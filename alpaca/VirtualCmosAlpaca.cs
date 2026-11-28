// VirtualCMOS D5100 — Standalone ASCOM Alpaca Dual-Camera Server (N.I.N.A. + PHD2 + SharpCap)
// Exposes one USB-connected Nikon D5100 (Sony IMX071, v1.01b) as TWO native 14-bit ICameraV3 Alpaca devices:
//   - camera/0: VirtualCMOS D5100 Main (14-bit)  -> 4928 x 2912 RGGB, 4.78 um, MaxADU=16383, PS06 zero-glow long exposure
//   - camera/1: VirtualCMOS D5100 Guide (14-bit) -> 2464 x 240 Mono 2x2 (9.56 um, default) or 4928 x 240 RGGB (--raw-guide)
// Implements: UDP 32227 discovery, /management/*, /api/v1/camera/{0|1}/*, fast binary application/imagebytes (UInt16 wire / Int32 array).
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Web.Script.Serialization;
using PortableDeviceApiLib;

public static class VirtualCmosAlpaca {
    // ---- Nikon D5100 v1.01b hardware constants ----
    const string ClientGuid = "204D9F0C-2292-4080-9F42-40664E70F859";
    const string CommonGuid = "F0422A9C-5DC8-4440-B5BD-5DF28835658A";
    const string MtpGuid    = "4D545058-1A2E-4106-A357-771E0819FC56";

    const uint PAYLOAD_ADDR = 0xCE7509A0U;
    const uint PAYLOAD_SIZE = 0x700U;
    const uint TRIGGER_ADDR = 0x8FF6DBACU;
    const uint PARAM_BASE   = 0x8FECC1FCU;
    const uint GUIDE_BUF    = 0xE5DB1000U;
    const uint MAIN_BUF     = 0xE7CEC000U;
    const uint MBOX_ADDR    = 0xEF560000U;

    const uint RAW_WIDTH    = 4992U;
    const uint RAW_STRIDE16 = 9984U; // 4992 * 2 bytes (14-bit Big-Endian uint16)
    const uint MAIN_ROW0    = 368U;
    const int  MAIN_WIDTH   = 4928;
    const int  MAIN_HEIGHT  = 2912;
    const int  GUIDE_ROWS   = 240;
    const int  GUIDE_PAD_Y  = 60;
    const uint GUIDE_FM     = 10U;   // verified ~20ms s2 settle -> ~100ms total 14-bit Guide readout

    // ---- ASCOM Alpaca Error Codes ----
    const int ERR_NOT_IMPL  = 0x400;
    const int ERR_INV_VAL   = 0x401;
    const int ERR_NOT_CONN  = 0x407;
    const int ERR_INV_OP    = 0x40B;
    const int ERR_DRIVER    = 0x500;

    // ---- ASCOM CameraState enum ----
    const int STATE_IDLE     = 0;
    const int STATE_EXPOSING = 2;
    const int STATE_READING  = 3;
    const int STATE_DOWNLOAD = 4;

    static volatile bool g_running = true;
    static int g_serverTxId = 0;
    static bool g_mockMode = false;
    static bool g_rawGuide = false;
    static int g_port = 11111;
    static string g_bindIp = "127.0.0.1";
    static string g_payloadPath = null;

    static void Log(string msg) {
        Console.WriteLine(String.Format("[{0}] {1}", DateTime.UtcNow.ToString("HH:mm:ss.fff"), msg));
        Console.Out.Flush();
    }

    // ---- Per-camera logical state (Main = 0, Guide = 1) ----
    class CameraState {
        public readonly int Id;
        public readonly bool IsMain;
        public readonly string Name;
        public readonly string UniqueId;
        public readonly int Width;
        public readonly int Height;
        public readonly double PixelUm;
        public readonly int SensorType; // 0 = Mono, 2 = RGGB
        public readonly int MaxAdu;
        public readonly double MinExpSec;
        public readonly double MaxExpSec;

        public readonly object Sync = new object();
        public bool Connected;
        public int State = STATE_IDLE;
        public bool ImageReady;
        public int Gain;
        public int BinX = 1, BinY = 1;
        public int StartX = 0, StartY = 0;
        public int NumX, NumY;
        public double LastDurationSec = 0.0;
        public DateTime LastStartUtc = DateTime.UtcNow;
        public double CcdTempC = 22.0;

        // Pending exposure request
        public bool ReqPending;
        public bool AbortReq;
        public double ReqDurationSec;
        public bool ReqLight;
        public long ExpStartMs;
        public long ExpEndMs;
        public int CaptureStartX, CaptureStartY, CaptureNumX, CaptureNumY, CaptureBin;

        // Completed frame (stored in standard row-major y*FrameW + x, native uint16 ADU)
        public ushort[] FrameData;
        public int FrameW, FrameH;

        public CameraState(int id, bool isMain, bool rawGuide) {
            Id = id;
            IsMain = isMain;
            if (isMain) {
                Name = "VirtualCMOS D5100 Main (14-bit)";
                UniqueId = "vcmos-d5100-main-0001";
                Width = MAIN_WIDTH;
                Height = MAIN_HEIGHT;
                PixelUm = 4.78;
                SensorType = 2; // RGGB
                MaxAdu = 16383;
                MinExpSec = 0.1;
                MaxExpSec = 3600.0;
                Gain = 100;
            } else {
                Name = rawGuide ? "VirtualCMOS D5100 Guide RGGB (14-bit)" : "VirtualCMOS D5100 Guide (14-bit)";
                UniqueId = "vcmos-d5100-guide-0002";
                Width = rawGuide ? MAIN_WIDTH : (MAIN_WIDTH / 2);
                Height = rawGuide ? GUIDE_ROWS : (GUIDE_ROWS / 2 + 2 * GUIDE_PAD_Y);
                PixelUm = rawGuide ? 4.78 : 9.56;
                SensorType = rawGuide ? 2 : 0;
                MaxAdu = rawGuide ? 16383 : 65535;
                MinExpSec = 0.1;
                MaxExpSec = 10.0;
                Gain = 200;
            }
            NumX = Width;
            NumY = Height;
        }

        public int PercentCompleted(long nowMs) {
            lock (Sync) {
                if (State == STATE_IDLE) return ImageReady ? 100 : 0;
                if (State == STATE_READING || State == STATE_DOWNLOAD) return 100;
                long dur = ExpEndMs - ExpStartMs;
                if (dur <= 0) return 100;
                long el = nowMs - ExpStartMs;
                if (el < 0) return 0;
                if (el >= dur) return 100;
                return (int)((el * 100L) / dur);
            }
        }
    }

    static CameraState[] g_cams;
    static readonly Stopwatch g_clock = Stopwatch.StartNew();
    static long NowMs() { return g_clock.ElapsedMilliseconds; }

    // ---- WPD USB PTP Helpers (dedicated STA thread only) ----
    static _tagpropertykey K(string g, uint id) { return new _tagpropertykey { fmtid = new Guid(g), pid = id }; }
    static IPortableDeviceValues V() { return (IPortableDeviceValues)(object)new PortableDeviceTypesLib.PortableDeviceValuesClass(); }
    static void U(IPortableDeviceValues v, string g, uint id, uint n) { var k = K(g, id); v.SetUnsignedIntegerValue(ref k, n); }
    static void S(IPortableDeviceValues v, string g, uint id, string s) { var k = K(g, id); v.SetStringValue(ref k, s); }
    static string GS(IPortableDeviceValues v, string g, uint id) { var k = K(g, id); string s; v.GetStringValue(ref k, out s); return s; }
    static uint GU(IPortableDeviceValues v, string g, uint id) { var k = K(g, id); uint n; v.GetUnsignedIntegerValue(ref k, out n); return n; }
    static string Sha256Hex(byte[] d) { using (var h = SHA256.Create()) return BitConverter.ToString(h.ComputeHash(d)).Replace("-", "").ToLowerInvariant(); }
    static uint Big32(byte[] b, int o) { return ((uint)b[o] << 24) | ((uint)b[o + 1] << 16) | ((uint)b[o + 2] << 8) | b[o + 3]; }
    static void PutBe32(byte[] b, int o, uint v) { b[o] = (byte)(v >> 24); b[o + 1] = (byte)(v >> 16); b[o + 2] = (byte)(v >> 8); b[o + 3] = (byte)v; }

