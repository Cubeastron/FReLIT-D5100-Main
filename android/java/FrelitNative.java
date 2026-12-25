package com.indigo.mobileobservatory.camera.frelit;

import java.io.IOException;
import java.util.concurrent.atomic.AtomicBoolean;

// Matches the Kotlin object in the alternative Indigo integration.
final class FrelitNative {
    static final int CAPTURE_OK = 0;
    static final int CAPTURE_CANCELLED = 1;
    static final int CAPTURE_MISSED_FRAME = 2;

    static { System.loadLibrary("frelit_d5100"); }

    native void open(int fd, int in, int out, int inPacket, int outPacket, int gain) throws IOException;
    native float effectiveUs(long us);
    native void heartbeat() throws IOException;
    native int capture(long us, int gain, AtomicBoolean cancelled, int x, int y, int w, int h,
                       byte[] dst) throws IOException;
    native void close() throws IOException;
}
