package com.indigo.mobileobservatory.camera.frelit

import com.indigo.mobileobservatory.camera.*
import com.indigo.mobileobservatory.camera.FloatRange
import com.indigo.mobileobservatory.stacking.PixelTraits
import com.indigo.mobileobservatory.stacking.SampleAlignment
import kotlinx.coroutines.flow.MutableStateFlow
import java.util.concurrent.ScheduledThreadPoolExecutor
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

internal enum class CaptureOutcome {
    OK,
    CANCELLED,
    MISSED_FRAME,
}

internal interface FrelitSession {
    fun effectiveUs(requested: Long): Float
    fun heartbeat()
    fun capture(us: Long, gain: Int, cancelled: AtomicBoolean, roi: Roi, dst: ByteArray): CaptureOutcome
    fun close()
}

/**
 * Only the camera worker touches the USB session. A pending integration never blocks STOP.
 * Host apps should hold a partial PowerManager.WakeLock during long exposures so the CPU
 * does not sleep across keepalive intervals.
 */
internal class FrelitCamera(
    private val session: FrelitSession, serial: String
) : Camera, CameraSingleExposureCapable {
    override val cameraInfo = CameraInfo("Nikon D5100 (FReLIT)", serial, 4928, 3264, 14, "Sony IMX071")
    override val currentPixelFormat = PixelFormat.BAYER_RG14
    override val supportedPixelFormats = listOf(currentPixelFormat)
    override val sciencePixelTraits = PixelTraits(alignment = SampleAlignment.RIGHT,
        validBits = 14, bayerPatternAtOutput = false)
    override val isOpen = MutableStateFlow(true)
    override val isCapturing = MutableStateFlow(false)
    override val hwExposureMaxUs = 3_600_000_000f
    private var requestedUs = 100_000L
    @Volatile override var currentExposureUs = session.effectiveUs(requestedUs)
        private set
    @Volatile override var currentGain = 100f
        private set
    override val gainRange get() = FloatRange(0f, 300f, currentGain)
    override val exposureRange get() = FloatRange(232f, hwExposureMaxUs, currentExposureUs)
    override var longExposureEnabled = false
    private val full = Roi(0, 0, 4928, 3264)
    @Volatile override var currentRoi = full
        private set
    override val cropInfo get() = currentRoi.let { CropInfo(it.x, it.y, it.width, it.height) }
    override val roiOffsetXStep = 2
    override val roiOffsetYStep = 2
    override val roiWidthStep = 2
    override val roiHeightStep = 2
    @Volatile override var lastCaptureError: String? = null
        private set
    private val pool = ReusableByteArrayPool(2)
    private val runs = CaptureGeneration()
    override val scienceCaptureGeneration get() = runs.scienceGeneration
    private val busy = AtomicBoolean(false)
    override val isCaptureStopped get() = !isCapturing.value && !busy.get()
    private var frameId = 0L
    private val worker = ScheduledThreadPoolExecutor(1) { r -> Thread(r, "D5100-USB") }.apply {
        removeOnCancelPolicy = true
        executeExistingDelayedTasksAfterShutdownPolicy = false
    }
    private var scheduled: ScheduledFuture<*>? = null
    private var cancellation = AtomicBoolean()
    private var revision = 0L
    private data class Settings(val revision: Long, val roi: Roi, val gain: Int, val us: Long)
    private var callback: FrameCallback? = null
    private var single = false
    private var runId = 0L
    private var failed = false

    init {
        worker.scheduleWithFixedDelay({
            if (isOpen.value && !failed) {
                try { session.heartbeat() } catch (e: Throwable) { fail(e) }
            }
        }, 4, 4, TimeUnit.SECONDS)
    }

    override fun startCapture(callback: FrameCallback) = start(callback, false)
    override fun startSingleExposure(callback: FrameCallback) = start(callback, true)

    @Synchronized private fun start(cb: FrameCallback, once: Boolean) {
        // An old, cancelled transfer may still be draining. The single USB worker
        // serializes the new run behind it. isCaptureStopped must remain false
        // until the actual transfer finishes, especially before a mount move.
        check(isOpen.value && !failed) { lastCaptureError ?: "D5100 closed" }
        check(!isCapturing.value) { "D5100 already capturing" }
        runs.stop()
        runId = runs.begin(verifiedSettings = true)
        callback = cb
        single = once
        isCapturing.value = true
        queueExposure()
    }

    @Synchronized private fun queueExposure() {
        val id = runId
        val settings = Settings(revision, currentRoi, currentGain.toInt(), requestedUs)
        val flag = AtomicBoolean()
        cancellation = flag
        scheduled = worker.schedule({ deliver(id, settings, flag) }, 0, TimeUnit.MILLISECONDS)
    }

    private fun valid(id: Long, settings: Settings) =
        runs.isActive(id) && revision == settings.revision && isCapturing.value

    private fun perform(id: Long, settings: Settings, operation: () -> Unit) {
        synchronized(this) {
            if (!valid(id, settings)) return
            busy.set(true)
        }
        try { operation() } catch (e: Throwable) { fail(e) } finally { busy.set(false) }
    }

    private fun deliver(id: Long, settings: Settings, flag: AtomicBoolean) = perform(id, settings) {
        val r = settings.roi
        val bytes = pool.acquire(r.width * r.height * 2)
        val outcome: CaptureOutcome
        try {
            outcome = session.capture(settings.us, settings.gain, flag, r, bytes)
            when (outcome) {
                CaptureOutcome.CANCELLED -> {
                    pool.release(bytes)
                    return@perform
                }
                CaptureOutcome.MISSED_FRAME -> {
                    // Camera is cleanly idle; record diagnostic without poisoning the session.
                    pool.release(bytes)
                    lastCaptureError = "D5100: missed frame (recoverable)"
                }
                CaptureOutcome.OK -> {
                    lastCaptureError = null
                    val cb = synchronized(this) { if (valid(id, settings)) callback else null }
                    if (cb == null) { pool.release(bytes); return@perform }
                    cb.onFrame(FrameData(bytes, r.width, r.height, currentPixelFormat, ++frameId,
                        System.currentTimeMillis(), captureGeneration = id))
                }
            }
        } catch (e: Throwable) {
            pool.release(bytes)
            throw e
        }
        synchronized(this) {
            if (valid(id, settings)) {
                if (single) {
                    callback = null
                    isCapturing.value = false
                } else queueExposure()
            }
        }
    }

    @Synchronized private fun fail(e: Throwable) {
        failed = true
        lastCaptureError = "D5100: " + (e.message ?: e.javaClass.simpleName)
        stopCapture()
    }

    @Synchronized override fun stopCapture() {
        cancellation.set(true)
        runs.stop()
        scheduled?.cancel(false)
        scheduled = null
        callback = null
        isCapturing.value = false
    }

    @Synchronized override fun close() {
        if (!isOpen.value) return
        isOpen.value = false
        stopCapture()
        // Android may discard queued zero-delay tasks when shutdown() is called
        // with delayed execution disabled. Let the final USB task shut itself down.
        worker.execute {
            try {
                session.close()
            } finally {
                pool.clear()
                worker.shutdown()
            }
        }
    }

    private fun changed() {
        revision++
        runs.invalidateScience()
        if (isCapturing.value) {
            cancellation.set(true)
            scheduled?.cancel(false)
            queueExposure()
        }
    }

    @Synchronized override fun setExposureTime(us: Float) {
        require(us.isFinite())
        val value = us.coerceIn(exposureRange.min, hwExposureMaxUs).toLong()
        if (value != requestedUs) {
            requestedUs = value
            currentExposureUs = session.effectiveUs(value)
            changed()
        }
    }
    @Synchronized override fun setGain(value: Float) {
        require(value.isFinite())
        val gain = value.coerceIn(0f, 300f).toInt().toFloat()
        if (gain != currentGain) { currentGain = gain; changed() }
    }
    @Synchronized override fun setRoi(roi: Roi) {
        require(roi.width in roiMinWidth..full.width && roi.height in roiMinHeight..full.height &&
            roi.x in 0..(full.width - roi.width) && roi.y in 0..(full.height - roi.height) &&
            (roi.x or roi.y or roi.width or roi.height) and 1 == 0) { "Invalid D5100 Bayer ROI" }
        if (roi != currentRoi) { currentRoi = roi; changed() }
    }
    override fun resetRoi() = setRoi(full)
    override fun setPixelFormat(format: PixelFormat) { require(format == currentPixelFormat) }
    override fun adjustGainForExposure(stops: Float) = currentGain
    override fun recycleBuffer(buf: ByteArray) = pool.release(buf)
}
