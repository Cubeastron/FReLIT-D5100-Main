"""Unit tests for zero-dependency FITS writer in tools/capture_fits.py."""
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

TOOLS_DIR = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS_DIR))
from capture_fits import write_fits_u16  # noqa: E402


class TestFitsWriter(unittest.TestCase):
    def test_block_alignment_and_u16_roundtrip(self):
        img = np.array([[0, 1, 600, 4095], [4096, 15800, 16383, 65535]], dtype=np.uint16)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "test.fits"
            write_fits_u16(
                p,
                img,
                [
                    ("BAYERPAT", "RGGB", "Bayer pattern"),
                    ("EXPTIME", 30.000007, "Seconds"),
                    ("GAIN", 100, "Gain"),
                ],
            )
            raw = p.read_bytes()
            self.assertEqual(len(raw) % 2880, 0)
            hdr = raw[:2880].decode("ascii")
            self.assertIn("BITPIX  =                   16", hdr)
            self.assertIn("BZERO   =                32768", hdr)
            self.assertIn("BAYERPAT= 'RGGB    '", hdr)
            self.assertIn("EXPTIME =            30.000007", hdr)
            data = np.frombuffer(raw[2880 : 2880 + img.size * 2], dtype=">i2").reshape(img.shape)
            decoded = (data.astype(np.int32) + 32768).astype(np.uint16)
            np.testing.assert_array_equal(decoded, img)


if __name__ == "__main__":
    unittest.main()
