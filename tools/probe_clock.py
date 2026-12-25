"""Stage 0 hardware probe for Nikon D5100 on-camera clock width, drift, and LV hold timer.

Uses VirtualCmosAlpaca.exe --enable-probe (/debug/probe) to perform read-only measurements:
  1. On-camera clock (0x68000914) readability and 32-bit width (> 70 s continuous run).
  2. Clock drift (ppm) between camera clock and host monotonic clock.
  3. Live View hold counter (0x8F960E84) unit and idle decay rate without resetting it.

Examples:
  # Offline smoke test (no camera):
  python tools/probe_clock.py --auto-server --mock --duration 3

  # Live Stage 0 quick 75 s bit-width + LV decay check:
  python tools/probe_clock.py --auto-server --duration 75

  # Live Stage 0 full 10-minute drift measurement:
  python tools/probe_clock.py --auto-server --duration 600 --out probe_600s.json
"""
from __future__ import annotations

import argparse
import json
import subprocess
import time
import urllib.parse
import urllib.request
from pathlib import Path


def _http_json(url: str, method: str = "GET", form: dict | None = None, timeout: float = 15.0) -> dict:
    data = urllib.parse.urlencode(form).encode("utf-8") if form is not None else None
    headers = {"Content-Type": "application/x-www-form-urlencoded"} if data is not None else {}
    req = urllib.request.Request(url, data=data, method=method, headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def analyze_samples(samples: list[dict]) -> dict:
    valid_clk = [s for s in samples if s.get("cam_clock_ok")]
    valid_lv = [s for s in samples if s.get("lv_hold_ok")]
    summary: dict = {"sample_count": len(samples)}

    if len(valid_clk) >= 2:
        first, last = valid_clk[0], valid_clk[-1]
        host_dt_ms = float(last["host_ms"] - first["host_ms"])
        cam_dt_ms = float((int(last["cam_clock"]) - int(first["cam_clock"])) & 0xFFFFFFFF)
        drift_ppm = ((cam_dt_ms - host_dt_ms) / host_dt_ms) * 1e6 if host_dt_ms > 0 else 0.0

        saw_gt_16bit = any(int(s["cam_clock"]) > 0xFFFF for s in valid_clk)
        monotonic = True
        wrap_detected = False
        for a, b in zip(valid_clk, valid_clk[1:]):
            dt_h = int(b["host_ms"]) - int(a["host_ms"])
            dt_c = (int(b["cam_clock"]) - int(a["cam_clock"])) & 0xFFFFFFFF
            if dt_c == 0 or dt_c > max(60000, dt_h * 5):
                monotonic = False
            if int(b["cam_clock"]) < int(a["cam_clock"]) and int(a["cam_clock"]) <= 0xFFFF:
                wrap_detected = True

        summary.update(
            {
                "cam_clock_readable": True,
                "host_dt_ms": round(host_dt_ms, 2),
                "cam_dt_ms": round(cam_dt_ms, 2),
                "drift_ppm": round(drift_ppm, 2),
                "saw_gt_16bit": saw_gt_16bit,
                "monotonic": monotonic,
                "wrap_16bit_detected": wrap_detected,
                "timer_32bit_confirmed": bool(saw_gt_16bit and monotonic and not wrap_detected and host_dt_ms >= 70000),
            }
        )
    else:
        summary["cam_clock_readable"] = False
        summary["timer_32bit_confirmed"] = False

    # Measure LV hold decay using samples taken WITHOUT intermediate safety heartbeats.
    unrefreshed = [s for s in valid_lv if not s.get("heartbeat_sent")]
    if len(unrefreshed) >= 2:
        lv0, lv1 = unrefreshed[0], unrefreshed[-1]
        dt_s = (float(lv1["host_ms"]) - float(lv0["host_ms"])) / 1000.0
        drop = int(lv0["lv_hold_raw"]) - int(lv1["lv_hold_raw"])
        rate = drop / dt_s if dt_s > 0 else 0.0
        summary.update(
            {
                "lv_hold_readable": True,
                "lv_hold_start": int(lv0["lv_hold_raw"]),
                "lv_hold_end": int(lv1["lv_hold_raw"]),
                "lv_decay_dt_s": round(dt_s, 2),
                "lv_decay_ticks_per_sec": round(rate, 4),
                "lv_timeout_est_sec": round(30000.0 / rate, 1) if rate > 0 else None,
            }
        )
    else:
        summary["lv_hold_readable"] = bool(valid_lv)

    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description="Stage 0 D5100 clock bit-width, drift, and LV timer probe")
    ap.add_argument("--url", default="http://127.0.0.1:11112", help="Alpaca server URL")
    ap.add_argument("--auto-server", action="store_true", help="Launch VirtualCmosAlpaca.exe --enable-probe")
    ap.add_argument("--mock", action="store_true", help="Run against --mock backend (offline check)")
    ap.add_argument("--exe", type=Path, help="Path to VirtualCmosAlpaca.exe")
    ap.add_argument("--duration", type=int, default=75, help="Probe duration in seconds (default 75 s; use 600 for drift)")
    ap.add_argument("--interval", type=float, default=1.0, help="Sampling interval in seconds (default 1.0)")
    ap.add_argument("--safety-lv-min", type=int, default=2000, help="Send safety heartbeat if lv_hold_raw falls below this")
    ap.add_argument("--out", type=Path, help="Optional JSON output path for raw samples and summary")
    args = ap.parse_args()

    proc = None
    if args.auto_server:
        parsed = urllib.parse.urlparse(args.url)
        port = parsed.port or 11112
        exe = args.exe or (Path(__file__).resolve().parent.parent / "alpaca" / "bin" / "VirtualCmosAlpaca.exe")
        cmd = [str(exe.resolve()), "--port", str(port), "--bind", parsed.hostname or "127.0.0.1", "--enable-probe"]
        if args.mock:
            cmd.append("--mock")
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    base = args.url.rstrip("/")
    connected = False
    samples: list[dict] = []
    try:
        for _ in range(50):
            try:
                if _http_json(f"{base}/management/apiversions?ClientID=90&ClientTransactionID=1").get("Value") == [1]:
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError(f"Could not reach Alpaca server at {base}")

        resp = _http_json(
            f"{base}/api/v1/camera/0/connected",
            method="PUT",
            form={"Connected": "true", "ClientID": "90", "ClientTransactionID": "2"},
            timeout=30.0,
        )
        if resp.get("ErrorNumber", 0) != 0:
            raise RuntimeError(f"Connect failed: {resp}")
        connected = True

        print(f"Probing {base}/debug/probe for {args.duration}s (interval={args.interval}s, mock={args.mock})...")
        print("t_s,host_ms,cam_clock_hex,cam_clock,pause_ts,lv_hold_raw,hb_sent")
        t_start = time.monotonic()
        next_t = t_start
        idx = 0
        need_safety_hb = True  # First sample refreshes LV hold timer to known 30000 baseline.

        while True:
            now = time.monotonic()
            elapsed = now - t_start
            if idx > 0 and elapsed > args.duration + 0.05:
                break
            q = "?heartbeat=true" if need_safety_hb else ""
            sample = _http_json(f"{base}/debug/probe{q}")
            sample["t_s"] = round(elapsed, 3)
            sample["heartbeat_sent"] = need_safety_hb
            samples.append(sample)

            clk = int(sample.get("cam_clock", 0))
            pts = int(sample.get("pause_ts", 0))
            lv = int(sample.get("lv_hold_raw", 0))
            print(f"{elapsed:6.2f},{sample.get('host_ms')},0x{clk:08X},{clk},0x{pts:08X},{lv},{int(need_safety_hb)}")

            need_safety_hb = bool(sample.get("lv_hold_ok") and lv > 0 and lv < args.safety_lv_min)
            idx += 1
            next_t += args.interval
            rem = next_t - time.monotonic()
            if elapsed >= args.duration:
                break
            if rem > 0:
                time.sleep(rem)

        # Final safety heartbeat before disconnect.
        _http_json(f"{base}/debug/probe?heartbeat=true")
        summary = analyze_samples(samples)
        print("\n=== Stage 0 Probe Summary ===")
        print(json.dumps(summary, indent=2))
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps({"summary": summary, "samples": samples}, indent=2) + "\n", encoding="utf-8")
            print(f"Saved report to {args.out}")
        return 0
    finally:
        if connected:
            try:
                _http_json(
                    f"{base}/api/v1/camera/0/connected",
                    method="PUT",
                    form={"Connected": "false", "ClientID": "90", "ClientTransactionID": "999"},
                    timeout=30.0,
                )
            except OSError:
                pass
        if proc is not None:
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    raise SystemExit(main())
