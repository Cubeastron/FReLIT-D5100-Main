"""Capture a full-frame 14-bit FITS from the VirtualCMOS D5100 Main camera.

Talks to VirtualCmosAlpaca.exe over standard ASCOM Alpaca HTTP + ImageBytes and writes standard
unsigned 16-bit astronomical FITS files (BITPIX=16, BZERO=32768, BAYERPAT='RGGB') readable directly
in Siril, PixInsight, ASTAP, and DS9—with zero third-party FITS packages required.

Examples:
  # Auto-start the server and capture one 2.0-second Main exposure:
  python tools/capture_fits.py --auto-server --exp 2.0 --gain 100 --out ./captures

  # Offline mock test (no camera required):
  python tools/capture_fits.py --auto-server --mock --exp 1.0 --out ./captures/mock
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
        vstr = f"{val:.12G}".rjust(20)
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
    ap.add_argument("--exp", type=float, default=2.0, help="Main exposure duration in seconds")
    ap.add_argument("--gain", type=int, default=100, help="Main gain (0..300 -> APGC 0x00..0x78)")
    ap.add_argument("--guide-count", type=int, choices=[0], default=0, help=argparse.SUPPRESS)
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
        proc = subprocess.Popen(cmd)

    c = AlpacaClient(args.url)
    connected = False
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
        connected = True

        c.put("/api/v1/camera/0/gain", {"Gain": args.gain})
        temp_c = float(c.get("/api/v1/camera/0/ccdtemperature"))
        ts = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ")

        c.put("/api/v1/camera/0/startexposure", {"Duration": str(args.exp), "Light": "true"})
        print(f"Started Main 14-bit exposure: {args.exp:.6f}s, gain={args.gain}, temp={temp_c:.1f}C")

        deadline = time.monotonic() + max(args.exp, 0.1) + 45
        while not c.get("/api/v1/camera/0/imageready"):
            if time.monotonic() >= deadline:
                raise TimeoutError("Timed out waiting for the Main exposure")
            time.sleep(0.1)
        mimg = c.get_image(0)
        seconds = float(c.get("/api/v1/camera/0/lastexposureduration"))
        m_path = out_dir / f"vcmos_main_{ts}_{seconds:.6f}s_g{args.gain}.fits"
        m_cards = [
            ("INSTRUME", "VirtualCMOS D5100 Main (IMX071 14-bit)", "Native 14-bit MODE 0"),
            ("EXPTIME", seconds, "Driver-reported duration (s)"),
            ("REQTIME", float(args.exp), "Requested duration (s)"),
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
        if connected:
            # Do not kill an auto-started server while a latched interval drains.
            # Leave the server running if communication fails during cleanup.
            camera = "/api/v1/camera/0/"
            if proc is not None and c.get(camera + "camerastate") != 0:
                c.put(camera + "abortexposure", {})
                print("Waiting for the current exposure to finish before disconnecting.")
                while c.get(camera + "camerastate") != 0:
                    time.sleep(0.25)
            c.put(camera + "connected", {"Connected": "false"})
        if proc is not None:
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    main()
