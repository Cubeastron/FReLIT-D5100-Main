package com.indigo.mobileobservatory.camera.frelit;

import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbEndpoint;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import java.io.Closeable;
import java.io.IOException;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * One authorized USB Host camera. Use a single background worker for all calls.
 * Another thread may set the per-exposure cancellation flag at any time, including
 * during frame download.
 *
 * <p>Host apps performing long exposures should hold a partial {@code PowerManager.WakeLock}
 * for the duration of the capture so the CPU does not sleep across keepalive intervals.
 */
public final class D5100 implements Closeable {
    public static final int WIDTH = 4928, HEIGHT = 3264;
    private static final AtomicBoolean held = new AtomicBoolean();
    private final FrelitNative driver;
    private final UsbDeviceConnection connection;
    private final UsbInterface ptp;
    private boolean closed;
    private boolean failed;

    /**
     * Recoverable frame drop (e.g. sensor readout deadline missed). The camera has
     * already returned to clean PS06 idle; the session remains usable without reopening.
     */
    public static final class MissedFrameException extends IOException {
        public MissedFrameException(String message) { super(message); }
    }

    private D5100(FrelitNative driver, UsbDeviceConnection connection, UsbInterface ptp) {
        this.driver = driver;
        this.connection = connection;
        this.ptp = ptp;
    }

    public static boolean matches(UsbDevice device) {
        return device.getVendorId() == 0x04b0 && device.getProductId() == 0x0429;
    }

    private static UsbInterface findInterface(UsbDevice device) throws IOException {
        for (int i = 0; i < device.getInterfaceCount(); i++) {
            UsbInterface usb = device.getInterface(i);
            if (usb.getInterfaceClass() != UsbConstants.USB_CLASS_STILL_IMAGE) continue;
            boolean in = false, out = false;
            for (int j = 0; j < usb.getEndpointCount(); j++) {
                UsbEndpoint ep = usb.getEndpoint(j);
                if (ep.getType() != UsbConstants.USB_ENDPOINT_XFER_BULK || ep.getMaxPacketSize() != 512)
                    continue;
                in |= ep.getAddress() == 0x81;
                out |= ep.getAddress() == 0x02;
            }
            if (in && out) return usb;
        }
        throw new IOException("D5100 high-speed PTP interface missing");
    }

    /** The host must obtain USB permission first. Only open with the dial in M. */
    public static D5100 open(UsbManager manager, UsbDevice device) throws IOException {
        if (!matches(device)) throw new IllegalArgumentException("Expected Nikon D5100");
        if (!manager.hasPermission(device)) throw new SecurityException("USB permission required");
        UsbInterface ptp = findInterface(device);
        FrelitNative driver = new FrelitNative();
        if (!held.compareAndSet(false, true)) throw new IOException("D5100 already in use");
        UsbDeviceConnection conn = null;
        boolean claimed = false, opened = false;
        try {
            conn = manager.openDevice(device);
            if (conn == null) throw new IOException("D5100 USB open failed");
            claimed = conn.claimInterface(ptp, true);
            if (!claimed) throw new IOException("D5100 interface busy");
            D5100 camera = new D5100(driver, conn, ptp);
            driver.open(conn.getFileDescriptor(), 0x81, 0x02, 512, 512, 100);
            opened = true;
            return camera;
        } finally {
            if (!opened) release(conn, claimed ? ptp : null);
        }
    }

    private static void release(UsbDeviceConnection conn, UsbInterface usb) {
        try {
            if (conn != null) {
                try {
                    if (usb != null) conn.releaseInterface(usb);
                } finally {
                    conn.close();
                }
            }
        } finally {
            held.set(false);
        }
    }

    private void checkReady() throws IOException {
        if (closed || failed) throw new IOException("D5100 session closed or failed");
    }

    /** Send once every four seconds when idle on the same worker as capture. */
    public synchronized void heartbeat() throws IOException {
        checkReady();
        try {
            driver.heartbeat();
        } catch (IOException e) {
            failed = true;
            throw e;
        }
    }

    private static void checkExposure(long us) {
        if (us < 232 || us > 3_600_000_000L) throw new IllegalArgumentException("Exposure in us");
    }

    /** Approximate effective setting in microseconds, including line quantization. */
    public float effectiveUs(long requestedUs) {
        checkExposure(requestedUs);
        return driver.effectiveUs(requestedUs);
    }

    /**
     * Fills dst with right-aligned RGGB14 in little-endian 16-bit words.
     * False means cancelled (during exposure or download). Discard dst on cancellation or exception.
     * Throws {@link MissedFrameException} on a recoverable missed frame without failing the session.
     * Allocate a fresh flag per request and never reset it during a capture.
     */
    public synchronized boolean capture(long us, int gain, AtomicBoolean cancel,
                                        int x, int y, int w, int h, byte[] dst) throws IOException {
        checkReady();
        checkExposure(us);
        if (gain < 0 || gain > 300 || cancel == null || dst == null ||
            w <= 0 || w > WIDTH || h <= 0 || h > HEIGHT ||
            x < 0 || x > WIDTH - w || y < 0 || y > HEIGHT - h ||
            ((x | y | w | h) & 1) != 0 || dst.length != w * h * 2)
            throw new IllegalArgumentException("Invalid gain, cancellation flag, Bayer ROI or buffer");
        if (cancel.get()) return false;
        try {
            int outcome = driver.capture(us, gain, cancel, x, y, w, h, dst);
            if (outcome == FrelitNative.CAPTURE_CANCELLED) return false;
            if (outcome == FrelitNative.CAPTURE_MISSED_FRAME) {
                throw new MissedFrameException("D5100 missed frame (camera idle, session intact)");
            }
            return !cancel.get();
        } catch (MissedFrameException e) {
            throw e;
        } catch (IOException e) {
            failed = true;
            throw e;
        }
    }

    /** Cancel any in-flight frame first. Wait for close to return before unplugging. */
    @Override public synchronized void close() throws IOException {
        if (closed) return;
        closed = true;
        try {
            driver.close();
        } finally {
            release(connection, ptp);
        }
    }
}
