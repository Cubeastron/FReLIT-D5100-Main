"""Zero-dependency native 14-bit FITS capture & inspection CLI for VirtualCMOS D5100 (ASCOM Alpaca).

Talks to VirtualCmosAlpaca.exe over standard ASCOM Alpaca HTTP + ImageBytes and writes standard
unsigned 16-bit astronomical FITS files (BITPIX=16, BZERO=32768, BAYERPAT='RGGB') readable directly
in Siril, PixInsight, ASTAP, and DS9—with zero third-party FITS packages required.

Examples:
  # Auto-start server and shoot one 2.0s native 14-bit Main FITS + 2 concurrent 0.8s Guide FITS:
  python tools/capture_fits.py --auto-server --exp 2.0 --gain 100 --guide-count 2 --out ./captures

  # Offline mock test (no camera required):
  python tools/capture_fits.py --auto-server --mock --exp 1.0 --guide-count 1 --out ./mock_out
"""
import argparse
import datetime as dt
import json
import math
import struct
import subprocess
import time
import urllib.parse
import urllib.request
from pathlib import Path

import numpy as np


def _fits_card(key: str, val, comment: str = "") -> bytes:
    key8 = key.upper().ljust(8)[:8]
    if isinstance(val, bool):
        vstr = ("T" if val else "F").rjust(20)
    elif isinstance(val, int):
        vstr = str(val).rjust(20)
    elif isinstance(val, float):
        vstr = f"{val:.6G}".rjust(20)
    else:
        s = str(val).replace("'", "''")
        vstr = f"'{s.ljust(8)}'" if len(s) < 8 else f"'{s}'"
    line = f"{key8}= {vstr}"
    if comment:
        line = f"{line} / {comment}"
    return line[:80].ljust(80).encode("ascii")


def write_fits_u16(path: Path, img_u16: np.ndarray, header_cards: list) -> None:
    """Write a standard FITS image (BITPIX=16, BZERO=32768, BSCALE=1 -> unsigned 16-bit 0..65535)."""
    arr = np.asarray(img_u16, dtype=np.uint16)
    if arr.ndim != 2:
        raise ValueError(f"Expected 2D array, got shape {arr.shape}")
    h, w = arr.shape
    cards = [
        _fits_card("SIMPLE", True, "Standard FITS format"),
        _fits_card("BITPIX", 16, "16-bit signed integer with BZERO=32768"),
        _fits_card("NAXIS", 2, "2D image"),
        _fits_card("NAXIS1", int(w), "Image width (pixels)"),
        _fits_card("NAXIS2", int(h), "Image height (pixels)"),
        _fits_card("BZERO", 32768, "Offset for unsigned 16-bit ADU"),
        _fits_card("BSCALE", 1, "Linear physical ADU scale"),
    ]
    for k, v, c in header_cards:
        cards.append(_fits_card(k, v, c))
    cards.append(b"END".ljust(80))

    hdr = b"".join(cards)
    hdr_pad = (-len(hdr)) % 2880
    hdr_block = hdr + (b" " * hdr_pad)

    # Convert unsigned uint16 -> big-endian signed int16 via XOR 0x8000 (exact val - 32768)
    raw = np.ascontiguousarray((arr ^ np.uint16(0x8000)).astype(">i2")).tobytes()
    data_pad = (-len(raw)) % 2880
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(hdr_block + raw + (b"\x00" * data_pad))


