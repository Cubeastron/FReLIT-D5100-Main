// Full-frame Nikon D5100 (v1.01b / Sony IMX071) PTP transport and shutter controller.
// Implements the verified hardware contract (docs/hardware-contract.md) for Native 14-bit MODE 0 + SHR/SVR.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace frelit {

// ---- Verified Nikon D5100 v1.01b hardware constants ----
static constexpr uint16_t NIKON_VID         = 0x04B0;
static constexpr uint16_t D5100_PID         = 0x0429;

static constexpr uint32_t PAYLOAD_ADDR      = 0xCE7509A0U;
static constexpr uint32_t PAYLOAD_SIZE      = 0x700U;
static constexpr uint32_t TRIGGER_ADDR      = 0x8FF6DBACU;
static constexpr uint32_t PARAM_BASE        = 0x8FECC1FCU;
static constexpr uint32_t MAIN_BUF          = 0xE7CEC000U;
static constexpr uint32_t MBOX_ADDR         = 0xEF560000U;
static constexpr uint32_t CAM_CLOCK_ADDR    = 0x68000914U; // On-camera millisecond tick counter
static constexpr uint32_t CAM_PAUSE_TS_ADDR = 0xCE751084U; // RESULT + 40 (pause timestamp)
static constexpr uint32_t LV_HOLD_ADDR      = 0x8F960E84U; // Live View hold remaining counter (BE16)

static constexpr uint32_t RAW_WIDTH         = 4992U;
static constexpr uint32_t RAW_STRIDE16      = 9984U; // 4992 * 2 bytes (14-bit BE uint16)
static constexpr int      MAIN_COL0         = 8;
static constexpr int      MAIN_ROW0         = 8;
static constexpr int      MAIN_WIDTH        = 4928;
static constexpr int      MAIN_HEIGHT       = 3264;
static constexpr int      MAIN_MAX_BIN      = 4;
static constexpr const char* PAYLOAD_NAME   = "vcmos_d5100_main_raw14.bin";

// ---- Calibration constants (synced with tools/shutter_timing.py) ----
constexpr double LINE_US      = 29.0;
constexpr double T0_US        = 0.0;
constexpr int    MIN_LINES    = 8;
constexpr int    FRAME_LINES  = 3450;
constexpr double MIN_EXPOSURE = (MIN_LINES * LINE_US + T0_US) / 1e6;
constexpr double MAX_EXPOSURE = 3600.0;

// ---- Unified polling & reliability defaults ----
// Stage 0 verified on D5100: LV hold counter decrements at 1 tick/s from 30000 (~8.3 h),
// and the 32-bit camera clock drifts ~-67 ppm, so 5 s keepalive is well within margin.
constexpr int64_t IDLE_HEARTBEAT_MS        = 4000;
constexpr int64_t HOLD_KEEPALIVE_MS        = 5000;
constexpr int64_t HOLD_FINAL_MS            = 300;
constexpr int     MAX_MBOX_RETRIES        = 3;
constexpr int     MAX_ARM_RETRIES         = 2;
constexpr int     MAX_SHORT_MISSED_RETRIES = 2;

struct ShutterTiming {
    uint32_t packet  = 0;
    double   seconds = 0.0;
    uint32_t hold_ms = 0;
};

ShutterTiming ShutterFor(double seconds);

struct MboxStatus {
    uint32_t state      = 0; // 1=active, 2=err, 3=pending, 4=cleaned, 5=holding
    uint32_t seq        = 0;
    uint32_t last_cmd   = 0;
    uint32_t dt_ms      = 0;
    uint32_t irq53      = 0;
    uint32_t irq31      = 0;
    uint32_t therm_raw  = 0x01E0;
    uint32_t lv_rem_sec = 0;
};

enum class HardwareError {
    None = 0,
    Cancelled,
    MissedFrame,
    ArmMissed,
    Transport,
    InvalidArgument,
};