    static IPortableDeviceValues WpdCmd(IPortableDevice d, uint cmd, IPortableDeviceValues input) {
        var cat = K(CommonGuid, 1001); var guid = new Guid(MtpGuid); input.SetGuidValue(ref cat, ref guid);
        U(input, CommonGuid, 1002, cmd);
        IPortableDeviceValues output; d.SendCommand(0, input, out output);
        var ek = K(CommonGuid, 1003); int hr; output.GetErrorValue(ref ek, out hr);
        if (hr < 0) Marshal.ThrowExceptionForHR(hr);
        return output;
    }
    static byte[] WpdBuf(IPortableDeviceValues values) {
        var key = K(MtpGuid, 1012); uint size; IntPtr slot = Marshal.AllocHGlobal(IntPtr.Size), data = IntPtr.Zero;
        try {
            Marshal.WriteIntPtr(slot, IntPtr.Zero);
            values.GetBufferValue(ref key, slot, out size);
            data = Marshal.ReadIntPtr(slot);
            var r = new byte[size]; if (size != 0) Marshal.Copy(data, r, 0, (int)size); return r;
        } finally { if (data != IntPtr.Zero) Marshal.FreeCoTaskMem(data); Marshal.FreeHGlobal(slot); }
    }
    static IPortableDeviceValues WpdReq(uint opcode, uint[] args) {
        var input = V(); U(input, MtpGuid, 1001, opcode);
        var pk = K(MtpGuid, 1002);
        var col = (IPortableDevicePropVariantCollection)(object)new PortableDeviceTypesLib.PortableDevicePropVariantCollectionClass();
        foreach (uint a in args) {
            var t = V(); U(t, MtpGuid, 1001, a); var k = K(MtpGuid, 1001);
            tag_inner_PROPVARIANT val; t.GetValue(ref k, out val); col.Add(ref val);
            Marshal.FinalReleaseComObject(t);
        }
        input.SetIPortableDevicePropVariantCollectionValue(ref pk, col);
        Marshal.FinalReleaseComObject(col);
        return input;
    }
    static uint PtpNoData(IPortableDevice d, uint op, params uint[] args) { return GU(WpdCmd(d, 12, WpdReq(op, args)), MtpGuid, 1003); }
    static byte[] PtpReadData(IPortableDevice d, uint op, uint budget, params uint[] args) {
        var begun = WpdCmd(d, 13, WpdReq(op, args));
        string ctx = GS(begun, MtpGuid, 1006);
        var ms = new MemoryStream(); uint rc = 0;
        try {
            var sk = K(MtpGuid, 1007); ulong total; begun.GetUnsignedLargeIntegerValue(ref sk, out total);
            if (total > budget) throw new InvalidDataException("Read exceeds budget: " + total);
            while ((ulong)ms.Length < total) {
                uint cnt = (uint)Math.Min(65536UL, total - (ulong)ms.Length);
                var rd = V(); S(rd, MtpGuid, 1006, ctx); U(rd, MtpGuid, 1008, cnt);
                var bk = K(MtpGuid, 1012); var tmp = new byte[cnt]; rd.SetBufferValue(ref bk, ref tmp[0], cnt);
                var ch = WpdCmd(d, 15, rd); uint got = GU(ch, MtpGuid, 1009); var bytes = WpdBuf(ch);
                ms.Write(bytes, 0, (int)got);
            }
        } finally { var end = V(); S(end, MtpGuid, 1006, ctx); rc = GU(WpdCmd(d, 17, end), MtpGuid, 1003); }
        if (rc != 0x2001) throw new InvalidDataException(String.Format("ReadData 0x{0:X4} rc=0x{1:X4}", op, rc));
        return ms.ToArray();
    }
    static void PtpWriteData(IPortableDevice d, uint op, byte[] data, params uint[] args) {
        var req = WpdReq(op, args);
        var sk = K(MtpGuid, 1007); req.SetUnsignedLargeIntegerValue(ref sk, (ulong)data.Length);
        var begun = WpdCmd(d, 14, req);
        string ctx = GS(begun, MtpGuid, 1006);
        uint rc = 0;
        try {
            int off = 0;
            while (off < data.Length) {
                int cnt = Math.Min(65536, data.Length - off);
                var wr = V(); S(wr, MtpGuid, 1006, ctx); U(wr, MtpGuid, 1010, (uint)cnt);
                var bk = K(MtpGuid, 1012); var tmp = new byte[cnt]; Array.Copy(data, off, tmp, 0, cnt);
                wr.SetBufferValue(ref bk, ref tmp[0], (uint)cnt);
                if (GU(WpdCmd(d, 16, wr), MtpGuid, 1011) != (uint)cnt) throw new InvalidDataException("Short WriteData");
                off += cnt;
            }
        } finally { var end = V(); S(end, MtpGuid, 1006, ctx); rc = GU(WpdCmd(d, 17, end), MtpGuid, 1003); }
        if (rc != 0x2001) throw new InvalidDataException(String.Format("WriteData 0x{0:X4} rc=0x{1:X4}", op, rc));
    }
    static byte[] MemRead(IPortableDevice d, uint addr, uint len) {
        var ms = new MemoryStream((int)len);
        uint off = 0;
        while (off < len) {
            uint chunk = Math.Min(96U * RAW_STRIDE16, len - off); // 958,464 B < 1 MiB
            var b = PtpReadData(d, 0xFE34, chunk + 64U, addr + off, chunk, 0);
            ms.Write(b, 0, b.Length); off += chunk;
        }
        return ms.ToArray();
    }
    static void MemWrite(IPortableDevice d, uint addr, byte[] data) { PtpWriteData(d, 0xFD31, data, unchecked(addr - PARAM_BASE), (uint)data.Length, 0); }
    static byte[] GetProp(IPortableDevice d, uint prop) { return PtpReadData(d, 0x1015, 1024, prop); }
    static void SetProp(IPortableDevice d, uint prop, byte[] val) { PtpWriteData(d, 0x1016, val, prop); }
    static void Ready(IPortableDevice d) {
        for (int i = 0; i < 60; i++) { uint rc = PtpNoData(d, 0x90C8); if (rc == 0x2001) return; if (rc != 0x2019) throw new InvalidDataException("Ready 0x" + rc.ToString("X4")); Thread.Sleep(50); }
        throw new TimeoutException("DeviceReady timeout");
    }

    static uint GainToApgc(int gain) {
        if (gain < 0) gain = 0;
        if (gain > 300) gain = 300;
        return (uint)((gain * 0x78) / 300);
    }
    static double ThermToC(uint raw) {
        double c = 22.0 + ((0x01E0 - (int)raw) * 33.0) / 233.0;
        if (c < -10.0) c = -10.0;
        if (c > 80.0) c = 80.0;
        return Math.Round(c, 1);
    }

    // ---- Hardware Controller (runs exclusively on dedicated STA thread) ----
    class D5100Hardware {
        public bool IsOpen;
        public string LastError;

        Mutex mutex;
        bool mutexHeld;
        IPortableDevice cam;
        bool pcActive, lvStarted, zoomChanged, svcActive, residentActive;
        bool mediaChanged, modeChanged, shutterChanged;
        byte[] origMedia, origMode, origShutter, origStaging;
        byte[] payload;
        string payloadSha;

        public D5100Hardware(string payloadPath) {
            if (!g_mockMode) {
                payload = File.ReadAllBytes(payloadPath);
                if (payload.Length != PAYLOAD_SIZE) throw new InvalidDataException("Invalid payload size: " + payload.Length);
                payloadSha = Sha256Hex(payload);
            }
        }

        public uint[] ExecMbox(uint cmd, uint n, uint gApgc, uint mApgc) {
            var mb = new byte[16];
            PutBe32(mb, 0, cmd); PutBe32(mb, 4, n); PutBe32(mb, 8, gApgc); PutBe32(mb, 12, mApgc);
            MemWrite(cam, MBOX_ADDR, mb);
            var trig = new byte[4]; PutBe32(trig, 0, PAYLOAD_ADDR);
            MemWrite(cam, TRIGGER_ADDR, trig);
            var st = MemRead(cam, MBOX_ADDR + 0x20U, 32);
            var res = new uint[8];
            for (int i = 0; i < 8; i++) res[i] = Big32(st, 4 * i);
            if (res[0] == 2U) throw new InvalidDataException("Mailbox ERR state=2 cmd=" + cmd);
            double tempC = ThermToC(res[6]);
            g_cams[0].CcdTempC = tempC;
            g_cams[1].CcdTempC = tempC;
            return res;
        }

