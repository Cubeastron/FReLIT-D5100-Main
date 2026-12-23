# Install the FReLIT D5100 full-frame driver

[简体中文](installation.zh-CN.md)

Start with a stock Nikon D5100 running the firmware identified by the driver as `v1.01b`. Set the mode dial to **M** and use a USB data cable. The single-camera builds deliver **`4928 × 3264` native 14-bit RGGB**. The FITS file uses a 16-bit container.

| Environment | Installation | Device name |
| --- | --- | --- |
| Windows 10/11 x64 | [Windows and N.I.N.A.](#windows-and-nina) | `VirtualCMOS D5100 Main (14-bit)` |
| RDK X5 with KStars Flatpak | [RDK X5 with KStars Flatpak](#rdk-x5-with-kstars-flatpak) | `FReLIT D5100 Full Frame` |
| Ubuntu/Debian with native KStars | [Native KStars on Linux](#native-kstars-on-linux) | `FReLIT D5100 Full Frame` |

The Windows bridge was verified with N.I.N.A. and the FITS CLI. The RDK X5 was verified on Ubuntu 22.04 ARM64 with host INDI 2.2.1 and KStars 3.8.5 Flatpak. The tests covered local registration, automatic connection, a full-frame preview, and camera standby after disconnect. Connect the D5100 to one camera driver at a time.

## Windows and N.I.N.A.

### Download the Windows package

1. Download [FReLIT-D5100-Main-Windows.zip](https://github.com/Cubeastron/FReLIT-D5100-Main/releases/latest/download/FReLIT-D5100-Main-Windows.zip) and choose **Extract All**. Keep the executable, two WPD DLLs and RAM payload in the same folder.
2. Install [N.I.N.A.](https://nighttime-imaging.eu/download/) if you do not already have it. The prebuilt FReLIT package runs on Windows 10/11 x64 without Git, Python, or a build step.

### Connect and capture

1. Set the D5100 to **M**, power it on, and connect the USB data cable.
2. Double-click `VirtualCmosAlpaca.exe` in the extracted folder and keep its console open.
3. In **N.I.N.A. → Equipment → Camera**, refresh the list and connect to **`VirtualCMOS D5100 Main (14-bit)`**. N.I.N.A. may append `@ 127.0.0.1 #0`.
4. In the imaging panel, choose `1×1` binning, turn off subsampling and take a preview. For a bright indoor test, start at `0.1 s` and gain `0`. Dim the light or stop down the lens if the image saturates.
5. Disconnect the camera in N.I.N.A., then press `Ctrl+C` in the bridge console.

### Test with a simulated camera

Open PowerShell in the extracted folder and run:

~~~powershell
.\VirtualCmosAlpaca.exe --mock
~~~

In a second window, check the published devices:

~~~powershell
(Invoke-RestMethod 'http://127.0.0.1:11111/management/v1/configureddevices').Value
~~~

Expect one device named `VirtualCMOS D5100 Main (14-bit)` with `DeviceNumber = 0`. Stop the simulated bridge with `Ctrl+C`.

### Build from source or capture FITS from the command line

Install [Git for Windows](https://git-scm.com/install/windows) and [Python 3](https://www.python.org/downloads/windows/) for these options. Open PowerShell in the directory where you want the source checkout and run:

~~~powershell
git clone https://github.com/Cubeastron/FReLIT-D5100-Main.git
cd FReLIT-D5100-Main
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\alpaca\build.ps1
~~~

The executable and its dependencies are in `alpaca\bin`. To build the portable ZIP from source, run `powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\alpaca\package.ps1`.

For FITS capture through a bridge already running on the default port, run the following from the source checkout. Use one capture client at a time.

~~~powershell
python -m pip install -r requirements.txt
python .\tools\capture_fits.py --exp 0.1 --gain 0 --out captures
~~~

To let the FITS tool start and stop the locally built executable, close the manually started bridge first and add `--auto-server`.

## Common Linux setup

On a fresh Ubuntu/Debian system install Git and USB enumeration tools first:

~~~bash
sudo apt update
sudo apt install git usbutils
~~~

Clone the repository, install the camera rule, and reconnect the USB cable:

~~~bash
git clone https://github.com/Cubeastron/FReLIT-D5100-Main.git
cd FReLIT-D5100-Main
sudo install -m 0644 indi/99-frelit-d5100.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
~~~

If Linux cannot reach GitHub, download and extract the [project ZIP](https://github.com/Cubeastron/FReLIT-D5100-Main/archive/refs/heads/main.zip) on another computer. Copy the extracted folder to the Linux machine over SSH or with a USB drive. Enter that folder and run the two `sudo` commands above.

After reconnecting, `lsusb -d 04b0:0429` should list the Nikon D5100. Continue with the instructions for your KStars installation.

## RDK X5 with KStars Flatpak

This registers the camera under **Ekos → Local → CCDs → Others**. Ekos starts the INDI server included in the Flatpak.

**Upgrading an existing single-camera installation to v1.3.0**. If the Flatpak launcher, host libraries and INDI development files are already in place and unchanged, disconnect the camera and stop Ekos. Open a terminal in a writable parent folder. For a custom INDI installation, set `indi_prefix` to the original installation prefix first. The default is `/usr`.

~~~bash
git clone --depth 1 --branch v1.3.0 https://github.com/Cubeastron/FReLIT-D5100-Main.git FReLIT-D5100-Main-1.3.0 &&
cd FReLIT-D5100-Main-1.3.0 &&
make -C indi main INDI_PREFIX="${indi_prefix:-/usr}" && sh indi/install-rdk-x5-main.sh
~~~

Start the existing `D5100 Full Frame` profile. Open the INDI control panel and check that **Driver Info → Version** reads `1.3`. The interface code stays `2`. To test cancellation, start a 30 s exposure, abort after 2 s, wait for the camera to become idle and take a 5 s exposure. [Ekos test results](hardware-contract.md#rdk-x5-and-ekos-in-13)

For a fresh installation, follow steps 1–4 below. If host libraries changed, refresh the Flatpak copies in step 3.

### 1. Install KStars Flatpak and build dependencies

From the repository directory:

~~~bash
sudo apt update
sudo apt install git python3 build-essential cmake pkg-config flatpak usbutils \
  libev-dev libusb-1.0-0-dev libcfitsio-dev libnova-dev libgsl-dev \
  libjpeg-dev libcurl4-gnutls-dev libfftw3-dev zlib1g-dev libudev-dev

flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install --user flathub org.kde.kstars
~~~

Ubuntu 22.04 ships INDI 1.9.4 in its standard repositories. This driver needs INDI 2.0 or later. The following build uses the INDI 2.2.1 version tested on RDK X5. If compatible INDI development files are already installed, use their installation prefix for `INDI_PREFIX` and skip the source build. [KStars downloads for Linux](https://kstars.kde.org/download/linux/) · [INDI 2.2.1 build documentation](https://github.com/indilib/indi/blob/v2.2.1/README.md)

### 2. Build host INDI 2.2.1

Run this in Bash from the repository directory and keep the same terminal for the next step:

~~~bash
indi_prefix="$HOME/.local/indi-2.2.1"
git clone --depth 1 --branch v2.2.1 https://github.com/indilib/indi.git "$HOME/indi-2.2.1-src"

cmake -S "$HOME/indi-2.2.1-src" -B "$HOME/indi-2.2.1-src/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$indi_prefix" \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_INSTALL_RPATH="$indi_prefix/lib" \
  -DINDI_BUILD_DRIVERS=OFF -DINDI_BUILD_EXAMPLES=OFF \
  -DINDI_BUILD_XISF=OFF -DINDI_INSTALL_UDEV_RULES=OFF -DBUILD_TESTING=OFF

cmake --build "$HOME/indi-2.2.1-src/build" -j2
cmake --install "$HOME/indi-2.2.1-src/build"
~~~

If RDK X5 cannot clone from GitHub, download the [INDI v2.2.1 source archive](https://github.com/indilib/indi/archive/refs/tags/v2.2.1.tar.gz) on another computer. Copy the extracted source to `$HOME/indi-2.2.1-src` on RDK X5. Set `indi_prefix` as shown above and continue with the `cmake` commands.

### 3. Build and register the camera

~~~bash
make -C indi main INDI_PREFIX="$indi_prefix"
ldd indi/indi_frelit_d5100_main
~~~

Check that `ldd` reports no `not found` entries and resolves `libindidriver.so.2` to the INDI installation you selected. Prepare the Flatpak driver registry, preserve its stock driver list, and copy the libraries resolved on this board:

~~~bash
root="$HOME/.var/app/org.kde.kstars/data/rdk-indi"
mkdir -p "$root"/{bin,registry,host-libs}

flatpak run --command=sh org.kde.kstars -c \
  'cp -n /app/share/indi/*.xml "$XDG_DATA_HOME/rdk-indi/registry/"'

install -m 0755 /lib/ld-linux-aarch64.so.1 "$root/host-libs/"
ldd indi/indi_frelit_d5100_main |
  awk '$2 == "=>" && $3 ~ /^\// {print $1, $3}' |
  while read -r lib src; do
    cp -L -- "$src" "$root/host-libs/$lib"
  done

sh indi/install-rdk-x5-main.sh
printf '%s\n' "$root/registry"
~~~

To verify the Flatpak launcher before opening Ekos, run a separate mock server:

~~~bash
flatpak run --die-with-parent --env=FRELIT_MOCK=1 --command=/app/bin/indiserver \
  org.kde.kstars -v -p 7625 -u /tmp/frelit-d5100-flatpak-mock \
  /../../var/data/rdk-indi/bin/indi_frelit_d5100_main
~~~

In another terminal, check `indi_getprop -p 7625 '*.CONNECTION.CONNECT'`. Use the `bin/indi_getprop` executable from a user-local INDI installation when needed. Stop the mock server before starting a real imaging session.

### 4. Create a local Ekos profile

1. Open **Settings → Configure KStars → INDI**. Set **INDI server** to `/app/bin/indiserver` and **INDI drivers XML directory** to the full registry path printed above. Save, then reopen KStars.
2. Open **Ekos → New Profile**. Name it `D5100 Full Frame`, choose **Local**, enable **Auto Connect**, and clear **Port Selector**.
3. Under **CCDs → Others**, select **`FReLIT D5100 Full Frame`**, use the right arrow to add it, and save.
4. Connect the D5100 and start the profile. In **Capture**, confirm a frame size of `4928 × 3264` and take a **Preview** at `1×1` binning. When finished, disconnect the camera and stop Ekos. [KStars INDI configuration](https://kstars-docs.kde.org/en/user_manual/indi-configure.html) · [Ekos Profile Editor](https://kstars-docs.kde.org/en/user_manual/ekos-profile-editor.html)

## Native KStars on Linux

Install the INDI server and development files for **INDI 2.0 or later**, and install `build-essential`, `pkg-config`, `python3`, `libusb-1.0-0-dev`, `libcfitsio-dev`, and `zlib1g-dev`. On Ubuntu/Debian, check versions with `apt-cache policy libindi-dev indi-bin`. If the distribution package is older, use the [INDI 2.2.1 source build](#2-build-host-indi-221) above. [INDI installation documentation](https://docs.indilib.org/getting-started/)

If the package repository provides a compatible INDI version, install native KStars and its dependencies, then build from the repository directory:

~~~bash
sudo apt install kstars indi-bin libindi-dev build-essential pkg-config python3 \
  libusb-1.0-0-dev libcfitsio-dev zlib1g-dev
make -C indi main INDI_PREFIX=/usr
sudo make -C indi install-main INDI_PREFIX=/usr
~~~

With the user-local INDI installation, install native KStars (for example, `sudo apt install kstars`) and run:

~~~bash
make -C indi main INDI_PREFIX="$HOME/.local/indi-2.2.1"
make -C indi install-main INDI_PREFIX="$HOME/.local/indi-2.2.1"
~~~

In **Settings → Configure KStars → INDI**, select `bin/indiserver` and `share/indi` from the same installation prefix. For example, the system installation uses `/usr/bin/indiserver` and `/usr/share/indi`. Follow the [local profile steps](#4-create-a-local-ekos-profile) to add **`FReLIT D5100 Full Frame`**.

## Verification and troubleshooting

- **Windows**. Alpaca publishes `camera/0` and a live FITS has dimensions of `4928 × 3264`. In the FITS header, `BITPIX=16` is the file container for native 14-bit samples.
- **Linux**. The INDI control panel lists one `FReLIT D5100 Full Frame`, running `indi_frelit_d5100_main`. The interface value `2` is the camera type code. Verify that Ekos receives a `4928 × 3264` preview and that the camera disconnects cleanly. [INDI interface codes](https://docs.indilib.org/drivers/basics/driver-interface.html)
- **Linux simulation**. Without a camera, start a separate mock server from the repository directory. Use the matching `bin/indiserver` path if INDI was installed in your home directory. In a second terminal, `indi_getprop -p 7625 '*.CONNECTION.CONNECT'` should report one device. End the test server before moving to a live session.

~~~bash
FRELIT_MOCK=1 indiserver -v -p 7625 -u /tmp/frelit-d5100-mock \
  "$PWD/indi/indi_frelit_d5100_main"
~~~

- **Ekos cannot find the camera**. Check that `indi_frelit_d5100_main.xml` is in the configured directory and reopen KStars. On RDK X5, check the executable wrapper in `rdk-indi/bin` and the copied libraries in `host-libs`.
- **The camera is listed but will not connect**. Check USB detection and permissions. Verify that another Nikon, FReLIT, or camera application has not opened the D5100. For `Firmware mismatch`, record the error and check the camera model and firmware.
- **Ekos prompts for manual connection**. Stop Ekos, edit the profile, and enable **Auto Connect**.
- **A bright test preview looks black**. Check raw FITS levels. A saturated exposure can appear dark after automatic stretching. Use `0.1 s` and gain `0` as an indoor starting point, then reduce the light if needed.

## AI-assisted installation

Give the following prompt to an assistant that can access the target computer. Replace the platform placeholder:

~~~text
Install the Nikon D5100 full-frame camera driver from
https://github.com/Cubeastron/FReLIT-D5100-Main on this machine.
My platform is [Windows + N.I.N.A. / RDK X5 ARM64 + KStars Flatpak / native Linux + KStars].
Read docs/installation.md on the main branch first. Check installed tools, the
D5100 USB state, and existing capture sessions. On Windows, use the prebuilt ZIP.
On Linux, follow the matching section and build the driver from this repository.
On RDK X5, register FReLIT D5100 Full Frame in the local Ekos driver list.
Create a separate profile with Auto Connect enabled and preserve existing profiles.
Verify that discovery or a mock run exposes a single camera. When USB is free,
verify a live 4928 × 3264 RGGB FITS and a clean disconnect. Report what worked,
the evidence and file paths, and any physical or GUI steps that require my input.
~~~