struct TimingConfig {
    int64_t keepalive_ms     = HOLD_KEEPALIVE_MS;
    int64_t final_ms         = HOLD_FINAL_MS;
    bool    use_camera_clock = true;
};

struct ClockProbeSample {
    int64_t    host_ms      = 0;
    bool       cam_clock_ok = false;
    uint32_t   cam_clock    = 0;
    bool       pause_ts_ok  = false;
    uint32_t   pause_ts     = 0;
    bool       lv_hold_ok   = false;
    uint16_t   lv_hold_raw  = 0;
    bool       status_ok    = false;
    MboxStatus status;
};

std::string FormatStatus(const MboxStatus& s);
uint32_t    GainToApgc(int gain);
double      ThermToC(uint32_t raw);
int64_t     NowMs();

// Low-level USB bulk transport implemented by libusb (Linux) or usbfs (Android).
class UsbBulkTransport {
public:
    virtual ~UsbBulkTransport() = default;
    virtual bool     Open(std::string& error) = 0;
    virtual void     Close() = 0;
    virtual bool     BulkOut(const uint8_t* data, size_t len, int timeout_ms,
                             size_t& transferred, std::string& error) = 0;
    virtual bool     BulkIn(uint8_t* data, size_t len, int timeout_ms,
                            size_t& transferred, std::string& error) = 0;
    virtual void     ClearHalt() = 0;
    virtual uint16_t MaxPacketIn() const = 0;
    virtual uint16_t MaxPacketOut() const = 0;
};

// Injectable memory/clock backend for deterministic unit tests (FakeCamera).
class CameraIO {
public:
    virtual ~CameraIO() = default;
    virtual bool    MemRead(uint32_t addr, uint32_t len, std::vector<uint8_t>& out,
                            const std::function<bool()>& abort, bool& cancelled,
                            std::string& error) = 0;
    virtual bool    MemWrite(uint32_t addr, const uint8_t* data, size_t len,
                             std::string& error) = 0;
    virtual void    ClearHalt() = 0;
    virtual int64_t NowMs() = 0;
    virtual void    SleepMs(int64_t ms) = 0;
};

class D5100UsbHardware {
public:
    explicit D5100UsbHardware(bool mock_mode = false);
    ~D5100UsbHardware();

    D5100UsbHardware(const D5100UsbHardware&) = delete;
    D5100UsbHardware& operator=(const D5100UsbHardware&) = delete;

    // Optional external USB transport (non-owning; must outlive Open..Close).
    void SetTransport(UsbBulkTransport* transport) { external_transport_ = transport; }
    // Optional injectable memory/clock backend for offline FakeCamera tests.
    void SetCameraIO(CameraIO* io) { external_io_ = io; }
    void SetTimingConfig(const TimingConfig& cfg) { timing_cfg_ = cfg; }
    const TimingConfig& GetTimingConfig() const { return timing_cfg_; }

    void SetPayloadPath(const std::string& path) { payload_path_ = path; }
    double LastTempC() const { return last_temp_c_; }
    const std::string& LastError() const { return last_error_; }
    HardwareError LastErrorKind() const { return last_error_kind_; }
    const MboxStatus& LastStatus() const { return last_status_; }
    bool IsOpen() const { return is_open_; }

    bool Open(int gain = 100);
    void Close();

    // Reliable mailbox call with seq-checked retries, backoff, clear_halt and error classification.
    bool ExecReliable(uint32_t cmd, uint32_t count, uint32_t apgc, MboxStatus* out = nullptr);
    // Compatibility alias for heartbeat / simple callers.
    bool ExecMbox(uint32_t cmd, uint32_t count, uint32_t apgc, MboxStatus* out = nullptr) {
        return ExecReliable(cmd, count, apgc, out);
    }

    // wait_or_abort(ms) returns true if cancelled early, false if ms elapsed.
    bool Integrate(ShutterTiming timing, uint32_t apgc,
                   const std::function<bool()>& abort = {},
                   const std::function<bool(int64_t)>& wait_or_abort = {});