        public bool Open() {
            if (IsOpen) return true;
            LastError = null;
            if (g_mockMode) {
                IsOpen = true;
                Log("[hw] Mock 14-bit D5100 session opened.");
                return true;
            }
            try {
                mutex = new Mutex(false, "Local\\VirtualCMOS_D5100_Controller");
                mutexHeld = mutex.WaitOne(0);
                if (!mutexHeld) throw new InvalidOperationException("D5100 hardware mutex is busy.");

                var client = V(); S(client, ClientGuid, 2, "VirtualCMOS Alpaca Server");
                U(client, ClientGuid, 3, 0); U(client, ClientGuid, 4, 1); U(client, ClientGuid, 9, 0xC0000000);
                var mgr = (IPortableDeviceManager)new PortableDeviceManagerClass();
                uint cnt = 0; mgr.GetDevices(null, ref cnt);
                var ids = new string[cnt]; mgr.GetDevices(ids, ref cnt);
                string devId = null;
                foreach (string id in ids)
                    if (id != null && id.IndexOf("VID_04B0&PID_0429", StringComparison.OrdinalIgnoreCase) >= 0) devId = id;
                Marshal.FinalReleaseComObject(mgr);
                if (devId == null) throw new InvalidOperationException("Nikon D5100 (VID_04B0&PID_0429) not found via USB.");

                cam = (IPortableDevice)new PortableDeviceClass();
                cam.Open(devId, client);

                origMode = GetProp(cam, 0x500E); origMedia = GetProp(cam, 0xD10B);
                byte[] lvBefore = GetProp(cam, 0xD1A2);
                uint pcRc = PtpNoData(cam, 0x90C2, 1);
                if (pcRc != 0x2001 && pcRc != 0xA003) throw new InvalidDataException("ChangeCameraMode(1) failed 0x" + pcRc.ToString("X4"));
                pcActive = true; Ready(cam);

                if (BitConverter.ToUInt16(origMode, 0) != 1) { SetProp(cam, 0x500E, new byte[] { 1, 0 }); modeChanged = true; Thread.Sleep(300); Ready(cam); }
                origShutter = GetProp(cam, 0x500D);
                if (BitConverter.ToUInt32(origShutter, 0) == 0xFFFFFFFFU) { SetProp(cam, 0x500D, BitConverter.GetBytes(1000U)); shutterChanged = true; Thread.Sleep(200); Ready(cam); }
                if (origMedia[0] != 1) { SetProp(cam, 0xD10B, new byte[] { 1 }); mediaChanged = true; Thread.Sleep(300); Ready(cam); }
                if (lvBefore[0] != 1) {
                    if (PtpNoData(cam, 0x9201) != 0x2001) throw new InvalidDataException("StartLiveView failed");
                    lvStarted = true; Ready(cam);
                    for (int i = 0; i < 20; i++) { Thread.Sleep(100); if (GetProp(cam, 0xD1A2)[0] == 1) break; }
                }
                SetProp(cam, 0xD1A3, new byte[] { 3 }); zoomChanged = true; Ready(cam); Thread.Sleep(350);
                for (int i = 0; i < 10; i++) { try { PtpReadData(cam, 0x9203, 512U * 1024U); break; } catch { Thread.Sleep(100); } }

                uint svcRc = PtpNoData(cam, 0xFC01, 0, 0, 0);
                if (svcRc != 0x2001 && svcRc != 0x201E) throw new InvalidDataException("Service mode 0xFC01 failed");
                svcActive = true;

                uint pbase = Big32(MemRead(cam, 0x8FEFB200U, 4), 0);
                if (pbase != PARAM_BASE) throw new InvalidDataException("Firmware mismatch (requires Nikon D5100 v1.01b): 0x" + pbase.ToString("X8"));

                // Auto-recover if a previous session exited abnormally while resident MODE 0 was still active.
                if (Big32(MemRead(cam, MBOX_ADDR + 0x10CU, 4), 0) == 1U) {
                    Log("[hw] Stale resident MODE 0 session detected; running CMD_CLEANUP auto-recovery...");
                    try {
                        ExecMbox(4, 0, 0, 0);
                        lvStarted = true;
                        Thread.Sleep(350);
                        Log("[hw] Stale resident session recovered to MODE 1.");
                    } catch (Exception re) {
                        Log("[hw] Stale recovery warning: " + re.Message);
                    }
                }

                origStaging = MemRead(cam, PAYLOAD_ADDR, PAYLOAD_SIZE);
                MemWrite(cam, PAYLOAD_ADDR, payload);
                if (Sha256Hex(MemRead(cam, PAYLOAD_ADDR, PAYLOAD_SIZE)) != payloadSha) throw new InvalidDataException("Payload verify mismatch");

                uint[] st = ExecMbox(1, 1, GainToApgc(g_cams[1].Gain), GainToApgc(g_cams[0].Gain));
                residentActive = true;
                IsOpen = true;
                Log(String.Format("[hw] Nikon D5100 native 14-bit MODE 0 READY (dt={0}ms, temp={1:F1}C, mirrorHold={2}s)",
                    st[3], ThermToC(st[6]), st[7]));
                return true;
            } catch (Exception e) {
                LastError = e.Message;
                Log("[hw] Open failed: " + e.Message);
                Close();
                return false;
            }
        }

        public void Close() {
            if (g_mockMode) { IsOpen = false; return; }
            if (cam != null) {
                if (residentActive) {
                    try { ExecMbox(4, 0, 0, 0); residentActive = false; Log("[hw] CMD_CLEANUP ok (MODE 1 + EI_SEL2 + 6700 + IRQs restored)."); }
                    catch (Exception e) { Log("[hw] CMD_CLEANUP error: " + e.Message); }
                }
                if (origStaging != null && !residentActive && svcActive) {
                    try {
                        MemWrite(cam, PAYLOAD_ADDR, origStaging);
                        bool ok = Sha256Hex(MemRead(cam, PAYLOAD_ADDR, PAYLOAD_SIZE)) == Sha256Hex(origStaging);
                        Log("[hw] Staging restored=" + ok);
                    } catch (Exception e) { Log("[hw] Staging restore err: " + e.Message); }
                    origStaging = null;
                }
                if (svcActive) { try { PtpNoData(cam, 0xFC02, 0, 0, 0); } catch { } svcActive = false; }
                if (zoomChanged) { try { SetProp(cam, 0xD1A3, new byte[] { 0 }); Ready(cam); } catch { } zoomChanged = false; }
                if (lvStarted) { try { PtpNoData(cam, 0x9202); Ready(cam); } catch { } lvStarted = false; }
                if (mediaChanged) { try { SetProp(cam, 0xD10B, origMedia); Ready(cam); } catch { } mediaChanged = false; }
                if (shutterChanged) { try { SetProp(cam, 0x500D, origShutter); Ready(cam); } catch { } shutterChanged = false; }
                if (modeChanged) { try { SetProp(cam, 0x500E, origMode); Ready(cam); } catch { } modeChanged = false; }
                if (pcActive) { try { PtpNoData(cam, 0x90C2, 0); } catch { } pcActive = false; }
                try { byte lv = GetProp(cam, 0xD1A2)[0]; Log("[hw] Camera standby verified: lv=" + lv); } catch { }
                try { cam.Close(); Marshal.FinalReleaseComObject(cam); } catch { }
                cam = null;
            }
            if (mutex != null) {
                if (mutexHeld) { try { mutex.ReleaseMutex(); } catch { } mutexHeld = false; }
                mutex.Dispose();
                mutex = null;
            }
            IsOpen = false;
        }

        public ushort[] ReadMainFrame(int startX, int startY, int numX, int numY, int bin) {
            if (g_mockMode) return MakeMockFrame(numX, numY, true, g_cams[0].LastDurationSec);
            int rawRowStart = startY * bin;
            int rawRowCount = numY * bin;
            if (rawRowStart + rawRowCount > MAIN_HEIGHT) rawRowCount = MAIN_HEIGHT - rawRowStart;
            byte[] raw = MemRead(cam, MAIN_BUF + (MAIN_ROW0 + (uint)rawRowStart) * RAW_STRIDE16, (uint)rawRowCount * RAW_STRIDE16);
            var dst = new ushort[numX * numY];
            if (bin == 1) {
                for (int y = 0; y < numY; y++) {
                    int rowOff = y * (int)RAW_STRIDE16;
                    int dstOff = y * numX;
                    for (int x = 0; x < numX; x++) {
                        int sx = startX + x;
                        int p = ((raw[rowOff + 2 * sx] << 8) | raw[rowOff + 2 * sx + 1]) & 0x3FFF;
                        dst[dstOff + x] = (ushort)p;
                    }
                }
            } else {
                // 2x2 Bayer-preserving box average (native 14-bit 0..16383)
                for (int y = 0; y < numY; y++) {
                    int r0 = (2 * y) * (int)RAW_STRIDE16;
                    int r1 = (2 * y + 1) * (int)RAW_STRIDE16;
                    int dstOff = y * numX;
                    for (int x = 0; x < numX; x++) {
                        int sx = (startX + x) * 2;
                        int p00 = ((raw[r0 + 2 * sx] << 8) | raw[r0 + 2 * sx + 1]) & 0x3FFF;
                        int p01 = ((raw[r0 + 2 * sx + 2] << 8) | raw[r0 + 2 * sx + 3]) & 0x3FFF;
                        int p10 = ((raw[r1 + 2 * sx] << 8) | raw[r1 + 2 * sx + 1]) & 0x3FFF;
                        int p11 = ((raw[r1 + 2 * sx + 2] << 8) | raw[r1 + 2 * sx + 3]) & 0x3FFF;
                        dst[dstOff + x] = (ushort)((p00 + p01 + p10 + p11 + 2) >> 2);
                    }
                }
            }
            return dst;
        }

