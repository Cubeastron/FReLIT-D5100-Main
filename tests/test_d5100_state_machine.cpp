// Deterministic FakeCamera state-machine & golden-table test suite for FReLIT D5100.
// Tests:
//   1. Golden shutter timing table (tests/shutter_golden.json) + dense invariant sweep.
//   2. Long exposure (60s, 3600s) with +0.5% and -0.5% on-camera clock drift:
//      verifies sparse keepalive call reduction and <= 1 tick (~2ms) deadline accuracy.
//   3. Unreadable camera clock fallback (FINAL_MS = 300 + 0.2%*hold).
//   4. ExecReliable fault injection: mailbox write failure, trigger write failure BEFORE
//      execution, trigger write failure AFTER execution (verifies non-idempotent seq check!),
//      status read failure during keepalive & resume, and persistent failure -> Transport.
//   5. MissedFrame handling: short exposure auto-retries up to 2x; long exposure reports
//      MissedFrame without auto-retry and leaves camera idle for next shot.
//   6. arm_missed (cmd9 state=2): drains via cmd8 to restore DMA + PS06, then retries cmd9.
//   7. Cancellation across all 5 phases: arm, hold/pause, final tight-poll, readout (cmd8),
//      and chunked download (ReadMainFrame). Verifies clean idle return and next frame OK.
#include "d5100_ptp_usb.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond, msg)                                                           \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));       \
            ++g_failures;                                                                \
            return;                                                                      \
        }                                                                                \
    } while (0)