    // Start coordinates are unbinned and relative to the active crop. Output dimensions are binned.
    // Checks abort between ~958 KB chunks and sets LastErrorKind() == Cancelled on abort.
    bool ReadMainFrame(int start_x, int start_y, int num_x, int num_y, int bin,
                       double mock_dur_sec, std::vector<uint16_t>& out,
                       const std::function<bool()>& abort = {});

    // Stage 0 read-only diagnostics: read camera clock (0x68000914), pause ts (0xCE751084),
    // raw LV hold counter (0x8F960E84) and mailbox status words without disturbing LV timer.
    bool ProbeClock(ClockProbeSample& out, bool send_heartbeat = false);

    static std::string FindPayloadPath(const std::string& explicit_path = "");

private:
    bool UsbOpenDevice();
    void UsbCloseDevice();
    bool SendContainer(uint16_t type, uint16_t code, uint32_t txid,
                       const uint32_t* params, int nparams,
                       const uint8_t* data, size_t data_len);
    bool RecvContainer(uint16_t& out_type, uint16_t& out_code, uint32_t& out_txid,
                       std::vector<uint8_t>& out_payload, int timeout_ms = 10000);

    bool PtpNoData(uint16_t op, const std::vector<uint32_t>& params, uint16_t* rc_out = nullptr);
    bool PtpReadData(uint16_t op, const std::vector<uint32_t>& params,
                     std::vector<uint8_t>& data_out, uint16_t* rc_out = nullptr);
    bool PtpWriteData(uint16_t op, const std::vector<uint32_t>& params,
                      const uint8_t* data, size_t len, uint16_t* rc_out = nullptr);

    bool MemRead(uint32_t addr, uint32_t len, std::vector<uint8_t>& out,
                 const std::function<bool()>& abort = {});
    bool MemWrite(uint32_t addr, const uint8_t* data, size_t len);
    bool ReadBe32(uint32_t addr, uint32_t& value);
    bool ReadStatusWords(MboxStatus& out);
    bool GetProp(uint32_t prop, std::vector<uint8_t>& out);
    bool SetProp(uint32_t prop, const std::vector<uint8_t>& val);
    bool DeviceReady();

    bool DrainPendingFrame(bool discard_errors, MboxStatus* last_out = nullptr);
    bool WaitOrAbort(int64_t ms, const std::function<bool()>& abort,
                     const std::function<bool(int64_t)>& wait_fn);

    int64_t NowMsImpl() const;
    void    SleepMsImpl(int64_t ms) const;
    void    ClearHaltImpl();

    void MakeMockFrame(int w, int h, double dur_sec, std::vector<uint16_t>& out);

    bool mock_mode_ = false;
    bool is_open_ = false;
    std::string payload_path_;
    std::string last_error_;
    HardwareError last_error_kind_ = HardwareError::None;
    MboxStatus last_status_;
    double last_temp_c_ = 22.0;
    TimingConfig timing_cfg_;

    bool seq_known_ = false;
    uint32_t last_seq_ = 0;

    std::unique_ptr<UsbBulkTransport> owned_transport_;
    UsbBulkTransport* external_transport_ = nullptr;
    UsbBulkTransport* transport_ = nullptr;
    CameraIO* external_io_ = nullptr;

    uint32_t txid_ = 0;
    bool session_open_ = false;

    bool pc_active_ = false;
    bool lv_started_ = false;
    bool zoom_changed_ = false;
    bool svc_active_ = false;
    bool resident_active_ = false;
    bool media_changed_ = false;
    bool mode_changed_ = false;
    bool shutter_changed_ = false;

    std::vector<uint8_t> orig_media_;
    std::vector<uint8_t> orig_mode_;
    std::vector<uint8_t> orig_shutter_;
    std::vector<uint8_t> orig_staging_;
    std::vector<uint8_t> payload_;
    uint64_t mock_seq_ = 0;
};

} // namespace frelit