        public ushort[] ReadGuideFrame(int startX, int startY, int numX, int numY) {
            if (g_mockMode) return MakeMockFrame(numX, numY, false, g_cams[1].LastDurationSec);
            byte[] raw = MemRead(cam, GUIDE_BUF, (uint)GUIDE_ROWS * RAW_STRIDE16);
            ushort[] full;
            int fullW = g_cams[1].Width;
            int fullH = g_cams[1].Height;
            if (g_rawGuide) {
                full = new ushort[fullW * fullH];
                for (int y = 0; y < fullH; y++) {
                    int rowOff = y * (int)RAW_STRIDE16;
                    int dstOff = y * fullW;
                    for (int x = 0; x < fullW; x++) {
                        full[dstOff + x] = (ushort)(((raw[rowOff + 2 * x] << 8) | raw[rowOff + 2 * x + 1]) & 0x3FFF);
                    }
                }
            } else {
                // 2x2 sum of native 14-bit Bayer -> 2464 x 120 active (0..65532) + 60px top/bottom median+MAD guard bands
                int actH = GUIDE_ROWS / 2; // 120
                full = new ushort[fullW * fullH];
                var hist = new int[4096];
                int histTotal = 0;
                for (int y = 0; y < actH; y++) {
                    int r0 = (2 * y) * (int)RAW_STRIDE16;
                    int r1 = (2 * y + 1) * (int)RAW_STRIDE16;
                    int dstOff = (GUIDE_PAD_Y + y) * fullW;
                    for (int x = 0; x < fullW; x++) {
                        int sx = 2 * x;
                        int s = (((raw[r0 + 2 * sx] << 8) | raw[r0 + 2 * sx + 1]) & 0x3FFF)
                              + (((raw[r0 + 2 * sx + 2] << 8) | raw[r0 + 2 * sx + 3]) & 0x3FFF)
                              + (((raw[r1 + 2 * sx] << 8) | raw[r1 + 2 * sx + 1]) & 0x3FFF)
                              + (((raw[r1 + 2 * sx + 2] << 8) | raw[r1 + 2 * sx + 3]) & 0x3FFF);
                        ushort v = (s > 65535) ? (ushort)65535 : (ushort)s;
                        full[dstOff + x] = v;
                        if (y >= 16 && y < actH - 4 && (x & 7) == 0) {
                            hist[v >> 4]++;
                            histTotal++;
                        }
                    }
                }
                int bg12 = 30, mad12 = 4;
                if (histTotal > 0) {
                    int half = histTotal / 2, acc = 0;
                    for (int b = 0; b < 4096; b++) { acc += hist[b]; if (acc >= half) { bg12 = b; break; } }
                    int madAcc = hist[bg12];
                    for (int d = 1; d < 2048 && madAcc < half; d++) {
                        if (bg12 >= d) madAcc += hist[bg12 - d];
                        if (bg12 + d < 4096) madAcc += hist[bg12 + d];
                        mad12 = d;
                    }
                    if (mad12 < 1) mad12 = 1;
                }
                int bg = bg12 << 4, mad = mad12 << 4;
                uint rng = (uint)(NowMs() ^ 0x9E3779B9L);
                for (int y = 0; y < GUIDE_PAD_Y; y++) {
                    int topOff = y * fullW;
                    int botOff = (GUIDE_PAD_Y + actH + y) * fullW;
                    for (int x = 0; x < fullW; x++) {
                        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                        int s1 = (int)((rng & 0xFF) + ((rng >> 8) & 0xFF) + ((rng >> 16) & 0xFF) + ((rng >> 24) & 0xFF)) - 510;
                        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                        int s2 = (int)((rng & 0xFF) + ((rng >> 8) & 0xFF) + ((rng >> 16) & 0xFF) + ((rng >> 24) & 0xFF)) - 510;
                        int v1 = bg + (s1 * mad) / 99;
                        int v2 = bg + (s2 * mad) / 99;
                        full[topOff + x] = (ushort)(v1 < 0 ? 0 : (v1 > 65535 ? 65535 : v1));
                        full[botOff + x] = (ushort)(v2 < 0 ? 0 : (v2 > 65535 ? 65535 : v2));
                    }
                }
            }
            if (startX == 0 && startY == 0 && numX == fullW && numY == fullH) return full;
            var sub = new ushort[numX * numY];
            for (int y = 0; y < numY; y++) Array.Copy(full, (startY + y) * fullW + startX, sub, y * numX, numX);
            return sub;
        }

