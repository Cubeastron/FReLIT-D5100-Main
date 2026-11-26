# FReLIT-CMOS — Native 14-bit Multi-Rate Regional Exposure Architecture (Nikon D5100 / Sony IMX071)

## Physical Principle: Single-CMOS 3-Zone Partitioning

A single Sony IMX071 APS-C CMOS sensor (`4992 × 3280` raw array, `4.78 µm` RGGB) inside a stock Nikon D5100 (firmware `v1.01b`) is partitioned via rolling window readout (`reg 0x01 = 0x01`) into three non-overlapping hardware zones over one standard USB cable:

1. **Zone 0 — Keep-Alive / Latch Strip** (`rows 20..59`, `04 01 SHR=0`): latches electronic-shutter-off (`SHR=0`) before entering zero-glow PowerSave sleep (`PS06`, `reg 0x00 = 0x06`), preserving photodiode charge across Zone 1 and Zone 2.
2. **Zone 1 — Independent 14-bit Hardware Guide Camera** (`rows 98..353`, 240 active raw rows, `04 01 SHR=1`): exposes and reads out independently (0.1 s .. 10 s single-frame hardware integration, zero software stacking) into RAW Pool Slot 3 (`0xE5DB1000`), leaving Zone 2 untouched.
3. **Zone 2 — Full-Resolution 14-bit Main Camera** (`rows 368..3279 × cols 0..4927` = `4928 × 2912`, 14.35 MP, `04 00 SHR=1`): integrates continuously across arbitrary long exposures while Guide frames run and reads out full-resolution 14-bit linear RAW into RAW Pool Slot 4 (`0xE7CEC000`).

## Why `MODE 0` + `EI_STILL` + 16-bit DMA Is Essential

Hardware measurements on a stock Nikon D5100 proved two critical facts:
- Native Live View `MODE 1` (`reg 0x00 = 0x14`) runs the IMX071 in a **10-bit fast ADC mode** (`step_gcd = 16` across all 4 Bayer channels). Combined with 12-bit packed DMA (`0xCC28`, low 12 bits `0..4095`), effective dynamic range was only **256 discrete levels (8-bit)**.
- Switching three chips together inside Live View—IMX071 to Still `MODE 0` (22-register diff), EI-155 timing generator to camera ROM `EI_STILL` (`0x8FECD914`, 18 words, `HMAX = 35.0 µs`, ~122 ms/frame), and EXPEED 2 `D2/D3` DMA to 16-bit Big-Endian (`0x4C2C`, `D250 = 0x2700` [9984 B/row], `D274 = 0x2800`, `C040 = 0x3FFF`, `670001F8..210 = 1.0x` unity)—unlocks **true native 14-bit readout (`step_gcd = 1`, uniform 25.0% `mod 4` LSB)** for **both** Main and Guide zones.

## Measured Hardware Performance (2026-11-26)

| Metric | Legacy `MODE 1` 12-bit | Native `MODE 0` 14-bit | Factory 14-bit Still NEF |
|---|---|---|---|
| Bayer channel `step_gcd` | 16 (10-bit ADC) | **1 (all 4 channels)** | 1 |
| LSB `mod 4` uniformity | 50 / 50 / 0 / 0% | **25.0% uniform** | 25.0% uniform |
| Linear usable range (above OB) | 0–4095 (256 levels) | **0–15,800 (13.95 bit)** | ~15,800–16,382 |
| Read noise `@ ISO 100` (right OB) | Masked by 16-ADU step | **0.89 ADU (~2.6 e⁻)** | 1.21–1.23 ADU |
| Guide zone bit depth | 10-bit | **True 14-bit (`step_gcd = 1`)** | N/A |
| Full-frame row 3279 integrity | Verified | **Verified (0 truncation)** | Verified |

## Safety & Non-Persistence Invariants

- **RAM-only runtime payload**: `vcmos_d5100_raw14.bin` (1714 B code / 1724 B budget) is uploaded transiently to SDRAM staging (`0xCE7509A0`) via Nikon PTP service mode; camera flash ROM is never touched.
- **Self-contained cleanup (`CMD 4`)**: unconditionally restores IMX071 `MODE 1`, EI-155 `EI_SEL2` (`0x8FECDA70`), original `670001F8..210`, `C040 = 0x3FFC`, native LV Slot 5 DMA, `APGC = 0`, IRQ slots 31/53, and RTOS tasks `TCB17/18`.
- **Mirror safety**: refreshes Nikon's Live View countdown (`0x8F960E84/0x8F960F84 = 30,000 s`) on every command and silent `PS06` heartbeat while leaving the hardware thermistor overheat protection (`0x8F9D1720`) untouched.
