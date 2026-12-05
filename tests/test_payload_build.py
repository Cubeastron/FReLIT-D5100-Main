"""Unit tests for the standalone VirtualCMOS D5100 native 14-bit payload builder."""
import hashlib
import sys
import unittest
from pathlib import Path

FW_DIR = Path(__file__).resolve().parent.parent / "firmware"
sys.path.insert(0, str(FW_DIR))
import build_payload  # noqa: E402

VERIFIED_RAW14_SHA256 = "131aba24ecb43b15134bd6f283fe4a7989e1c8a5867dd0fc25bd1c4df16cff94"


class TestStandalonePayload(unittest.TestCase):
    def test_deterministic_and_bit_exact_with_verified_silicon_payload(self):
        blob, total, _ = build_payload.build_blob()
        self.assertEqual(len(blob), 0x700)
        self.assertLessEqual(total, 1724)
        self.assertEqual(hashlib.sha256(blob).hexdigest(), VERIFIED_RAW14_SHA256)

    def test_emitted_binary_matches_builder(self):
        bin_path = FW_DIR / "vcmos_d5100_raw14.bin"
        if bin_path.exists():
            blob, _, _ = build_payload.build_blob()
            self.assertEqual(bin_path.read_bytes(), blob)

    def test_full_frame_payload_moves_only_the_latch_window(self):
        dual, total, layout = build_payload.build_blob()
        full_frame, main_total, main_layout = build_payload.build_blob(main_only=True)
        self.assertEqual((main_total, main_layout), (total, layout))
        latch_offset = int(layout["helpers"], 16) - build_payload.BASE + 12
        self.assertEqual(dual[latch_offset + 8:latch_offset + 12], bytes.fromhex("4a004000"))
        expected = dual[:latch_offset + 8] + bytes.fromhex("40000400") + dual[latch_offset + 12:]
        self.assertEqual(full_frame, expected)


if __name__ == "__main__":
    unittest.main()
