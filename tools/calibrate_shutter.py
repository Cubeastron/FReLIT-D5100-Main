"""Stage 3A short-exposure optical linearity calibration for FReLIT D5100.

Captures a flat-field ladder (232 us .. 1 s, 3 frames per step by default), computes
central ROI green-channel medians, subtracts bias, and fits:
    ADU_net = k * (lines * LINE_US + T0_US)

Pass criterion: relative residual < 2% across the calibrated range.

Examples:
  # Offline dry-run with mock server:
  python tools/calibrate_shutter.py --auto-server --mock --reps 1 --steps 0.000232,0.0005,0.001,0.01,0.1

  # Live flat-field calibration:
  python tools/calibrate_shutter.py --auto-server --gain 100 --bias 400 --out cal_3a.json
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
import urllib.parse
from pathlib import Path

import numpy as np

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
from capture_fits import AlpacaClient  # noqa: E402
from shutter_timing import LINE_US, shutter_for  # noqa: E402

DEFAULT_STEPS_SEC: list[float] = [
    0.000232,
    0.000261,
    0.000290,
    0.000348,
    0.000500,
    0.001,
    0.002,
    0.005,
    0.010,
    0.050,
    0.100,
    0.200,
    0.399,
    0.400,
    1.000,
]


def central_green_median(img: np.ndarray, roi_size: int = 256) -> float:
    h, w = img.shape
    cy, cx = (h // 2) & ~1, (w // 2) & ~1
    half = min(roi_size // 2, cy, cx) & ~1
    crop = img[cy - half : cy + half, cx - half : cx + half]
    # RGGB Bayer: Gr is [0::2, 1::2], Gb is [1::2, 0::2]
    g = np.concatenate([crop[0::2, 1::2].ravel(), crop[1::2, 0::2].ravel()])
    return float(np.median(g))


def fit_shutter_offset(records: list[dict], bias_adu: float, line_us: float = LINE_US) -> dict:
    """Fit ADU - bias = slope_us * (lines * line_us + T0_us) using weighted least squares.

    Uses relative-error weighting (1 / t_us) so 250 us points carry the same fractional
    leverage as 100 ms points. Excludes saturated frames (ADU >= 15000).
    """
    pts = [r for r in records if r["median_g"] < 15000.0 and (r["median_g"] - bias_adu) > 5.0]
    if len(pts) < 3:
        raise ValueError(f"Need at least 3 unsaturated points above bias; got {len(pts)}")

    t_us = np.array([r["programmed_us"] for r in pts], dtype=np.float64)
    y = np.array([r["median_g"] - bias_adu for r in pts], dtype=np.float64)
    w = 1.0 / np.maximum(y, 1.0)

    # Fit y = a + k * t_us  =>  T0_us = a / k
    X = np.column_stack([t_us, np.ones_like(t_us)])
    WX = X * w[:, None]
    Wy = y * w
    coef, *_ = np.linalg.lstsq(WX, Wy, rcond=None)
    k, a = float(coef[0]), float(coef[1])
    t0_us = a / k if abs(k) > 1e-12 else 0.0

    pred = k * (t_us + t0_us)
    rel_err_pct = np.abs(y - pred) / np.maximum(pred, 1e-9) * 100.0
    max_rel = float(rel_err_pct.max())

    per_point = []
    for r, yi, pi, ei in zip(pts, y, pred, rel_err_pct):
        per_point.append(
            {
                "requested_s": r["requested_s"],
                "programmed_us": r["programmed_us"],
                "adu_net": round(float(yi), 2),
                "adu_pred": round(float(pi), 2),
                "rel_err_pct": round(float(ei), 3),
            }
        )

    return {
        "line_us_assumed": line_us,
        "bias_adu": bias_adu,
        "slope_adu_per_us": round(k, 6),
        "t0_us_estimated": round(t0_us, 2),
        "max_rel_residual_pct": round(max_rel, 3),
        "pass_lt_2pct": bool(max_rel < 2.0),
        "points_used": len(pts),
        "points": per_point,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Stage 3A short-exposure linear calibration")
    ap.add_argument("--url", default="http://127.0.0.1:11111")
    ap.add_argument("--auto-server", action="store_true")
    ap.add_argument("--mock", action="store_true")
    ap.add_argument("--gain", type=int, default=100)
    ap.add_argument("--reps", type=int, default=3, help="Frames per exposure step (default 3)")
    ap.add_argument("--bias", type=float, default=0.0, help="Known dark/bias median ADU to subtract")
    ap.add_argument("--roi", type=int, default=256, help="Central square ROI size (even)")
    ap.add_argument("--steps", help="Comma-separated exposure seconds (defaults to Stage 3A ladder)")
    ap.add_argument("--analyze-json", type=Path, help="Re-run fit on an existing calibration JSON without camera")
    ap.add_argument("--out", type=Path, help="Save raw measurements and fit JSON")
    args = ap.parse_args()

    if args.analyze_json:
        raw = json.loads(args.analyze_json.read_text(encoding="utf-8"))
        fit = fit_shutter_offset(raw["records"], bias_adu=args.bias)
        print(json.dumps(fit, indent=2))
        return 0

    steps = [float(x) for x in args.steps.split(",")] if args.steps else DEFAULT_STEPS_SEC
    proc = None
    if args.auto_server:
        parsed = urllib.parse.urlparse(args.url)
        port = parsed.port or 11111
        exe = Path(__file__).resolve().parent.parent / "alpaca" / "bin" / "VirtualCmosAlpaca.exe"
        cmd = [str(exe.resolve()), "--port", str(port), "--bind", parsed.hostname or "127.0.0.1"]
        if args.mock:
            cmd.append("--mock")
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    c = AlpacaClient(args.url)
    connected = False
    records: list[dict] = []
    try:
        for _ in range(50):
            try:
                if c.get("/management/apiversions") == [1]:
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("Could not reach Alpaca server at " + args.url)

        c.put("/api/v1/camera/0/connected", {"Connected": "true"})
        connected = True
        c.put("/api/v1/camera/0/gain", {"Gain": args.gain})

        # Center 512x512 ROI keeps downloads fast while preserving exact RGGB phase.
        w = int(c.get("/api/v1/camera/0/cameraxsize"))
        h = int(c.get("/api/v1/camera/0/cameraysize"))
        roi = max(64, args.roi) & ~1
        sx = ((w - roi) // 2) & ~1
        sy = ((h - roi) // 2) & ~1
        for prop, val in (("BinX", 1), ("StartX", sx), ("StartY", sy), ("NumX", roi), ("NumY", roi)):
            c.put(f"/api/v1/camera/0/{prop.lower()}", {prop: val})

        for sec in steps:
            expected = shutter_for(sec)
            meds = []
            for _ in range(args.reps):
                c.put("/api/v1/camera/0/startexposure", {"Duration": str(sec), "Light": "true"})
                deadline = time.monotonic() + max(sec, 0.1) + 20.0
                while not c.get("/api/v1/camera/0/imageready"):
                    if time.monotonic() >= deadline:
                        raise TimeoutError(f"Exposure {sec}s timed out")
                    time.sleep(0.02)
                img = c.get_image(0)
                meds.append(central_green_median(img, roi_size=roi))
            med = float(np.median(meds))
            rec = {
                "requested_s": sec,
                "programmed_us": round(expected.seconds * 1e6, 3),
                "reps_median_g": [round(m, 2) for m in meds],
                "median_g": round(med, 2),
            }
            records.append(rec)
            print(f"req={sec:9.6f}s prog={expected.seconds*1e6:10.1f}us  G_med={med:8.2f}  reps={rec['reps_median_g']}")

        fit = fit_shutter_offset(records, bias_adu=args.bias)
        print("\n=== Stage 3A Calibration Fit ===")
        print(json.dumps(fit, indent=2))
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps({"fit": fit, "records": records}, indent=2) + "\n", encoding="utf-8")
            print(f"Saved calibration data to {args.out}")
        return 0
    finally:
        if connected:
            try:
                c.put("/api/v1/camera/0/connected", {"Connected": "false"})
            except OSError:
                pass
        if proc is not None:
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    raise SystemExit(main())
