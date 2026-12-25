"""End-to-end ASCOM Alpaca verifier for the full-frame D5100 Main camera.

Usage:
  python tests/verify_alpaca_live.py --mock                   # offline protocol + ImageBytes check
  python tests/verify_alpaca_live.py --mock --abort-matrix    # offline abort matrix + download cancel
  python tests/verify_alpaca_live.py --live                   # live Nikon D5100 USB verification
  python tests/verify_alpaca_live.py --live --ladder          # Stage 3B dark ladder (60..3600 s)
  python tests/verify_alpaca_live.py --live --abort-matrix    # Stage 3C full cancellation matrix
"""
import argparse
import json
import math
import socket
import struct
import subprocess
import tempfile
import time
import urllib.error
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


def take_exposure(client: AlpacaClient, duration: float) -> tuple[np.ndarray, float]:
    client.put("/api/v1/camera/0/startexposure", {"Duration": str(duration), "Light": "true"})
    deadline = time.monotonic() + max(duration * 1.05 + 30.0, 20.0)
    while not client.get("/api/v1/camera/0/imageready"):
        if time.monotonic() >= deadline:
            raise TimeoutError(f"Main exposure ({duration}s) did not finish")
        state = client.get("/api/v1/camera/0/camerastate")
        if state == 0 and not client.get("/api/v1/camera/0/imageready"):
            raise RuntimeError(f"Exposure ({duration}s) returned to idle without image")
        time.sleep(0.05)
    return client.get_image_bytes(0)


def run_ladder(client: AlpacaClient, durations: list[float], gain: int):
    """Stage 3B: long-exposure dark ladder with timing, temperature, and follow-up checks."""
    camera = "/api/v1/camera/0/"
    client.put(camera + "gain", {"Gain": gain})
    for prop, val in (("BinX", 1), ("StartX", 0), ("StartY", 0), ("NumX", 4928), ("NumY", 3264)):
        client.put(f"{camera}{prop.lower()}", {prop: val})

    print(f"\n=== Stage 3B Long-Exposure Ladder: {durations} s (gain={gain}) ===")
    for sec in durations:
        t0 = time.monotonic()
        client.put(camera + "startexposure", {"Duration": str(sec), "Light": "false"})
        dl_start = None
        deadline = t0 + sec * 1.05 + 30.0
        while not client.get(camera + "imageready"):
            state = client.get(camera + "camerastate")
            if state == 4 and dl_start is None:
                dl_start = time.monotonic()
            if state == 0 and not client.get(camera + "imageready"):
                raise RuntimeError(f"Ladder {sec}s returned to idle without image")
            if time.monotonic() >= deadline:
                raise TimeoutError(f"Ladder {sec}s timed out")
            time.sleep(0.05)
        t_ready = time.monotonic()
        img, xfer_ms = client.get_image_bytes(0)
        temp_c = client.get(camera + "ccdtemperature")
        exp_wall = (dl_start - t0) if dl_start is not None else (t_ready - t0)
        med = float(np.median(img[1000:2000, 2000:3000]))
        print(
            f"[LADDER] target={sec:6.1f}s exp_wall={exp_wall:7.2f}s total={t_ready - t0:7.2f}s "
            f"http={xfer_ms:5.0f}ms temp={temp_c:4.1f}C med={med:7.2f} ADU"
        )
        assert img.shape == (3264, 4928) and img.max() <= 16383
        # Verify a follow-up 1 s exposure completes cleanly after each long exposure.
        follow, _ = take_exposure(client, 1.0)
        assert follow.shape == (3264, 4928)
        print(f"[PASS] Ladder {sec:g}s + follow-up 1.0s OK")


