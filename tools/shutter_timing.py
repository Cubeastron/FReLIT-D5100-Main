"""Centralized shutter timing constants and golden table generator for FReLIT D5100.

All three host drivers (C# Alpaca, C++ INDI/libusb, Rust Android) must use the
same LINE_US and T0_US constants and match tests/shutter_golden.json.

After Stage 3A optical calibration, update LINE_US / T0_US here, sync the three
drivers, and regenerate tests/shutter_golden.json via:
    python tools/shutter_timing.py --write-golden
"""
from __future__ import annotations

import argparse
import json
import math
from dataclasses import asdict, dataclass
from pathlib import Path

# ---- Single source of truth for shutter calibration constants ----
LINE_US: float = 29.0
T0_US: float = 0.0
FRAME_LINES: int = 3450
MIN_LINES: int = 8
HOLD_SWITCH_SECONDS: float = 0.4
MAX_SECONDS: float = 3600.0

REPO_ROOT = Path(__file__).resolve().parent.parent
GOLDEN_PATH = REPO_ROOT / "tests" / "shutter_golden.json"


@dataclass(frozen=True)
class ShutterCase:
    requested: float
    valid: bool
    packet: int
    svr: int
    shr: int
    hold_ms: int
    seconds: float


def _sensor_word(value: int) -> int:
    return ((value & 0xFF) << 8) | ((value >> 8) & 0xFF)


def shutter_for(requested: float, line_us: float = LINE_US, t0_us: float = T0_US) -> ShutterCase:
    """Reference implementation of the FReLIT D5100 rolling-shutter + hold split."""
    if not math.isfinite(requested) or requested < 0.0 or requested > MAX_SECONDS:
        return ShutterCase(requested=requested, valid=False, packet=0, svr=0, shr=0, hold_ms=0, seconds=0.0)

    raw_lines = (requested * 1e6 - t0_us) / line_us
    total = max(MIN_LINES, int(math.floor(raw_lines + 0.5)))

    if requested < HOLD_SWITCH_SECONDS:
        blocks = 0
    else:
        blocks = max(0, (total - (3 * FRAME_LINES - 1) + 999) // 1000)

    hold_ms = int(math.floor(blocks * line_us + 0.5))
    short_lines = total - blocks * 1000
    svr = short_lines // FRAME_LINES
    fine = short_lines % FRAME_LINES

    # SHR=0 disables the shutter. Round across the gap near wraps to the nearer tested value.
    if fine < (MIN_LINES // 2):
        svr -= 1
        fine = FRAME_LINES - 1
    elif fine < MIN_LINES:
        fine = MIN_LINES

    shr = FRAME_LINES - fine
    packet = (_sensor_word(svr) << 16) | _sensor_word(shr)
    total_lines = blocks * 1000 + svr * FRAME_LINES + fine
    seconds = (total_lines * line_us + t0_us) / 1e6

    return ShutterCase(
        requested=requested,
        valid=True,
        packet=packet,
        svr=svr,
        shr=shr,
        hold_ms=hold_ms,
        seconds=seconds,
    )


DEFAULT_REQUESTS: list[float] = [
    0.0,
    0.000232,
    0.00025,
    0.000261,
    0.00029,
    0.0005,
    0.001,
    0.09999,
    0.1,
    0.100021,
    0.10005,
    0.100108,
    0.100137,
    0.100166,
    0.100253,
    0.100282,
    0.101,
    0.15,
    0.2,
    0.2001,
    0.20022,
    0.3999,
    0.39999,
    0.4,
    0.40001,
    0.5,
    1.0,
    5.0,
    30.0,
    60.0,
    300.0,
    900.0,
    1800.0,
    3600.0,
    -0.001,
    3600.1,
]


def build_golden_document(line_us: float = LINE_US, t0_us: float = T0_US) -> dict:
    cases = [asdict(shutter_for(r, line_us=line_us, t0_us=t0_us)) for r in DEFAULT_REQUESTS]
    return {
        "schema_version": 1,
        "constants": {
            "line_us": line_us,
            "t0_us": t0_us,
            "frame_lines": FRAME_LINES,
            "min_lines": MIN_LINES,
            "hold_switch_seconds": HOLD_SWITCH_SECONDS,
            "max_seconds": MAX_SECONDS,
        },
        "cases": cases,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate or verify tests/shutter_golden.json")
    parser.add_argument("--write-golden", action="store_true", help="Write tests/shutter_golden.json")
    parser.add_argument("--output", type=Path, default=GOLDEN_PATH, help="Target golden JSON path")
    args = parser.parse_args()

    doc = build_golden_document()
    text = json.dumps(doc, indent=2) + "\n"
    if args.write_golden:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(text, encoding="utf-8")
        print(f"Wrote {args.output} ({len(doc['cases'])} cases, LINE_US={LINE_US}, T0_US={T0_US})")
    else:
        print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
