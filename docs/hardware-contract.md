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
3. Command 7 or 9 arms one electronic rolling exposure. The host downloads the frame only after the camera acknowledges completion. Between exposures, the sensor latches a four-row window above the active crop before entering `PS06` standby.
4. Cleanup restores the sensor mode, Live View DMA, interrupt handlers and watchdog tasks. The host restores the staging area and closes the PTP session.

## Timing in 1.3 (experimental)

The programmed estimate is `((SVR + 1) × 3450 − SHR) × 29 µs + hold_ms × 1000 µs`. Durations below 0.4 s use command 7 and no hold. The drivers round to the nearest line, keeping the fine part between 8 and 3449 lines and selecting the closer allowed value around each wrap.

For requests of 0.4 s or longer, the drivers move whole blocks of 1000 lines (29 ms) into an interruptible delay. The remainder uses SVR=2 and SHR=1–1000. Command 9 pauses readout via PS06 about 170 ms after DMA setup, with IRQ31 advanced by exactly one. All active rows must have begun integrating before the pause. Do not widen this SHR range without checking the last rows. At SHR=3442 a 170 ms pause point left the bottom underexposed in a prototype.

Command 10 uses the elapsed time since the pause on the camera's millisecond clock (`0x68000914`, pause timestamp at `RESULT+40 = 0xCE751084`). Hardware probing over 75 s across a 16-bit rollover (`0x000FFF5D -> 0x00100340`) confirmed `0x68000914` is a monotonic 32-bit millisecond counter (`-66.68 ppm` vs host) and `0x8F960E84` decrements at 1 tick/s from 30,000 (~8.33 h). During extended holds, all three host drivers poll sparsely every 5 s (`HOLD_KEEPALIVE_MS = 5000`), calculate remaining time from the camera clock (falling back to host clock with a widened `300 ms + 0.2% × hold` final window if unreadable), and switch to tight polling only in the final 300 ms. Mailbox commands run through `ExecReliable` (up to 3 retries with 50/200/500 ms backoff and `clear_halt`, verifying status `seq`/`last_cmd` before any re-trigger), classify `MissedFrame` / `ArmMissed` separately from fatal transport errors, and support chunk-level cancellation during `MAIN_BUF` download. There is one integration and one image. Timing is approximate until externally calibrated via `tools/calibrate_shutter.py`.

| Request (s) | SVR | SHR | Hold (ms) | Estimated duration (s) |
| --- | --- | --- | --- | --- |
| 0.000232 | 0 | 3442 | 0 | 0.000232 |
| 0.000250 | 0 | 3441 | 0 | 0.000261 |
| 0.001000 | 0 | 3416 | 0 | 0.000986 |
| 0.099990 or 0.100000 | 0 | 2 | 0 | 0.099992 |
| 0.101000 | 1 | 3417 | 0 | 0.101007 |
| 0.4 | 2 | 557 | 116 | 0.399997 |
| 1 | 2 | 867 | 725 | 1.000007 |
| 30 | 2 | 867 | 29725 | 30.000007 |

Alpaca `LastExposureDuration` and INDI FITS `EXPTIME` report the programmed estimate. The Python FITS tool also records the request as `REQTIME`. Clock accuracy has not been calibrated externally. USB transfer and setup time are separate. The software accepts up to 3600 s. Completed exposures reached 60 s on one D5100 v1.01b over Windows USB. Longer values are experimental. A host timing check rejects implausibly early completions.

### Windows USB checks in 1.3

A 30 s exposure at gain 100 produced a full 4928 × 3264 image in 31.91 s including download. Central green medians were 1521 and 1518 ADU, compared with 51 and 50 ADU for the adjacent 1 s frames. The 0.4 s transition was checked at gain 200, with green medians of 67 and 66 ADU across the switch.

| Time before aborting a 30 s request (s) | 0.05 | 0.6 | 1.5 | 3 |
| --- | --- | --- | --- | --- |
| Time to confirm idle and no image (s) | 0.785 | 0.516 | 0.556 | 0.557 |

Each abort was followed immediately by a successful 1 s full-frame capture. An additional 30 s abort after 1.1 s returned to idle in 0.480 s and was followed by a 0.1 s subframe. These results exclude client UI delay. Abort discards the image. A short exposure or download already underway drains before idle. Allow cleanup to finish before removing power or USB.

In a separate gain-0 sweep with the 5 s sparse keepalive and chunk-cancellable readout, a 60 s and 120 s full-frame ladder completed cleanly with identical 0.54 s arm/readout overhead (`60.54 s` / `120.54 s` excluding 1.15 s download, followed by 1 s full-frame captures). The live cancellation matrix passed across 3600 s aborts at 0.05 s (`0.760 s`), 1 s (`0.447 s`), 10 s (`0.445 s`), a 2 s exposure aborted 0.2 s before deadline (`0.516 s`), a 0.2 s short-exposure abort (`0.655 s`), a full-frame download-phase abort (`0.019 s`, no image delivered), and 20 consecutive abort cycles (max `0.512 s`).