class AlpacaClient:
    def __init__(self, base_url: str, client_id: int = 71):
        self.base = base_url.rstrip("/")
        self.client_id = client_id
        self.tx = 0

    def _tx(self) -> int:
        self.tx += 1
        return self.tx

    def get(self, path: str):
        url = f"{self.base}{path}?ClientID={self.client_id}&ClientTransactionID={self._tx()}"
        with urllib.request.urlopen(url, timeout=30) as r:
            obj = json.loads(r.read().decode("utf-8"))
        if obj.get("ErrorNumber", 0) != 0:
            raise RuntimeError(f"GET {path} err {obj['ErrorNumber']}: {obj.get('ErrorMessage')}")
        return obj.get("Value")

    def put(self, path: str, params=None):
        form = {"ClientID": self.client_id, "ClientTransactionID": self._tx()}
        if params:
            form.update(params)
        req = urllib.request.Request(
            f"{self.base}{path}",
            data=urllib.parse.urlencode(form).encode("utf-8"),
            method="PUT",
            headers={"Content-Type": "application/x-www-form-urlencoded"},
        )
        with urllib.request.urlopen(req, timeout=30) as r:
            obj = json.loads(r.read().decode("utf-8"))
        if obj.get("ErrorNumber", 0) != 0:
            raise RuntimeError(f"PUT {path} err {obj['ErrorNumber']}: {obj.get('ErrorMessage')}")
        return obj

    def get_image(self, cam_id: int) -> np.ndarray:
        url = f"{self.base}/api/v1/camera/{cam_id}/imagearray?ClientID={self.client_id}&ClientTransactionID={self._tx()}"
        req = urllib.request.Request(url, headers={"Accept": "application/imagebytes"})
        with urllib.request.urlopen(req, timeout=60) as r:
            raw = r.read()
        ver, err, _, _, data_start, img_t, wire_t, rank, w, h, _ = struct.unpack_from("<iiIIiiiiiii", raw, 0)
        if ver != 1 or err != 0 or wire_t != 8 or rank != 2:
            raise RuntimeError(f"Invalid ImageBytes header: ver={ver} err={err} wire={wire_t} rank={rank}")
        return np.ascontiguousarray(np.frombuffer(raw[data_start:], dtype="<u2").reshape(w, h).T)


def frame_stats(img: np.ndarray, is_bayer: bool) -> dict:
    h, w = img.shape
    roi = img[10 : max(11, h - 10), 40 : max(41, w - 40)]
    u = np.unique(roi)
    gcd = int(np.gcd.reduce(np.diff(u))) if len(u) > 1 else 0
    ch_gcds = []
    if is_bayer and roi.shape[0] >= 4 and roi.shape[1] >= 4:
        for r0 in (0, 1):
            for c0 in (0, 1):
                cu = np.unique(roi[r0::2, c0::2])
                ch_gcds.append(int(np.gcd.reduce(np.diff(cu))) if len(cu) > 1 else 0)
    rd = (roi[2::2, ::2].astype(np.float64) - roi[:-2:2, ::2].astype(np.float64)) / math.sqrt(2.0)
    return {
        "shape": f"{w}x{h}",
        "mean": round(float(roi.mean()), 2),
        "min": int(roi.min()),
        "max": int(roi.max()),
        "uniq": int(len(u)),
        "step_gcd": gcd,
        "ch_gcd": ch_gcds,
        "rowdiff_std": round(float(rd.std()), 2),
        "mod4": [int(np.sum((roi & 3) == k)) for k in range(4)],
    }