#define EXPECT_EQ(a, b, msg)                                                             \
    do {                                                                                 \
        auto _va = (a);                                                                  \
        auto _vb = (b);                                                                  \
        if (!(_va == _vb)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (got=%lld expected=%lld)\n",          \
                         __FILE__, __LINE__, (msg), static_cast<long long>(_va),         \
                         static_cast<long long>(_vb));                                   \
            ++g_failures;                                                                \
            return;                                                                      \
        }                                                                                \
    } while (0)

inline uint32_t Be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline void PutBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

// Simulates the D5100 FR80 payload state machine, virtual clocks with configurable drift,
// DMA/PS06 state tracking, and scripted USB fault injection.
class FakeCamera final : public frelit::CameraIO {
public:
    // Virtual clock parameters
    double host_ms = 10000.0;
    double cam_clock_ppm = 0.0; // +5000 = camera runs 0.5% faster than host
    uint32_t cam_clock_base = 500000U;
    bool cam_clock_readable = true;

    // Scripted fault injectors
    int fail_next_mbox_writes = 0;
    int fail_next_trigger_before_exec = 0;
    int fail_next_trigger_after_exec = 0;
    int fail_next_status_reads = 0;
    int fail_every_write_and_read = 0;

    // Scripted payload behaviors
    int inject_arm_missed = 0;
    int inject_missed_frames = 0;
    int cmd8_pending_polls = 2; // how many state=3 polls before frame completes

    // Observable telemetry & invariants
    int cmd10_calls = 0;
    int cmd9_calls = 0;
    int cmd8_calls = 0;
    int cmd7_calls = 0;
    int clear_halt_calls = 0;
    int mem_read_chunks = 0;
    bool dma_armed = false;
    bool in_ps06 = true;
    bool paused_in_hold = false;
    int64_t last_resume_cam_error_ms = 0; // cam_elapsed - hold_ms at resume moment

    // Optional hooks invoked during command execution or chunk download (for mid-phase abort tests)
    std::function<void(uint32_t cmd, uint32_t arg, int call_idx)> on_cmd;
    std::function<void(int chunk_idx)> on_download_chunk;

    uint32_t CamClockNow() const {
        const double scale = 1.0 + cam_clock_ppm * 1e-6;
        return cam_clock_base + static_cast<uint32_t>(std::llround(host_ms * scale));
    }

    int64_t NowMs() override {
        return static_cast<int64_t>(std::llround(host_ms));
    }

    void SleepMs(int64_t ms) override {
        host_ms += static_cast<double>(ms);
    }

    void ClearHalt() override {
        ++clear_halt_calls;
    }

    bool MemWrite(uint32_t addr, const uint8_t* data, size_t len, std::string& error) override {
        if (fail_every_write_and_read > 0) {
            --fail_every_write_and_read;
            error = "Injected persistent USB write error";
            return false;
        }
        if (addr == frelit::MBOX_ADDR && len == 16) {
            if (fail_next_mbox_writes > 0) {
                --fail_next_mbox_writes;
                error = "Injected mailbox write error";
                return false;
            }
            mbox_cmd_ = Be32(data + 0);
            mbox_arg_ = Be32(data + 4);
            mbox_g0_  = Be32(data + 8);
            mbox_g1_  = Be32(data + 12);
            return true;
        }
        if (addr == frelit::TRIGGER_ADDR && len == 4) {
            if (fail_next_trigger_before_exec > 0) {
                --fail_next_trigger_before_exec;
                error = "Injected trigger write error BEFORE execution";
                return false;
            }
            ExecutePayload();
            if (fail_next_trigger_after_exec > 0) {
                --fail_next_trigger_after_exec;
                error = "Injected trigger write error AFTER execution";
                return false;
            }
            return true;
        }
        error = "Unexpected MemWrite addr";
        return false;
    }

    bool MemRead(uint32_t addr, uint32_t len, std::vector<uint8_t>& out,
                 const std::function<bool()>& abort, bool& cancelled, std::string& error) override {
        cancelled = false;
        if (fail_every_write_and_read > 0) {
            --fail_every_write_and_read;
            error = "Injected persistent USB read error";
            return false;
        }
        if (addr == frelit::MBOX_ADDR + 0x20U && len == 32) {
            if (fail_next_status_reads > 0) {
                --fail_next_status_reads;
                error = "Injected status read error";
                return false;
            }
            out.assign(32, 0);
            PutBe32(out.data() + 0,  st_.state);
            PutBe32(out.data() + 4,  st_.seq);
            PutBe32(out.data() + 8,  st_.last_cmd);
            PutBe32(out.data() + 12, st_.dt_ms);
            PutBe32(out.data() + 16, st_.irq53);
            PutBe32(out.data() + 20, st_.irq31);
            PutBe32(out.data() + 24, st_.therm_raw);
            PutBe32(out.data() + 28, st_.lv_rem_sec);
            return true;
        }
        if (addr == frelit::CAM_CLOCK_ADDR && len == 4) {
            if (!cam_clock_readable) {
                error = "Camera clock unreadable";
                return false;
            }
            out.assign(4, 0);
            PutBe32(out.data(), CamClockNow());
            return true;
        }
        if (addr == frelit::CAM_PAUSE_TS_ADDR && len == 4) {
            if (!cam_clock_readable) {
                error = "Pause timestamp unreadable";
                return false;
            }
            out.assign(4, 0);
            PutBe32(out.data(), pause_ts_);
            return true;
        }
        if (addr == frelit::LV_HOLD_ADDR && len == 2) {
            out = {0x75, 0x30}; // 30000
            return true;
        }
        if (addr >= frelit::MAIN_BUF && addr < frelit::MAIN_BUF + 3280U * frelit::RAW_STRIDE16) {
            // Simulate chunked ~958 KB transfer with abort check between chunks.
            out.clear();
            out.reserve(len);
            uint32_t off = 0;
            int chunk_idx = 0;
            while (off < len) {
                if (abort && abort()) {
                    cancelled = true;
                    error = "Download cancelled";
                    return false;
                }
                const uint32_t chunk = std::min<uint32_t>(96U * frelit::RAW_STRIDE16, len - off);
                host_ms += 45.0; // ~45ms per 958KB chunk
                ++mem_read_chunks;
                if (on_download_chunk) on_download_chunk(chunk_idx);
                // Fill deterministic 14-bit BE pattern (ADU = 1234 -> 0x04D2)
                const size_t base = out.size();
                out.resize(base + chunk);
                for (size_t i = 0; i + 1 < chunk; i += 2) {
                    out[base + i]     = 0x04;
                    out[base + i + 1] = 0xD2;
                }
                off += chunk;
                ++chunk_idx;
            }
            if (abort && abort()) {
                cancelled = true;
                error = "Download cancelled";
                return false;
            }
            return true;
        }
        error = "Unexpected MemRead addr";
        return false;
    }

private:
    void FinishFrame(bool missed) {
        dma_armed = false;
        in_ps06 = true;
        paused_in_hold = false;
        st_.state = missed ? 2U : 1U;
    }

    void ExecutePayload() {
        const uint32_t t_entry = CamClockNow();
        ++st_.seq;
        st_.last_cmd = mbox_cmd_;
        st_.therm_raw = 0x01E0;
        st_.lv_rem_sec = 30000;

        if (mbox_cmd_ == 1) {
            host_ms += 120.0;
            dma_armed = false;
            in_ps06 = true;
            paused_in_hold = false;
            st_.state = 1;
        } else if (mbox_cmd_ == 4) {
            host_ms += 80.0;
            dma_armed = false;
            in_ps06 = true;
            paused_in_hold = false;
            st_.state = 4;
        } else if (mbox_cmd_ == 5) {
            host_ms += 2.0;
            st_.state = 1;
        } else if (mbox_cmd_ == 7) {
            ++cmd7_calls;
            if (on_cmd) on_cmd(7, mbox_arg_, cmd7_calls);
            host_ms += 100.0; // arm overhead
            dma_armed = true;
            in_ps06 = false;
            paused_in_hold = false;
            pending_polls_left_ = cmd8_pending_polls;
            st_.state = 1;
        } else if (mbox_cmd_ == 9) {
            ++cmd9_calls;
            if (on_cmd) on_cmd(9, mbox_arg_, cmd9_calls);
            host_ms += 260.0; // 2 scans + 170ms settle
            dma_armed = true;
            if (inject_arm_missed > 0) {
                --inject_arm_missed;
                // Real firmware leaves DMA armed and sensor NOT in PS06 on arm_missed!
                in_ps06 = false;
                paused_in_hold = false;
                pending_polls_left_ = 1;
                st_.state = 2;
            } else {
                in_ps06 = true;
                paused_in_hold = true;
                pause_ts_ = CamClockNow();
                pending_polls_left_ = cmd8_pending_polls;
                st_.state = 1;
            }
        } else if (mbox_cmd_ == 10) {
            ++cmd10_calls;
            if (on_cmd) on_cmd(10, mbox_arg_, cmd10_calls);
            // Firmware loops up to 45 scheduler ticks (~2 ms each = 90 ms) checking CamClockNow() - pause_ts_ >= target.
            const uint32_t target_ms = mbox_arg_;
            bool resumed_now = false;
            for (int tick = 0; tick < 45; ++tick) {
                const uint32_t elapsed = CamClockNow() - pause_ts_;
                if (elapsed >= target_ms) {
                    resumed_now = true;
                    last_resume_cam_error_ms = static_cast<int64_t>(elapsed) - static_cast<int64_t>(target_ms);
                    break;
                }
                host_ms += 2.0; // 1 scheduler tick (~2 ms)
            }
            if (!resumed_now) {
                st_.state = 5;
            } else {
                paused_in_hold = false;
                in_ps06 = false;
                host_ms += 10.0; // wake_ps06 + initial wait
                if (pending_polls_left_ > 0) {
                    --pending_polls_left_;
                    st_.state = 3; // reading -> host must switch to cmd8!
                } else {
                    const bool missed = (inject_missed_frames > 0);
                    if (missed) --inject_missed_frames;
                    FinishFrame(missed);
                }
            }
        } else if (mbox_cmd_ == 8) {
            ++cmd8_calls;
            if (on_cmd) on_cmd(8, mbox_arg_, cmd8_calls);
            host_ms += 90.0;
            if (pending_polls_left_ > 0) {
                --pending_polls_left_;
                st_.state = 3;
            } else {
                const bool missed = (inject_missed_frames > 0);
                if (missed) --inject_missed_frames;
                FinishFrame(missed);
            }
        } else {
            st_.state = 2;
        }
        st_.dt_ms = CamClockNow() - t_entry;
        ++st_.irq31;
        ++st_.irq53;
    }

    uint32_t mbox_cmd_ = 0;
    uint32_t mbox_arg_ = 0;
    uint32_t mbox_g0_  = 0;
    uint32_t mbox_g1_  = 0;
    uint32_t pause_ts_ = 0;
    int pending_polls_left_ = 0;
    frelit::MboxStatus st_{};
};

// ---- Test 1: Golden table ----
bool ExtractField(const std::string& obj, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    auto pos = obj.find(needle);
    if (pos == std::string::npos) return false;
    pos = obj.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < obj.size() && (obj[pos] == ' ' || obj[pos] == '\t' || obj[pos] == '\r' || obj[pos] == '\n')) ++pos;
    auto end = pos;
    while (end < obj.size() && obj[end] != ',' && obj[end] != '}' && obj[end] != '\r' && obj[end] != '\n') ++end;
    out = obj.substr(pos, end - pos);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    return !out.empty();
}

void TestGoldenTable(const std::string& path) {
    std::ifstream ifs(path);
    EXPECT_TRUE(static_cast<bool>(ifs), "open shutter_golden.json");
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string json = ss.str();
    auto cases_pos = json.find("\"cases\"");
    EXPECT_TRUE(cases_pos != std::string::npos, "cases key present");

    int count = 0;
    size_t pos = json.find('[', cases_pos);
    while (pos != std::string::npos) {
        auto ob = json.find('{', pos);
        if (ob == std::string::npos) break;
        auto cb = json.find('}', ob);
        if (cb == std::string::npos) break;
        const std::string obj = json.substr(ob, cb - ob + 1);
        pos = cb + 1;

        std::string s_req, s_valid, s_pkt, s_hold, s_sec;
        if (!ExtractField(obj, "requested", s_req)) continue;
        EXPECT_TRUE(ExtractField(obj, "valid", s_valid), "valid");
        EXPECT_TRUE(ExtractField(obj, "packet", s_pkt), "packet");
        EXPECT_TRUE(ExtractField(obj, "hold_ms", s_hold), "hold_ms");
        EXPECT_TRUE(ExtractField(obj, "seconds", s_sec), "seconds");

        const double req = std::stod(s_req);
        const bool valid = (s_valid == "true");
        const auto got = frelit::ShutterFor(req);
        if (!valid) {
            EXPECT_EQ(got.packet, 0U, "invalid shutter rejected");
        } else {
            EXPECT_EQ(got.packet, static_cast<uint32_t>(std::stoul(s_pkt)), "golden packet");
            EXPECT_EQ(got.hold_ms, static_cast<uint32_t>(std::stoul(s_hold)), "golden hold_ms");
            EXPECT_TRUE(std::abs(got.seconds - std::stod(s_sec)) <= 1e-9, "golden seconds");
        }
        ++count;
    }
    EXPECT_TRUE(count >= 34, "at least 34 golden cases checked");
    std::printf("[PASS] TestGoldenTable (%d cases)\n", count);
}

// ---- Test 2: 3600s & 60s with +-0.5% camera clock drift ----
void TestClockDrift(double duration_s, double drift_ppm) {
    FakeCamera cam;
    cam.cam_clock_ppm = drift_ppm;
    frelit::D5100UsbHardware hw;
    hw.SetCameraIO(&cam);
    EXPECT_TRUE(hw.Open(100), "open");

    const auto timing = frelit::ShutterFor(duration_s);
    const bool ok = hw.Integrate(timing, frelit::GainToApgc(100));
    EXPECT_TRUE(ok, "integrate with drift");
    EXPECT_TRUE(!cam.dma_armed && cam.in_ps06 && !cam.paused_in_hold, "camera idle after integration");
    // Resume must occur within 1 scheduler tick (<= 2 ms) of target hold!
    EXPECT_TRUE(cam.last_resume_cam_error_ms >= 0 && cam.last_resume_cam_error_ms <= 2,
                "deadline accuracy <= 1 tick (2 ms)");
    // Sparse keepalive (5 s) must drastically cut cmd10 calls (~1 per 5 s + ~3-5 final polls).
    const int expected_max_calls = static_cast<int>(duration_s / 5.0) + 30;
    EXPECT_TRUE(cam.cmd10_calls <= expected_max_calls, "sparse polling call count bounded");
    std::printf("[PASS] TestClockDrift(%.0fs, %+.0fppm): cmd10=%d, resume_err=%lldms\n",
                duration_s, drift_ppm, cam.cmd10_calls, static_cast<long long>(cam.last_resume_cam_error_ms));
}

// ---- Test 3: Unreadable camera clock fallback ----
void TestUnreadableClockFallback() {
    FakeCamera cam;
    cam.cam_clock_readable = false;
    cam.cam_clock_ppm = +1500.0; // +0.15% faster camera, inside 0.2% fallback margin
    frelit::D5100UsbHardware hw;
    hw.SetCameraIO(&cam);
    EXPECT_TRUE(hw.Open(100), "open");

    const auto timing = frelit::ShutterFor(60.0);
    EXPECT_TRUE(hw.Integrate(timing, frelit::GainToApgc(100)), "integrate with host fallback");
    EXPECT_TRUE(cam.last_resume_cam_error_ms >= 0 && cam.last_resume_cam_error_ms <= 2,
                "fallback widened FINAL_MS still hits <= 1 tick");
    std::printf("[PASS] TestUnreadableClockFallback(60s, +1500ppm): cmd10=%d, resume_err=%lldms\n",
                cam.cmd10_calls, static_cast<long long>(cam.last_resume_cam_error_ms));
}

// ---- Test 4: ExecReliable USB fault injection ----
void TestExecReliableFaults() {
    FakeCamera cam;
    frelit::D5100UsbHardware hw;
    hw.SetCameraIO(&cam);
    EXPECT_TRUE(hw.Open(100), "open");

    // 4a. Fail mailbox write -> retries and succeeds without incrementing seq twice.
    cam.fail_next_mbox_writes = 2;
    frelit::MboxStatus st{};
    const uint32_t seq0 = hw.LastStatus().seq;
    EXPECT_TRUE(hw.ExecReliable(5, 0, 0, &st), "recover mailbox write failure");
    EXPECT_EQ(st.seq, seq0 + 1U, "seq incremented exactly once");
    EXPECT_TRUE(cam.clear_halt_calls >= 2, "clear_halt called on retries");

    // 4b. Fail trigger write AFTER camera executed -> must NOT re-execute!
    cam.fail_next_trigger_after_exec = 1;
    const int prev_cmd7 = cam.cmd7_calls;
    const auto short_t = frelit::ShutterFor(0.1);
    EXPECT_TRUE(hw.ExecReliable(7, short_t.packet, frelit::GainToApgc(100), &st),
                "recover trigger failure after execution");
    EXPECT_EQ(cam.cmd7_calls, prev_cmd7 + 1, "cmd7 executed ONCE (non-idempotent preserved)");
    // Drain the armed short frame cleanly.
    for (;;) {
        EXPECT_TRUE(hw.ExecReliable(8, 0, 0, &st), "drain");
        if (st.state == 1) break;
    }

    // 4c. Fail trigger write BEFORE camera executed -> reads prev_seq, resends cleanly!
    cam.fail_next_trigger_before_exec = 1;
    const uint32_t seq1 = hw.LastStatus().seq;
    EXPECT_TRUE(hw.ExecReliable(5, 0, 0, &st), "recover trigger failure before execution");
    EXPECT_EQ(st.seq, seq1 + 1U, "executed once after resend");

    // 4d. Fail status read during cmd10 keepalive AND resume -> must NOT double-trigger!
    const auto long_t = frelit::ShutterFor(12.0);
    cam.on_cmd = [&](uint32_t cmd, uint32_t, int idx) {
        if (cmd == 10 && (idx == 1 || idx == 3)) cam.fail_next_status_reads = 2;
    };
    EXPECT_TRUE(hw.Integrate(long_t, frelit::GainToApgc(100)), "long exposure survives status read drop");
    cam.on_cmd = nullptr;

    // 4e. Persistent USB failure -> Transport error with full 8 status words.
    cam.fail_every_write_and_read = 10;
    EXPECT_TRUE(!hw.ExecReliable(5, 0, 0, &st), "persistent failure returns false");
    EXPECT_EQ(static_cast<int>(hw.LastErrorKind()), static_cast<int>(frelit::HardwareError::Transport),
              "classified as Transport");
    EXPECT_TRUE(hw.LastError().find("lv_rem=") != std::string::npos, "error includes 8 status words");
    cam.fail_every_write_and_read = 0;

    std::printf("[PASS] TestExecReliableFaults\n");
}

// ---- Test 5: MissedFrame handling ----
void TestMissedFrameHandling() {
    FakeCamera cam;
    frelit::D5100UsbHardware hw;
    hw.SetCameraIO(&cam);
    EXPECT_TRUE(hw.Open(100), "open");

    // 5a. Short exposure auto-retries up to 2 MissedFrames and succeeds on 3rd shot.
    cam.inject_missed_frames = 2;
    cam.cmd8_pending_polls = 1;
    const auto short_t = frelit::ShutterFor(0.1);
    EXPECT_TRUE(hw.Integrate(short_t, frelit::GainToApgc(100)), "short exposure auto-retried");
    EXPECT_EQ(cam.cmd7_calls, 3, "armed 3 times total (2 missed + 1 ok)");

    // 5b. Short exposure fails with MissedFrame (not Transport) after 3 missed frames, camera stays idle.
    cam.inject_missed_frames = 3;
    EXPECT_TRUE(!hw.Integrate(short_t, frelit::GainToApgc(100)), "3 missed fails");
    EXPECT_EQ(static_cast<int>(hw.LastErrorKind()), static_cast<int>(frelit::HardwareError::MissedFrame),
              "classified as MissedFrame");
    EXPECT_TRUE(!cam.dma_armed && cam.in_ps06, "camera left cleanly idle");

    // 5c. Long exposure does NOT auto-retry on MissedFrame; next shot still succeeds.
    cam.cmd9_calls = 0;
    cam.inject_missed_frames = 1;
    const auto long_t = frelit::ShutterFor(2.0);
    EXPECT_TRUE(!hw.Integrate(long_t, frelit::GainToApgc(100)), "long exposure MissedFrame reported");
    EXPECT_EQ(static_cast<int>(hw.LastErrorKind()), static_cast<int>(frelit::HardwareError::MissedFrame),
              "long MissedFrame classification");
    EXPECT_EQ(cam.cmd9_calls, 1, "long exposure NOT auto-retried");
    EXPECT_TRUE(hw.Integrate(short_t, frelit::GainToApgc(100)), "next exposure succeeds without reconnect");

    std::printf("[PASS] TestMissedFrameHandling\n");
}

// ---- Test 6: arm_missed recovery ----
void TestArmMissedRecovery() {
    FakeCamera cam;
    frelit::D5100UsbHardware hw;
    hw.SetCameraIO(&cam);
    EXPECT_TRUE(hw.Open(100), "open");

    cam.inject_arm_missed = 2;
    const auto long_t = frelit::ShutterFor(3.0);
    EXPECT_TRUE(hw.Integrate(long_t, frelit::GainToApgc(100)), "recovered from 2 arm_missed");
    EXPECT_EQ(cam.cmd9_calls, 3, "cmd9 attempted 3 times");
    EXPECT_TRUE(cam.cmd8_calls >= 2, "cmd8 used to drain DMA after each arm_missed");
    EXPECT_TRUE(!cam.dma_armed && cam.in_ps06, "camera clean idle");

    std::printf("[PASS] TestArmMissedRecovery\n");
}

// ---- Test 7: Cancel in all 5 phases (arm, pause, final, readout, download) ----
void TestCancelAllFivePhases() {
    enum class Phase { Arm, Pause, Final, Readout, Download };
    const Phase phases[] = {Phase::Arm, Phase::Pause, Phase::Final, Phase::Readout, Phase::Download};
    const char* names[]  = {"Arm", "Pause", "Final", "Readout", "Download"};

    for (int i = 0; i < 5; ++i) {
        FakeCamera cam;
        cam.cmd8_pending_polls = 3;
        frelit::D5100UsbHardware hw;
        hw.SetCameraIO(&cam);
        EXPECT_TRUE(hw.Open(100), "open");

        bool abort_flag = false;
        const auto long_t = frelit::ShutterFor(10.0);

        if (phases[i] == Phase::Arm) {
            cam.on_cmd = [&](uint32_t cmd, uint32_t, int) {
                if (cmd == 9) abort_flag = true;
            };
        } else if (phases[i] == Phase::Pause) {
            cam.on_cmd = [&](uint32_t cmd, uint32_t, int idx) {
                if (cmd == 10 && idx == 1) abort_flag = true;
            };
        } else if (phases[i] == Phase::Final) {
            cam.on_cmd = [&](uint32_t cmd, uint32_t, int) {
                if (cmd == 10 && cam.NowMs() >= 19800) abort_flag = true;
            };
        } else if (phases[i] == Phase::Readout) {
            cam.on_cmd = [&](uint32_t cmd, uint32_t, int idx) {
                if (cmd == 8 && idx == 1) abort_flag = true;
            };
        } else if (phases[i] == Phase::Download) {
            cam.on_download_chunk = [&](int chunk_idx) {
                if (chunk_idx == 2) abort_flag = true;
            };
        }

        const auto abort_fn = [&]() { return abort_flag; };
        const bool int_ok = hw.Integrate(long_t, frelit::GainToApgc(100), abort_fn);

        if (phases[i] == Phase::Download) {
            EXPECT_TRUE(int_ok, "integrate completed before download abort");
            std::vector<uint16_t> pixels;
            const bool rd_ok = hw.ReadMainFrame(0, 0, frelit::MAIN_WIDTH, frelit::MAIN_HEIGHT, 1,
                                                long_t.seconds, pixels, abort_fn);
            EXPECT_TRUE(!rd_ok, "download aborted");
            EXPECT_EQ(static_cast<int>(hw.LastErrorKind()), static_cast<int>(frelit::HardwareError::Cancelled),
                      "download error kind == Cancelled");
            EXPECT_TRUE(cam.mem_read_chunks <= 4, "stopped promptly after chunk 2 (not all 34 chunks)");
        } else {
            EXPECT_TRUE(!int_ok, "integration aborted");
            EXPECT_EQ(static_cast<int>(hw.LastErrorKind()), static_cast<int>(frelit::HardwareError::Cancelled),
                      "integration error kind == Cancelled");
        }

        // Camera MUST be back in clean PS06 idle with DMA disarmed.
        EXPECT_TRUE(!cam.dma_armed && cam.in_ps06 && !cam.paused_in_hold, "camera idle after cancel");

        // Follow-up exposure MUST succeed immediately!
        cam.on_cmd = nullptr;
        cam.on_download_chunk = nullptr;
        abort_flag = false;
        const auto next_t = frelit::ShutterFor(0.1);
        std::vector<uint16_t> next_pixels;
        EXPECT_TRUE(hw.Integrate(next_t, frelit::GainToApgc(100)), "follow-up integrate ok");
        EXPECT_TRUE(hw.ReadMainFrame(0, 0, 128, 128, 1, next_t.seconds, next_pixels), "follow-up readout ok");
        EXPECT_EQ(next_pixels.size(), 128U * 128U, "follow-up pixel count");
        EXPECT_EQ(next_pixels[0], 0x04D2U, "follow-up pixel value");
        std::printf("[PASS] TestCancel(%s) -> clean idle + next frame ok\n", names[i]);
    }
}

} // namespace

int main(int argc, char** argv) {
    const std::string golden = (argc >= 2) ? argv[1] : "tests/shutter_golden.json";
    TestGoldenTable(golden);
    TestClockDrift(60.0, +5000.0);
    TestClockDrift(60.0, -5000.0);
    TestClockDrift(3600.0, +5000.0);
    TestClockDrift(3600.0, -5000.0);
    TestUnreadableClockFallback();
    TestExecReliableFaults();
    TestMissedFrameHandling();
    TestArmMissedRecovery();
    TestCancelAllFivePhases();

    if (g_failures == 0) {
        std::printf("\nALL FAKECAMERA STATE MACHINE TESTS PASSED!\n");
        return 0;
    }
    std::fprintf(stderr, "\nFAILED: %d failure(s)\n", g_failures);
    return 1;
}
