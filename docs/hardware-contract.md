# FReLIT-CMOS Hardware & Mailbox Contract (Nikon D5100 `v1.01b` / Sony IMX071)

This document contains **everything** required to maintain the FR80 payload or port the host controller (Linux `libusb`, macOS, INDI, Rust, C++, Python) to the verified **Native 14-bit `MODE 0` + `PS06` 3-Zone** architecture—without reading any historical reverse-engineering notes.

---

## 1. Target Fingerprint & Safety Preconditions

- **Supported body / firmware**: Nikon D5100 (`USB VID 0x04B0, PID 0x0429`), stock firmware `v1.01b`.
- **Mandatory runtime check** (before uploading any payload):
  - Enter Nikon PTP service mode: opcode `0xFC01(0, 0, 0)`.
  - Read 4-byte big-endian `PARAM_BASE` at `0x8FEFB200` via PTP `0xFE34(addr, len, 0)` → **must equal `0x8FECC1FC`**.
  - Confirm camera is in Live View Zoom=3 (`0xD1A3 = 3`) and `((mem[0x8F80C471] >> 2) & 3) == 1` (native `MODE 1` active) before invoking `CMD 1`.
- **RAM-only non-persistence**:
  - Host writes to SDRAM via PTP `0xFD31(addr - 0x8FECC1FC, len, 0)` (unsigned 32-bit wraparound offset).
  - Always back up `0xCE7509A0` (`0x700` bytes) before upload and restore it verbatim after `CMD 4`. Flash ROM is never modified.

---

## 2. SDRAM & MMIO Memory Map

| Address | Size / Format | Purpose |
|---|---|---|
| `0xCE7509A0` | `0x700` B (code budget `1724` B) | Resident FR80 RAM payload staging area |
| `0x8FF6DBAC` | `u32 BE` | Command trigger pointer (write `0xCE7509A0` to execute one mailbox call) |
| `0x0012AEC2` | code | Original Nikon handler restored/tail-called on every payload return |
| `0xEF560000` | `0x80` B | Host ↔ Payload Mailbox (`+0x00..0x0F` request, `+0x20..0x3F` status, `+0x40..0x4B` guide `s1/s2` timestamps) |
| `0xEF560100` | `0x40` B | Payload private state (`+0x0C` active flag, `+0x10` start tick, `+0x20..0x3B` saved `670001F8..210`) |
| `0xE5DB1000` | `32,747,520` B (`3280 × 9984`) | RAW Pool Slot 3 — **`GUIDE_BUF`** (14-bit BE16, active guide rows `0..239`) |
| `0xE7CEC000` | `32,747,520` B (`3280 × 9984`) | RAW Pool Slot 4 — **`MAIN_BUF`** (14-bit BE16, full `4992 × 3280`; see the host crop below) |
| `0x8F9D704C` / `0x8F9D70A4` | `u32 BE` | Hardware IRQ vector slots `irq31` (orig `0x001D9AD8`) and `irq53` (orig `0x001D9BB8`) |
| `0x68000D04` | RTOS TCB | `TCB17` (LV frame controller, suspended during active session); `TCB18` (500 ms LV watchdog, suspended) |
| `0x8F960E84` / `0x8F960F84` | `u16 BE` | Live View mirror countdown & backup (refreshed to `30000` s on every mailbox call) |
| `0x8F9D1720` | `u16 BE` | Hardware thermistor raw ADC (`0x01E0` ≈ 22 °C, `0x00F7` ≈ 55 °C; overheat guard untouched) |

---

## 3. Verified 3-Chip Native 14-bit Recipe (Built Into `vcmos_d5100_raw14.bin`)

### 3.1 Sony IMX071 Sensor (`0x00125150(reg, val)` / `0x0012522A(reg, buf, len)`)
- **Enter native 14-bit `MODE 0` (22 register pairs)**:
  `57=02, 58=00, 5A=00, 5B=00, 5C=00, 67=00, 68=00, 6A=00, 72=A8, 76=54, 7B=30, 8F=05, E4=02, 13=50, 14=01, 15=00, 16=00, 17=00, 18=00, 19=00, 23=07, 29=54`
- **Restore stock LV `MODE 1` on `CMD 4` (18 register pairs)**:
  `57=82, 58=34, 5A=50, 5B=02, 5C=0C, 67=B0, 68=01, 6A=20, 8F=15, 13=32, 14=E8, 15=00, 16=80, 17=0E, 18=44, 19=74, 23=17, 29=14`
- **3-Zone Rolling Window & Sleep Packets (`reg 0x00..0x0B`, 12 bytes)**:
  - **Zone 2 Main Full-Frame (`4992 × 3280`)**: `04 00 00 00 00 00 01 00 00 00 00 00` (`MODE 0`, full frame, `SHR=1`)
  - **Dummy latch (`SHR=0`)**: the dual-zone payload uses `WIN_START=74`, `WIN_H=64`. The Windows full-frame payload uses `WIN_START=64`, `WIN_H=4` to latch sleep outside the output crop, which starts at RAW row 8. `alpaca/build.ps1` builds and selects this payload.
  - **Zone 1 Guide Readout (`rows 98..353`)**: `04 01 00 00 00 00 01 00 A0 00 00 01` (`MODE 0` window, `SHR=1`, `WIN_START=160`, `WIN_H=256`)
  - **Zero-Glow Sleep (`PS06`)**: latch 1 dummy frame (`SHR=0`), then write single byte `reg 0x00 = 0x06` (**no `SSBRK`**). Wake via `reg 0x00 = 0x04` + 6.4 ms settle (`4` RTOS ticks; 1 FR80 tick = 1.6 ms).
