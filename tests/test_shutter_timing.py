"""Unit tests for shared shutter timing constants and tests/shutter_golden.json."""
import json
import math
import re
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))
import shutter_timing  # noqa: E402
import probe_clock  # noqa: E402
import calibrate_shutter  # noqa: E402


class TestShutterTiming(unittest.TestCase):
    def test_golden_file_matches_reference(self):
        golden = json.loads((REPO_ROOT / "tests" / "shutter_golden.json").read_text(encoding="utf-8"))
        expected = shutter_timing.build_golden_document()
        self.assertEqual(golden, expected)

    def test_long_exposure_constraints(self):
        # Every long exposure >= 0.4 s must stay in SVR=2, SHR=1..1000.
        for ms in range(400, 3_600_001, 137):
            case = shutter_timing.shutter_for(ms / 1000.0)
            self.assertTrue(case.valid)
            self.assertEqual(case.svr, 2)
            self.assertGreaterEqual(case.shr, 1)
            self.assertLessEqual(case.shr, 1000)
            self.assertGreater(case.hold_ms, 0)
            self.assertLessEqual(abs(case.seconds * 1000.0 - ms), shutter_timing.LINE_US / 2000.0 + 1e-6)

    def test_nonzero_t0_calibration_offset(self):
        # Verify T0_US is subtracted before line rounding and added back to effective duration.
        c = shutter_timing.shutter_for(0.00025, line_us=29.0, t0_us=18.0)
        # (250 - 18) / 29 = 8.0 exactly -> 8 lines -> 8*29 + 18 = 250 us
        self.assertTrue(c.valid)
        self.assertEqual(c.svr, 0)
        self.assertEqual(c.shr, 3450 - 8)
        self.assertTrue(math.isclose(c.seconds, 0.00025, abs_tol=1e-12))

    def test_constants_synced_across_all_three_drivers(self):
        line_str = str(shutter_timing.LINE_US)
        t0_str = str(shutter_timing.T0_US)

        cs = (REPO_ROOT / "alpaca" / "VirtualCmosAlpaca.cs").read_text(encoding="utf-8")
        cpp_h = (REPO_ROOT / "indi" / "d5100_ptp_usb.h").read_text(encoding="utf-8")
        rs = (REPO_ROOT / "android" / "rust" / "lib.rs").read_text(encoding="utf-8")

        for label, src, line_pat, t0_pat in (
            ("C#", cs, r"const double LINE_US\s*=\s*([0-9.]+);", r"const double T0_US\s*=\s*([-0-9.]+);"),
            ("C++", cpp_h, r"constexpr double LINE_US\s*=\s*([0-9.]+);", r"constexpr double T0_US\s*=\s*([-0-9.]+);"),
            ("Rust", rs, r"const LINE_US:\s*f64\s*=\s*([0-9.]+);", r"const T0_US:\s*f64\s*=\s*([-0-9.]+);"),
        ):
            m_line = re.search(line_pat, src)
            m_t0 = re.search(t0_pat, src)
            self.assertIsNotNone(m_line, f"{label} missing LINE_US constant")
            self.assertIsNotNone(m_t0, f"{label} missing T0_US constant")
            self.assertAlmostEqual(float(m_line.group(1)), float(line_str), places=9, msg=label)
            self.assertAlmostEqual(float(m_t0.group(1)), float(t0_str), places=9, msg=label)

    def test_probe_clock_analysis(self):
        # Simulate 75 seconds with +40 ppm drift and LV hold decaying at 1 tick/s.
        samples = []
        for s in range(76):
            samples.append(
                {
                    "host_ms": 10000 + s * 1000,
                    "cam_clock_ok": True,
                    "cam_clock": 100000 + round(s * 1000 * 1.00004),
                    "lv_hold_ok": True,
                    "lv_hold_raw": 30000 - s,
                    "heartbeat_sent": (s == 0),
                }
            )
        summary = probe_clock.analyze_samples(samples)
        self.assertTrue(summary["timer_32bit_confirmed"])
        self.assertAlmostEqual(summary["drift_ppm"], 40.0, delta=1.5)
        self.assertAlmostEqual(summary["lv_decay_ticks_per_sec"], 1.0, places=3)
        self.assertAlmostEqual(summary["lv_timeout_est_sec"], 30000.0, delta=5.0)

    def test_calibrate_shutter_linear_fit(self):
        # Synthetic flat-field with true T0 = +18 us, bias = 400 ADU, slope = 0.05 ADU/us.
        records = []
        for sec in (0.000232, 0.000261, 0.0005, 0.001, 0.005, 0.05, 0.2):
            prog_us = shutter_timing.shutter_for(sec).seconds * 1e6
            adu = 400.0 + 0.05 * (prog_us + 18.0)
            records.append({"requested_s": sec, "programmed_us": prog_us, "median_g": adu})
        fit = calibrate_shutter.fit_shutter_offset(records, bias_adu=400.0)
        self.assertTrue(fit["pass_lt_2pct"])
        self.assertAlmostEqual(fit["t0_us_estimated"], 18.0, delta=0.1)
        self.assertLess(fit["max_rel_residual_pct"], 0.01)


if __name__ == "__main__":
    unittest.main()
