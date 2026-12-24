# FReLIT D5100 Main

[English](README.md)

在 Windows、Linux 或 Android 上将 Nikon D5100 用作天文主相机。主摄一次曝光覆盖整个 **4928 × 3264** 有效成像区，1×1 时输出 **原生 14 位 RGGB**。FITS 使用 16 位容器保存像素。三个平台均支持子帧和增益。Windows 和 Linux 还支持合并像素和模拟拍摄。

| 平台 | 拍摄软件里的设备 | 从零安装 |
| --- | --- | --- |
| Windows · N.I.N.A.（ASCOM Alpaca） | `VirtualCMOS D5100 Main (14-bit)` · `camera/0` | [Windows 与 N.I.N.A.](docs/installation.zh-CN.md#windows-与-nina) |
| RDK X5 · KStars/Ekos Flatpak | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [RDK X5 与 KStars Flatpak 本地模式](docs/installation.zh-CN.md#rdk-x5-与-kstars-flatpak-本地模式) |
| Linux · 原生 KStars/Ekos | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [Linux 原生 KStars](docs/installation.zh-CN.md#linux-原生-kstars) |
| Android · 手机 OTG 直连，arm64 | 靛空台中的 `Nikon D5100 · FReLIT 1.3 RAW14 (M)` | [安卓驱动、构建与实测](android/README_zh.md) |

使用原厂 Nikon D5100，已验证的固件指纹为 `v1.01b`。将模式拨盘设为 **M** 档，用 USB 数据线连接。同一时间只让一套拍摄软件使用相机。

## 1.3 支持提前取消长曝光（实验功能）

将 [v1.3.0 Windows 免安装包](https://github.com/Cubeastron/FReLIT-D5100-Main/releases/tag/v1.3.0) 完整解压到独立目录，或从源码编译。驱动和机内 RAM 程序必须使用同一版本。

所有曝光都由 SHR 电子滚动快门启动。短于 0.4 秒时直接用 SHR/SVR 计时。从 0.4 秒起，驱动等有效行都开始积分后，用 PS06 暂停读出计时。机身时钟控制延长时间，每张照片只做一次积分。取消时，驱动提前恢复读出、丢弃这一帧，返回空闲后即可再拍。

**读出间隙休眠**。每次读出完成后，传感器回到 PS06 低功耗状态，减少持续扫描。

在 Windows 上用 D5100 真机测试，30 秒曝光中途取消后约 **0.48～0.79 秒**恢复空闲。短曝光和已开始的 USB 下载仍需收尾，耗时取决于所处阶段。取消不保存半张照片。退出时保持供电和 USB 连接，直到驱动清理完毕。

最短设置约 232 微秒，输入 0.00025 秒时取约 261 微秒。行周期估计为 29 微秒，长曝光的延长段使用毫秒时钟。时间未经外部标定。软件上限为 3600 秒，真机完整拍摄到 60 秒。另一次设为 300 秒，拍摄 5.5 秒后取消，0.477 秒恢复空闲。

**RDK X5 真机验证**通过。KStars 3.8.5 Flatpak 中的 Ekos 启动和重启后均自动连接一台 D5100。分别设置 1 秒、0.00025 秒和 5 秒曝光，三张全幅 FITS 均保存成功。两次 30 秒曝光都在约 2 秒时取消，其中一次计时测得驱动约 **0.66 秒**恢复空闲。[安装与升级](docs/installation.zh-CN.md#rdk-x5-与-kstars-flatpak-本地模式) · [测试记录](docs/hardware-contract.md#rdk-x5-and-ekos-in-13)

## Windows 快速开始

[下载 Windows 免安装 ZIP](https://github.com/Cubeastron/FReLIT-D5100-Main/releases/latest/download/FReLIT-D5100-Main-Windows.zip)，全部解压后双击 `VirtualCmosAlpaca.exe`。在 N.I.N.A. 刷新相机列表并选择 `VirtualCMOS D5100 Main (14-bit)`。[详细连接步骤](docs/installation.zh-CN.md#windows-与-nina)

## 从源码编译

克隆本仓库并进入工程目录。

~~~sh
git clone https://github.com/Cubeastron/FReLIT-D5100-Main.git
cd FReLIT-D5100-Main
~~~

**Windows PowerShell**，需安装 Python 3。

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\alpaca\build.ps1
.\alpaca\bin\VirtualCmosAlpaca.exe --mock
~~~

**Linux**，需安装 INDI 和 libusb 开发包。

~~~sh
make -C indi
./indi/d5100_libusb_test --mock
~~~

USB 权限、驱动注册、Ekos 自动连接和第一张全幅 FITS 的完整步骤见[从零安装指南](docs/installation.zh-CN.md)。如果由 AI 操作目标机器，可直接使用[安装提示词](docs/installation.zh-CN.md#交给-ai-安装)。

## 源码来源与许可

Alpaca 桥接、Nikon PTP/USB 通信和 FR80 RAM 载荷基于 [Narrowcat/FReLIT-CMOS](https://github.com/Narrowcat/FReLIT-CMOS)。本仓库包含 Windows、Linux 和 Android 驱动、载荷生成器及安装说明。三个平台都从 `firmware/` 的 Python 源码生成同一份载荷。成像尺寸和相机端接口见[硬件与邮箱协议](docs/hardware-contract.md)。

采用 [PolyForm Noncommercial 1.0.0](LICENSE) 许可。

> Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)