def main():
    ap = argparse.ArgumentParser(description="Capture native 14-bit FITS from VirtualCMOS D5100 Alpaca server")
    ap.add_argument("--url", default="http://127.0.0.1:11111", help="Alpaca server URL")
    ap.add_argument("--auto-server", action="store_true", help="Launch and cleanly stop VirtualCmosAlpaca.exe")
    ap.add_argument("--mock", action="store_true", help="Pass --mock to auto-started server")
    ap.add_argument("--raw-guide", action="store_true", help="Use raw 14-bit RGGB guide frames instead of 2x2 Mono")
    ap.add_argument("--exp", type=float, default=2.0, help="Main exposure duration in seconds")
    ap.add_argument("--gain", type=int, default=100, help="Main gain (0..300 -> APGC 0x00..0x78)")
    ap.add_argument("--guide-count", type=int, default=0, help="Concurrent Guide frames to capture during Main exposure")
    ap.add_argument("--guide-exp", type=float, default=0.8, help="Guide exposure duration in seconds")
    ap.add_argument("--guide-gain", type=int, default=100, help="Guide gain (0..300)")
    ap.add_argument("--out", default="captures", help="Output directory for FITS files")
    args = ap.parse_args()

    out_dir = Path(args.out)
    proc = None
    if args.auto_server:
        parsed = urllib.parse.urlparse(args.url)
        port = parsed.port or 11111
        exe = Path(__file__).resolve().parent.parent / "alpaca" / "bin" / "VirtualCmosAlpaca.exe"
        cmd = [str(exe), "--port", str(port), "--bind", parsed.hostname or "127.0.0.1"]
        if args.mock:
            cmd.append("--mock")
        if args.raw_guide:
            cmd.append("--raw-guide")
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    c = AlpacaClient(args.url)
    try:
        for _ in range(50):
            try:
                if c.get("/management/apiversions") == [1]:
                    break
            except Exception:
                time.sleep(0.1)
        else:
            raise RuntimeError("Could not reach Alpaca server at " + args.url)

        c.put("/api/v1/camera/0/connected", {"Connected": "true"})
        if args.guide_count > 0:
            c.put("/api/v1/camera/1/connected", {"Connected": "true"})

        c.put("/api/v1/camera/0/gain", {"Gain": args.gain})
        temp_c = float(c.get("/api/v1/camera/0/ccdtemperature"))
        ts = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ")

        c.put("/api/v1/camera/0/startexposure", {"Duration": str(args.exp), "Light": "true"})
        print(f"Started Main 14-bit exposure: {args.exp:.2f}s, gain={args.gain}, temp={temp_c:.1f}C")

        if args.guide_count > 0:
            c.put("/api/v1/camera/1/gain", {"Gain": args.guide_gain})
            g_st = int(c.get("/api/v1/camera/1/sensortype"))
            g_pix = float(c.get("/api/v1/camera/1/pixelsizex"))
            for gi in range(1, args.guide_count + 1):
                c.put("/api/v1/camera/1/startexposure", {"Duration": str(args.guide_exp), "Light": "true"})
                while not c.get("/api/v1/camera/1/imageready"):
                    time.sleep(0.05)
                gimg = c.get_image(1)
                g_path = out_dir / f"vcmos_guide_{ts}_{gi:02d}.fits"
                cards = [
                    ("INSTRUME", "VirtualCMOS D5100 Guide (IMX071 14-bit)", "Guide zone"),
                    ("EXPTIME", float(args.guide_exp), "Exposure duration (s)"),
                    ("GAIN", int(args.guide_gain), "Analog gain index (0..300)"),
                    ("CCD-TEMP", temp_c, "Sensor thermistor temperature (C)"),
                    ("XPIXSZ", g_pix, "Pixel pitch X (um)"),
                    ("YPIXSZ", g_pix, "Pixel pitch Y (um)"),
                    ("DATE-OBS", c.get("/api/v1/camera/1/lastexposurestarttime"), "UTC exposure start"),
                ]
                if g_st == 2:
                    cards.append(("BAYERPAT", "RGGB", "Bayer CFA pattern"))
                write_fits_u16(g_path, gimg, cards)
                print(f"Saved {g_path} -> {frame_stats(gimg, is_bayer=(g_st == 2))}")

        while not c.get("/api/v1/camera/0/imageready"):
            time.sleep(0.1)
        mimg = c.get_image(0)
        m_path = out_dir / f"vcmos_main_{ts}_{args.exp:.1f}s_g{args.gain}.fits"
        m_cards = [
            ("INSTRUME", "VirtualCMOS D5100 Main (IMX071 14-bit)", "Native 14-bit MODE 0"),
            ("EXPTIME", float(args.exp), "Exposure duration (s)"),
            ("GAIN", int(args.gain), "Analog gain index (0..300)"),
            ("CCD-TEMP", temp_c, "Sensor thermistor temperature (C)"),
            ("XPIXSZ", 4.78, "Pixel pitch X (um)"),
            ("YPIXSZ", 4.78, "Pixel pitch Y (um)"),
            ("BAYERPAT", "RGGB", "Bayer CFA pattern"),
            ("MAXADU", 16383, "Native 14-bit ADC ceiling"),
            ("DATE-OBS", c.get("/api/v1/camera/0/lastexposurestarttime"), "UTC exposure start"),
        ]
        write_fits_u16(m_path, mimg, m_cards)
        print(f"Saved {m_path} -> {frame_stats(mimg, is_bayer=True)}")
    finally:
        for cid in (1, 0):
            try:
                c.put(f"/api/v1/camera/{cid}/connected", {"Connected": "false"})
            except Exception:
                pass
        if proc is not None:
            time.sleep(0.5)
            proc.terminate()
            try:
                proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()


if __name__ == "__main__":
    main()
