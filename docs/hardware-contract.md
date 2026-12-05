# D5100 full-frame readout

The camera is a Nikon D5100 with a Sony IMX071 sensor. Both host drivers use PTP over USB (VID `04b0`, PID `0429`) and check the verified `v1.01b` firmware fingerprint before loading the generated `vcmos_d5100_main_raw14.bin`. The program runs in camera RAM. Disconnect triggers cleanup and restores the staging data, Live View and the original camera settings.

## Image geometry

| Quantity | Value |
| --- | --- |
| Raw camera buffer | `4992 × 3280`, 9984 bytes per row |
| Active image delivered by both drivers | `4928 × 3264`, starting at raw column 8 and row 8 |
| 1×1 pixel format | RGGB Bayer, native unsigned 14-bit samples |
| Byte order in camera RAM | Big-endian 16-bit words, low 14 bits contain the pixel value |
| FITS container | 16-bit samples with unsigned scaling |

The active crop uses raw columns 8–4935 and rows 8–3271, inclusive. Client subframe coordinates are relative to that crop. Symmetric binning averages the pixels in each bin.

## Capture and cleanup

1. The host enters PTP service mode, checks the 4-byte `PARAM_BASE` fingerprint `0x8FECC1FC` at `0x8FEFB200`, and checks native Live View mode before initialization. It backs up the 1792-byte staging area at `0xCE7509A0`, uploads the payload, and verifies the RAM readback.
2. The payload switches the IMX071 to 14-bit `MODE 0`, selects EI-155 still-frame timing, and configures EXPEED 2 for 16-bit DMA into `0xE7CEC000`.
3. A capture resets the sensor, integrates for the requested time, and reads one frame. Before entering `PS06` sleep, the sensor latches `SHR=0` in a four-row window (`WIN_START=64`, `WIN_H=4`) above the active crop.
4. Cleanup restores the sensor mode, Live View DMA, interrupt handlers and watchdog tasks. The host restores the staging area and closes the PTP session.

## Mailbox

The host writes four big-endian 32-bit words starting at `0xEF560000`, then writes the payload address `0xCE7509A0` to the trigger at `0x8FF6DBAC`. The request contains the operation, frame count and two gain words. For full-frame capture both gain words carry the same APGC value. The eight status words at mailbox offset `+0x20` report state, sequence, operation, elapsed time, two interrupt counters, thermistor value and remaining Live View hold time.

| Operation | Value | Frame count |
| --- | --- | --- |
| Initialize full-frame mode | `1` | `1` |
| Read the full-frame buffer | `3` | `1` |
| Restore camera state | `4` | `0` |
| Keep the Live View hold active | `5` | `0` |
| Reset the sensor before integration | `6` | `1` |

The register data and mailbox implementation are in [the payload builder](../firmware/build_payload.py). [The payload regression test](../tests/test_payload_build.py) pins the SHA-256 of the hardware-verified full-frame build.