To repeat the Windows protocol check, first build the matching server or pass the extracted executable via `--exe`. Close other camera clients. This test takes a full frame, checks subframes, cancels the specified exposure, then verifies a new 0.1 s subframe. Add `--abort-matrix` and `--ladder` for extended verification, or run `tools/probe_clock.py` for Stage 0 clock diagnostics. Use `--mock` to check without a camera.

~~~powershell
python tests/verify_alpaca_live.py --mock --exp 0.5 --abort-duration 300 --abort-after 5.5 --abort-matrix
python tests/verify_alpaca_live.py --live --exp 1 --gain 0 --abort-duration 300 --abort-after 2.0 --abort-matrix
python tools/probe_clock.py --auto-server --duration 75
~~~

### RDK X5 and Ekos in 1.3

On RDK X5 (ARM64, host INDI 2.2.1, KStars 3.8.5 Flatpak), the local Ekos profile automatically connected to one USB D5100 at startup and after restarting the INDI service. The live driver reported version `1.3`. Ekos Capture ran the following jobs in order at 1×1 binning.

| Requested exposure | Result in Ekos | FITS `EXPTIME` (s) |
| --- | --- | --- |
| 1 s | Saved | 1.000007 |
| 30 s | Cancelled after about 2 s, no file | — |
| 0.00025 s | Saved after the first cancellation | 0.000261 |
| 30 s | Cancelled after about 2 s, no file | — |
| 5 s | Saved after the second cancellation | 5.000006 |

All three files contained 4928 × 3264 pixels with `BITPIX=16` and `BAYERPAT=RGGB`. The 29 µs line interval rounds the 250 µs request to nine lines. Ekos logged the request as `0.000` s at three decimal places. Read the programmed estimate from the FITS header.

On the second cancellation, the host observed the Ekos queue change to `Aborted` about 0.10 s after sending the abort request. INDI still reported `CCD_EXPOSURE` as `Busy` at that point. It reached `Idle` with zero seconds remaining after about 0.66 s. With the 5 s sparse keepalive update (`changed_.wait_for` abortable wait), live Ekos verification on RDK X5 passed a 1 s capture (`EXPTIME=1.000007 s`), a 3600 s capture cancelled after 2.5 s (UI `Aborted` in `0.087 s`, INDI `Idle` in `0.574 s`, zero stray FITS), an immediate 0.00025 s capture (`EXPTIME=0.000261 s`), a 30 s capture cancelled after 2.0 s (INDI `Idle` in `0.512 s`), and a 15 s sparse-keepalive capture (`EXPTIME=14.999990 s`, 14-bit `gcd=1`), followed by clean Ekos disconnect. Wait for the camera to return to idle before starting another exposure.

### Earlier 1.2 reference measurements without the hold

A gain-0 sweep across the first wrap gave 481 and 488 green ADU for (SVR, SHR) pairs (0, 1) and (1, 3400). In a separate dimmer sweep, the following medians came from red samples in a central 512 × 128 crop. The other channels approached saturation at 30 s. Illumination drift, clipping and sensor response limit the accuracy.

| Request (s) | 1 | 2 | 5 | 10 | 30 | 1 (repeat) |
| --- | --- | --- | --- | --- | --- | --- |
| Red median (ADU) | 501 | 1005 | 2511 | 5016 | 14652 | 504 |

A separate 30 s, gain-0 full-frame download returned 4928 × 3264 samples in 31.79 s including exposure and transfer. To check the old boundary, we compared consecutive eight-row strips starting at image rows 216, 224 and 232 (zero-based) and columns 1024–3903. Median samples for the four RGGB positions were (256, 522, 531, 324), (256, 522, 531, 324) and (257, 523, 533, 324) ADU. No abrupt step was visible there in that exposure.

## Mailbox

The host writes four big-endian 32-bit words at `0xEF560000`, then writes the payload address `0xCE7509A0` to the trigger at `0x8FF6DBAC`. Word 0 carries the operation. Word 1 contains the argument. For commands 7 and 9 its four bytes encode SVR then SHR, each little-endian. Both gain words carry the same APGC value on capture. Eight status words at offset `+0x20` report state, sequence, operation, elapsed time, two interrupt counters, thermistor value and remaining Live View hold time.

| Operation | Value | Argument |
| --- | --- | --- |
| Initialize full-frame mode | `1` | `1` |
| Restore camera state | `4` | `0` |
| Idle heartbeat | `5` | `0` |
| Arm one exposure | `7` | SVR and SHR |
| Wait for the target frame | `8` | `0` |
| Arm and pause for extended integration | `9` | SVR=2, SHR=1–1000 |
| Check hold and resume at deadline | `10` | total hold in ms, zero on abort |

Command 7 or 9 restores normal timing for the following scan and saves the initial IRQ31 counter. Each command 8 waits for a bounded interval. State 5 requests another command 10. State 3 means readout is underway and only command 8 should follow. State 1 signals completion for the target interrupt. A missed frame returns state 2. The host checks the command and sequence on each poll. Install the matching [payload](../firmware/build_payload.py) and driver together. The [regression test](../tests/test_payload_build.py) checks the generated binary against both driver checksums.
