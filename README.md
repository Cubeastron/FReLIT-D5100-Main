# FReLIT D5100 Main

[简体中文](README_zh.md)

Use a Nikon D5100 as one astronomy camera on Windows or Linux. The main camera uses the entire **4928 × 3264** active image area in a single exposure and outputs **native 14-bit RGGB** at 1×1. FITS stores the samples in a 16-bit container. The drivers support subframes, binning, gain and simulated capture.

| Platform | Camera shown in the capture software | From-scratch setup |
| --- | --- | --- |
| Windows · N.I.N.A. over ASCOM Alpaca | `VirtualCMOS D5100 Main (14-bit)` · `camera/0` | [Windows and N.I.N.A.](docs/installation.md#windows-and-nina) |
| RDK X5 · KStars/Ekos Flatpak | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [RDK X5 with KStars Flatpak](docs/installation.md#rdk-x5-with-kstars-flatpak) |
| Linux · native KStars/Ekos | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [Native KStars on Linux](docs/installation.md#native-kstars-on-linux) |

Use a stock Nikon D5100 with the verified firmware fingerprint `v1.01b`, set the mode dial to **M**, and connect it with a USB data cable. Let one capture application use the camera at a time.

## Windows quick start

[Download the portable Windows ZIP](https://github.com/Cubeastron/FReLIT-D5100-Main/releases/latest/download/FReLIT-D5100-Main-Windows.zip), extract it and double-click `VirtualCmosAlpaca.exe`. Refresh the camera list in N.I.N.A. and select `VirtualCMOS D5100 Main (14-bit)`. [Detailed Windows setup](docs/installation.md#windows-and-nina)

## Build from source

Clone this repository and enter its directory.

~~~sh
git clone https://github.com/Cubeastron/FReLIT-D5100-Main.git
cd FReLIT-D5100-Main
~~~

**Windows PowerShell** with Python 3 installed.

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\alpaca\build.ps1
.\alpaca\bin\VirtualCmosAlpaca.exe --mock
~~~

**Linux** with the INDI and libusb development packages installed.

~~~sh
make -C indi
./indi/d5100_libusb_test --mock
~~~

For USB permissions, driver registration, Ekos Auto Connect and your first full-frame FITS, follow the [complete installation guide](docs/installation.md). An assistant with access to the target computer can follow the [AI installation prompt](docs/installation.md#ai-assisted-installation).

## Source and license

The Alpaca bridge, Nikon PTP/USB transport, and FR80 RAM payload are based on [Narrowcat/FReLIT-CMOS](https://github.com/Narrowcat/FReLIT-CMOS). The Windows and Linux drivers, payload builder, and installation instructions are included here. Both builds generate the same payload from the Python sources in `firmware/`. See the [hardware and mailbox contract](docs/hardware-contract.md) for image geometry and the camera-side interface.

Licensed under [PolyForm Noncommercial 1.0.0](LICENSE).

> Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)
