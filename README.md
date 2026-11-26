# FReLIT-CMOS

*Firmware-defined Regional Light Integration Timing*

**One sensor. Multiple time scales.**

An open-source, non-destructive firmware research project for programmable regional exposure and decoupled multi-rate native 14-bit readout on stock CMOS camera hardware, initially targeting the **Nikon D5100** and its **Sony IMX071** image sensor (`v1.01b`).

FReLIT-CMOS unlocks spatially and temporally programmable image acquisition without redesigning the image sensor or replacing the original camera electronics—enabling simultaneous deep-sky imaging and hardware guiding, multi-scale HDR, and new computational imaging workflows over a single standard USB cable via open-standard **ASCOM Alpaca** (N.I.N.A., PHD2, SharpCap, KStars/Ekos) or standalone FITS CLI.

## Measured Hardware Specs

| Property | Main (`camera/0`) | Guide (`camera/1`) |
|---|---|---|
| Active resolution | `4928 × 2912` (14.35 MP, rows `368..3279`) | `2464 × 240` Mono 2×2 (`9.56 µm`) or `4928 × 240` RGGB (`--raw-guide`) |
| Native ADC bit depth | **True 14-bit (`step_gcd = 1`, uniform 25% `mod 4`)** | **True 14-bit (`step_gcd = 1`, uniform 25% `mod 4`)** |
| Linear usable range | `0 .. 15,800` ADU (`13.95 bit`, matches factory D5100 NEF) | `0 .. 65,532` (2×2 summed) / `0 .. 15,800` (`--raw-guide`) |
| Read noise `@ ISO 100` | `0.89 ADU` (~2.6 e⁻, measured on right optical black) | Same IMX071 `MODE 0` ADC |
| Exposure control | `0.1 s .. 3600 s`, `PS06` zero-glow PowerSave sleep | `0.1 s .. 10 s` independent single-frame hardware integration |
| Flash modification | **None** (1714 B transient RAM payload, full restore on exit) | Same |

## Repository Layout

```text
frelit-cmos/
├── firmware/
│   ├── fr80_asm.py                  # Minimal FR80 code emitter
│   ├── build_payload.py             # Deterministic 14-bit MODE 0 3-zone payload builder
│   └── vcmos_d5100_raw14.bin        # 1792 B transient RAM payload (1714 B code)
├── alpaca/
│   ├── VirtualCmosAlpaca.cs         # Windows WPD USB bridge + ASCOM Alpaca ICameraV3 server
│   ├── build.ps1                    # Zero-SDK build using built-in .NET 4.0 x86 csc.exe
│   └── lib/                         # Standard Windows WPD COM interop wrappers
├── tools/
│   └── capture_fits.py              # Zero-dependency native 14-bit FITS capture & inspection CLI
├── docs/
│   ├── native-14bit-architecture.md # Physical principle & verified benchmarks
│   └── hardware-contract.md         # Single-page register, memory map & Mailbox ABI for porters
└── tests/
    ├── test_payload_build.py        # Verifies bit-exact payload build & size budget
    ├── test_fits_writer.py          # Verifies FITS block alignment & unsigned 16-bit round-trip
    └── verify_alpaca_live.py        # Concurrent N.I.N.A.+PHD2 verifier (--mock / --live)
```

## Quick Start (Windows)

```powershell
# 1. Build the transient 14-bit RAM payload (Python 3 stdlib only) and ASCOM Alpaca server
python firmware\build_payload.py
powershell -ExecutionPolicy Bypass -File alpaca\build.ps1

# 2a. Run standalone FITS capture directly (no N.I.N.A. required; requires numpy: pip install -r requirements.txt)
python tools\capture_fits.py --auto-server --exp 2.0 --gain 100 --guide-count 2 --out captures

# 2b. Or start the ASCOM Alpaca server for N.I.N.A. + PHD2 + SharpCap
.\alpaca\bin\VirtualCmosAlpaca.exe
```

In **N.I.N.A.**, select `VirtualCMOS D5100 Main (14-bit)` via Alpaca discovery (`UDP 32227`); in **PHD2**, select `VirtualCMOS D5100 Guide (14-bit)`. Press `Ctrl+C` in the server console to run self-contained `CMD 4` cleanup and restore the D5100 to stock standby (`lv=0`).

## Where to Adapt / Extend

| Goal | Exact File to Read / Edit |
|---|---|
| Port host controller to Linux (`libusb`), macOS, INDI, or Rust | Read [docs/hardware-contract.md](docs/hardware-contract.md) and drive `firmware/vcmos_d5100_raw14.bin` via `CMD 1..6` |
| Adjust Guide strip height (`WIN_START` / `WIN_H`) or `PS06` timing | Edit [firmware/build_payload.py](firmware/build_payload.py) and re-run `python firmware/build_payload.py` |
| Customize ASCOM properties, binning, or ROI behavior | Edit [alpaca/VirtualCmosAlpaca.cs](alpaca/VirtualCmosAlpaca.cs) and re-run `alpaca/build.ps1` |
| Script automated dark/flat/sky sequences directly to FITS | Edit or wrap [tools/capture_fits.py](tools/capture_fits.py) |

## Verification & Safety

```powershell
# Offline unit tests + mock Alpaca concurrent test
python -m unittest discover -s tests -v
python tests\verify_alpaca_live.py --mock

# Live Nikon D5100 verification (requires D5100 v1.01b connected via USB)
python tests\verify_alpaca_live.py --live
```

- **Firmware requirement**: Stock Nikon D5100 `v1.01b` (`0x8FEFB200 == 0x8FECC1FC`). The server aborts safely if another firmware version is detected.
- **No proprietary firmware redistributed**: This repository contains only our clean-room FR80 payload builder, hardware contract notes, standard Windows WPD COM interop wrappers (`alpaca/lib/`), and open-standard Alpaca/FITS host tools.
