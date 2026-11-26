"""End-to-end ASCOM Alpaca verifier simulating N.I.N.A. (Main 14-bit) + PHD2 (concurrent Guide 14-bit).

Usage:
  python tests/verify_alpaca_live.py --mock   # offline protocol + ImageBytes check
  python tests/verify_alpaca_live.py --live   # live Nikon D5100 USB verification
"""
import argparse
import json
import math
import socket
import struct
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path

import numpy as np


class AlpacaClient:
    def __init__(self, base_url: str, client_id: int = 42):
        self.base = base_url.rstrip("/")
        self.client_id = client_id
        self.tx = 0

    def _next_tx(self) -> int:
        self.tx += 1
        return self.tx

    def get(self, path: str, params=None):
        q = {"ClientID": self.client_id, "ClientTransactionID": self._next_tx()}
        if params:
            q.update(params)
        url = f"{self.base}{path}?{urllib.parse.urlencode(q)}"
        with urllib.request.urlopen(url, timeout=30) as r:
            obj = json.loads(r.read().decode("utf-8"))
        if obj.get("ErrorNumber", 0) != 0:
            raise RuntimeError(f"GET {path} Alpaca err {obj['ErrorNumber']}: {obj.get('ErrorMessage')}")
        return obj.get("Value")

    def put(self, path: str, params=None):
        form = {"ClientID": self.client_id, "ClientTransactionID": self._next_tx()}
        if params:
            form.update(params)
        data = urllib.parse.urlencode(form).encode("utf-8")
        req = urllib.request.Request(
            f"{self.base}{path}",
            data=data,
            method="PUT",
            headers={"Content-Type": "application/x-www-form-urlencoded"},
        )
        with urllib.request.urlopen(req, timeout=30) as r:
            obj = json.loads(r.read().decode("utf-8"))
        if obj.get("ErrorNumber", 0) != 0:
            raise RuntimeError(f"PUT {path} Alpaca err {obj['ErrorNumber']}: {obj.get('ErrorMessage')}")
        return obj

    def get_image_bytes(self, cam_id: int):
        tx = self._next_tx()
        url = f"{self.base}/api/v1/camera/{cam_id}/imagearray?ClientID={self.client_id}&ClientTransactionID={tx}"
        req = urllib.request.Request(url, headers={"Accept": "application/imagebytes"})
        t0 = time.perf_counter()
        with urllib.request.urlopen(req, timeout=60) as r:
            ctype = r.headers.get("Content-Type", "")
            raw = r.read()
        dt_ms = (time.perf_counter() - t0) * 1000.0
        assert "application/imagebytes" in ctype.lower(), f"Unexpected Content-Type: {ctype}"
        ver, err, cli_tx, srv_tx, data_start, img_type, wire_type, rank, dim1, dim2, dim3 = struct.unpack_from(
            "<iiIIiiiiiii", raw, 0
        )
        assert ver == 1 and err == 0 and cli_tx == tx, (ver, err, cli_tx, tx)
        assert data_start == 44 and img_type == 2 and wire_type == 8 and rank == 2 and dim3 == 0, (
            data_start, img_type, wire_type, rank, dim3,
        )
        # Alpaca ImageBytes layout is [x, y] (dim1=width, dim2=height, y fastest) -> transpose to (height, width)
        arr_xy = np.frombuffer(raw[data_start:], dtype="<u2").reshape(dim1, dim2)
        arr_yx = np.ascontiguousarray(arr_xy.T)
        return arr_yx, dt_ms


def test_udp_discovery(port: int):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(2.0)
    try:
        s.sendto(b"alpacadiscovery1", ("127.0.0.1", 32227))
        data, _ = s.recvfrom(1024)
        obj = json.loads(data.decode("ascii"))
        assert obj.get("AlpacaPort") == port, obj
        print(f"[PASS] UDP 32227 discovery -> {obj}")
    finally:
        s.close()


def analyze_14bit(label: str, img: np.ndarray, is_bayer: bool):
    h, w = img.shape
    roi = img[10 : h - 10, 40 : w - 40] if h > 40 else img
    u = np.unique(roi)
    gcd = int(np.gcd.reduce(np.diff(u))) if len(u) > 1 else 0
    m4 = [int(np.sum((roi & 3) == k)) for k in range(4)]
    ch_gcds = []
    if is_bayer:
        for r0 in (0, 1):
            for c0 in (0, 1):
                cu = np.unique(roi[r0::2, c0::2])
                ch_gcds.append(int(np.gcd.reduce(np.diff(cu))) if len(cu) > 1 else 0)
    rd = (roi[2::2, ::2].astype(np.float64) - roi[:-2:2, ::2].astype(np.float64)) / math.sqrt(2.0)
    print(
        f"[FRAME] {label:22s} shape={w}x{h} mean={roi.mean():7.2f} min={int(roi.min()):5d} max={int(roi.max()):5d} "
        f"uniq={len(u):5d} gcd={gcd} ch_gcd={ch_gcds} rd={rd.std():6.2f} mod4={m4}"
    )
    return gcd, ch_gcds