        static ushort[] MakeMockFrame(int w, int h, bool isMain, double durSec) {
            var buf = new ushort[w * h];
            int bg = isMain ? (int)Math.Min(12000, 400 + durSec * 250) : (int)Math.Min(40000, 1200 + durSec * 600);
            uint rng = (uint)(NowMs() ^ (isMain ? 0x12345678L : 0x87654321L));
            for (int i = 0; i < buf.Length; i++) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                int v = bg + (int)(rng & 31) - 16;
                buf[i] = (ushort)(v < 0 ? 0 : (isMain ? Math.Min(15800, v) : Math.Min(65535, v)));
            }
            // Inject 3 synthetic Gaussian stars for N.I.N.A./PHD2 verification
            int[,] stars = isMain ? new int[,] { { w / 2, h / 2, 14500 }, { w / 3, h / 3, 9800 }, { 2 * w / 3, 2 * h / 3, 12200 } }
                                  : new int[,] { { w / 2, h / 2, 52000 }, { w / 4, h / 2, 34000 }, { 3 * w / 4, h / 2, 41000 } };
            for (int k = 0; k < 3; k++) {
                int cx = stars[k, 0], cy = stars[k, 1], amp = stars[k, 2];
                for (int dy = -6; dy <= 6; dy++) {
                    int y = cy + dy; if (y < 0 || y >= h) continue;
                    for (int dx = -6; dx <= 6; dx++) {
                        int x = cx + dx; if (x < 0 || x >= w) continue;
                        int add = (int)(amp * Math.Exp(-(dx * dx + dy * dy) / 6.0));
                        int nv = buf[y * w + x] + add;
                        buf[y * w + x] = (ushort)(isMain ? Math.Min(15800, nv) : Math.Min(65535, nv));
                    }
                }
            }
            return buf;
        }
    }

    // ---- Background STA Hardware Scheduler ----
    static D5100Hardware g_hw;
    static readonly AutoResetEvent g_hwWake = new AutoResetEvent(false);
    static readonly ManualResetEventSlim g_hwConnDone = new ManualResetEventSlim(true);
    static volatile bool g_wantHwOpen = false;
    static volatile bool g_hwOpenResult = false;

    static void HardwareLoop() {
        long lastHbMs = NowMs();
        long guideResetStartMs = NowMs();
        bool guideArmed = false;
        long guideReadStartMs = 0;
        bool mainActive = false;
        long mainEndMs = 0;

        while (g_running) {
            // Handle connect / disconnect transitions
            if (g_wantHwOpen && !g_hw.IsOpen) {
                g_hwOpenResult = g_hw.Open();
                lastHbMs = NowMs();
                guideResetStartMs = lastHbMs;
                guideArmed = false;
                mainActive = false;
                g_hwConnDone.Set();
                if (!g_hwOpenResult) { g_wantHwOpen = false; continue; }
            } else if (!g_wantHwOpen && g_hw.IsOpen) {
                g_hw.Close();
                guideArmed = false;
                mainActive = false;
                g_hwConnDone.Set();
                continue;
            }
            if (!g_hw.IsOpen) {
                g_hwWake.WaitOne(50);
                continue;
            }

            CameraState main = g_cams[0], guide = g_cams[1];
            long now = NowMs();

            try {
                // 1. Handle Main abort
                lock (main.Sync) {
                    if (main.AbortReq) {
                        main.AbortReq = false;
                        main.ReqPending = false;
                        mainActive = false;
                        main.State = STATE_IDLE;
                        Log("[main] Exposure aborted.");
                    }
                }

                // 2. Start new Main exposure (CMD 6 FLUSH_ALL -> PS06 zero-glow!)
                bool startMain = false;
                double mainDur = 0;
                int mainGain = 0;
                lock (main.Sync) {
                    if (!mainActive && main.ReqPending) {
                        main.ReqPending = false;
                        startMain = true;
                        mainDur = main.ReqDurationSec;
                        mainGain = main.Gain;
                        main.State = STATE_EXPOSING;
                        main.ImageReady = false;
                    }
                }
                if (startMain) {
                    long tm0 = NowMs();
                    if (!g_mockMode) g_hw.ExecMbox(6, 1, GainToApgc(guide.Gain), GainToApgc(mainGain));
                    now = NowMs();
                    guideResetStartMs = tm0;
                    guideArmed = false;
                    lastHbMs = now;
                    mainActive = true;
                    mainEndMs = now + (long)Math.Round(mainDur * 1000.0);
                    lock (main.Sync) {
                        main.ExpStartMs = now;
                        main.ExpEndMs = mainEndMs;
                        main.LastStartUtc = DateTime.UtcNow;
                        main.LastDurationSec = mainDur;
                    }
                    Log(String.Format("[main] Exposure START dur={0:F2}s gain={1} (APGC=0x{2:X2}) {3}x{4} bin={5}",
                        mainDur, mainGain, GainToApgc(mainGain), main.CaptureNumX, main.CaptureNumY, main.CaptureBin));
                }

                // 3. Finish Main exposure when due (highest priority!)
                now = NowMs();
                if (mainActive && now >= mainEndMs) {
                    int sx, sy, nx, ny, bn, mg, gg;
                    lock (main.Sync) {
                        main.State = STATE_READING;
                        sx = main.CaptureStartX; sy = main.CaptureStartY;
                        nx = main.CaptureNumX; ny = main.CaptureNumY; bn = main.CaptureBin;
                        mg = main.Gain;
                    }
                    lock (guide.Sync) { gg = guide.Gain; }
                    long t0 = NowMs();
                    if (!g_mockMode) g_hw.ExecMbox(3, 1, GainToApgc(gg), GainToApgc(mg));
                    // CMD 3 resets the full sensor (including Zone 1); invalidate Guide arming BEFORE USB download
                    // so any queued Guide request cleanly flushes Zone 1 instead of leaking ReadMainFrame download time.
                    guideResetStartMs = t0;
                    guideArmed = false;
                    lock (main.Sync) { main.State = STATE_DOWNLOAD; }
                    ushort[] frame = g_hw.ReadMainFrame(sx, sy, nx, ny, bn);
                    long dt = NowMs() - t0;
                    mainActive = false;
                    lastHbMs = NowMs();
                    lock (main.Sync) {
                        main.FrameData = frame;
                        main.FrameW = nx;
                        main.FrameH = ny;
                        main.ImageReady = true;
                        main.State = STATE_IDLE;
                    }
                    Log(String.Format("[main] Exposure DONE {0}x{1} 14-bit (read+dl={2}ms)", nx, ny, dt));
                    continue;
                }

                // 4. Service Guide exposure (independent 14-bit Zone 1 readout without touching Main!)
                bool wantGuide = false;
                double guideDur = 0;
                int gGain = 0, gsx = 0, gsy = 0, gnx = 0, gny = 0;
                lock (guide.Sync) {
                    if (guide.AbortReq) {
                        guide.AbortReq = false;
                        guide.ReqPending = false;
                        guideArmed = false;
                        guide.State = STATE_IDLE;
                    } else if (guide.ReqPending) {
                        wantGuide = true;
                        guideDur = guide.ReqDurationSec;
                        gGain = guide.Gain;
                        gsx = guide.CaptureStartX; gsy = guide.CaptureStartY;
                        gnx = guide.CaptureNumX; gny = guide.CaptureNumY;
                        if (guide.State == STATE_IDLE) {
                            guide.State = STATE_EXPOSING;
                            guide.ImageReady = false;
                            guide.LastStartUtc = DateTime.UtcNow;
                            guide.LastDurationSec = guideDur;
                            guide.ExpStartMs = now;
                            guide.ExpEndMs = now + (long)Math.Round(guideDur * 1000.0);
                            guideArmed = false;
                        }
                    }
                }
                if (wantGuide) {
                    long gExpMs = (long)Math.Round(guideDur * 1000.0);
                    if (!guideArmed) {
                        // Defer arming if Main will finish and reset the full sensor before this Guide frame completes.
                        bool mainWouldClobber = mainActive && (mainEndMs - now) < gExpMs + 150L;
                        if (!mainWouldClobber) {
                            // Always flush ONLY Zone 1 at t=0 of each Guide request so pre-request idle/USB time
                            // never leaks into integration. Because Call #1 (flush) and Call #2 (readout) execute the
                            // identical pre-SSBRK path, scheduling Call #2 at (tf0 + gExpMs) yields exact row-to-row
                            // physical integration = (tr0 - tf0) = gExpMs regardless of window height / DMA guard delay.
                            long tf0 = NowMs();
                            if (!g_mockMode) g_hw.ExecMbox(2, 1, GainToApgc(gGain), GUIDE_FM);
                            guideResetStartMs = tf0;
                            guideReadStartMs = tf0 + gExpMs;
                            guideArmed = true;
                            now = NowMs();
                            lastHbMs = now;
                            lock (guide.Sync) {
                                guide.ExpStartMs = tf0;
                                guide.ExpEndMs = guideReadStartMs;
                                guide.LastStartUtc = DateTime.UtcNow;
                            }
                        }
                    }
                    if (guideArmed) {
                        now = NowMs();
                        if (now >= guideReadStartMs) {
                            lock (guide.Sync) { guide.State = STATE_READING; }
                            long tr0 = NowMs();
                            long hwExpMs = tr0 - guideResetStartMs;
                            uint cmd2DtMs = 0;
                            if (!g_mockMode) {
                                uint[] st = g_hw.ExecMbox(2, 1, GainToApgc(gGain), GUIDE_FM);
                                cmd2DtMs = (st != null && st.Length > 3) ? st[3] : 0U;
                            }
                            guideResetStartMs = tr0;
                            guideArmed = false;
                            lock (guide.Sync) { guide.State = STATE_DOWNLOAD; }
                            ushort[] gframe = g_hw.ReadGuideFrame(gsx, gsy, gnx, gny);
                            long dt = NowMs() - tr0;
                            lastHbMs = NowMs();
                            lock (guide.Sync) {
                                guide.FrameData = gframe;
                                guide.FrameW = gnx;
                                guide.FrameH = gny;
                                guide.ReqPending = false;
                                guide.ImageReady = true;
                                guide.State = STATE_IDLE;
                            }
                            Log(String.Format("[guide] Exposure DONE {0}x{1} 14-bit (hw_exp={2}ms, cmd2={3}ms, read+dl={4}ms)",
                                gnx, gny, hwExpMs, cmd2DtMs, dt));
                            continue;
                        }
                    }
                }

                // 5. Silent PS06 mirror-hold heartbeat every 4s (0 SPI, 0 frames, keeps 30,000s countdown refreshed)
                if (!g_mockMode && now - lastHbMs >= 4000) {
                    g_hw.ExecMbox(5, 0, GainToApgc(guide.Gain), GainToApgc(main.Gain));
                    lastHbMs = NowMs();
                }

                // Compute optimal wake sleep
                int sleepMs = 30;
                if (mainActive) {
                    long r = mainEndMs - NowMs();
                    if (r < sleepMs) sleepMs = (int)Math.Max(1, r);
                }
                if (wantGuide && guideArmed) {
                    long r = guideReadStartMs - NowMs();
                    if (r < sleepMs) sleepMs = (int)Math.Max(1, r);
                }
                g_hwWake.WaitOne(sleepMs);
            } catch (Exception e) {
                Log("[hw] Loop error: " + e.Message);
                mainActive = false;
                guideArmed = false;
                lock (main.Sync) { main.ReqPending = false; main.State = STATE_IDLE; }
                lock (guide.Sync) { guide.ReqPending = false; guide.State = STATE_IDLE; }
                g_hw.Close();
                g_wantHwOpen = false;
                g_cams[0].Connected = false;
                g_cams[1].Connected = false;
            }
        }
        if (g_hw.IsOpen) g_hw.Close();
    }

    static bool EnsureHardwareState(bool needOpen) {
        if (needOpen == g_hw.IsOpen) return true;
        g_hwConnDone.Reset();
        g_wantHwOpen = needOpen;
        g_hwWake.Set();
        if (!g_hwConnDone.Wait(20000)) return false;
        return needOpen ? g_hwOpenResult : true;
    }

    // ---- UDP 32227 ASCOM Alpaca Discovery Responder ----
    static void DiscoveryLoop() {
        UdpClient udp = null;
        try {
            udp = new UdpClient();
            udp.Client.SetSocketOption(SocketOptionLevel.Socket, SocketOptionName.ReuseAddress, true);
            udp.Client.Bind(new IPEndPoint(IPAddress.Any, 32227));
            udp.Client.ReceiveTimeout = 500;
            Log("[alpaca] UDP discovery listening on port 32227 -> AlpacaPort=" + g_port);
            byte[] reply = Encoding.ASCII.GetBytes("{\"AlpacaPort\":" + g_port + "}");
            while (g_running) {
                try {
                    IPEndPoint ep = new IPEndPoint(IPAddress.Any, 0);
                    byte[] data = udp.Receive(ref ep);
                    if (data != null && data.Length >= 16 && Encoding.ASCII.GetString(data, 0, 16) == "alpacadiscovery1") {
                        udp.Send(reply, reply.Length, ep);
                    }
                } catch (SocketException) { }
            }
        } catch (Exception e) {
            Log("[alpaca] UDP 32227 discovery unavailable (non-fatal): " + e.Message);
        } finally {
            if (udp != null) try { udp.Close(); } catch { }
        }
    }

    // ---- Lightweight Zero-Admin HTTP/1.1 Server ----
    static Dictionary<string, string> ParseParams(string qs, string body) {
        var d = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (string src in new string[] { qs, body }) {
            if (String.IsNullOrEmpty(src)) continue;
            foreach (string pair in src.Split('&')) {
                if (pair.Length == 0) continue;
                int eq = pair.IndexOf('=');
                if (eq < 0) d[Uri.UnescapeDataString(pair.Replace('+', ' '))] = "";
                else d[Uri.UnescapeDataString(pair.Substring(0, eq).Replace('+', ' '))] =
                     Uri.UnescapeDataString(pair.Substring(eq + 1).Replace('+', ' '));
            }
        }
        return d;
    }

    static uint GetClientTxId(Dictionary<string, string> p) {
        string v; uint id;
        return (p.TryGetValue("ClientTransactionID", out v) && uint.TryParse(v, out id)) ? id : 0U;
    }

    static string JsonVal(object val, uint cliTx, uint srvTx, int err = 0, string msg = "") {
        var js = new JavaScriptSerializer { MaxJsonLength = int.MaxValue };
        var obj = new Dictionary<string, object>();
        if (val != null) obj["Value"] = val;
        obj["ClientTransactionID"] = cliTx;
        obj["ServerTransactionID"] = srvTx;
        obj["ErrorNumber"] = err;
        obj["ErrorMessage"] = msg ?? "";
        return js.Serialize(obj);
    }

    static string JsonNoVal(uint cliTx, uint srvTx, int err = 0, string msg = "") {
        return JsonVal(null, cliTx, srvTx, err, msg);
    }

    static byte[] BuildImageBytes(ushort[] frame, int w, int h, uint cliTx, uint srvTx) {
        // ASCOM Alpaca ImageBytes v1: 44-byte LE header + UInt16 (enum=8) pixels in [x, y] order (y fastest)!
        byte[] outBuf = new byte[44 + w * h * 2];
        Buffer.BlockCopy(BitConverter.GetBytes(1), 0, outBuf, 0, 4);        // MetadataVersion = 1
        Buffer.BlockCopy(BitConverter.GetBytes(0), 0, outBuf, 4, 4);        // ErrorNumber = 0
        Buffer.BlockCopy(BitConverter.GetBytes(cliTx), 0, outBuf, 8, 4);    // ClientTransactionID
        Buffer.BlockCopy(BitConverter.GetBytes(srvTx), 0, outBuf, 12, 4);   // ServerTransactionID
        Buffer.BlockCopy(BitConverter.GetBytes(44), 0, outBuf, 16, 4);      // DataStart = 44
        Buffer.BlockCopy(BitConverter.GetBytes(2), 0, outBuf, 20, 4);       // ImageElementType = Int32 (2)
        Buffer.BlockCopy(BitConverter.GetBytes(8), 0, outBuf, 24, 4);       // TransmissionElementType = UInt16 (8)
        Buffer.BlockCopy(BitConverter.GetBytes(2), 0, outBuf, 28, 4);       // Rank = 2
        Buffer.BlockCopy(BitConverter.GetBytes(w), 0, outBuf, 32, 4);       // Dimension1 = Width (X)
        Buffer.BlockCopy(BitConverter.GetBytes(h), 0, outBuf, 36, 4);       // Dimension2 = Height (Y)
        Buffer.BlockCopy(BitConverter.GetBytes(0), 0, outBuf, 40, 4);       // Dimension3 = 0
        int pos = 44;
        for (int x = 0; x < w; x++) {
            for (int y = 0; y < h; y++) {
                ushort v = frame[y * w + x];
                outBuf[pos++] = (byte)(v & 0xFF);
                outBuf[pos++] = (byte)(v >> 8);
            }
        }
        return outBuf;
    }

    static byte[] BuildImageJson(ushort[] frame, int w, int h, uint cliTx, uint srvTx) {
        var sb = new StringBuilder(64 + w * h * 6);
        sb.Append("{\"Type\":2,\"Rank\":2,\"Value\":[");
        for (int x = 0; x < w; x++) {
            if (x > 0) sb.Append(',');
            sb.Append('[');
            for (int y = 0; y < h; y++) {
                if (y > 0) sb.Append(',');
                sb.Append(frame[y * w + x]);
            }
            sb.Append(']');
        }
        sb.Append("],\"ClientTransactionID\":").Append(cliTx)
          .Append(",\"ServerTransactionID\":").Append(srvTx)
          .Append(",\"ErrorNumber\":0,\"ErrorMessage\":\"\"}");
        return Encoding.UTF8.GetBytes(sb.ToString());
    }

    static void SendHttp(NetworkStream ns, int status, string contentType, byte[] body) {
        string statusText = status == 200 ? "OK" : (status == 400 ? "Bad Request" : "Not Found");
        string hdr = String.Format(
            "HTTP/1.1 {0} {1}\r\nContent-Type: {2}\r\nContent-Length: {3}\r\nConnection: close\r\n\r\n",
            status, statusText, contentType, body.Length);
        byte[] hb = Encoding.ASCII.GetBytes(hdr);
        ns.Write(hb, 0, hb.Length);
        if (body.Length > 0) ns.Write(body, 0, body.Length);
    }

    static void HandleClient(object state) {
        using (var tcp = (TcpClient)state) {
            try {
                tcp.ReceiveTimeout = 10000;
                tcp.SendTimeout = 30000;
                using (var ns = tcp.GetStream()) {
                    // Read HTTP header up to \r\n\r\n
                    var headerMs = new MemoryStream();
                    var tmp = new byte[4096];
                    int hdrEnd = -1;
                    while (hdrEnd < 0 && headerMs.Length < 65536) {
                        int n = ns.Read(tmp, 0, tmp.Length);
                        if (n <= 0) return;
                        headerMs.Write(tmp, 0, n);
                        byte[] buf = headerMs.GetBuffer();
                        int len = (int)headerMs.Length;
                        for (int i = Math.Max(0, len - n - 3); i <= len - 4; i++) {
                            if (buf[i] == 13 && buf[i + 1] == 10 && buf[i + 2] == 13 && buf[i + 3] == 10) { hdrEnd = i + 4; break; }
                        }
                    }
                    if (hdrEnd < 0) return;
                    byte[] rawAll = headerMs.ToArray();
                    string headerStr = Encoding.ASCII.GetString(rawAll, 0, hdrEnd - 4);
                    string[] lines = headerStr.Split(new string[] { "\r\n" }, StringSplitOptions.None);
                    if (lines.Length == 0) return;
                    string[] reqLine = lines[0].Split(' ');
                    if (reqLine.Length < 2) return;
                    string method = reqLine[0].ToUpperInvariant();
                    string rawPath = reqLine[1];
                    int qIdx = rawPath.IndexOf('?');
                    string path = (qIdx >= 0 ? rawPath.Substring(0, qIdx) : rawPath).ToLowerInvariant();
                    string qs = qIdx >= 0 ? rawPath.Substring(qIdx + 1) : "";

                    int contentLen = 0;
                    string accept = "";
                    for (int i = 1; i < lines.Length; i++) {
                        int c = lines[i].IndexOf(':');
                        if (c <= 0) continue;
                        string k = lines[i].Substring(0, c).Trim().ToLowerInvariant();
                        string v = lines[i].Substring(c + 1).Trim();
                        if (k == "content-length") int.TryParse(v, out contentLen);
                        else if (k == "accept") accept = v.ToLowerInvariant();
                    }

                    string bodyStr = "";
                    if (contentLen > 0 && contentLen < 1024 * 1024) {
                        var bodyBuf = new byte[contentLen];
                        int have = Math.Min(contentLen, rawAll.Length - hdrEnd);
                        if (have > 0) Array.Copy(rawAll, hdrEnd, bodyBuf, 0, have);
                        while (have < contentLen) {
                            int n = ns.Read(bodyBuf, have, contentLen - have);
                            if (n <= 0) break;
                            have += n;
                        }
                        bodyStr = Encoding.UTF8.GetString(bodyBuf, 0, have);
                    }

                    var p = ParseParams(qs, bodyStr);
                    uint cliTx = GetClientTxId(p);
                    uint srvTx = (uint)Interlocked.Increment(ref g_serverTxId);

                    // ---- Alpaca Setup HTML (for N.I.N.A. / ASCOM Chooser gear button) ----
                    if (path == "/setup" || path.StartsWith("/setup/")) {
                        string html = String.Format(
                            "<!doctype html><html><head><title>VirtualCMOS D5100 Alpaca</title></head><body style='font-family:sans-serif;padding:20px'>"
                            + "<h2>VirtualCMOS D5100 — Native 14-bit Dual-Zone Server</h2>"
                            + "<p><b>Hardware:</b> Nikon D5100 (Sony IMX071, v1.01b) &nbsp;|&nbsp; <b>State:</b> {0} &nbsp;|&nbsp; <b>Temp:</b> {1:F1} &deg;C</p>"
                            + "<ul><li><b>camera/0:</b> {2} ({3}x{4}, RGGB, MaxADU={5}) — Connected={6}</li>"
                            + "<li><b>camera/1:</b> {7} ({8}x{9}, MaxADU={10}) — Connected={11}</li></ul>"
                            + "<p>Mode: {12}. Configure gain/ROI directly in N.I.N.A. and PHD2.</p></body></html>",
                            g_hw.IsOpen ? "Active (14-bit MODE 0 + PS06)" : "Standby",
                            g_cams[0].CcdTempC,
                            g_cams[0].Name, g_cams[0].Width, g_cams[0].Height, g_cams[0].MaxAdu, g_cams[0].Connected,
                            g_cams[1].Name, g_cams[1].Width, g_cams[1].Height, g_cams[1].MaxAdu, g_cams[1].Connected,
                            g_mockMode ? "Mock" : "Live USB");
                        SendHttp(ns, 200, "text/html; charset=utf-8", Encoding.UTF8.GetBytes(html));
                        return;
                    }

                    // ---- Management API ----
                    if (path == "/management/apiversions") {
                        SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonVal(new int[] { 1 }, cliTx, srvTx)));
                        return;
                    }
                    if (path == "/management/v1/description") {
                        var desc = new { ServerName = "VirtualCMOS D5100", Manufacturer = "VirtualCMOS Project", ManufacturerVersion = "1.0.0", Location = "Local USB" };
                        SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonVal(desc, cliTx, srvTx)));
                        return;
                    }
                    if (path == "/management/v1/configureddevices") {
                        var devs = new object[] {
                            new { DeviceName = g_cams[0].Name, DeviceType = "Camera", DeviceNumber = 0, UniqueID = g_cams[0].UniqueId },
                            new { DeviceName = g_cams[1].Name, DeviceType = "Camera", DeviceNumber = 1, UniqueID = g_cams[1].UniqueId }
                        };
                        SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonVal(devs, cliTx, srvTx)));
                        return;
                    }

                    // ---- Camera Device API: /api/v1/camera/{0|1}/{action} ----
                    string[] segs = path.Trim('/').Split('/');
                    if (segs.Length != 5 || segs[0] != "api" || segs[1] != "v1" || segs[2] != "camera") {
                        SendHttp(ns, 404, "text/plain", Encoding.UTF8.GetBytes("Not found: " + path));
                        return;
                    }
                    int devNum;
                    if (!int.TryParse(segs[3], out devNum) || devNum < 0 || devNum > 1) {
                        SendHttp(ns, 400, "text/plain", Encoding.UTF8.GetBytes("Invalid camera device number"));
                        return;
                    }
                    CameraState cam = g_cams[devNum];
                    string act = segs[4];

                    // Image array (binary ImageBytes or JSON)
                    if (method == "GET" && (act == "imagearray" || act == "imagearrayvariant")) {
                        ushort[] frame; int fw, fh; bool conn, ready;
                        lock (cam.Sync) { conn = cam.Connected; ready = cam.ImageReady; frame = cam.FrameData; fw = cam.FrameW; fh = cam.FrameH; }
                        if (!conn) { SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonNoVal(cliTx, srvTx, ERR_NOT_CONN, "Camera not connected"))); return; }
                        if (!ready || frame == null) { SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonNoVal(cliTx, srvTx, ERR_INV_OP, "No image available"))); return; }
                        if (accept.Contains("application/imagebytes")) {
                            SendHttp(ns, 200, "application/imagebytes", BuildImageBytes(frame, fw, fh, cliTx, srvTx));
                        } else {
                            SendHttp(ns, 200, "application/json", BuildImageJson(frame, fw, fh, cliTx, srvTx));
                        }
                        return;
                    }

                    string resp = DispatchCamera(cam, method, act, p, cliTx, srvTx);
                    SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(resp));
                }
            } catch (Exception e) {
                Log("[http] Client error: " + e.Message);
            }
        }
    }

    static readonly object g_connLock = new object();

    static string DispatchCamera(CameraState c, string method, string act, Dictionary<string, string> p, uint cliTx, uint srvTx) {
        // Common methods that work even before Connected=true
        if (method == "GET") {
            switch (act) {
                case "connected":        return JsonVal(c.Connected, cliTx, srvTx);
                case "name":             return JsonVal(c.Name, cliTx, srvTx);
                case "description":      return JsonVal("Nikon D5100 Sony IMX071 Native 14-bit Partitioned VirtualCMOS", cliTx, srvTx);
                case "driverinfo":       return JsonVal("VirtualCMOS D5100 Native 14-bit MODE 0 + PS06 Alpaca Server", cliTx, srvTx);
                case "driverversion":    return JsonVal("1.0.0", cliTx, srvTx);
                case "interfaceversion": return JsonVal(3, cliTx, srvTx);
                case "supportedactions": return JsonVal(new string[0], cliTx, srvTx);
            }
        }
        if (method == "PUT" && act == "connected") {
            string val;
            if (!p.TryGetValue("Connected", out val)) return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Missing Connected parameter");
            bool target;
            if (!bool.TryParse(val, out target)) return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Invalid Connected boolean");
            lock (g_connLock) {
                if (target) {
                    if (!EnsureHardwareState(true)) return JsonNoVal(cliTx, srvTx, ERR_DRIVER, "D5100 open failed: " + g_hw.LastError);
                    lock (c.Sync) { c.Connected = true; }
                    Log(String.Format("[alpaca] camera/{0} CONNECTED", c.Id));
                } else {
                    lock (c.Sync) { c.Connected = false; c.ReqPending = false; c.AbortReq = true; }
                    Log(String.Format("[alpaca] camera/{0} DISCONNECTED", c.Id));
                    if (!g_cams[0].Connected && !g_cams[1].Connected) EnsureHardwareState(false);
                }
            }
            return JsonNoVal(cliTx, srvTx);
        }

        if (!c.Connected) return JsonNoVal(cliTx, srvTx, ERR_NOT_CONN, "Camera not connected");

        if (method == "GET") {
            switch (act) {
                case "cameraxsize":          return JsonVal(c.Width, cliTx, srvTx);
                case "cameraysize":          return JsonVal(c.Height, cliTx, srvTx);
                case "pixelsizex":           return JsonVal(c.PixelUm, cliTx, srvTx);
                case "pixelsizey":           return JsonVal(c.PixelUm, cliTx, srvTx);
                case "sensortype":           return JsonVal(c.SensorType, cliTx, srvTx);
                case "sensorname":           return JsonVal(c.IsMain ? "Sony IMX071 (14-bit Main)" : "Sony IMX071 (14-bit Guide)", cliTx, srvTx);
                case "bayeroffsetx":         return JsonVal(0, cliTx, srvTx);
                case "bayeroffsety":         return JsonVal(0, cliTx, srvTx);
                case "maxadu":               return JsonVal(c.MaxAdu, cliTx, srvTx);
                case "fullwellcapacity":     return JsonVal(48000.0, cliTx, srvTx);
                case "electronsperadu":      return JsonVal(Math.Round(2.93 / Math.Pow(2.0, c.Gain / 60.0), 3), cliTx, srvTx);
                case "exposuremin":          return JsonVal(c.MinExpSec, cliTx, srvTx);
                case "exposuremax":          return JsonVal(c.MaxExpSec, cliTx, srvTx);
                case "exposureresolution":   return JsonVal(0.01, cliTx, srvTx);
                case "canabortexposure":     return JsonVal(true, cliTx, srvTx);
                case "canstopexposure":      return JsonVal(true, cliTx, srvTx);
                case "canasymmetricbin":     return JsonVal(false, cliTx, srvTx);
                case "canfastreadout":       return JsonVal(false, cliTx, srvTx);
                case "cangetcoolerpower":    return JsonVal(false, cliTx, srvTx);
                case "canpulseguide":        return JsonVal(false, cliTx, srvTx);
                case "cansetccdtemperature": return JsonVal(false, cliTx, srvTx);
                case "hasshutter":           return JsonVal(false, cliTx, srvTx);
                case "ispulseguiding":       return JsonVal(false, cliTx, srvTx);
                case "cooleron":             return JsonVal(false, cliTx, srvTx);
                case "ccdtemperature":       return JsonVal(c.CcdTempC, cliTx, srvTx);
                case "maxbinx":              return JsonVal(c.IsMain ? 2 : 1, cliTx, srvTx);
                case "maxbiny":              return JsonVal(c.IsMain ? 2 : 1, cliTx, srvTx);
                case "binx":                 return JsonVal(c.BinX, cliTx, srvTx);
                case "biny":                 return JsonVal(c.BinY, cliTx, srvTx);
                case "startx":               return JsonVal(c.StartX, cliTx, srvTx);
                case "starty":               return JsonVal(c.StartY, cliTx, srvTx);
                case "numx":                 return JsonVal(c.NumX, cliTx, srvTx);
                case "numy":                 return JsonVal(c.NumY, cliTx, srvTx);
                case "gainmin":              return JsonVal(0, cliTx, srvTx);
                case "gainmax":              return JsonVal(300, cliTx, srvTx);
                case "gain":                 return JsonVal(c.Gain, cliTx, srvTx);
                case "readoutmodes":         return JsonVal(new string[] { "Native 14-bit MODE 0" }, cliTx, srvTx);
                case "readoutmode":          return JsonVal(0, cliTx, srvTx);
                case "camerastate":          return JsonVal(c.State, cliTx, srvTx);
                case "imageready":           return JsonVal(c.ImageReady, cliTx, srvTx);
                case "percentcompleted":     return JsonVal(c.PercentCompleted(NowMs()), cliTx, srvTx);
                case "lastexposureduration": return JsonVal(c.LastDurationSec, cliTx, srvTx);
                case "lastexposurestarttime":return JsonVal(c.LastStartUtc.ToString("yyyy-MM-ddTHH:mm:ss.fffZ"), cliTx, srvTx);
                case "subexposureduration":  return JsonVal(0.0, cliTx, srvTx);
                case "gains":
                case "offset":
                case "offsetmin":
                case "offsetmax":
                case "offsets":
                case "coolerpower":
                case "heatsinktemperature":
                case "setccdtemperature":
                case "fastreadout":
                    return JsonNoVal(cliTx, srvTx, ERR_NOT_IMPL, "Property not implemented: " + act);
                default:
                    return JsonNoVal(cliTx, srvTx, ERR_NOT_IMPL, "Unknown GET property: " + act);
            }
        }

        if (method == "PUT") {
            string s; int iv;
            switch (act) {
                case "gain":
                    if (!p.TryGetValue("Gain", out s) || !int.TryParse(s, out iv) || iv < 0 || iv > 300)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Gain must be 0..300");
                    lock (c.Sync) { c.Gain = iv; }
                    return JsonNoVal(cliTx, srvTx);
                case "binx":
                case "biny":
                    string bk = act == "binx" ? "BinX" : "BinY";
                    if (!p.TryGetValue(bk, out s) || !int.TryParse(s, out iv) || iv < 1 || iv > (c.IsMain ? 2 : 1))
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Unsupported binning: " + s);
                    lock (c.Sync) { c.BinX = iv; c.BinY = iv; }
                    return JsonNoVal(cliTx, srvTx);
                case "startx":
                    if (!p.TryGetValue("StartX", out s) || !int.TryParse(s, out iv) || iv < 0 || iv >= c.Width / c.BinX)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Invalid StartX");
                    lock (c.Sync) { c.StartX = iv; }
                    return JsonNoVal(cliTx, srvTx);
                case "starty":
                    if (!p.TryGetValue("StartY", out s) || !int.TryParse(s, out iv) || iv < 0 || iv >= c.Height / c.BinY)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Invalid StartY");
                    lock (c.Sync) { c.StartY = iv; }
                    return JsonNoVal(cliTx, srvTx);
                case "numx":
                    if (!p.TryGetValue("NumX", out s) || !int.TryParse(s, out iv) || iv < 1 || iv > c.Width / c.BinX)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Invalid NumX");
                    lock (c.Sync) { c.NumX = iv; }
                    return JsonNoVal(cliTx, srvTx);
                case "numy":
                    if (!p.TryGetValue("NumY", out s) || !int.TryParse(s, out iv) || iv < 1 || iv > c.Height / c.BinY)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Invalid NumY");
                    lock (c.Sync) { c.NumY = iv; }
                    return JsonNoVal(cliTx, srvTx);
                case "readoutmode":
                    if (!p.TryGetValue("ReadoutMode", out s) || !int.TryParse(s, out iv) || iv != 0)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "ReadoutMode must be 0");
                    return JsonNoVal(cliTx, srvTx);
                case "startexposure": {
                    string ds, ls; double dur; bool light = true;
                    if (!p.TryGetValue("Duration", out ds) || !double.TryParse(ds, NumberStyles.Float, CultureInfo.InvariantCulture, out dur) || dur < 0.0)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Invalid Duration");
                    if (p.TryGetValue("Light", out ls)) bool.TryParse(ls, out light);
                    if (dur < c.MinExpSec) dur = c.MinExpSec;
                    if (dur > c.MaxExpSec) return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Duration exceeds ExposureMax");
                    lock (c.Sync) {
                        int maxW = c.Width / c.BinX, maxH = c.Height / c.BinY;
                        int sx = Math.Max(0, Math.Min(c.StartX, maxW - 1));
                        int sy = Math.Max(0, Math.Min(c.StartY, maxH - 1));
                        int nx = Math.Max(1, Math.Min(c.NumX, maxW - sx));
                        int ny = Math.Max(1, Math.Min(c.NumY, maxH - sy));
                        c.CaptureStartX = sx; c.CaptureStartY = sy; c.CaptureNumX = nx; c.CaptureNumY = ny; c.CaptureBin = c.BinX;
                        c.ReqDurationSec = dur;
                        c.ReqLight = light;
                        c.AbortReq = false;
                        c.ImageReady = false;
                        c.ReqPending = true;
                        c.State = STATE_EXPOSING;
                        long now = NowMs();
                        c.ExpStartMs = now;
                        c.ExpEndMs = now + (long)Math.Round(dur * 1000.0);
                    }
                    g_hwWake.Set();
                    return JsonNoVal(cliTx, srvTx);
                }
                case "abortexposure":
                case "stopexposure":
                    lock (c.Sync) { c.AbortReq = true; c.ReqPending = false; }
                    g_hwWake.Set();
                    return JsonNoVal(cliTx, srvTx);
                default:
                    return JsonNoVal(cliTx, srvTx, ERR_NOT_IMPL, "Method/Property not implemented: " + act);
            }
        }
        return JsonNoVal(cliTx, srvTx, ERR_NOT_IMPL, "Unsupported HTTP method");
    }

    public static int Main(string[] args) {
        string exeDir = Path.GetDirectoryName(typeof(VirtualCmosAlpaca).Assembly.Location);
        g_payloadPath = Path.Combine(exeDir, "vcmos_d5100_raw14.bin");
        if (!File.Exists(g_payloadPath)) {
            string alt = Path.GetFullPath(Path.Combine(exeDir, "..", "..", "firmware", "vcmos_d5100_raw14.bin"));
            if (File.Exists(alt)) g_payloadPath = alt;
        }
        for (int i = 0; i < args.Length; i++) {
            if (args[i] == "--port" && i + 1 < args.Length) int.TryParse(args[++i], out g_port);
            else if (args[i] == "--bind" && i + 1 < args.Length) g_bindIp = args[++i];
            else if (args[i] == "--payload" && i + 1 < args.Length) g_payloadPath = args[++i];
            else if (args[i] == "--raw-guide") g_rawGuide = true;
            else if (args[i] == "--mock") g_mockMode = true;
        }

        if (!g_mockMode && !File.Exists(g_payloadPath)) {
            Console.Error.WriteLine("Payload not found: " + g_payloadPath);
            return 1;
        }

        g_cams = new CameraState[] {
            new CameraState(0, true, g_rawGuide),
            new CameraState(1, false, g_rawGuide),
        };
        g_hw = new D5100Hardware(g_payloadPath);

        var hwThread = new Thread(HardwareLoop) { Name = "D5100-STA-HW", IsBackground = false };
        hwThread.SetApartmentState(ApartmentState.STA);
        hwThread.Start();

        var discThread = new Thread(DiscoveryLoop) { Name = "Alpaca-UDP", IsBackground = true };
        discThread.Start();

        var listener = new TcpListener(IPAddress.Parse(g_bindIp), g_port);
        listener.Start();
        Log(String.Format("[alpaca] VirtualCMOS D5100 Server listening on http://{0}:{1} (mock={2}, rawGuide={3})",
            g_bindIp, g_port, g_mockMode, g_rawGuide));
        Log("[alpaca]   camera/0: " + g_cams[0].Name + " (" + g_cams[0].Width + "x" + g_cams[0].Height + ")");
        Log("[alpaca]   camera/1: " + g_cams[1].Name + " (" + g_cams[1].Width + "x" + g_cams[1].Height + ")");
        Log("[alpaca] Press Ctrl+C to cleanly restore camera and exit.");

        Console.CancelKeyPress += (s, e) => {
            e.Cancel = true;
            Log("[alpaca] Shutdown requested -> cleanly restoring D5100...");
            g_running = false;
            g_wantHwOpen = false;
            g_hwWake.Set();
            try { listener.Stop(); } catch { }
        };

        while (g_running) {
            try {
                if (!listener.Pending()) { Thread.Sleep(15); continue; }
                TcpClient cli = listener.AcceptTcpClient();
                ThreadPool.QueueUserWorkItem(HandleClient, cli);
            } catch (SocketException) {
                if (!g_running) break;
            } catch (ObjectDisposedException) {
                break;
            }
        }

        g_wantHwOpen = false;
        g_hwWake.Set();
        hwThread.Join(15000);
        Log("[alpaca] Exited cleanly.");
        return 0;
    }
}
