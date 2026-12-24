# FReLIT D5100 Main

[简体中文](README_zh.md)

Use a Nikon D5100 as one astronomy camera on Windows, Linux or Android. The main camera uses the entire **4928 × 3264** active image area in a single exposure and outputs **native 14-bit RGGB** at 1×1. FITS stores the samples in a 16-bit container. All three support subframes and gain. Windows and Linux also support binning and simulated capture.

| Platform | Camera shown in the capture software | From-scratch setup |
| --- | --- | --- |
| Windows · N.I.N.A. over ASCOM Alpaca | `VirtualCMOS D5100 Main (14-bit)` · `camera/0` | [Windows and N.I.N.A.](docs/installation.md#windows-and-nina) |
| RDK X5 · KStars/Ekos Flatpak | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [RDK X5 with KStars Flatpak](docs/installation.md#rdk-x5-with-kstars-flatpak) |
| Linux · native KStars/Ekos | `FReLIT D5100 Full Frame` · `indi_frelit_d5100_main` | [Native KStars on Linux](docs/installation.md#native-kstars-on-linux) |
| Android · USB Host (OTG), arm64 | `Nikon D5100 · FReLIT 1.3 RAW14 (M)` in Indigo Observatory | [Android driver and AAR](android/README.md) |

Use a stock Nikon D5100 with the verified firmware fingerprint `v1.01b`, set the mode dial to **M**, and connect it with a USB data cable. Let one capture application use the camera at a time.

## Interruptible long exposures in 1.3 (experimental)

Extract the [v1.3.0 Windows package](https://github.com/Cubeastron/FReLIT-D5100-Main/releases/tag/v1.3.0) into a separate folder or build from source. Keep the driver and its matching RAM payload together.

All exposures start with the SHR rolling electronic shutter. Below 0.4 s the sensor uses SHR/SVR directly. For longer settings the driver uses PS06 to pause readout while all active rows integrate. The camera clock times the extension. Aborting releases the hold early and discards the single frame. Start the next exposure once the device is idle.

Between captures the sensor returns to PS06 standby to reduce active readout time.

Windows USB tests on one D5100 returned to idle in **0.48–0.79 s** after aborting 30 s exposures. A short capture or USB transfer in progress still needs to finish. Leave power and USB connected until cleanup completes.

The minimum setting is about 232 µs. A 0.00025 s request selects about 261 µs. The estimated line interval is 29 µs and the extension uses a millisecond timer. Times lack external calibration. Full-frame captures reached 60 s. A 300 s request was cancelled after 5.5 s and returned to idle in 0.477 s. The software limit remains 3600 s.

On **RDK X5 with KStars 3.8.5 Flatpak**, Ekos automatically connected to one D5100 on startup and reconnected after a restart. It saved full-frame FITS files at requested exposures of 1 s, 0.00025 s and 5 s. Both 30 s exposures were cancelled about 2 s in. In the timed run the driver returned to idle about **0.66 s** after cancellation. [Setup and upgrade](docs/installation.md#rdk-x5-with-kstars-flatpak) · [Test results](docs/hardware-contract.md#rdk-x5-and-ekos-in-13)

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

The Alpaca bridge, Nikon PTP/USB transport, and FR80 RAM payload are based on [Narrowcat/FReLIT-CMOS](https://github.com/Narrowcat/FReLIT-CMOS). The Windows, Linux and Android drivers, payload builder, and installation instructions are included here. All three builds generate the same payload from the Python sources in `firmware/`. See the [hardware and mailbox contract](docs/hardware-contract.md) for image geometry and the camera-side interface.

Licensed under [PolyForm Noncommercial 1.0.0](LICENSE).

> Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)
