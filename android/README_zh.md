# Nikon D5100 安卓 OTG 驱动 · FReLIT 1.3.0

[English](README.md) · [返回项目](../README_zh.md)

安卓手机通过 OTG 数据线直连 D5100。手机端需支持 USB Host、Android 8.0 或以上和 arm64-v8a。驱动提供给安卓应用集成，AAR 需要由应用加载。拍摄时无需电脑、Alpaca 服务或 INDI 服务。

## 连接和断开

1. 确认 D5100 供电充足、没有拍摄或写卡任务，拨盘置于 **M**。退出其他占用 USB 相机的应用。
2. 打开 OTG，连接相机。在已集成此驱动的靛空台中选择主相机 **Nikon D5100 · FReLIT 1.3 RAW14 (M)**，允许 USB 访问。普通 Nikon D5100 选项仍使用原有 PTP 驱动。
3. 驱动仅接受 `04b0:0429` 的高速 PTP 接口并校验机身固件指纹 `v1.01b`。不匹配时停止使用该模式。
4. FReLIT 会暂时改变机身设置，在相机 RAM 内运行配套程序。保持 USB 和供电稳定。先停止曝光，在应用内断开，等清理完成和机身恢复后再拔线。意外掉线后，确认机身没有写卡再重启相机。

## 构建

在仓库根目录运行。使用 Python 3.10+、JDK 17 或 21、rustup、Android SDK Platform 34 和 NDK 25.1.8937393。可用 `JAVA_HOME`、`ANDROID_HOME` 和 `ANDROID_NDK_HOME` 指定路径。其他 SDK 平台可通过 `--platform` 指定包含 android.jar 的目录。

```sh
rustup toolchain install 1.95.0 --profile minimal --target aarch64-linux-android
python android/build.py
```

构建脚本从 [firmware](../firmware/) 生成同版相机程序，验证 SHA-256 和 CRC32，校验 [INDI 通信源码](../indi/d5100_ptp_usb.cpp) 版本，只在 `android/build/` 生成适配后的源码和产物。脚本还会检查五个 JNI 入口。Windows 和 Linux 驱动源码保持独立。修改底层协议后需要重新验证再更新校验值。

### 方式一 · 独立安卓应用

将 `android/build/frelit-d5100-1.3.0.aar` 复制到应用模块的 `libs/`，在该模块的 Gradle 依赖中添加 `implementation(files("libs/frelit-d5100-1.3.0.aar"))`。应用负责枚举 USB 设备、调用 `UsbManager.requestPermission` 并等待用户授权。以下示例在单独的 USB 工作线程上拍摄一张 30 秒全幅图。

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

每次曝光使用新的 `AtomicBoolean(false)`，停止按钮调用同一对象的 `cancel.set(true)`。等函数返回再重用缓冲区或断开。短曝光或已开始的读图可能需要先完成。连续拍摄时只打开一次相机，用同一个串行工作线程拍摄，空闲时每 4 秒调用一次 `heartbeat()`。发生 I/O 错误时丢弃该帧并关闭会话，等待机身恢复再连接。

- 输出为 4928 × 3264 RGGB14，16 位小端右对齐，整帧 32,169,984 字节。支持 1×1，ROI 起点和尺寸必须为偶数。
- 请求曝光范围为 232–3,600,000,000 微秒，增益 0–300。默认测试增益为 100。可用 `effectiveUs()` 查询量化后的估计值。曝光时间未经外部标定。

### 方式二 · 靛空台现有适配层

`python android/build.py --native-only` 生成 `android/build/sdk-1.3.0/`。在已有 FReLIT 接入代码的靛空台版本中，将该目录复制到项目的 `out/frelit/sdk-1.3.0/`，确保内部直接包含 `jniLibs/` 和 `assets/`，运行 `.\Build.ps1 -NonCommercial`。该方式和 AAR 二选一，以免重复定义 FrelitNative。

[indigo](indigo/) 保留了手机实测的 Kotlin 适配器和单元测试，依赖靛空台的 Camera、DslrUsb、帧缓冲和协程接口。集成时仅在主相机列表追加独立选项，授权后调用 `FrelitUsb.open`，停止后等待 `isCaptureStopped`。断开是异步操作，等待日志 `D5100 USB released`。这些示例依赖宿主应用，不随通用 AAR 编译。

## 验证范围

```sh
python -m unittest discover -s tests
cd android
rustc --edition=2024 --test rust/lib.rs -o build/pixel-tests
```

运行生成的 `./build/pixel-tests`（Windows 下为 `.\build\pixel-tests.exe`）。Kotlin 测试在靛空台宿主工程中运行。

靛空台 1.3.0-r3 适配器实测单台 D5100，增益 100，全幅预览。三张 30 秒曝光平均到帧间隔约 31.43 秒，包含传输。两次 30 秒曝光在约 5 秒时取消，一次 60 秒曝光在约 8 秒时取消，均未收到多余帧。60 秒完整曝光、保存和序列拍摄尚未在手机上验证。

**已知问题**　取消后切回 100 毫秒预览，曾在 4 帧后报 `Mailbox did not acknowledge cmd=8`，界面帧率仍显示旧值。断开重连后再次取消并切回短曝光，31 秒内收到 21 帧。原因尚未确定。独立 AAR 已通过应用编译和打包验证，真机记录来自共享同一原生库的 Kotlin 适配器。

[PolyForm Noncommercial 1.0.0](../LICENSE) · 分发时保留 `assets/THIRD_PARTY_FRELIT.txt`。

Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)
