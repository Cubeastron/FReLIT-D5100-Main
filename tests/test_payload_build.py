"""Regression tests for the hardware-verified full-frame D5100 payload."""
import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

FW_DIR = Path(__file__).resolve().parent.parent / "firmware"
sys.path.insert(0, str(FW_DIR))
import build_payload  # noqa: E402

VERIFIED_FULL_FRAME_SHA256 = "2bf318b4bd85cb3d944b9dc9cf7036c0c763f2afc9e38033a7ace530d10a2124"


class TestFullFramePayload(unittest.TestCase):
    def test_matches_the_hardware_verified_payload(self):
        blob, code_bytes, _ = build_payload.build_blob()
        self.assertEqual(len(blob), 0x700)
        self.assertLessEqual(code_bytes, 1724)
        self.assertEqual(hashlib.sha256(blob).hexdigest(), VERIFIED_FULL_FRAME_SHA256)

    def test_sleep_latch_sits_above_the_active_crop(self):
        blob, _, layout = build_payload.build_blob()
        latch_offset = int(layout["helpers"], 16) - build_payload.BASE + 12
        self.assertEqual(blob[latch_offset + 8:latch_offset + 12], bytes.fromhex("40000400"))

    def test_cli_emits_matching_binary_and_metadata(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "vcmos_d5100_main_raw14.bin"
            subprocess.run(
                [sys.executable, "-B", str(FW_DIR / "build_payload.py"), "--output", str(output)],
                check=True,
                capture_output=True,
            )
            blob, code_bytes, layout = build_payload.build_blob()
            self.assertEqual(output.read_bytes(), blob)
            metadata = json.loads(output.with_suffix(".json").read_text(encoding="utf-8"))
            self.assertEqual(metadata["sha256"], VERIFIED_FULL_FRAME_SHA256)
            self.assertEqual(metadata["code_bytes"], code_bytes)
            self.assertEqual(metadata["layout"], layout)


if __name__ == "__main__":
    unittest.main()