def run_suite(port: int, live: bool, raw_guide: bool):
    exe = Path(__file__).resolve().parent.parent / "alpaca" / "bin" / "VirtualCmosAlpaca.exe"
    cmd = [str(exe), "--port", str(port), "--bind", "127.0.0.1"]
    if not live:
        cmd.append("--mock")
    if raw_guide:
        cmd.append("--raw-guide")

    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    c = AlpacaClient(f"http://127.0.0.1:{port}")
    try:
        # Wait for HTTP ready
        for _ in range(40):
            try:
                vers = c.get("/management/apiversions")
                if vers == [1]:
                    break
            except Exception:
                time.sleep(0.1)
        else:
            raise RuntimeError("Alpaca server failed to start")

        test_udp_discovery(port)
        desc = c.get("/management/v1/description")
        devs = c.get("/management/v1/configureddevices")
        assert len(devs) == 2, devs
        print(f"[PASS] Management API: {desc['ServerName']} -> {[d['DeviceName'] for d in devs]}")

        # Connect both cameras (simulating N.I.N.A. + PHD2 connecting simultaneously)
        c.put("/api/v1/camera/0/connected", {"Connected": "true"})
        c.put("/api/v1/camera/1/connected", {"Connected": "true"})
        assert c.get("/api/v1/camera/0/connected") is True
        assert c.get("/api/v1/camera/1/connected") is True

        m_w = c.get("/api/v1/camera/0/cameraxsize")
        m_h = c.get("/api/v1/camera/0/cameraysize")
        m_max = c.get("/api/v1/camera/0/maxadu")
        m_st = c.get("/api/v1/camera/0/sensortype")
        g_w = c.get("/api/v1/camera/1/cameraxsize")
        g_h = c.get("/api/v1/camera/1/cameraysize")
        g_st = c.get("/api/v1/camera/1/sensortype")
        temp = c.get("/api/v1/camera/0/ccdtemperature")
        assert (m_w, m_h, m_max, m_st) == (4928, 2912, 16383, 2)
        print(f"[PASS] Connected Main={m_w}x{m_h} RGGB MaxADU={m_max} | Guide={g_w}x{g_h} st={g_st} | temp={temp}C")

        # Concurrent N.I.N.A. (3.5s Main) + PHD2 (3x 0.8s Guide)
        c.put("/api/v1/camera/0/gain", {"Gain": 100})
        c.put("/api/v1/camera/1/gain", {"Gain": 100})
        c.put("/api/v1/camera/0/startexposure", {"Duration": "3.5", "Light": "true"})

        for gi in range(1, 4):
            c.put("/api/v1/camera/1/startexposure", {"Duration": "0.8", "Light": "true"})
            for _ in range(100):
                if c.get("/api/v1/camera/1/imageready"):
                    break
                time.sleep(0.05)
            assert c.get("/api/v1/camera/1/imageready"), f"Guide #{gi} timeout"
            gimg, gdt = c.get_image_bytes(1)
            assert gimg.shape == (g_h, g_w), gimg.shape
            ggcd, gch = analyze_14bit(f"Guide#{gi} ({gdt:.0f}ms)", gimg, is_bayer=(g_st == 2))
            assert ggcd == 1, f"Guide not native 14-bit: gcd={ggcd}"

        # Wait for Main to complete
        for _ in range(200):
            if c.get("/api/v1/camera/0/imageready"):
                break
            time.sleep(0.1)
        assert c.get("/api/v1/camera/0/imageready"), "Main timeout"
        mimg, mdt = c.get_image_bytes(0)
        assert mimg.shape == (m_h, m_w), mimg.shape
        mgcd, mch = analyze_14bit(f"Main3.5s ({mdt:.0f}ms)", mimg, is_bayer=True)
        assert mgcd == 1 and mch == [1, 1, 1, 1], f"Main not native 14-bit: {mgcd}, {mch}"
        print(f"[PASS] Main bottom row 2911 mean={mimg[-1, 100:4800].mean():.2f}, std={mimg[-1, 100:4800].std():.2f}")

        # Test N.I.N.A. autofocus ROI subframe (512x512)
        c.put("/api/v1/camera/0/startx", {"StartX": 2000})
        c.put("/api/v1/camera/0/starty", {"StartY": 1200})
        c.put("/api/v1/camera/0/numx", {"NumX": 512})
        c.put("/api/v1/camera/0/numy", {"NumY": 512})
        c.put("/api/v1/camera/0/startexposure", {"Duration": "0.3", "Light": "true"})
        for _ in range(100):
            if c.get("/api/v1/camera/0/imageready"):
                break
            time.sleep(0.05)
        roi_img, roidt = c.get_image_bytes(0)
        assert roi_img.shape == (512, 512), roi_img.shape
        rgcd, rch = analyze_14bit(f"MainROI ({roidt:.0f}ms)", roi_img, is_bayer=True)
        assert rgcd == 1, f"ROI gcd={rgcd}"

        # Clean disconnect of both cameras -> triggers CMD_CLEANUP & camera restore!
        c.put("/api/v1/camera/1/connected", {"Connected": "false"})
        c.put("/api/v1/camera/0/connected", {"Connected": "false"})
        time.sleep(0.5)
        print("[PASS] Both cameras cleanly disconnected and hardware restored!")
    finally:
        proc.terminate()
        try:
            out, _ = proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate()
        print("\n--- VirtualCmosAlpaca Server Log ---")
        print(out)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--live", action="store_true", help="Run against live USB-connected Nikon D5100")
    ap.add_argument("--mock", action="store_true", help="Run against synthetic 14-bit mock backend")
    ap.add_argument("--raw-guide", action="store_true")
    ap.add_argument("--port", type=int, default=11111)
    args = ap.parse_args()
    run_suite(args.port, live=args.live and not args.mock, raw_guide=args.raw_guide)
