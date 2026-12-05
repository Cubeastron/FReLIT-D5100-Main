# FReLIT-CMOS Native Linux INDI Drivers

Native Linux C++17 host controller and **INDI 2.0+** drivers for a stock **Nikon D5100** (`v1.01b` / Sony IMX071).

## Single full-frame camera

For a new installation, see the [step-by-step guide](../docs/installation.md), including [building the RDK X5 Flatpak registry from scratch](../docs/installation.md#rdk-x5-with-kstars-flatpak) and [AI-assisted setup](../docs/installation.md#ai-assisted-installation). [简体中文](../docs/installation.zh-CN.md)

`indi_frelit_d5100_main` exposes **FReLIT D5100 Full Frame**, one INDI camera with `4928 × 3264` native 14-bit RGGB in a 16-bit FITS container. The driver supports `0.1–3600 s` exposures, analog gain, ROI, and binning. `make` also builds the matching RAM payload, which places the sensor sleep latch above the output crop.

```bash
make -C indi main
sudo make -C indi install-main
```

For a native installation, use the D5100 udev rule described below. Select **FReLIT D5100 Full Frame** as the camera in an Ekos profile. On an RDK X5 with the existing KStars Flatpak INDI registry and host libraries, use the Flatpak installer as your desktop user:

```bash
make -C indi main INDI_PREFIX=/usr
sh indi/install-rdk-x5-main.sh
```

Reopen KStars to load the new entry, then choose **CCDs → Others → FReLIT D5100 Full Frame** in the local profile editor. The full-frame and dual-camera entries can coexist. Disconnect the D5100 from any other camera driver before connecting this one.

For an offline check, run `FRELIT_MOCK=1 indiserver -v ./indi/indi_frelit_d5100_main`. The full-frame binary resolves `vcmos_d5100_main_raw14.bin` next to the executable or in the INDI data directory.

## Dual-camera driver

Over a single USB cable (no `gphoto2`, no firmware ROM flashing), `indi_frelit_d5100` exposes **two independent standard `INDI::CCD` devices** from one physical sensor:

| INDI Device | Default Format | Exposure & Gain | Role |
|---|---|---|---|
| **`FReLIT D5100 Main`** | `4928 × 2912` native 14-bit RGGB (`4.78 µm`) | Independent long exposure (`0.1 s`–`3600 s`), ISO 100–3200, ROI subframe | Main imaging camera |
| **`FReLIT D5100 Guide`** | `2464 × 240` 2×2 mono (`9.56 µm`, padded 120 active rows for guider star boxes; set `FRELIT_RAW_GUIDE=1` for `4928 × 240` RGGB) | Independent short exposure (`0.1 s`–`10 s`), ISO 100–3200, non-blocking readout | Concurrent guider / monitor |

Verified on Ubuntu 24.04 with **INDI 2.0.8**, **KStars/Ekos**, and **QHY QUARCS** open-source astro box + official QUARCS mobile App (`MainCamera` + `Guider` concurrently bound and capturing verified 14-bit FITS).

---

## Build & Install

### 1. Dependencies (Debian / Ubuntu / Raspberry Pi OS)

```bash
sudo apt-get update
sudo apt-get install -y g++ make pkg-config libusb-1.0-0-dev libcfitsio-dev zlib1g-dev libindi-dev
```

### 2. Build

First ensure `../firmware/vcmos_d5100_raw14.bin` exists (run `python3 firmware/build_payload.py` at repo root if needed), then build:

```bash
cd indi
make
# If INDI is installed in a custom prefix (e.g. QHY QUARCS):
# make INDI_PREFIX=/opt/quarcs/indi-2.0.8
```

This compiles:
- `d5100_libusb_test`: standalone `libusb-1.0` silicon diagnostic CLI (`--mock` or `--live`)
- `indi_frelit_d5100`: multi-device INDI CCD driver

### 3. Install Driver, Payload & `udev` Rule

```bash
sudo make install
# Or for a custom INDI prefix:
# sudo make install INDI_PREFIX=/opt/quarcs/indi-2.0.8

sudo install -m 0644 99-frelit-d5100.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger

# Register driver manifest for INDI clients (KStars / Ekos / QUARCS)
sudo install -m 0644 indi_frelit_d5100.xml /usr/share/indi/
```

---

## Usage & Verification

### Standalone `libusb-1.0` Self-Test (No INDI Needed)

```bash
./d5100_libusb_test --mock   # Offline check
./d5100_libusb_test --live   # Live Nikon D5100 MODE 0 + concurrent Guide/Main + clean restore
```

### Running Under `indiserver`

```bash
indiserver -v indi_frelit_d5100
# Offline synthetic starfield simulation (no camera attached):
FRELIT_MOCK=1 indiserver -v indi_frelit_d5100
```

Connect from **KStars/Ekos**, **PHD2**, **CCDciel**, or **QHY QUARCS** (`Device Allocation` → bind `FReLIT D5100 Main` as MainCamera and `FReLIT D5100 Guide` as Guider). Disconnecting both devices cleanly runs `CMD_CLEANUP` and restores the D5100 to stock standby (`lv=0`).

### Optional Environment Variables

- `FRELIT_MOCK=1`: synthetic starfield mode without physical camera hardware
- `FRELIT_RAW_GUIDE=1`: output full `4928 × 240` native 14-bit RGGB on `FReLIT D5100 Guide` instead of `2464 × 240` 2×2 mono
- `FRELIT_PAYLOAD=/path/to/vcmos_d5100_raw14.bin`: override runtime RAM payload path
