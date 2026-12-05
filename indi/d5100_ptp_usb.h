// FReLIT-CMOS Nikon D5100 (v1.01b / Sony IMX071) Linux libusb-1.0 PTP/MTP Controller
// Implements the verified hardware contract (docs/hardware-contract.md) for Native 14-bit MODE 0 + PS06.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct libusb_context;
struct libusb_device_handle;

namespace frelit {

// ---- Verified Nikon D5100 v1.01b hardware constants ----
static constexpr uint16_t NIKON_VID     = 0x04B0;
static constexpr uint16_t D5100_PID     = 0x0429;

static constexpr uint32_t PAYLOAD_ADDR  = 0xCE7509A0U;
static constexpr uint32_t PAYLOAD_SIZE  = 0x700U;
static constexpr uint32_t TRIGGER_ADDR  = 0x8FF6DBACU;
static constexpr uint32_t PARAM_BASE    = 0x8FECC1FCU;
static constexpr uint32_t GUIDE_BUF     = 0xE5DB1000U;
static constexpr uint32_t MAIN_BUF      = 0xE7CEC000U;
static constexpr uint32_t MBOX_ADDR     = 0xEF560000U;

static constexpr uint32_t RAW_WIDTH     = 4992U;
static constexpr uint32_t RAW_STRIDE16  = 9984U; // 4992 * 2 bytes (14-bit BE uint16)
#ifdef FRELIT_MAIN_ONLY
static constexpr bool MAIN_ONLY = true;
#else
static constexpr bool MAIN_ONLY = false;
#endif
static constexpr int      MAIN_COL0     = MAIN_ONLY ? 8 : 0;
static constexpr int      MAIN_ROW0     = MAIN_ONLY ? 8 : 368;
static constexpr int      MAIN_WIDTH    = 4928;
static constexpr int      MAIN_HEIGHT   = MAIN_ONLY ? 3264 : 2912;
static constexpr int      MAIN_MAX_BIN  = 4;
static constexpr const char* PAYLOAD_NAME = MAIN_ONLY ? "vcmos_d5100_main_raw14.bin" : "vcmos_d5100_raw14.bin";
static constexpr int      GUIDE_ROWS    = 240;
static constexpr uint32_t GUIDE_FM      = 10U;   // ~20 ms s2 settle -> ~100 ms 14-bit Guide readout

struct MboxStatus {
    uint32_t state      = 0; // 1=active, 2=err, 4=cleaned
    uint32_t seq        = 0;
    uint32_t last_cmd   = 0;
    uint32_t dt_ms      = 0;
    uint32_t irq53      = 0;
    uint32_t irq31      = 0;
    uint32_t therm_raw  = 0x01E0;
    uint32_t lv_rem_sec = 0;
};

uint32_t GainToApgc(int gain);
double   ThermToC(uint32_t raw);
int64_t  NowMs();

class D5100UsbHardware {
public:
    explicit D5100UsbHardware(bool mock_mode = false);
    ~D5100UsbHardware();

    D5100UsbHardware(const D5100UsbHardware&) = delete;
    D5100UsbHardware& operator=(const D5100UsbHardware&) = delete;

    void SetPayloadPath(const std::string& path) { payload_path_ = path; }
    bool IsOpen() const { return is_open_; }
    bool IsMock() const { return mock_mode_; }
    double LastTempC() const { return last_temp_c_; }
    const std::string& LastError() const { return last_error_; }

    bool Open(int init_guide_gain = 0, int init_main_gain = 100);
    void Close();

    bool ExecMbox(uint32_t cmd, uint32_t n, uint32_t g_apgc, uint32_t m_apgc, MboxStatus* out = nullptr);

    // Start coordinates are unbinned and relative to the active crop. Output dimensions are binned.
    bool ReadMainFrame(int start_x, int start_y, int num_x, int num_y, int bin,
                       double mock_dur_sec, std::vector<uint16_t>& out);

    // If raw_guide=true: returns 4928 x GUIDE_ROWS (14-bit RGGB).
    // If raw_guide=false: returns 2464 x (GUIDE_ROWS/2) 2x2 binned mono (14-bit).
    bool ReadGuideFrame(int start_x, int start_y, int num_x, int num_y, bool raw_guide,
                        double mock_dur_sec, std::vector<uint16_t>& out);

    static std::string FindPayloadPath(const std::string& explicit_path = "");

private:
    // Low-level PTP/MTP over USB bulk endpoints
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

    bool MemRead(uint32_t addr, uint32_t len, std::vector<uint8_t>& out);
    bool MemWrite(uint32_t addr, const uint8_t* data, size_t len);
    bool GetProp(uint32_t prop, std::vector<uint8_t>& out);
    bool SetProp(uint32_t prop, const std::vector<uint8_t>& val);
    bool DeviceReady();

    void MakeMockFrame(int w, int h, bool is_main, double dur_sec, std::vector<uint16_t>& out);

    bool mock_mode_ = false;
    bool is_open_ = false;
    std::string payload_path_;
    std::string last_error_;
    double last_temp_c_ = 22.0;

    libusb_context* usb_ctx_ = nullptr;
    libusb_device_handle* usb_dev_ = nullptr;
    int usb_iface_ = -1;
    bool kernel_detached_ = false;
    uint8_t ep_in_ = 0;
    uint8_t ep_out_ = 0;
    uint16_t max_pkt_in_ = 512;
    uint16_t max_pkt_out_ = 512;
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