def run_abort_matrix(client: AlpacaClient, live: bool, cycles: int,
                     custom_points: list[tuple[float, float]] | None = None):
    """Stage 3C: cancellation matrix across hold points, short exposure, download, and repeated cycles."""
    camera = "/api/v1/camera/0/"
    print(f"\n=== Stage 3C Cancellation Matrix (live={live}, cycles={cycles}) ===")

    # 1. Long-exposure hold cancellation points.
    if custom_points is not None:
        long_points = custom_points
    elif live:
        long_points = [(3600.0, 0.05), (3600.0, 1.0), (3600.0, 10.0), (3600.0, 600.0), (2.0, 1.8)]
    else:
        long_points = [(3600.0, 0.05), (3600.0, 0.25), (3600.0, 0.5), (2.0, 1.8)]

    for prop, val in (("BinX", 1), ("StartX", 0), ("StartY", 0), ("NumX", 128), ("NumY", 128)):
        client.put(f"{camera}{prop.lower()}", {prop: val})

    for dur, delay in long_points:
        client.put(camera + "startexposure", {"Duration": str(dur), "Light": "true"})
        time.sleep(delay)
        t_ab = time.monotonic()
        client.put(camera + "abortexposure")
        latency = time.monotonic() - t_ab
        assert client.get(camera + "camerastate") == 0
        assert not client.get(camera + "imageready")
        assert latency < 1.0, f"Abort ({dur}s @ {delay}s) took {latency:.3f}s >= 1.0s"
        roi, _ = take_exposure(client, 0.1)
        assert roi.shape == (128, 128)
        print(f"[PASS] Abort {dur:g}s after {delay:g}s -> idle in {latency:.3f}s, follow-up 0.1s OK")

    # 2. Short-exposure cancellation.
    client.put(camera + "startexposure", {"Duration": "0.2", "Light": "true"})
    time.sleep(0.05)
    t_ab = time.monotonic()
    client.put(camera + "abortexposure")
    latency = time.monotonic() - t_ab
    assert client.get(camera + "camerastate") == 0
    assert not client.get(camera + "imageready")
    roi, _ = take_exposure(client, 0.1)
    assert roi.shape == (128, 128)
    print(f"[PASS] Short exposure (0.2s) abort -> idle in {latency:.3f}s, follow-up 0.1s OK")

    # 3. Download-phase cancellation (full frame).
    for prop, val in (("BinX", 1), ("StartX", 0), ("StartY", 0), ("NumX", 4928), ("NumY", 3264)):
        client.put(f"{camera}{prop.lower()}", {prop: val})
    client.put(camera + "startexposure", {"Duration": "0.05", "Light": "true"})
    dl_seen = False
    t_wait = time.monotonic()
    while time.monotonic() - t_wait < 5.0:
        st = client.get(camera + "camerastate")
        if st == 4:  # STATE_DOWNLOAD
            dl_seen = True
            break
        if st == 0:
            break
        time.sleep(0.01)
    if dl_seen:
        t_ab = time.monotonic()
        client.put(camera + "abortexposure")
        dl_latency = time.monotonic() - t_ab
        assert client.get(camera + "camerastate") == 0
        assert not client.get(camera + "imageready")
        assert dl_latency < 0.25, f"Download abort took {dl_latency:.3f}s"
        print(f"[PASS] Download-phase abort -> idle in {dl_latency:.3f}s (no image delivered)")
    else:
        print("[INFO] Download finished before abort trigger; skipping latency assert")

    # 4. Repeated abort-and-recover stress loop (20 cycles).
    for prop, val in (("BinX", 1), ("StartX", 0), ("StartY", 0), ("NumX", 128), ("NumY", 128)):
        client.put(f"{camera}{prop.lower()}", {prop: val})
    max_lat = 0.0
    for i in range(cycles):
        client.put(camera + "startexposure", {"Duration": "60", "Light": "true"})
        time.sleep(0.05 if not live else 0.3)
        t_ab = time.monotonic()
        client.put(camera + "abortexposure")
        lat = time.monotonic() - t_ab
        max_lat = max(max_lat, lat)
        assert client.get(camera + "camerastate") == 0
        assert not client.get(camera + "imageready")
        assert lat < 1.0, f"Cycle {i + 1} abort took {lat:.3f}s"
    roi, _ = take_exposure(client, 0.1)
    assert roi.shape == (128, 128)
    print(f"[PASS] {cycles} consecutive abort cycles succeeded (max latency={max_lat:.3f}s), follow-up 0.1s OK")


