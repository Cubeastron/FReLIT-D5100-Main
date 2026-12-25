// VirtualCMOS D5100 — standalone ASCOM Alpaca server for one full-frame 14-bit RGGB camera.
// USB-connected Nikon D5100 (Sony IMX071, v1.01b): camera/0, 4928 x 3264, 4.78 um, MaxADU=16383.
// Supports UDP discovery, Alpaca ICameraV3, and binary ImageBytes.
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

    const uint PAYLOAD_ADDR      = 0xCE7509A0U;
    const uint PAYLOAD_SIZE      = 0x700U;
    const uint TRIGGER_ADDR      = 0x8FF6DBACU;
    const uint PARAM_BASE        = 0x8FECC1FCU;
    const uint MAIN_BUF          = 0xE7CEC000U;
    const uint MBOX_ADDR         = 0xEF560000U;
    const uint CAM_CLOCK_ADDR    = 0x68000914U;
    const uint CAM_PAUSE_TS_ADDR = 0xCE751084U;
    const uint LV_HOLD_ADDR      = 0x8F960E84U;

    const uint RAW_STRIDE16 = 4992U * 2U; // Full DMA row, big-endian uint16.
    // Match the stock D5100 image area in the full RAW buffer. Both origins preserve RGGB phase.
    const int MAIN_COL0 = 8;
    const int MAIN_ROW0 = 8;
    const int MAIN_WIDTH = 4928;
    const int MAIN_HEIGHT = 3264;

    // One exposure spans SVR extra frame periods and FRAME_LINES - SHR lines.
    // Calibration constants (synced with tools/shutter_timing.py).
    const double LINE_US = 29.0;
    const double T0_US = 0.0;
    const int FRAME_LINES = 3450;
    const int MIN_LINES = 8;
    const double MAX_SECONDS = 3600.0;

    // Unified polling and reliability settings (Stage 0 verified: LV hold = 1 s/tick, 30000 s).
    const int IDLE_HEARTBEAT_MS = 4000;
    const int HOLD_KEEPALIVE_MS = 5000;
    const int HOLD_FINAL_MS = 300;
    const int MAX_MBOX_RETRIES = 3;
    const int MAX_ARM_RETRIES = 2;
    const int MAX_SHORT_MISSED_RETRIES = 2;

    const uint ES_CONTINUOUS = 0x80000000U;
    const uint ES_SYSTEM_REQUIRED = 0x00000001U;

    [DllImport("kernel32.dll", CharSet = CharSet.Auto, SetLastError = true)]
    static extern uint SetThreadExecutionState(uint esFlags);

    static uint SensorWord(uint word) {
        return ((word & 255) << 8) | (word >> 8);
    }

    static uint ShutterPacket(double requested, out double seconds, out uint holdMs) {
        if (double.IsNaN(requested) || double.IsInfinity(requested) || requested < 0 || requested > MAX_SECONDS)
            throw new ArgumentOutOfRangeException("requested");
        int total = Math.Max(MIN_LINES, (int)Math.Floor((requested * 1e6 - T0_US) / LINE_US + 0.5));
        // Keep the sensor part of a long exposure in the safe pause window.
        // 1000 lines = 29 ms (at LINE_US=29). The remainder always gives SVR=2, SHR=1..1000.
        int blocks = requested < 0.4 ? 0 : Math.Max(0, (total - (3 * FRAME_LINES - 1) + 999) / 1000);
        holdMs = (uint)Math.Floor(blocks * LINE_US + 0.5);
        total -= blocks * 1000;
        int svr = total / FRAME_LINES;
        int fine = total % FRAME_LINES;
        // SHR=0 disables the shutter. Choose the nearer tested setting at wraps.
        if (fine < (MIN_LINES / 2)) { svr--; fine = FRAME_LINES - 1; }
        else if (fine < MIN_LINES) fine = MIN_LINES;
        double effLines = blocks * 1000.0 + svr * (double)FRAME_LINES + fine;
        seconds = (effLines * LINE_US + T0_US) / 1e6;
        return (SensorWord((uint)svr) << 16) | SensorWord((uint)(FRAME_LINES - fine));
    }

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
    static bool g_enableProbe = false;
    static int g_port = 11111;
    static string g_bindIp = "127.0.0.1";
    static string g_payloadPath = null;

    static void Log(string msg) {
        Console.WriteLine(String.Format("[{0}] {1}", DateTime.UtcNow.ToString("HH:mm:ss.fff"), msg));
        Console.Out.Flush();
    }

    // ---- Logical camera state ----
    class CameraState {
        public readonly string Name;
        public readonly string UniqueId;
        public readonly int Width;
        public readonly int Height;
        public readonly double PixelUm;
        public readonly int MaxAdu;
        public readonly double MinExpSec;
        public readonly double MaxExpSec;

        public readonly object Sync = new object();
        public bool Connected;
        public int State = STATE_IDLE;
        public bool ImageReady;
        public int Gain, CaptureGain;
        public int BinX = 1, BinY = 1;
        public int StartX = 0, StartY = 0;
        public int NumX, NumY;
        public double LastDurationSec = 0.0;
        public DateTime LastStartUtc = DateTime.UtcNow;
        public double CcdTempC = 22.0;

        // Pending exposure request
        public bool ReqPending;
        public volatile bool AbortReq;
        public double ReqDurationSec;
        public bool ReqLight;
        public long ExpStartMs;
        public long ExpEndMs;
        public int CaptureStartX, CaptureStartY, CaptureNumX, CaptureNumY, CaptureBin;

        // Completed frame (stored in standard row-major y*FrameW + x, native uint16 ADU)
        public ushort[] FrameData;
        public int FrameW, FrameH;

        public CameraState() {
            Name = "VirtualCMOS D5100 Main (14-bit)";
            UniqueId = "vcmos-d5100-main-0001";
            Width = MAIN_WIDTH;
            Height = MAIN_HEIGHT;
            PixelUm = 4.78;
            MaxAdu = 16383;
            MinExpSec = (MIN_LINES * LINE_US + T0_US) / 1000000.0;
            MaxExpSec = MAX_SECONDS;
            Gain = 100;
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

    static readonly CameraState g_main = new CameraState();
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
    static ushort Big16(byte[] b, int o) { return (ushort)((b[o] << 8) | b[o + 1]); }
    static void PutBe32(byte[] b, int o, uint v) { b[o] = (byte)(v >> 24); b[o + 1] = (byte)(v >> 16); b[o + 2] = (byte)(v >> 8); b[o + 3] = (byte)v; }

    enum HardwareError {
        None = 0,
        Cancelled,
        MissedFrame,
        ArmMissed,
        Transport
    }

    class D5100Exception : Exception {
        public readonly HardwareError Kind;
        public readonly uint[] Status;
        public D5100Exception(HardwareError kind, string message, uint[] status = null, Exception inner = null)
            : base(message, inner) {
            Kind = kind;
            Status = status;
        }
    }

    static string FormatStatus(uint[] st) {
        if (st == null || st.Length < 8) return "status=unavailable";
        return String.Format("state={0} seq={1} last_cmd={2} dt={3}ms irq53={4} irq31={5} therm=0x{6:X4} lv_rem={7}",
            st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7]);
    }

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
    static byte[] MemRead(IPortableDevice d, uint addr, uint len, Func<bool> abort = null) {
        var ms = new MemoryStream((int)len);
        uint off = 0;
        while (off < len) {
            if (abort != null && abort()) throw new D5100Exception(HardwareError.Cancelled, "Download cancelled");
            uint chunk = Math.Min(96U * RAW_STRIDE16, len - off); // 958,464 B < 1 MiB
            var b = PtpReadData(d, 0xFE34, chunk + 64U, addr + off, chunk, 0);
            if ((uint)b.Length != chunk) throw new InvalidDataException("Short D5100 block: " + b.Length + " != " + chunk);
            ms.Write(b, 0, b.Length); off += chunk;
        }
        if (abort != null && abort()) throw new D5100Exception(HardwareError.Cancelled, "Download cancelled");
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
        public volatile bool IsOpen;
        public string LastError;
        public uint[] LastStatus;

        Mutex mutex;
        bool mutexHeld;
        IPortableDevice cam;
        bool pcActive, lvStarted, zoomChanged, svcActive, residentActive;
        bool mediaChanged, modeChanged, shutterChanged;
        byte[] origMedia, origMode, origShutter, origStaging;
        byte[] payload;
        string payloadSha;
        bool seqKnown;
        uint lastSeq;

        public D5100Hardware(string payloadPath) {
            if (!g_mockMode) {
                payload = File.ReadAllBytes(payloadPath);
                if (payload.Length != PAYLOAD_SIZE) throw new InvalidDataException("Invalid payload size: " + payload.Length);
                payloadSha = Sha256Hex(payload);
                if (payloadSha != "185d283bd841eb691c6dad3607db060cd3de43003482c6fec6f5b2f978cd2568")
                    throw new InvalidDataException("Mismatched D5100 payload. Rebuild or extract the complete driver package.");
            }
        }

        uint[] ReadStatusWords() {
            var st = MemRead(cam, MBOX_ADDR + 0x20U, 32);
            if (st.Length < 32) throw new InvalidDataException("Short mailbox status readback");
            var res = new uint[8];
            for (int i = 0; i < 8; i++) res[i] = Big32(st, 4 * i);
            LastStatus = res;
            g_main.CcdTempC = ThermToC(res[6]);
            return res;
        }

        bool TryReadBe32(uint addr, out uint val) {
            val = 0;
            try {
                var b = MemRead(cam, addr, 4);
                if (b.Length < 4) return false;
                val = Big32(b, 0);
                return true;
            } catch {
                return false;
            }
        }

        public uint[] ExecReliable(uint cmd, uint n, uint gApgc, uint mApgc) {
            if (g_mockMode) {
                uint[] ms = new uint[] { cmd == 4 ? 4U : 1U, ++lastSeq, cmd, 120U, 1U, 1U, 0x01E0U, 30000U };
                seqKnown = true;
                LastStatus = ms;
                return ms;
            }
            if (!seqKnown) {
                for (int i = 0; i < 3; i++) {
                    try {
                        var prev = ReadStatusWords();
                        lastSeq = prev[1];
                        seqKnown = true;
                        break;
                    } catch {
                        Thread.Sleep(50);
                    }
                }
            }
            uint prevSeq = lastSeq;
            uint expectedSeq = unchecked(prevSeq + 1U);

            var mb = new byte[16];
            PutBe32(mb, 0, cmd); PutBe32(mb, 4, n); PutBe32(mb, 8, gApgc); PutBe32(mb, 12, mApgc);
            var trig = new byte[4];
            PutBe32(trig, 0, PAYLOAD_ADDR);

            int[] backoffs = { 50, 200, 500 };
            bool triggerAttempted = false;
            Exception lastTransportEx = null;

            for (int attempt = 0; attempt <= MAX_MBOX_RETRIES; attempt++) {
                uint[] res = null;
                if (attempt > 0) {
                    Thread.Sleep(backoffs[attempt - 1]);
                    if (triggerAttempted && seqKnown) {
                        // Non-idempotent trigger may already have executed: read status ONLY first.
                        try {
                            var probe = ReadStatusWords();
                            if (probe[1] == expectedSeq && probe[2] == cmd) {
                                res = probe;
                            } else if (probe[1] == prevSeq) {
                                triggerAttempted = false;
                            } else {
                                throw new D5100Exception(HardwareError.Transport,
                                    String.Format("Mailbox seq desync after USB error (cmd={0} prev={1} expected={2}) [{3}]",
                                        cmd, prevSeq, expectedSeq, FormatStatus(probe)), probe);
                            }
                        } catch (D5100Exception) {
                            throw;
                        } catch (Exception ex) {
                            lastTransportEx = ex;
                            continue;
                        }
                    }
                }

                if (res == null) {
                    try {
                        MemWrite(cam, MBOX_ADDR, mb);
                    } catch (Exception ex) {
                        lastTransportEx = ex;
                        triggerAttempted = false;
                        continue;
                    }
                    triggerAttempted = true;
                    try {
                        MemWrite(cam, TRIGGER_ADDR, trig);
                        res = ReadStatusWords();
                    } catch (Exception ex) {
                        lastTransportEx = ex;
                        continue;
                    }
                }

                if (seqKnown && res[1] != expectedSeq) {
                    throw new D5100Exception(HardwareError.Transport,
                        String.Format("Unexpected mailbox seq for cmd={0} (expected={1}) [{2}]",
                            cmd, expectedSeq, FormatStatus(res)), res);
                }
                lastSeq = res[1];
                seqKnown = true;

                if (res[2] != cmd) {
                    throw new D5100Exception(HardwareError.Transport,
                        String.Format("Mailbox command mismatch (wanted={0}) [{1}]", cmd, FormatStatus(res)), res);
                }
                if (res[0] == 2U) {
                    HardwareError kind = cmd == 8U ? HardwareError.MissedFrame
                                       : (cmd == 9U ? HardwareError.ArmMissed : HardwareError.Transport);
                    throw new D5100Exception(kind,
                        String.Format("Mailbox {0} on cmd={1} [{2}]", kind, cmd, FormatStatus(res)), res);
                }
                return res;
            }

            throw new D5100Exception(HardwareError.Transport,
                String.Format("Mailbox transport failed after {0} retries (cmd={1}): {2} [last: {3}]",
                    MAX_MBOX_RETRIES, cmd, lastTransportEx != null ? lastTransportEx.Message : "unknown",
                    FormatStatus(LastStatus)), LastStatus, lastTransportEx);
        }

        public uint[] ExecMbox(uint cmd, uint n, uint gApgc, uint mApgc) {
            return ExecReliable(cmd, n, gApgc, mApgc);
        }

        void DrainPendingFrame() {
            long deadline = NowMs() + 20000;
            while (true) {
                try {
                    var st = ExecReliable(8, 0, 0, 0);
                    if (st[0] == 1U) return;
                    if (st[0] != 3U) {
                        throw new D5100Exception(HardwareError.Transport,
                            "Unexpected state while draining frame [" + FormatStatus(st) + "]", st);
                    }
                } catch (D5100Exception ex) {
                    if (ex.Kind == HardwareError.MissedFrame) {
                        // cmd8 already ran restore_frame + enter_ps06 before returning state=2.
                        return;
                    }
                    throw;
                }
                if (NowMs() > deadline) {
                    throw new D5100Exception(HardwareError.Transport,
                        "Timed out draining pending frame [" + FormatStatus(LastStatus) + "]", LastStatus);
                }
            }
        }

        static bool IsAborted() {
            return g_main.AbortReq || !g_running || !g_wantHwOpen;
        }

        static bool WaitOrAbort(int ms) {
            if (ms <= 0) return IsAborted();
            if (IsAborted()) return true;
            g_hwWake.WaitOne(ms);
            return IsAborted();
        }

        public bool Integrate(uint packet, uint gain, double seconds, uint holdMs) {
            if (IsAborted()) return false;

            // ---- Short exposure (< 0.4 s): cmd7 + cmd8 with up to 2 MissedFrame retries ----
            if (holdMs == 0) {
                for (int shot = 0; shot <= MAX_SHORT_MISSED_RETRIES; shot++) {
                    if (IsAborted()) return false;
                    var start = ExecReliable(7, packet, gain, gain);
                    if (start[0] != 1U) {
                        throw new D5100Exception(HardwareError.Transport,
                            "D5100 did not arm short exposure [" + FormatStatus(start) + "]", start);
                    }
                    long t0 = NowMs();
                    bool cancelled = false;
                    bool retryShot = false;
                    while (true) {
                        cancelled |= IsAborted();
                        uint[] st;
                        try {
                            st = ExecReliable(8, 0, 0, 0);
                        } catch (D5100Exception ex) {
                            if (ex.Kind == HardwareError.MissedFrame) {
                                if (cancelled) return false;
                                if (shot < MAX_SHORT_MISSED_RETRIES) {
                                    Log(String.Format("[main] Short exposure missed frame (attempt {0}/{1}), retrying: {2}",
                                        shot + 1, MAX_SHORT_MISSED_RETRIES + 1, ex.Message));
                                    retryShot = true;
                                    break;
                                }
                                throw;
                            }
                            throw;
                        }
                        long elapsed = NowMs() - t0;
                        if (st[0] == 1U) {
                            if (cancelled) return false;
                            if (elapsed + 100 < seconds * 980.0) {
                                throw new D5100Exception(HardwareError.Transport,
                                    "Frame arrived too early for the requested integration [" + FormatStatus(st) + "]", st);
                            }
                            return true;
                        }
                        if (st[0] != 3U) {
                            throw new D5100Exception(HardwareError.Transport,
                                "Unexpected short-exposure state [" + FormatStatus(st) + "]", st);
                        }
                        if (elapsed > seconds * 1020.0 + 5000.0) {
                            throw new D5100Exception(HardwareError.Transport,
                                "Short exposure timed out [" + FormatStatus(st) + "]", st);
                        }
                    }
                    if (!retryShot) break;
                }
                return false;
            }

            // ---- Long exposure (>= 0.4 s): cmd9 + sparse cmd10 keepalive + final tight poll + cmd8 ----
            long tArmStart = 0;
            for (int armTry = 0; armTry <= MAX_ARM_RETRIES; armTry++) {
                if (IsAborted()) return false;
                tArmStart = NowMs();
                try {
                    var start = ExecReliable(9, packet, gain, gain);
                    if (start[0] != 1U) {
                        throw new D5100Exception(HardwareError.Transport,
                            "D5100 did not arm long exposure [" + FormatStatus(start) + "]", start);
                    }
                    break;
                } catch (D5100Exception ex) {
                    if (ex.Kind == HardwareError.ArmMissed) {
                        Log(String.Format("[main] cmd9 arm_missed (attempt {0}/{1}), draining via cmd8: {2}",
                            armTry + 1, MAX_ARM_RETRIES + 1, ex.Message));
                        DrainPendingFrame();
                        if (IsAborted()) return false;
                        if (armTry < MAX_ARM_RETRIES) continue;
                        throw;
                    }
                    throw;
                }
            }

            long hostPauseMs = NowMs();
            long fallbackFinalMs = HOLD_FINAL_MS + (long)Math.Ceiling(holdMs * 0.002);
            bool useCamClock = false;
            uint camPauseTs = 0;
            long finalMs = fallbackFinalMs;
            long camLeftCacheMs = holdMs;
            long camLeftSampleHostMs = hostPauseMs;

            uint pauseTs, camNow0;
            if (TryReadBe32(CAM_PAUSE_TS_ADDR, out pauseTs) && TryReadBe32(CAM_CLOCK_ADDR, out camNow0)) {
                uint initElapsed = unchecked(camNow0 - pauseTs);
                if (initElapsed < 5000U) {
                    useCamClock = true;
                    camPauseTs = pauseTs;
                    finalMs = HOLD_FINAL_MS;
                    camLeftCacheMs = (long)holdMs - initElapsed;
                    camLeftSampleHostMs = NowMs();
                }
            }

            Func<bool, long> sampleRemainingMs = (bool queryCam) => {
                if (useCamClock && queryCam) {
                    uint camNow;
                    if (TryReadBe32(CAM_CLOCK_ADDR, out camNow)) {
                        uint el = unchecked(camNow - camPauseTs);
                        if (el <= holdMs + 60000U) {
                            camLeftCacheMs = (long)holdMs - el;
                            camLeftSampleHostMs = NowMs();
                            return camLeftCacheMs;
                        }
                    }
                    useCamClock = false;
                    finalMs = fallbackFinalMs;
                }
                if (useCamClock) return camLeftCacheMs - (NowMs() - camLeftSampleHostMs);
                return (long)holdMs - (NowMs() - hostPauseMs);
            };

            long lastCallMs = hostPauseMs;
            bool inFinalPhase = false;
            bool cancelledLong = false;
            bool resumed = false;
            long maxTotalMs = (long)(seconds * 1020.0 + 5000.0);

            while (true) {
                cancelledLong |= IsAborted();
                if (cancelledLong) {
                    try {
                        var cst = ExecReliable(10, 0, 0, 0);
                        if (cst[0] == 3U) {
                            DrainPendingFrame();
                        } else if (cst[0] != 1U) {
                            throw new D5100Exception(HardwareError.Transport,
                                "Unexpected state after cancel cmd=10(0) [" + FormatStatus(cst) + "]", cst);
                        }
                    } catch (D5100Exception ex) {
                        if (ex.Kind != HardwareError.MissedFrame) throw;
                    }
                    return false;
                }

                if (NowMs() - tArmStart > maxTotalMs) {
                    throw new D5100Exception(HardwareError.Transport,
                        "Long exposure timed out during hold [" + FormatStatus(LastStatus) + "]", LastStatus);
                }

                long left = sampleRemainingMs(false);
                if (left <= finalMs) inFinalPhase = true;

                if (inFinalPhase || (NowMs() - lastCallMs >= HOLD_KEEPALIVE_MS)) {
                    var st = ExecReliable(10, holdMs, 0, 0);
                    lastCallMs = NowMs();
                    if (st[0] == 1U) {
                        if (IsAborted()) return false;
                        long elapsed = NowMs() - tArmStart;
                        if (elapsed + 100 < seconds * 980.0) {
                            throw new D5100Exception(HardwareError.Transport,
                                "Frame arrived too early for the requested integration [" + FormatStatus(st) + "]", st);
                        }
                        return true;
                    }
                    if (st[0] == 3U) {
                        resumed = true;
                        break;
                    }
                    if (st[0] != 5U) {
                        throw new D5100Exception(HardwareError.Transport,
                            "Unexpected hold state on cmd=10 [" + FormatStatus(st) + "]", st);
                    }
                    if (!inFinalPhase && sampleRemainingMs(true) <= finalMs) {
                        inFinalPhase = true;
                    }
                    continue;
                }

                long untilFinal = Math.Max(0L, left - finalMs);
                long untilKeepalive = Math.Max(0L, HOLD_KEEPALIVE_MS - (NowMs() - lastCallMs));
                int sleepMs = (int)Math.Min(int.MaxValue, Math.Min(untilFinal, untilKeepalive));
                if (sleepMs > 0 && WaitOrAbort(sleepMs)) {
                    cancelledLong = true;
                }
            }

            if (!resumed) return false;
            while (true) {
                cancelledLong |= IsAborted();
                uint[] st;
                try {
                    st = ExecReliable(8, 0, 0, 0);
                } catch (D5100Exception ex) {
                    if (ex.Kind == HardwareError.MissedFrame && cancelledLong) return false;
                    throw;
                }
                long elapsed = NowMs() - tArmStart;
                if (st[0] == 1U) {
                    if (cancelledLong) return false;
                    if (elapsed + 100 < seconds * 980.0) {
                        throw new D5100Exception(HardwareError.Transport,
                            "Frame arrived too early for the requested integration [" + FormatStatus(st) + "]", st);
                    }
                    return true;
                }
                if (st[0] != 3U) {
                    throw new D5100Exception(HardwareError.Transport,
                        "Unexpected readout state on cmd=8 [" + FormatStatus(st) + "]", st);
                }
                if (elapsed > maxTotalMs) {
                    throw new D5100Exception(HardwareError.Transport,
                        "Long exposure timed out during readout [" + FormatStatus(st) + "]", st);
                }
            }
        }

        public Dictionary<string, object> ProbeClock(bool sendHeartbeat) {
            var d = new Dictionary<string, object>();
            d["host_ms"] = NowMs();
            d["mock"] = g_mockMode;
            if (!IsOpen) {
                d["ok"] = false;
                d["error"] = "Camera is not open";
                return d;
            }
            if (g_mockMode) {
                long now = NowMs();
                d["ok"] = true;
                d["cam_clock_ok"] = true;
                d["cam_clock"] = (uint)now;
                d["pause_ts_ok"] = true;
                d["pause_ts"] = 0U;
                d["lv_hold_ok"] = true;
                d["lv_hold_raw"] = 29995;
                d["status"] = LastStatus ?? new uint[] { 1, 0, 5, 1, 0, 0, 0x01E0, 30000 };
                return d;
            }
            uint[] st = sendHeartbeat ? ExecReliable(5, 0, 0, 0) : ReadStatusWords();
            uint camClock, pauseTs;
            bool clkOk = TryReadBe32(CAM_CLOCK_ADDR, out camClock);
            bool ptsOk = TryReadBe32(CAM_PAUSE_TS_ADDR, out pauseTs);
            bool lvOk = false;
            int lvRaw = 0;
            try {
                var lvb = MemRead(cam, LV_HOLD_ADDR, 2);
                if (lvb.Length == 2) { lvRaw = Big16(lvb, 0); lvOk = true; }
            } catch { }
            d["host_ms"] = NowMs();
            d["ok"] = clkOk || lvOk;
            d["cam_clock_ok"] = clkOk;
            d["cam_clock"] = camClock;
            d["pause_ts_ok"] = ptsOk;
            d["pause_ts"] = pauseTs;
            d["lv_hold_ok"] = lvOk;
            d["lv_hold_raw"] = lvRaw;
            d["status"] = st;
            d["status_text"] = FormatStatus(st);
            return d;
        }

        public bool Open() {
            if (IsOpen) return true;
            LastError = null;
            seqKnown = false;
            lastSeq = 0;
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

                uint gain = GainToApgc(g_main.Gain);
                uint[] st = ExecMbox(1, 1, gain, gain);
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

        public ushort[] ReadMainFrame(int startX, int startY, int numX, int numY, int bin, Func<bool> abort = null) {
            if (abort != null && abort()) throw new D5100Exception(HardwareError.Cancelled, "Download cancelled");
            if (g_mockMode) {
                if (numX == MAIN_WIDTH && numY == MAIN_HEIGHT) {
                    // Brief chunked pacing in mock mode so download cancellation is testable.
                    for (int c = 0; c < 10; c++) {
                        if (abort != null && abort()) throw new D5100Exception(HardwareError.Cancelled, "Download cancelled");
                        g_hwWake.WaitOne(15);
                    }
                }
                return MakeMockFrame(numX, numY, g_main.LastDurationSec);
            }
            int rawRowStart = startY * bin;
            int rawRowCount = numY * bin;
            if (rawRowStart + rawRowCount > MAIN_HEIGHT) rawRowCount = MAIN_HEIGHT - rawRowStart;
            byte[] raw = MemRead(cam, MAIN_BUF + (uint)(MAIN_ROW0 + rawRowStart) * RAW_STRIDE16,
                                 (uint)rawRowCount * RAW_STRIDE16, abort);
            if (abort != null && abort()) throw new D5100Exception(HardwareError.Cancelled, "Download cancelled");
            var dst = new ushort[numX * numY];
            if (bin == 1) {
                for (int y = 0; y < numY; y++) {
                    int rowOff = y * (int)RAW_STRIDE16;
                    int dstOff = y * numX;
                    for (int x = 0; x < numX; x++) {
                        int sx = MAIN_COL0 + startX + x;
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
                        int sx = MAIN_COL0 + (startX + x) * bin;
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

        static ushort[] MakeMockFrame(int w, int h, double durSec) {
            var buf = new ushort[w * h];
            int bg = (int)Math.Min(12000, 400 + durSec * 250);
            uint rng = (uint)(NowMs() ^ 0x12345678L);
            for (int i = 0; i < buf.Length; i++) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                int v = bg + (int)(rng & 31) - 16;
                buf[i] = (ushort)Math.Max(0, Math.Min(15800, v));
            }
            // Inject three synthetic Gaussian stars for imaging and autofocus tests.
            int[,] stars = { { w / 2, h / 2, 14500 }, { w / 3, h / 3, 9800 }, { 2 * w / 3, 2 * h / 3, 12200 } };
            for (int k = 0; k < 3; k++) {
                int cx = stars[k, 0], cy = stars[k, 1], amp = stars[k, 2];
                for (int dy = -6; dy <= 6; dy++) {
                    int y = cy + dy; if (y < 0 || y >= h) continue;
                    for (int dx = -6; dx <= 6; dx++) {
                        int x = cx + dx; if (x < 0 || x >= w) continue;
                        int add = (int)(amp * Math.Exp(-(dx * dx + dy * dy) / 6.0));
                        int nv = buf[y * w + x] + add;
                        buf[y * w + x] = (ushort)Math.Min(15800, nv);
                    }
                }
            }
            return buf;
        }
    }

    class ProbeRequest {
        public bool SendHeartbeat;
        public Dictionary<string, object> Result;
        public string Error;
        public readonly ManualResetEventSlim Done = new ManualResetEventSlim(false);
    }

    // ---- Background STA Hardware Scheduler ----
    static D5100Hardware g_hw;
    static readonly AutoResetEvent g_hwWake = new AutoResetEvent(false);
    static readonly ManualResetEventSlim g_hwConnDone = new ManualResetEventSlim(true);
    static readonly object g_probeLock = new object();
    static ProbeRequest g_probeReq = null;
    static volatile bool g_wantHwOpen = false;
    static volatile bool g_hwOpenResult = false;

    static Dictionary<string, object> RunProbeOnSta(bool sendHeartbeat) {
        var req = new ProbeRequest { SendHeartbeat = sendHeartbeat };
        lock (g_probeLock) {
            if (g_probeReq != null) return new Dictionary<string, object> { { "ok", false }, { "error", "Probe busy" } };
            g_probeReq = req;
        }
        g_hwWake.Set();
        if (!req.Done.Wait(10000)) {
            lock (g_probeLock) { if (g_probeReq == req) g_probeReq = null; }
            return new Dictionary<string, object> { { "ok", false }, { "error", "Probe timed out (camera busy)" } };
        }
        if (req.Error != null) return new Dictionary<string, object> { { "ok", false }, { "error", req.Error } };
        return req.Result;
    }

    // Only this STA thread accesses WPD. No heartbeat or second exposure can
    // interleave with the arm/poll sequence, including during shutdown.
    static void HardwareLoop() {
        long lastHbMs = NowMs();
        var main = g_main;
        while (g_running) {
            if (g_wantHwOpen != g_hw.IsOpen) {
                if (g_wantHwOpen) {
                    g_hwOpenResult = g_hw.Open();
                    if (!g_hwOpenResult) g_wantHwOpen = false;
                } else {
                    g_hw.Close();
                }
                lastHbMs = NowMs();
                g_hwConnDone.Set();
                continue;
            }

            ProbeRequest probe = null;
            lock (g_probeLock) { probe = g_probeReq; g_probeReq = null; }
            if (probe != null) {
                try {
                    probe.Result = g_hw.ProbeClock(probe.SendHeartbeat);
                    if (probe.SendHeartbeat) lastHbMs = NowMs();
                } catch (Exception ex) {
                    probe.Error = ex.Message;
                } finally {
                    probe.Done.Set();
                }
                continue;
            }

            if (!g_hw.IsOpen) { g_hwWake.WaitOne(50); continue; }
            try {
                bool pending;
                double seconds;
                uint packet, gain, holdMs;
                lock (main.Sync) {
                    pending = main.ReqPending;
                    main.ReqPending = false;
                    if (main.AbortReq) {
                        main.State = STATE_IDLE;
                        Monitor.PulseAll(main.Sync);
                        main.AbortReq = false;
                        pending = false;
                    }
                    if (pending) {
                        packet = ShutterPacket(main.ReqDurationSec, out seconds, out holdMs);
                        gain = GainToApgc(main.CaptureGain);
                        main.LastStartUtc = DateTime.UtcNow;
                        main.LastDurationSec = seconds;
                        main.ExpStartMs = NowMs();
                        main.ExpEndMs = main.ExpStartMs + (long)Math.Round(seconds * 1000);
                    } else {
                        packet = gain = holdMs = 0;
                        seconds = 0;
                    }
                }
                if (!pending) {
                    if (!g_mockMode && !g_enableProbe && NowMs() - lastHbMs >= IDLE_HEARTBEAT_MS) {
                        g_hw.ExecReliable(5, 0, 0, 0);
                        lastHbMs = NowMs();
                    }
                    g_hwWake.WaitOne(50);
                    continue;
                }

                Log(String.Format("[main] Exposure START dur={0:F6}s gain={1} SHR={2} SVR={3} hold={4}ms",
                    seconds, main.CaptureGain, SensorWord(packet & 65535), SensorWord(packet >> 16), holdMs));
                ushort[] frame = null;
                bool exposureCompleted = false;
                SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
                try {
                    if (g_mockMode) {
                        while (g_running && g_wantHwOpen && !main.AbortReq && NowMs() < main.ExpEndMs)
                            g_hwWake.WaitOne((int)Math.Max(1, Math.Min(50, main.ExpEndMs - NowMs())));
                        exposureCompleted = g_running && g_wantHwOpen && !main.AbortReq;
                    } else {
                        exposureCompleted = g_hw.Integrate(packet, gain, seconds, holdMs);
                    }
                    if (exposureCompleted && !main.AbortReq && g_running && g_wantHwOpen) {
                        lock (main.Sync) { main.State = STATE_DOWNLOAD; }
                        frame = g_hw.ReadMainFrame(main.CaptureStartX, main.CaptureStartY,
                                                   main.CaptureNumX, main.CaptureNumY, main.CaptureBin,
                                                   () => main.AbortReq || !g_running || !g_wantHwOpen);
                    }
                } catch (D5100Exception dex) {
                    if (dex.Kind == HardwareError.Cancelled) {
                        frame = null;
                    } else if (dex.Kind == HardwareError.MissedFrame || dex.Kind == HardwareError.ArmMissed) {
                        // Camera is cleanly idle; keep session connected instead of closing hardware.
                        Log("[main] Recoverable exposure error (staying connected): " + dex.Message);
                        g_hw.LastError = dex.Message;
                        frame = null;
                    } else {
                        throw;
                    }
                } finally {
                    SetThreadExecutionState(ES_CONTINUOUS);
                }
                lastHbMs = NowMs();
                lock (main.Sync) {
                    main.State = STATE_IDLE;
                    Monitor.PulseAll(main.Sync);
                    main.ImageReady = frame != null && !main.AbortReq && main.Connected;
                    main.AbortReq = false;
                    if (!main.ImageReady) { Log("[main] Frame discarded."); continue; }
                    main.FrameData = frame;
                    main.FrameW = main.CaptureNumX;
                    main.FrameH = main.CaptureNumY;
                }
                Log(String.Format("[main] Exposure DONE {0}x{1} 14-bit", main.FrameW, main.FrameH));
            } catch (Exception e) {
                Log("[hw] Fatal transport error: " + e.Message);
                lock (main.Sync) {
                    main.ReqPending = main.ImageReady = main.Connected = false;
                    main.State = STATE_IDLE;
                    Monitor.PulseAll(main.Sync);
                }
                g_wantHwOpen = false;
                g_hw.Close();
                g_hwConnDone.Set();
            }
        }
        if (g_hw.IsOpen) g_hw.Close();
    }

    static bool EnsureHardwareState(bool needOpen) {
        if (needOpen == g_hw.IsOpen) return needOpen == g_wantHwOpen;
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
                            + "<h2>VirtualCMOS D5100 — Full-Frame 14-bit Alpaca Server</h2>"
                            + "<p><b>Hardware:</b> Nikon D5100 (Sony IMX071, v1.01b) &nbsp;|&nbsp; <b>State:</b> {0} &nbsp;|&nbsp; <b>Temp:</b> {1:F1} &deg;C</p>"
                            + "<ul><li><b>camera/0:</b> {2} ({3}x{4}, RGGB, MaxADU={5}) — Connected={6}</li></ul>"
                            + "<p>Mode: {7}. Configure gain and ROI in your capture client.</p></body></html>",
                            g_hw.IsOpen ? "Active (14-bit MODE 0 + SHR/SVR)" : "Standby",
                            g_main.CcdTempC,
                            g_main.Name, g_main.Width, g_main.Height, g_main.MaxAdu, g_main.Connected,
                            g_mockMode ? "Mock" : "Live USB");
                        SendHttp(ns, 200, "text/html; charset=utf-8", Encoding.UTF8.GetBytes(html));
                        return;
                    }

                    // ---- Stage 0 Read-Only Clock / LV Probe (enabled only with --enable-probe) ----
                    if (g_enableProbe && method == "GET" && path == "/debug/probe") {
                        string hbVal;
                        bool sendHb = p.TryGetValue("heartbeat", out hbVal) &&
                                      (hbVal.Equals("true", StringComparison.OrdinalIgnoreCase) || hbVal == "1");
                        var result = RunProbeOnSta(sendHb);
                        var js = new JavaScriptSerializer();
                        SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(js.Serialize(result)));
                        return;
                    }

                    // ---- Management API ----
                    if (path == "/management/apiversions") {
                        SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonVal(new int[] { 1 }, cliTx, srvTx)));
                        return;
                    }
                    if (path == "/management/v1/description") {
                        var desc = new { ServerName = "VirtualCMOS D5100", Manufacturer = "VirtualCMOS Project", ManufacturerVersion = "1.3.0", Location = "Local USB" };
                        SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonVal(desc, cliTx, srvTx)));
                        return;
                    }
                    if (path == "/management/v1/configureddevices") {
                        var devs = new object[] {
                            new { DeviceName = g_main.Name, DeviceType = "Camera", DeviceNumber = 0, UniqueID = g_main.UniqueId }
                        };
                        SendHttp(ns, 200, "application/json", Encoding.UTF8.GetBytes(JsonVal(devs, cliTx, srvTx)));
                        return;
                    }

                    // ---- Camera Device API: /api/v1/camera/0/{action} ----
                    string[] segs = path.Trim('/').Split('/');
                    if (segs.Length != 5 || segs[0] != "api" || segs[1] != "v1" || segs[2] != "camera") {
                        SendHttp(ns, 404, "text/plain", Encoding.UTF8.GetBytes("Not found: " + path));
                        return;
                    }
                    int devNum;
                    if (!int.TryParse(segs[3], out devNum) || devNum != 0) {
                        SendHttp(ns, 400, "text/plain", Encoding.UTF8.GetBytes("Invalid camera device number"));
                        return;
                    }
                    CameraState cam = g_main;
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
                case "description":      return JsonVal("Nikon D5100 Sony IMX071 Full-Frame Native 14-bit VirtualCMOS", cliTx, srvTx);
                case "driverinfo":       return JsonVal("VirtualCMOS D5100 Native 14-bit MODE 0 + SHR/SVR Alpaca Server", cliTx, srvTx);
                case "driverversion":    return JsonVal("1.3.0", cliTx, srvTx);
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
                    if (!g_wantHwOpen && g_hw.IsOpen)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_OP, "Waiting for the previous exposure and camera cleanup");
                    if (!EnsureHardwareState(true)) return JsonNoVal(cliTx, srvTx, ERR_DRIVER, "D5100 open failed: " + g_hw.LastError);
                    lock (c.Sync) { if (!c.Connected) { c.State = STATE_IDLE; c.AbortReq = false; } c.Connected = true; }
                    Log("[alpaca] camera/0 CONNECTED");
                } else {
                    lock (c.Sync) { c.Connected = false; c.ReqPending = false; c.AbortReq = true; }
                    Log("[alpaca] camera/0 DISCONNECTED");
                    if (!EnsureHardwareState(false)) return JsonNoVal(cliTx, srvTx, ERR_DRIVER, "D5100 close timed out");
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
                case "sensortype":           return JsonVal(2, cliTx, srvTx);
                case "sensorname":           return JsonVal("Sony IMX071 (14-bit Main)", cliTx, srvTx);
                case "bayeroffsetx":         return JsonVal(0, cliTx, srvTx);
                case "bayeroffsety":         return JsonVal(0, cliTx, srvTx);
                case "maxadu":               return JsonVal(c.MaxAdu, cliTx, srvTx);
                case "fullwellcapacity":     return JsonVal(48000.0, cliTx, srvTx);
                case "electronsperadu":      return JsonVal(Math.Round(2.93 / Math.Pow(2.0, c.Gain / 60.0), 3), cliTx, srvTx);
                case "exposuremin":          return JsonVal(c.MinExpSec, cliTx, srvTx);
                case "exposuremax":          return JsonVal(c.MaxExpSec, cliTx, srvTx);
                case "exposureresolution":   return JsonVal(LINE_US / 1000000.0, cliTx, srvTx);
                case "canabortexposure":     return JsonVal(true, cliTx, srvTx);
                case "canstopexposure":      return JsonVal(false, cliTx, srvTx);
                case "canasymmetricbin":     return JsonVal(false, cliTx, srvTx);
                case "canfastreadout":       return JsonVal(false, cliTx, srvTx);
                case "cangetcoolerpower":    return JsonVal(false, cliTx, srvTx);
                case "canpulseguide":        return JsonVal(false, cliTx, srvTx);
                case "cansetccdtemperature": return JsonVal(false, cliTx, srvTx);
                case "hasshutter":           return JsonVal(false, cliTx, srvTx);
                case "ispulseguiding":       return JsonVal(false, cliTx, srvTx);
                case "cooleron":             return JsonVal(false, cliTx, srvTx);
                case "ccdtemperature":       return JsonVal(c.CcdTempC, cliTx, srvTx);
                case "maxbinx":              return JsonVal(2, cliTx, srvTx);
                case "maxbiny":              return JsonVal(2, cliTx, srvTx);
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
                    if (!p.TryGetValue(bk, out s) || !int.TryParse(s, out iv) || iv < 1 || iv > 2)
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
                    if (!p.TryGetValue("Duration", out ds) || !double.TryParse(ds, NumberStyles.Float, CultureInfo.InvariantCulture, out dur) || double.IsNaN(dur) || double.IsInfinity(dur) || dur < 0.0)
                        return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Invalid Duration");
                    if (p.TryGetValue("Light", out ls)) bool.TryParse(ls, out light);
                    if (dur < c.MinExpSec) dur = c.MinExpSec;
                    if (dur > c.MaxExpSec) return JsonNoVal(cliTx, srvTx, ERR_INV_VAL, "Duration exceeds ExposureMax");
                    lock (c.Sync) {
                        if (!c.Connected) return JsonNoVal(cliTx, srvTx, ERR_NOT_CONN, "Camera not connected");
                        if (c.State != STATE_IDLE || c.ReqPending)
                            return JsonNoVal(cliTx, srvTx, ERR_INV_OP, "Exposure already in progress");
                        int maxW = c.Width / c.BinX, maxH = c.Height / c.BinY;
                        int sx = Math.Max(0, Math.Min(c.StartX, maxW - 1));
                        int sy = Math.Max(0, Math.Min(c.StartY, maxH - 1));
                        int nx = Math.Max(1, Math.Min(c.NumX, maxW - sx));
                        int ny = Math.Max(1, Math.Min(c.NumY, maxH - sy));
                        c.CaptureStartX = sx; c.CaptureStartY = sy; c.CaptureNumX = nx; c.CaptureNumY = ny; c.CaptureBin = c.BinX;
                        c.ReqDurationSec = dur;
                        c.CaptureGain = c.Gain;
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
                    lock (c.Sync) {
                        if (c.State == STATE_IDLE) return JsonNoVal(cliTx, srvTx);
                        c.AbortReq = true;
                        c.ReqPending = false;
                        Log("[main] Cancel requested.");
                        g_hwWake.Set();
                        // Return success only after the worker can accept the next frame.
                        if (!Monitor.Wait(c.Sync, 5000) || c.State != STATE_IDLE || !c.Connected)
                            return JsonNoVal(cliTx, srvTx, ERR_DRIVER, "Camera did not return to idle after abort");
                    }
                    return JsonNoVal(cliTx, srvTx);
                default:
                    return JsonNoVal(cliTx, srvTx, ERR_NOT_IMPL, "Method/Property not implemented: " + act);
            }
        }
        return JsonNoVal(cliTx, srvTx, ERR_NOT_IMPL, "Unsupported HTTP method");
    }

    static int RunSelfTest(string goldenPath) {
        if (!File.Exists(goldenPath)) {
            Console.Error.WriteLine("Golden table not found: " + goldenPath);
            return 1;
        }
        var js = new JavaScriptSerializer();
        var root = (Dictionary<string, object>)js.DeserializeObject(File.ReadAllText(goldenPath));
        var cases = (object[])root["cases"];
        int checkedCount = 0;
        foreach (object item in cases) {
            var c = (Dictionary<string, object>)item;
            double req = Convert.ToDouble(c["requested"], CultureInfo.InvariantCulture);
            bool valid = Convert.ToBoolean(c["valid"], CultureInfo.InvariantCulture);
            uint expPkt = Convert.ToUInt32(c["packet"], CultureInfo.InvariantCulture);
            uint expHold = Convert.ToUInt32(c["hold_ms"], CultureInfo.InvariantCulture);
            double expSec = Convert.ToDouble(c["seconds"], CultureInfo.InvariantCulture);

            if (!valid) {
                bool threw = false;
                try {
                    double sec; uint hold;
                    ShutterPacket(req, out sec, out hold);
                } catch (ArgumentOutOfRangeException) {
                    threw = true;
                }
                if (!threw) {
                    Console.Error.WriteLine("FAIL: expected ArgumentOutOfRangeException for req=" + req);
                    return 1;
                }
            } else {
                double sec; uint hold;
                uint pkt = ShutterPacket(req, out sec, out hold);
                if (pkt != expPkt || hold != expHold || Math.Abs(sec - expSec) > 1e-9) {
                    Console.Error.WriteLine(String.Format(
                        "FAIL req={0}: got (pkt=0x{1:X8} hold={2} sec={3:F9}) != exp (pkt=0x{4:X8} hold={5} sec={6:F9})",
                        req, pkt, hold, sec, expPkt, expHold, expSec));
                    return 1;
                }
            }
            checkedCount++;
        }
        for (int ms = 400; ms <= 3600000; ms += 37) {
            double sec; uint hold;
            uint pkt = ShutterPacket(ms / 1000.0, out sec, out hold);
            uint svr = SensorWord(pkt >> 16);
            uint shr = SensorWord(pkt & 65535U);
            if (svr != 2U || shr < 1U || shr > 1000U || Math.Abs(sec * 1000.0 - ms) > (LINE_US / 2000.0 + 0.001)) {
                Console.Error.WriteLine("FAIL dense invariant at ms=" + ms);
                return 1;
            }
        }
        Console.WriteLine(String.Format("[PASS] C# ShutterPacket verified against {0} golden cases + dense sweep", checkedCount));
        return 0;
    }

    public static int Main(string[] args) {
        string exeDir = Path.GetDirectoryName(typeof(VirtualCmosAlpaca).Assembly.Location);
        g_payloadPath = Path.Combine(exeDir, "vcmos_d5100_main_raw14.bin");
        for (int i = 0; i < args.Length; i++) {
            if (args[i] == "--selftest") {
                string golden = (i + 1 < args.Length && !args[i + 1].StartsWith("--"))
                    ? args[++i]
                    : Path.GetFullPath(Path.Combine(exeDir, "..", "..", "tests", "shutter_golden.json"));
                return RunSelfTest(golden);
            }
            if (args[i] == "--port" && i + 1 < args.Length) int.TryParse(args[++i], out g_port);
            else if (args[i] == "--bind" && i + 1 < args.Length) g_bindIp = args[++i];
            else if (args[i] == "--payload" && i + 1 < args.Length) g_payloadPath = args[++i];
            else if (args[i] == "--mock") g_mockMode = true;
            else if (args[i] == "--enable-probe") g_enableProbe = true;
        }

        if (!g_mockMode && !File.Exists(g_payloadPath)) {
            Console.Error.WriteLine("Payload not found: " + g_payloadPath);
            return 1;
        }

        TcpListener listener;
        try {
            g_hw = new D5100Hardware(g_payloadPath);
            listener = new TcpListener(IPAddress.Parse(g_bindIp), g_port);
            listener.Start();
        } catch (Exception ex) {
            Console.Error.WriteLine("Cannot start D5100 server: " + ex.Message);
            return 1;
        }

        var hwThread = new Thread(HardwareLoop) { Name = "D5100-STA-HW", IsBackground = false };
        hwThread.SetApartmentState(ApartmentState.STA);
        hwThread.Start();

        var discThread = new Thread(DiscoveryLoop) { Name = "Alpaca-UDP", IsBackground = true };
        discThread.Start();

        Log(String.Format("[alpaca] VirtualCMOS D5100 Server listening on http://{0}:{1} (mock={2})",
            g_bindIp, g_port, g_mockMode));
        Log("[alpaca]   camera/0: " + g_main.Name + " (" + g_main.Width + "x" + g_main.Height + ")");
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
        hwThread.Join();
        Log("[alpaca] Exited cleanly.");
        return 0;
    }
}