- **Analog Gain (`APGC`, `0x00..0x78`)**: writes 8-byte Nikon ROM LUT entry at `PARAM_BASE + 0x0C48A + (apgc << 3)` to IMX071 `reg 0x2C..0x33` (`0x00` = ISO 100 ≈ 2.93 e⁻/ADU, `0x28` ≈ 3×, `0x60` ≈ 16×, `0x78` ≈ 32× max analog PGA).

### 3.2 EI-155 Timing Generator (`0x0012540C(rom_ptr, 18)`)
- **Native 14-bit `MODE 0`**: `EI_STILL` at camera ROM `0x8FECD914` (`PARAM_BASE + 0x1718`, 18 words, `HMAX = 35.0 µs`, ~122 ms/frame).
- **Restore `MODE 1` on `CMD 4`**: `EI_SEL2` at camera ROM `0x8FECDA70` (`PARAM_BASE + 0x1874`, 18 words, `HMAX = 29.0 µs`, 100 ms/frame).

### 3.3 EXPEED 2 Frontend & `D2/D3` 16-bit Big-Endian DMA
- **1.0× Unity Digital Gain (`0x670001F8..0x67000210`)**: `[00004000, 40004000×5, 00000001]` (original 7 words saved at `0xEF560120` and restored on `CMD 4`).
- **14-bit Ceiling (`0x4000C040..C046`)**: `0x3FFF` during capture (restored to `0x3FFC` on `CMD 4`).
- **16-bit BE DMA (`arm_16bit`)**: `D240/D340 = 0x4C2C`, `D250/D350 = 0x2700` (`9984` B/row = `4992 × 2`), `D274/D374 = 0x2800`, `D248 = dst`, `D348 = dst + 0x2700`; commit via `D840=0x1000, C010=0xC001, 0010=0x0101`.
- **Restore Stock LV Slot 5 (`restore_d2d3`)**: `D240/D340 = 0xCC28`, `D250/D350 = 0x1D40`, `D274/D374 = 0x1E40`, `D248 = 0x29C27000`, `D348 = 0x29C28D40`; commit via `D840=0x1000, C010=0xC003, 0010=0x0103`.

---

## 4. Host-to-Payload Mailbox ABI (`0xEF560000`)

Every host port (Windows WPD, Linux `libusb`, macOS, INDI) uses the exact same 4-word big-endian request written to `0xEF560000`, followed by writing `0xCE7509A0` to `0x8FF6DBAC`, then reading 8 `u32 BE` status words at `0xEF560020`:

### Request (`0xEF560000..0xEF56000F`, 4 × `u32 BE`)
| Offset | Field | Meaning |
|---|---|---|
| `+0x00` | `cmd` | `1=INIT`, `2=GUIDE`, `3=MAIN`, `4=CLEANUP`, `5=DUMMY/HEARTBEAT`, `6=FLUSH_ALL` |
| `+0x04` | `n` | Frame count (`1` for `INIT`/`FLUSH`/`MAIN`/`GUIDE`; `0` on `CMD 5` = silent zero-SPI mirror-hold heartbeat) |
| `+0x08` | `guide_apgc` | Analog PGA for Guide / Flush (`0x00..0x78`) |
| `+0x0C` | `main_apgc` / `fm` | On `CMD 3`: Main analog PGA (`0x00..0x78`). On `CMD 2`: `s2` settle ticks (`10` recommended ≈ 20 ms → ~100 ms Guide readout; `0` = full 1-frame wait) |

### Status Readback (`0xEF560020..0xEF56003F`, 8 × `u32 BE`)
`+0x20 state (1=active, 2=err, 4=cleaned)`, `+0x24 seq`, `+0x28 last_cmd`, `+0x2C dt_ms`, `+0x30 irq53_total`, `+0x34 irq31_total`, `+0x38 therm_raw`, `+0x3C lv_rem_sec`.

### Pixel Geometry & Unpacking
- Every row in `MAIN_BUF` and `GUIDE_BUF` is **`9984` bytes** (`4992` big-endian `uint16` pixels, low 14 bits valid: `val = ((b[2x] << 8) | b[2x+1]) & 0x3FFF`).
- **Active columns**: `0..4947`, with **`RGGB`** Bayer phase at `(0, 0)`. Columns `4948..4983` are right optical black (`~600` ADU), and `4984..4991` are zero padding.
- **Windows Main crop**: columns `8..4935` and rows `8..3271` of `MAIN_BUF`, yielding `4928 × 3264` RGGB. The entire crop shares one exposure.
- **Linux INDI Main crop**: columns `0..4927` and rows `368..3279`, yielding `4928 × 2912` RGGB with a 14-row guard after the Guide window.
- **Active Guide rows**: `0..239` in `GUIDE_BUF` (rows `252..255` are sensor post-window blanking).

---

## 5. Common Adaptation Points for Developers

1. **Porting to Linux / Raspberry Pi / INDI**: Reuse `firmware/vcmos_d5100_raw14.bin` verbatim; implement PTP bulk-transfer wrappers for `0x1002/0x90C2/0x9201/0xFC01/0xFD31/0xFE34/0xFC02` over `libusb-1.0` and call `CMD 1..6` per Section 4.
2. **Changing Guide strip height or position**: Edit `pkt_guide_win` (`WIN_START` at bytes `8..9` LE, `WIN_H` at bytes `10..11` LE) in `firmware/build_payload.py`, keep Zone 1 strictly above `MAIN_ROW0` (`368`), and rebuild with `python firmware/build_payload.py`.
3. **Changing output bit scaling**: `VirtualCmosAlpaca.cs` emits untouched native 14-bit integers (`0..16383`, `MaxADU = 16383`) for Main; if an application expects 16-bit full-scale (`0..65532`), shift `<< 2` and set `MaxADU = 65535`.