def run_suite(port: int, live: bool, exposure: float, gain: int, exe: Path | None = None,
              abort_duration: float = 30, abort_after: float = 1.1,
              do_ladder: bool = False, ladder_secs: list[float] | None = None,
              do_abort_matrix: bool = False, abort_cycles: int = 20,
              abort_points: list[tuple[float, float]] | None = None):
    if not (0 < abort_after < abort_duration <= 3600):
        raise ValueError("Require 0 < abort-after < abort-duration <= 3600 seconds")
    if exe is None:
        exe = Path(__file__).resolve().parent.parent / "alpaca" / "bin" / "VirtualCmosAlpaca.exe"
    cmd = [str(exe.resolve()), "--port", str(port), "--bind", "127.0.0.1"]
    if not live:
        cmd.append("--mock")

    # A full sweep can fill a pipe while the host is still servicing the shutter.
    log = tempfile.TemporaryFile(mode="w+t", errors="replace")
    proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
    base_url = f"http://127.0.0.1:{port}"
    client = AlpacaClient(base_url)
    connected = False
    try:
        for _ in range(40):
            if proc.poll() is not None:
                raise RuntimeError(f"Server exited at startup. Check TCP port {port} and the payload.")
            try:
                if client.get("/management/apiversions") == [1]:
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("Alpaca server failed to start")

        test_udp_discovery(port)
        devices = client.get("/management/v1/configureddevices")
        assert devices == [{
            "DeviceName": "VirtualCMOS D5100 Main (14-bit)",
            "DeviceType": "Camera",
            "DeviceNumber": 0,
            "UniqueID": "vcmos-d5100-main-0001",
        }], devices
        with urllib.request.urlopen(f"{base_url}/setup", timeout=5) as response:
            setup = response.read().decode("utf-8")
        assert "4928x3264" in setup and "camera/1" not in setup, setup
        try:
            client.get("/api/v1/camera/1/name")
        except urllib.error.HTTPError as exc:
            assert exc.code == 400, exc
            exc.close()
        else:
            raise AssertionError("camera/1 is still exposed")
        print("[PASS] Alpaca discovery, setup and device routes expose Main only")

        client.put("/api/v1/camera/0/connected", {"Connected": "true"})
        connected = True
        assert client.get("/api/v1/camera/0/connected") is True
        width, height, max_adu, sensor_type, offset_x, offset_y = (
            client.get(f"/api/v1/camera/0/{property_name}") for property_name in
            ("cameraxsize", "cameraysize", "maxadu", "sensortype", "bayeroffsetx", "bayeroffsety")
        )
        assert (width, height, max_adu, sensor_type, offset_x, offset_y) == (4928, 3264, 16383, 2, 0, 0)
        assert client.get("/api/v1/camera/0/exposuremin") == 0.000232
        assert client.get("/api/v1/camera/0/exposureresolution") == 0.000029
        client.put("/api/v1/camera/0/gain", {"Gain": gain})
        image, transfer_ms = take_exposure(client, exposure)
        assert image.shape == (height, width), image.shape
        assert image.max() <= max_adu
        pixel_step, bayer_steps = analyze_14bit(f"Main {exposure:g}s ({transfer_ms:.0f}ms)", image, is_bayer=True)
        assert pixel_step == 1 and bayer_steps == [1, 1, 1, 1], (pixel_step, bayer_steps)

        client.put("/api/v1/camera/0/gain", {"Gain": 0})
        # Exercise the new top rows, the opposite edge, and binned bottom-right coordinates.
        for binning, start_x, start_y, size in (
            (1, 0, 0, 256),
            (1, width - 512, height - 512, 512),
            (2, width // 2 - 128, height // 2 - 128, 128),
        ):
            for prop, value in (("BinX", binning), ("StartX", start_x), ("StartY", start_y),
                                ("NumX", size), ("NumY", size)):
                client.put(f"/api/v1/camera/0/{prop.lower()}", {prop: value})
            roi, _ = take_exposure(client, 0.3)
            assert roi.shape == (size, size) and roi.max() <= max_adu, roi.shape
            print(f"[PASS] {binning}x{binning} ROI ({start_x}, {start_y}) -> {size}x{size}")

        # Check both sides of the old cutoff, a wrap and multi-period exposures.
        for requested, expected in ((0.000232, 0.000232), (0.00025, 0.000261),
                                    (0.001, 0.000986), (0.09999, 0.099992),
                                    (0.1, 0.099992), (0.10005, 0.100021),
                                    (0.101, 0.101007), (0.15, 0.149988),
                                    (0.2, 0.200013), (0.39999, 0.399997),
                                    (0.4, 0.399997), (0.5, 0.499989),
                                    (1.0, 1.000007), (0.00025, 0.000261)):
            client.put("/api/v1/camera/0/gain", {"Gain": gain if requested <= 0.001 else 0})
            roi, _ = take_exposure(client, requested)
            assert roi.shape == (128, 128) and roi.max() <= max_adu
            reported = client.get("/api/v1/camera/0/lastexposureduration")
            assert math.isclose(reported, expected, abs_tol=1e-9), (requested, reported)
            print(f"[PASS] {requested:.6f}s -> {reported:.6f}s, ROI median={np.median(roi)}")

        camera = "/api/v1/camera/0/"
        assert client.get(camera + "canstopexposure") is False
        client.put(camera + "startexposure", {"Duration": str(abort_duration), "Light": "true"})
        time.sleep(abort_after)
        assert client.get(camera + "camerastate") == 2
        before_abort = time.monotonic()
        client.put(camera + "abortexposure")
        assert client.get(camera + "camerastate") == 0
        assert not client.get(camera + "imageready")
        latency = time.monotonic() - before_abort
        roi, _ = take_exposure(client, 0.1)
        assert roi.shape == (128, 128)
        assert math.isclose(client.get(camera + "lastexposureduration"), 0.099992)
        assert latency < 1.0, f"Abort took {latency:.3f}s"
        print(f"[PASS] {abort_duration:g}s exposure aborted in {latency:.3f}s, next 0.1s completed")

        if do_abort_matrix:
            run_abort_matrix(client, live=live, cycles=abort_cycles, custom_points=abort_points)

        if do_ladder:
            secs = ladder_secs or ([60.0, 120.0, 300.0, 900.0, 1800.0, 3600.0] if live else [0.5, 1.0])
            run_ladder(client, secs, gain=gain)

        client.put(camera + "connected", {"Connected": "false"})
        connected = False
        assert client.get("/api/v1/camera/0/connected") is False
        print("[PASS] Main disconnected")
    finally:
        if connected:
            try:
                client.put("/api/v1/camera/0/connected", {"Connected": "false"})
            except (OSError, RuntimeError):
                pass
        proc.terminate()
        proc.wait(timeout=10)
        log.seek(0)
        logs = log.read()
        log.close()
        print("\n--- VirtualCmosAlpaca Server Log ---")
        print(logs)
    if live:
        assert "CMD_CLEANUP ok" in logs and "Staging restored=True" in logs
        assert "Camera standby verified: lv=0" in logs
        print("[PASS] D5100 RAM restored and standby verified")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--live", action="store_true", help="Run against live USB-connected Nikon D5100")
    mode.add_argument("--mock", action="store_true", help="Run against the synthetic backend (default)")
    ap.add_argument("--exe", type=Path, help="Path to a built or extracted VirtualCmosAlpaca.exe")
    ap.add_argument("--port", type=int, default=11111)
    ap.add_argument("--exp", type=float, default=3.5, help="Full-frame exposure in seconds")
    ap.add_argument("--gain", type=int, default=100, help="Gain index for image validation")
    ap.add_argument("--abort-duration", type=float, default=30, help="Length of exposure to cancel (s)")
    ap.add_argument("--abort-after", type=float, default=1.1, help="Delay before sending AbortExposure (s)")
    ap.add_argument("--ladder", action="store_true", help="Run Stage 3B long-exposure dark ladder")
    ap.add_argument("--ladder-secs", help="Comma-separated ladder durations in seconds")
    ap.add_argument("--abort-matrix", action="store_true", help="Run Stage 3C cancellation matrix")
    ap.add_argument("--abort-cycles", type=int, default=20, help="Consecutive abort cycles in matrix (default 20)")
    ap.add_argument("--abort-points", help="Comma-separated dur:delay pairs, e.g. 3600:0.05,3600:1,3600:10,2:1.8")
    args = ap.parse_args()
    lsecs = [float(x) for x in args.ladder_secs.split(",")] if args.ladder_secs else None
    apts = None
    if args.abort_points:
        apts = [(float(a), float(b)) for a, b in (item.split(":") for item in args.abort_points.split(","))]
    run_suite(args.port, live=args.live, exposure=args.exp, gain=args.gain, exe=args.exe,
              abort_duration=args.abort_duration, abort_after=args.abort_after,
              do_ladder=args.ladder, ladder_secs=lsecs,
              do_abort_matrix=args.abort_matrix, abort_cycles=args.abort_cycles,
              abort_points=apts)
