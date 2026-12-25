package com.indigo.mobileobservatory.camera.frelit

import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.util.Log
import com.indigo.mobileobservatory.camera.Roi
import com.indigo.mobileobservatory.camera.dslr.DslrUsb
import java.util.concurrent.atomic.AtomicBoolean

internal object FrelitNative {
    const val CAPTURE_OK = 0
    const val CAPTURE_CANCELLED = 1
    const val CAPTURE_MISSED_FRAME = 2

    init { System.loadLibrary("frelit_d5100") }
    external fun open(fd: Int, input: Int, output: Int, inPacket: Int, outPacket: Int, gain: Int)
    external fun effectiveUs(us: Long): Float
    external fun heartbeat()
    external fun capture(us: Long, gain: Int, cancelled: AtomicBoolean, x: Int, y: Int, w: Int, h: Int, dst: ByteArray): Int
    external fun close()
}

internal object FrelitUsb {
    private val held = AtomicBoolean()
    fun matches(device: UsbDevice) = device.vendorId == 0x04b0 && device.productId == 0x0429
    fun open(manager: UsbManager, device: UsbDevice): FrelitCamera {
        check(matches(device) && manager.hasPermission(device))
        val ep = checkNotNull(DslrUsb.findPtpInterface(device))
        check(held.compareAndSet(false, true)) { "D5100 is still disconnecting" }
        try {
            val conn = checkNotNull(manager.openDevice(device)) { "D5100 USB open failed" }
            var claimed = false
            var opened = false
            fun release() {
                try {
                    if (opened) FrelitNative.close()
                } finally {
                    try {
                        if (claimed) conn.releaseInterface(ep.usbInterface)
                    } finally {
                        conn.close()
                    }
                }
            }
            try {
                claimed = conn.claimInterface(ep.usbInterface, true)
                check(claimed) { "D5100 USB interface busy" }
                val serial = runCatching { device.serialNumber }.getOrNull() ?: device.deviceName
                FrelitNative.open(conn.fileDescriptor, ep.bulkIn.address, ep.bulkOut.address,
                    ep.bulkIn.maxPacketSize, ep.bulkOut.maxPacketSize, 100)
                opened = true
                Log.i("FReLIT", "D5100 v1.3.0 open OK, 4928x3264 RGGB14")
                return FrelitCamera(object : FrelitSession {
                    private var first = true
                    override fun heartbeat() = FrelitNative.heartbeat()
                    override fun effectiveUs(requested: Long) = FrelitNative.effectiveUs(requested)
                    override fun capture(us: Long, gain: Int, cancelled: AtomicBoolean, roi: Roi, dst: ByteArray): CaptureOutcome {
                        val rc = FrelitNative.capture(us, gain, cancelled, roi.x, roi.y, roi.width, roi.height, dst)
                        if (rc == FrelitNative.CAPTURE_CANCELLED || cancelled.get()) return CaptureOutcome.CANCELLED
                        if (rc == FrelitNative.CAPTURE_MISSED_FRAME) {
                            Log.w("FReLIT", "Recoverable missed frame: exposureUs=$us gain=$gain $roi (session intact)")
                            return CaptureOutcome.MISSED_FRAME
                        }
                        if (first) {
                            Log.i("FReLIT", "First D5100 frame: exposureUs=$us gain=$gain $roi, ${dst.size} bytes")
                            first = false
                        }
                        return CaptureOutcome.OK
                    }
                    override fun close() {
                        try {
                            release()
                            Log.i("FReLIT", "D5100 USB released")
                        } finally { held.set(false) }
                    }
                }, "FReLIT-$serial")
            } catch (e: Throwable) {
                release()
                throw e
            }
        } catch (e: Throwable) {
            held.set(false)
            throw e
        }
    }
}
