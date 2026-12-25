package com.indigo.mobileobservatory.camera.frelit

import com.indigo.mobileobservatory.camera.*
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicBoolean
import org.junit.Assert.*
import org.junit.Test

class FrelitCameraTest {
    private class Fake : FrelitSession, FrameCallback {
        val begin = CountDownLatch(1)
        val received = CountDownLatch(1)
        val closed = CountDownLatch(1)
        val count = AtomicInteger()
        var frame: FrameData? = null
        var fail = false
        var missCount = AtomicInteger(0)
        var draining: CountDownLatch? = null
        val calls = AtomicInteger()
        val releases = AtomicInteger()
        override fun effectiveUs(requested: Long) = requested.toFloat()
        override fun heartbeat() {}
        override fun capture(us: Long, gain: Int, cancelled: AtomicBoolean, roi: Roi, dst: ByteArray): CaptureOutcome {
            calls.incrementAndGet()
            begin.countDown()
            if (us > 1_000_000) {
                while (!cancelled.get()) Thread.sleep(5)
                draining?.let { check(it.await(3, TimeUnit.SECONDS)) }
                return CaptureOutcome.CANCELLED
            }
            Thread.sleep(90)
            check(!fail) { "USB detached" }
            if (missCount.getAndDecrement() > 0) return CaptureOutcome.MISSED_FRAME
            check(dst.size == roi.width * roi.height * 2)
            return if (cancelled.get()) CaptureOutcome.CANCELLED else CaptureOutcome.OK
        }
        override fun close() { releases.incrementAndGet(); closed.countDown() }
        override fun onFrame(frame: FrameData) {
            this.frame = frame
            count.incrementAndGet()
            received.countDown()
        }
    }
    private fun exercise(block: (FrelitCamera, Fake) -> Unit) {
        val fake = Fake()
        val camera = FrelitCamera(fake, "test")
        try {
            camera.setRoi(Roi(2,4,640,480))
            block(camera, fake)
        } finally {
            camera.close()
            camera.close()
            assertTrue(fake.closed.await(2, TimeUnit.SECONDS))
        }
    }

    @Test fun singleFrame() = exercise { camera, fake ->
        camera.startSingleExposure(fake)
        assertTrue(fake.received.await(2, TimeUnit.SECONDS))
        Thread.sleep(180)
        assertEquals(1, fake.count.get())
        assertEquals(PixelFormat.BAYER_RG14, fake.frame!!.pixelFormat)
        assertEquals(camera.scienceCaptureGeneration, fake.frame!!.captureGeneration)
        assertTrue(camera.isCaptureStopped)
    }

    @Test fun missedFrameDoesNotPoisonSession() = exercise { camera, fake ->
        fake.missCount.set(2)
        camera.startCapture(fake)
        assertTrue(fake.received.await(3, TimeUnit.SECONDS))
        assertTrue(fake.calls.get() >= 3)
        assertTrue(fake.count.get() >= 1)
        camera.stopCapture()
        for (n in 0..100) { if (camera.isCaptureStopped) break; Thread.sleep(5) }
        assertTrue(camera.isCaptureStopped)
        // Session must still accept a new capture run after recoverable missed frames.
        camera.startSingleExposure(fake)
        Thread.sleep(250)
        assertTrue(fake.count.get() >= 2)
    }

    @Test fun switchWhilePreviousCaptureDrains() = exercise { camera, fake ->
        val drain = CountDownLatch(1)
        fake.draining = drain
        try {
            camera.setExposureTime(5_000_000f)
            camera.startCapture(fake)
            val oldId = camera.scienceCaptureGeneration
            assertTrue(fake.begin.await(2, TimeUnit.SECONDS))
            camera.stopCapture()
            assertFalse(camera.isCaptureStopped)
            camera.setExposureTime(406f)
            camera.startSingleExposure(fake)
            assertNotEquals(oldId, camera.scienceCaptureGeneration)
            assertThrows(IllegalStateException::class.java) { camera.startCapture(fake) }
            assertEquals(1, fake.calls.get())
            assertEquals(0, fake.count.get())
        } finally { drain.countDown() }
        assertTrue(fake.received.await(2, TimeUnit.SECONDS))
        assertEquals(2, fake.calls.get())
        assertEquals(1, fake.count.get())
        assertEquals(camera.scienceCaptureGeneration, fake.frame!!.captureGeneration)
    }

    @Test fun releaseOnceAfterUsbFinishes() = exercise { camera, fake ->
        val drain = CountDownLatch(1)
        fake.draining = drain
        camera.setExposureTime(5_000_000f)
        camera.startCapture(fake)
        try {
            assertTrue(fake.begin.await(2, TimeUnit.SECONDS))
            camera.close()
            camera.close()
            assertFalse(fake.closed.await(80, TimeUnit.MILLISECONDS))
        } finally { drain.countDown() }
        assertTrue(fake.closed.await(2, TimeUnit.SECONDS))
        assertEquals(1, fake.releases.get())
        assertEquals(0, fake.count.get())
    }

    @Test fun cancelThenRestart() = exercise { camera, fake ->
        camera.setExposureTime(3600_000_000f)
        camera.startCapture(fake)
        assertTrue(fake.begin.await(2, TimeUnit.SECONDS))
        Thread.sleep(20)
        camera.stopCapture()
        assertNull(camera.scienceCaptureGeneration)
        for (n in 0..100) { if (camera.isCaptureStopped) break; Thread.sleep(5) }
        assertTrue(camera.isCaptureStopped)
        assertEquals(0, fake.count.get())
        camera.setExposureTime(100000f)
        camera.startCapture(fake)
        assertTrue(fake.received.await(2, TimeUnit.SECONDS))
        camera.stopCapture()
        val stopped = fake.count.get()
        Thread.sleep(250)
        assertEquals(stopped, fake.count.get())
    }
    @Test fun rejectInvalidCfaAndSettings() = exercise { camera, _ ->
        for (roi in listOf(Roi(1,0,8,8),Roi(0,5,10,8),Roi(0,0,4929,3264),Roi(0,0,8,9))) {
            assertThrows(IllegalArgumentException::class.java) { camera.setRoi(roi) }
        }
        assertThrows(IllegalArgumentException::class.java) { camera.setPixelFormat(PixelFormat.MONO8) }
        assertThrows(IllegalArgumentException::class.java) { camera.setExposureTime(Float.NaN) }
    }
    @Test fun unplug() = exercise { camera, fake ->
        fake.fail = true
        camera.startCapture(fake)
        assertTrue(fake.begin.await(2, TimeUnit.SECONDS))
        Thread.sleep(300)
        assertTrue(camera.isCaptureStopped)
        assertEquals(0, fake.count.get())
        assertTrue(camera.lastCaptureError.orEmpty().contains("USB detached"))
    }
}
