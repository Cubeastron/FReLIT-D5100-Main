# Nikon D5100 USB Host driver for Android · FReLIT 1.3.0

[简体中文](README_zh.md) · [Project](../README.md)

Use a D5100 over an OTG data cable with an arm64-v8a Android 8.0+ phone supporting USB Host. This is a library for an Android app. The phone operates the camera directly without a computer.

## Connect and disconnect

Use a powered, idle D5100 in **M** mode. Close other camera apps. Enable OTG, connect the camera and grant USB access. In an Indigo Observatory build with this integration, select **Nikon D5100 · FReLIT 1.3 RAW14 (M)** as the main camera. The ordinary Nikon D5100 entry keeps its original PTP path.

Only the high-speed PTP interface on `04b0:0429` and the verified `v1.01b` camera fingerprint are supported. Stop if the checks fail. FReLIT temporarily changes camera settings and runs the bundled program in camera RAM. Keep power and USB connected until capture stops, the app disconnects and the camera recovers. After an unexpected disconnect, let any card writes finish before restarting the camera.

## Build

Run from the repository root with Python 3.10+, JDK 17 or 21, rustup, Android SDK Platform 34 and NDK 25.1.8937393. Set `JAVA_HOME`, `ANDROID_HOME` and `ANDROID_NDK_HOME` as needed. Use `--platform` to select another folder containing android.jar.

```sh
rustup toolchain install 1.95.0 --profile minimal --target aarch64-linux-android
python android/build.py
```

The build compiles the shared [PTP transport](../indi/d5100_ptp_usb.cpp) directly against `AndroidUsbTransport` (`-DFRELIT_ANDROID`) and the tracked [firmware generator](../firmware/), verifying the payload SHA-256 and CRC32 and all five JNI exports. Generated files stay under `android/build/`.

### Standalone AAR

Copy `android/build/frelit-d5100-1.3.0.aar` to your app module's `libs/` and add `implementation(files("libs/frelit-d5100-1.3.0.aar"))` to its Gradle dependencies. Enumerate devices and wait for the result of `UsbManager.requestPermission` before calling this example on a dedicated background worker.

```kotlin
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import com.indigo.mobileobservatory.camera.frelit.D5100
import java.util.concurrent.atomic.AtomicBoolean

fun takeFrame(manager: UsbManager, device: UsbDevice, cancel: AtomicBoolean): ByteArray? {
    require(D5100.matches(device) && manager.hasPermission(device))
    val frame = ByteArray(D5100.WIDTH * D5100.HEIGHT * 2)
    return D5100.open(manager, device).use { camera ->
        val ok = camera.capture(30_000_000L, 100, cancel,
            0, 0, D5100.WIDTH, D5100.HEIGHT, frame)
        if (ok) frame else null
    }
}
```

Allocate a new `AtomicBoolean(false)` per frame. To abort, call `cancel.set(true)` from another thread; cancellation works during long-exposure holds (waking within 20 ms) and between ~958 KB chunks during download. Wait for capture to return before recycling the buffer or disconnecting. For repeated captures keep one session open on a serial worker and call `heartbeat()` every four seconds when idle. Hold a partial `PowerManager.WakeLock` in the host app during long exposures so the CPU stays awake across keepalive intervals. Recoverable missed frames throw `D5100.MissedFrameException` without failing the session (short exposures already auto-retry up to 2 times in native code); only fatal transport errors poison the session and require closing and reopening.

- Full frame is 4928 × 3264 RGGB14, right-aligned in little-endian 16-bit words, 32,169,984 bytes. Use 1×1 and even offsets and dimensions for subframes.
- Request 232–3,600,000,000 µs and gain 0–300. Tests used gain 100. Use `effectiveUs()` for the quantized estimate. Timing lacks external calibration.

### Existing Indigo Observatory integration

Run `python android/build.py --native-only`. In an Indigo checkout already wired for FReLIT, copy `android/build/sdk-1.3.0/` to `out/frelit/sdk-1.3.0/` with `jniLibs/` and `assets/` directly inside. Run `.\Build.ps1 -NonCommercial`. Choose one integration per app because both define FrelitNative.

[indigo](indigo/) contains the tested Kotlin adapter and host unit tests. They use Indigo's Camera, DslrUsb, buffer and coroutine interfaces and are excluded from the standalone AAR. Add a separate main-camera entry, open via `FrelitUsb.open` after permission, wait for `isCaptureStopped` on stop, then wait for `D5100 USB released` after asynchronous close.

## Verification

```sh
python -m unittest discover -s tests
cd android
rustc --edition=2024 --test rust/lib.rs -o build/pixel-tests
```

Run `./build/pixel-tests` (Windows `.\build\pixel-tests.exe`). Run the Kotlin tests in the Indigo host.

On an arm64 Android 13 phone (OPPO PEYM00) with Indigo `1.3.0-r4` (5 s sparse keepalive, `ExecReliable` retries, chunked download abort, and recoverable `MissedFrame` handling), live OTG verification passed:
- Initial `100 ms` full-frame `4928 × 3264` RGGB14 preview at `0.7 fps` (`32,169,984 bytes`).
- **Cancel-to-100 ms regression**: five consecutive long-exposure aborts (`30 s`, `60 s`, `600 s`, `300 s`, and `120 s` across a 5 s keepalive boundary) each followed immediately by `100 ms` preview, then 45 s of sustained full-frame `100 ms` preview at steady `0.7 fps` with zero stalls or session failures (resolving the earlier `cmd=8` session-poisoning issue).
- Mid-transfer preview pause and resume, a complete `60 s` full-frame capture saved to the gallery, and clean disconnect (`D5100 USB released`).

The standalone AAR and Indigo APK were built and verified with Rust (5/5, including `tests/shutter_golden.json`) and Kotlin (`FrelitCameraTest`, 7/7) unit tests.

[PolyForm Noncommercial 1.0.0](../LICENSE) · Preserve `assets/THIRD_PARTY_FRELIT.txt` when distributing.

Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)
