# FReLIT D5100 Main

[English](README.md)

在 Windows 或 Linux 上把一台 Nikon D5100 用作一台天文主相机。主摄一次曝光覆盖整个 **4928 × 3264** 有效成像区，1×1 时输出 **原生 14 位 RGGB**。FITS 使用 16 位容器保存像素。驱动支持子帧、合并像素、增益和模拟拍摄。

| 平台 | 拍摄软件里的设备 | 从零安装 |
| --- | --- | --- |
| Windows · N.I.N.A.（ASCOM Alpaca） | `VirtualCMOS D5100 Main (14-bit)` · `camera/0` | [Windows 与 N.I.N.A.](docs/installation.zh-CN.md#windows-与-nina) |
| RDK X5 · KStars/Ekos Flatpak | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [RDK X5 与 KStars Flatpak 本地模式](docs/installation.zh-CN.md#rdk-x5-与-kstars-flatpak-本地模式) |
| Linux · 原生 KStars/Ekos | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [Linux 原生 KStars](docs/installation.zh-CN.md#linux-原生-kstars) |

使用原厂 Nikon D5100，已验证的固件指纹为 `v1.01b`。将模式拨盘设为 **M** 档，用 USB 数据线连接。同一时间只让一套拍摄软件使用相机。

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

Alpaca 桥接、Nikon PTP/USB 通信和 FR80 RAM 载荷基于 [Narrowcat/FReLIT-CMOS](https://github.com/Narrowcat/FReLIT-CMOS)。本仓库包含 Windows 和 Linux 驱动、载荷生成器及安装说明。两个平台都从 `firmware/` 的 Python 源码生成同一份载荷。成像尺寸和相机端接口见[硬件与邮箱协议](docs/hardware-contract.md)。

采用 [PolyForm Noncommercial 1.0.0](LICENSE) 许可。

> Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)
