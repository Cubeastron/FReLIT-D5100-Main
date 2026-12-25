// Full-frame Nikon D5100 (v1.01b / Sony IMX071) PTP transport and shutter controller.
#include "d5100_ptp_usb.h"

#if defined(FRELIT_ANDROID)
#include "android_usb.hpp"
#include "bundled_payload.h"
#include <zlib.h>
#elif !defined(FRELIT_NO_LIBUSB)
#include <libusb-1.0/libusb.h>
#include <unistd.h>
#include <zlib.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

namespace frelit {

namespace {

inline uint16_t Le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
inline uint32_t Le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline void PutLe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}
inline void PutLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}
inline uint16_t Be16(const uint8_t* p) {
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}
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

std::string Hex32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", v);
    return buf;
}

std::string Hex16(uint16_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%04X", v);
    return buf;
}

#if !defined(FRELIT_ANDROID) && !defined(FRELIT_NO_LIBUSB)
bool FileExists(const std::string& p) {
    return !p.empty() && ::access(p.c_str(), R_OK) == 0;
}

class LibusbTransport final : public UsbBulkTransport {
public:
    ~LibusbTransport() override { Close(); }

    bool Open(std::string& error) override {
        if (libusb_init(&ctx_) != 0) {
            error = "libusb_init failed";
            return false;
        }
        dev_ = libusb_open_device_with_vid_pid(ctx_, NIKON_VID, D5100_PID);
        if (!dev_) {
            error = "Nikon D5100 (VID_04B0:PID_0429) not found on USB";
            Close();
            return false;
        }

        libusb_device* dev = libusb_get_device(dev_);
        libusb_config_descriptor* cfg = nullptr;
        if (libusb_get_active_config_descriptor(dev, &cfg) != 0 || !cfg) {
            error = "libusb_get_active_config_descriptor failed";
            Close();
            return false;
        }

        iface_ = -1;
        ep_in_ = 0;
        ep_out_ = 0;
        for (int i = 0; i < cfg->bNumInterfaces && iface_ < 0; ++i) {
            const libusb_interface& iface = cfg->interface[i];
            for (int a = 0; a < iface.num_altsetting; ++a) {
                const libusb_interface_descriptor& alt = iface.altsetting[a];
                if (alt.bInterfaceClass == 0x06) { // Still Image / PTP
                    uint8_t bin = 0, bout = 0;
                    uint16_t minp = 512, moutp = 512;
                    for (int e = 0; e < alt.bNumEndpoints; ++e) {
                        const libusb_endpoint_descriptor& ep = alt.endpoint[e];
                        if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK) {
                            if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) {
                                bin = ep.bEndpointAddress;
                                minp = ep.wMaxPacketSize ? ep.wMaxPacketSize : 512;
                            } else {
                                bout = ep.bEndpointAddress;
                                moutp = ep.wMaxPacketSize ? ep.wMaxPacketSize : 512;
                            }
                        }
                    }
                    if (bin && bout) {
                        iface_ = alt.bInterfaceNumber;
                        ep_in_ = bin;
                        ep_out_ = bout;
                        max_pkt_in_ = minp;
                        max_pkt_out_ = moutp;
                        break;
                    }
                }
            }
        }
        libusb_free_config_descriptor(cfg);

        if (iface_ < 0) {
            error = "PTP Still Image interface (class 0x06) not found on D5100";
            Close();
            return false;
        }

        if (libusb_kernel_driver_active(dev_, iface_) == 1) {
            if (libusb_detach_kernel_driver(dev_, iface_) == 0) {
                kernel_detached_ = true;
            }
        }
        int rc = libusb_claim_interface(dev_, iface_);
        if (rc != 0) {
            error = std::string("libusb_claim_interface failed: ") + libusb_strerror(static_cast<libusb_error>(rc));
            Close();
            return false;
        }
        ClearHalt();
        return true;
    }

    void Close() override {
        if (dev_) {
            if (iface_ >= 0) {
                libusb_release_interface(dev_, iface_);
                if (kernel_detached_) {
                    libusb_attach_kernel_driver(dev_, iface_);
                    kernel_detached_ = false;
                }
                iface_ = -1;
            }
            libusb_close(dev_);
            dev_ = nullptr;
        }
        if (ctx_) {
            libusb_exit(ctx_);
            ctx_ = nullptr;
        }
    }

    bool BulkOut(const uint8_t* data, size_t len, int timeout_ms,
                 size_t& transferred, std::string& error) override {
        int xfer = 0;
        int rc = libusb_bulk_transfer(dev_, ep_out_, const_cast<uint8_t*>(data),
                                      static_cast<int>(len), &xfer, timeout_ms);
        if (rc != 0) {
            error = std::string("USB bulk OUT failed: ") + libusb_strerror(static_cast<libusb_error>(rc));
            return false;
        }
        transferred = static_cast<size_t>(std::max(0, xfer));
        return true;
    }

    bool BulkIn(uint8_t* data, size_t len, int timeout_ms,
                size_t& transferred, std::string& error) override {
        int xfer = 0;
        int rc = libusb_bulk_transfer(dev_, ep_in_, data, static_cast<int>(len), &xfer, timeout_ms);
        if (rc != 0) {
            error = std::string("USB bulk IN failed: ") + libusb_strerror(static_cast<libusb_error>(rc));
            return false;
        }
        transferred = static_cast<size_t>(std::max(0, xfer));
        return true;
    }

    void ClearHalt() override {
        if (dev_) {
            libusb_clear_halt(dev_, ep_in_);
            libusb_clear_halt(dev_, ep_out_);
        }
    }

    uint16_t MaxPacketIn() const override { return max_pkt_in_; }
    uint16_t MaxPacketOut() const override { return max_pkt_out_; }

private:
    libusb_context* ctx_ = nullptr;
    libusb_device_handle* dev_ = nullptr;
    int iface_ = -1;
    bool kernel_detached_ = false;
    uint8_t ep_in_ = 0;
    uint8_t ep_out_ = 0;
    uint16_t max_pkt_in_ = 512;
    uint16_t max_pkt_out_ = 512;
};
#endif

} // namespace

std::string FormatStatus(const MboxStatus& s) {
    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "state=%u seq=%u last_cmd=%u dt=%ums irq53=%u irq31=%u therm=0x%04X lv_rem=%u",
                  s.state, s.seq, s.last_cmd, s.dt_ms, s.irq53, s.irq31, s.therm_raw, s.lv_rem_sec);
    return buf;
}

#if defined(FRELIT_ANDROID)
ShutterTiming ShutterFor(double seconds) {
    ShutterTiming t{};
    t.packet = ::frelit_shutter(seconds, &t.seconds, &t.hold_ms);
    return t;
}

uint32_t GainToApgc(int gain) {
    return ::frelit_gain(gain);
}

double ThermToC(uint32_t raw) {
    return ::frelit_temperature(raw);
}
#else
ShutterTiming ShutterFor(double seconds) {
    // Match tools/shutter_timing.py, C# Alpaca, and Rust Android.
    if (!std::isfinite(seconds) || seconds < 0.0 || seconds > MAX_EXPOSURE)
        return {0, 0.0, 0};
    const double raw_lines = (seconds * 1e6 - T0_US) / LINE_US;
    int total = std::max(MIN_LINES, static_cast<int>(std::floor(raw_lines + 0.5)));
    // Transfer whole 1000-line blocks (29 ms at LINE_US=29) into the interruptible hold.
    // SVR=2 and SHR=1..1000 keep all active rows integrating at pause time.
    const int blocks = seconds < 0.4 ? 0 : std::max(0, (total - (3 * FRAME_LINES - 1) + 999) / 1000);
    total -= blocks * 1000;
    int svr = total / FRAME_LINES;
    int fine = total % FRAME_LINES;
    if (fine < MIN_LINES / 2) {
        --svr;
        fine = FRAME_LINES - 1;
    } else if (fine < MIN_LINES) {
        fine = MIN_LINES;
    }
    auto word = [](uint32_t n) { return ((n & 255U) << 8) | (n >> 8); };
    const double eff_lines = static_cast<double>(blocks) * 1000.0 +
                             static_cast<double>(svr) * FRAME_LINES +
                             static_cast<double>(fine);
    const uint32_t hold_ms = static_cast<uint32_t>(std::floor(static_cast<double>(blocks) * LINE_US + 0.5));
    return {(word(static_cast<uint32_t>(svr)) << 16) | word(static_cast<uint32_t>(FRAME_LINES - fine)),
            (eff_lines * LINE_US + T0_US) / 1e6,
            hold_ms};
}

uint32_t GainToApgc(int gain) {
    if (gain < 0) gain = 0;
    if (gain > 300) gain = 300;
    return static_cast<uint32_t>((gain * 0x78) / 300);
}

double ThermToC(uint32_t raw) {
    double c = 22.0 + ((0x01E0 - static_cast<int>(raw)) * 33.0) / 233.0;
    if (c < -10.0) c = -10.0;
    if (c > 80.0) c = 80.0;
    return std::round(c * 10.0) / 10.0;
}
#endif

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string D5100UsbHardware::FindPayloadPath(const std::string& explicit_path) {
#if defined(FRELIT_ANDROID) || defined(FRELIT_NO_LIBUSB)
    return explicit_path;
#else
    if (FileExists(explicit_path)) return explicit_path;
    if (const char* env = std::getenv("FRELIT_PAYLOAD")) {
        if (FileExists(env)) return env;
    }
    char exe_buf[1024];
    ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    std::string exe_dir;
    if (n > 0) {
        exe_buf[n] = '\0';
        std::string s(exe_buf);
        auto slash = s.find_last_of('/');
        if (slash != std::string::npos) exe_dir = s.substr(0, slash);
    }
    std::vector<std::string> candidates;
    if (!exe_dir.empty()) {
        candidates.push_back(exe_dir + "/" + PAYLOAD_NAME);
        candidates.push_back(exe_dir + "/../firmware/" + PAYLOAD_NAME);
        candidates.push_back(exe_dir + "/../share/indi/" + PAYLOAD_NAME);
    }
    candidates.push_back(std::string("/opt/quarcs/indi-2.0.8/share/indi/") + PAYLOAD_NAME);
    candidates.push_back(std::string("/usr/share/indi/") + PAYLOAD_NAME);
    candidates.push_back(std::string("/usr/local/share/indi/") + PAYLOAD_NAME);
    candidates.push_back(PAYLOAD_NAME);
    for (const auto& c : candidates) {
        if (FileExists(c)) return c;
    }
    return "";
#endif
}

D5100UsbHardware::D5100UsbHardware(bool mock_mode) : mock_mode_(mock_mode) {}

D5100UsbHardware::~D5100UsbHardware() {
    Close();
}

int64_t D5100UsbHardware::NowMsImpl() const {
    return external_io_ ? external_io_->NowMs() : NowMs();
}

void D5100UsbHardware::SleepMsImpl(int64_t ms) const {
    if (ms <= 0) return;
    if (external_io_) {
        external_io_->SleepMs(ms);
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
}

void D5100UsbHardware::ClearHaltImpl() {
    if (external_io_) {
        external_io_->ClearHalt();
    } else if (transport_) {
        transport_->ClearHalt();
    }
}

bool D5100UsbHardware::UsbOpenDevice() {
    if (external_transport_) {
        transport_ = external_transport_;
    } else {
#if !defined(FRELIT_ANDROID) && !defined(FRELIT_NO_LIBUSB)
        owned_transport_ = std::make_unique<LibusbTransport>();
        transport_ = owned_transport_.get();
#else
        last_error_ = "No USB transport configured";
        last_error_kind_ = HardwareError::Transport;
        return false;
#endif
    }
    if (!transport_->Open(last_error_)) {
        last_error_kind_ = HardwareError::Transport;
        transport_ = nullptr;
        owned_transport_.reset();
        return false;
    }
    return true;
}

void D5100UsbHardware::UsbCloseDevice() {
    if (transport_) {
        transport_->Close();
        transport_ = nullptr;
    }
    owned_transport_.reset();
    session_open_ = false;
}

bool D5100UsbHardware::SendContainer(uint16_t type, uint16_t code, uint32_t txid,
                                     const uint32_t* params, int nparams,
                                     const uint8_t* data, size_t data_len) {
    const size_t total = 12 + static_cast<size_t>(nparams) * 4 + data_len;
    std::vector<uint8_t> buf(total);
    PutLe32(buf.data() + 0, static_cast<uint32_t>(total));
    PutLe16(buf.data() + 4, type);
    PutLe16(buf.data() + 6, code);
    PutLe32(buf.data() + 8, txid);
    for (int i = 0; i < nparams; ++i) {
        PutLe32(buf.data() + 12 + i * 4, params[i]);
    }
    if (data && data_len > 0) {
        std::memcpy(buf.data() + 12 + static_cast<size_t>(nparams) * 4, data, data_len);
    }

    size_t sent = 0;
    while (sent < total) {
        const size_t chunk = std::min<size_t>(65536, total - sent);
        size_t xfer = 0;
        if (!transport_->BulkOut(buf.data() + sent, chunk, 10000, xfer, last_error_)) {
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        if (xfer == 0) {
            last_error_ = "Short USB write";
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        sent += xfer;
    }
    // USB PTP ZLP if total is exact multiple of max packet size.
    const uint16_t max_pkt_out = transport_->MaxPacketOut();
    if (total > 0 && max_pkt_out > 0 && (total % max_pkt_out) == 0) {
        size_t xfer = 0;
        std::string ignored;
        transport_->BulkOut(nullptr, 0, 2000, xfer, ignored);
    }
    return true;
}

bool D5100UsbHardware::RecvContainer(uint16_t& out_type, uint16_t& out_code, uint32_t& out_txid,
                                     std::vector<uint8_t>& out_payload, int timeout_ms) {
    std::vector<uint8_t> first(65536);
    size_t xfer = 0;
    // Skip any stray 0-byte ZLP before header.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!transport_->BulkIn(first.data(), first.size(), timeout_ms, xfer, last_error_)) {
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        if (xfer > 0) break;
    }
    if (xfer < 12) {
        last_error_ = "Short PTP container header: " + std::to_string(xfer) + " bytes";
        last_error_kind_ = HardwareError::Transport;
        return false;
    }

    const uint32_t total = Le32(first.data() + 0);
    out_type = Le16(first.data() + 4);
    out_code = Le16(first.data() + 6);
    out_txid = Le32(first.data() + 8);
    if (total < 12 || total > 2U * 1024U * 1024U) {
        last_error_ = "Invalid PTP container length: " + std::to_string(total);
        last_error_kind_ = HardwareError::Transport;
        return false;
    }

    const size_t payload_len = static_cast<size_t>(total) - 12;
    out_payload.resize(payload_len);
    size_t got_payload = std::min<size_t>(payload_len, xfer - 12);
    if (got_payload > 0) {
        std::memcpy(out_payload.data(), first.data() + 12, got_payload);
    }

    while (got_payload < payload_len) {
        const size_t want = std::min<size_t>(65536, payload_len - got_payload);
        size_t n = 0;
        if (!transport_->BulkIn(out_payload.data() + got_payload, want, timeout_ms, n, last_error_)) {
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        if (n == 0) {
            last_error_ = "Short USB read";
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        got_payload += n;
    }
    return true;
}

bool D5100UsbHardware::PtpNoData(uint16_t op, const std::vector<uint32_t>& params, uint16_t* rc_out) {
    uint32_t tx = (op == 0x1002) ? 0U : ++txid_;
    if (!SendContainer(1, op, tx, params.data(), static_cast<int>(params.size()), nullptr, 0)) {
        return false;
    }
    uint16_t type = 0, code = 0;
    uint32_t rtx = 0;
    std::vector<uint8_t> resp;
    if (!RecvContainer(type, code, rtx, resp)) return false;
    if (type != 3) {
        last_error_ = "Expected PTP RESP (3) for " + Hex16(op) + ", got type=" + std::to_string(type);
        last_error_kind_ = HardwareError::Transport;
        return false;
    }
    if (rc_out) *rc_out = code;
    return true;
}

bool D5100UsbHardware::PtpReadData(uint16_t op, const std::vector<uint32_t>& params,
                                   std::vector<uint8_t>& data_out, uint16_t* rc_out) {
    uint32_t tx = ++txid_;
    if (!SendContainer(1, op, tx, params.data(), static_cast<int>(params.size()), nullptr, 0)) {
        return false;
    }
    uint16_t type = 0, code = 0;
    uint32_t rtx = 0;
    std::vector<uint8_t> payload;
    if (!RecvContainer(type, code, rtx, payload, 15000)) return false;

    if (type == 3) {
        data_out.clear();
        if (rc_out) *rc_out = code;
        if (code != 0x2001) {
            last_error_ = "PTP ReadData " + Hex16(op) + " returned rc=" + Hex16(code);
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        return true;
    }
    if (type != 2) {
        last_error_ = "Expected PTP DATA (2) for " + Hex16(op) + ", got type=" + std::to_string(type);
        last_error_kind_ = HardwareError::Transport;
        return false;
    }
    data_out.swap(payload);

    uint16_t rtype = 0, rcode = 0;
    uint32_t rtx2 = 0;
    std::vector<uint8_t> rpay;
    if (!RecvContainer(rtype, rcode, rtx2, rpay, 15000)) return false;
    if (rc_out) *rc_out = rcode;
    if (rtype != 3 || rcode != 0x2001) {
        last_error_ = "PTP ReadData " + Hex16(op) + " resp type=" + std::to_string(rtype) + " rc=" + Hex16(rcode);
        last_error_kind_ = HardwareError::Transport;
        return false;
    }
    return true;
}

bool D5100UsbHardware::PtpWriteData(uint16_t op, const std::vector<uint32_t>& params,
                                    const uint8_t* data, size_t len, uint16_t* rc_out) {
    uint32_t tx = ++txid_;
    if (!SendContainer(1, op, tx, params.data(), static_cast<int>(params.size()), nullptr, 0)) {
        return false;
    }
    if (!SendContainer(2, op, tx, nullptr, 0, data, len)) {
        return false;
    }
    uint16_t rtype = 0, rcode = 0;
    uint32_t rtx = 0;
    std::vector<uint8_t> rpay;
    if (!RecvContainer(rtype, rcode, rtx, rpay, 15000)) return false;
    if (rc_out) *rc_out = rcode;
    if (rtype != 3 || rcode != 0x2001) {
        last_error_ = "PTP WriteData " + Hex16(op) + " resp type=" + std::to_string(rtype) + " rc=" + Hex16(rcode);
        last_error_kind_ = HardwareError::Transport;
        return false;
    }
    return true;
}

bool D5100UsbHardware::MemRead(uint32_t addr, uint32_t len, std::vector<uint8_t>& out,
                               const std::function<bool()>& abort) {
    if (external_io_) {
        bool cancelled = false;
        if (!external_io_->MemRead(addr, len, out, abort, cancelled, last_error_)) {
            last_error_kind_ = cancelled ? HardwareError::Cancelled : HardwareError::Transport;
            return false;
        }
        return true;
    }
    out.clear();
    out.reserve(len);
    uint32_t off = 0;
    while (off < len) {
        if (abort && abort()) {
            last_error_ = "Download cancelled";
            last_error_kind_ = HardwareError::Cancelled;
            return false;
        }
        const uint32_t chunk = std::min<uint32_t>(96U * RAW_STRIDE16, len - off); // 958,464 B < 1 MiB
        std::vector<uint8_t> part;
        if (!PtpReadData(0xFE34, {addr + off, chunk, 0U}, part)) return false;
        if (part.size() != chunk) {
            last_error_ = "Short D5100 block";
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        out.insert(out.end(), part.begin(), part.end());
        off += chunk;
    }
    if (abort && abort()) {
        last_error_ = "Download cancelled";
        last_error_kind_ = HardwareError::Cancelled;
        return false;
    }
    return true;
}

bool D5100UsbHardware::MemWrite(uint32_t addr, const uint8_t* data, size_t len) {
    if (external_io_) {
        if (!external_io_->MemWrite(addr, data, len, last_error_)) {
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        return true;
    }
    const uint32_t rel = addr - PARAM_BASE; // unsigned 32-bit wraparound per hardware contract
    return PtpWriteData(0xFD31, {rel, static_cast<uint32_t>(len), 0U}, data, len);
}

bool D5100UsbHardware::ReadBe32(uint32_t addr, uint32_t& value) {
    std::vector<uint8_t> buf;
    if (!MemRead(addr, 4, buf) || buf.size() < 4) return false;
    value = Be32(buf.data());
    return true;
}

bool D5100UsbHardware::ReadStatusWords(MboxStatus& out) {
    std::vector<uint8_t> st;
    if (!MemRead(MBOX_ADDR + 0x20U, 32, st) || st.size() < 32) {
        if (last_error_.empty()) last_error_ = "Short mailbox status readback";
        last_error_kind_ = HardwareError::Transport;
        return false;
    }
    out.state      = Be32(st.data() + 0);
    out.seq        = Be32(st.data() + 4);
    out.last_cmd   = Be32(st.data() + 8);
    out.dt_ms      = Be32(st.data() + 12);
    out.irq53      = Be32(st.data() + 16);
    out.irq31      = Be32(st.data() + 20);
    out.therm_raw  = Be32(st.data() + 24);
    out.lv_rem_sec = Be32(st.data() + 28);
    last_status_   = out;
    last_temp_c_   = ThermToC(out.therm_raw);
    return true;
}

bool D5100UsbHardware::GetProp(uint32_t prop, std::vector<uint8_t>& out) {
    return PtpReadData(0x1015, {prop}, out);
}

bool D5100UsbHardware::SetProp(uint32_t prop, const std::vector<uint8_t>& val) {
    return PtpWriteData(0x1016, {prop}, val.data(), val.size());
}

bool D5100UsbHardware::DeviceReady() {
    for (int i = 0; i < 60; ++i) {
        uint16_t rc = 0;
        if (!PtpNoData(0x90C8, {}, &rc)) return false;
        if (rc == 0x2001) return true;
        if (rc != 0x2019) {
            last_error_ = "DeviceReady unexpected rc=" + Hex16(rc);
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        SleepMsImpl(50);
    }
    last_error_ = "DeviceReady timeout";
    last_error_kind_ = HardwareError::Transport;
    return false;
}

bool D5100UsbHardware::ExecReliable(uint32_t cmd, uint32_t count, uint32_t apgc, MboxStatus* out) {
    last_error_.clear();
    last_error_kind_ = HardwareError::None;

    if (mock_mode_) {
        MboxStatus ms;
        ms.state      = (cmd == 4) ? 4U : 1U;
        ms.seq        = ++last_seq_;
        ms.last_cmd   = cmd;
        ms.dt_ms      = 120U;
        ms.therm_raw  = 0x01E0;
        ms.lv_rem_sec = 30000U;
        seq_known_    = true;
        last_status_  = ms;
        last_temp_c_  = 22.0;
        if (out) *out = ms;
        return true;
    }

    if (!seq_known_) {
        MboxStatus prev{};
        for (int i = 0; i < 3; ++i) {
            if (ReadStatusWords(prev)) {
                last_seq_ = prev.seq;
                seq_known_ = true;
                break;
            }
            ClearHaltImpl();
            SleepMsImpl(50);
        }
    }
    const uint32_t prev_seq = last_seq_;
    const uint32_t expected_seq = prev_seq + 1U;

    uint8_t mb[16];
    PutBe32(mb + 0, cmd);
    PutBe32(mb + 4, count);
    // Keep both gain fields in the on-camera mailbox ABI.
    PutBe32(mb + 8, apgc);
    PutBe32(mb + 12, apgc);

    uint8_t trig[4];
    PutBe32(trig, PAYLOAD_ADDR);

    static constexpr int kBackoffMs[MAX_MBOX_RETRIES] = {50, 200, 500};
    bool trigger_attempted = false;
    std::string last_transport_err;

    for (int attempt = 0; attempt <= MAX_MBOX_RETRIES; ++attempt) {
        MboxStatus ms{};
        bool have_status = false;

        if (attempt > 0) {
            ClearHaltImpl();
            SleepMsImpl(kBackoffMs[attempt - 1]);
            if (trigger_attempted && seq_known_) {
                // Non-idempotent trigger may already have executed: read status first.
                if (!ReadStatusWords(ms)) {
                    last_transport_err = last_error_;
                    continue;
                }
                if (ms.seq == expected_seq && ms.last_cmd == cmd) {
                    have_status = true;
                } else if (ms.seq == prev_seq) {
                    // Confirmed not executed; safe to resend mailbox + trigger.
                    trigger_attempted = false;
                } else {
                    last_error_kind_ = HardwareError::Transport;
                    last_error_ = "Mailbox seq desync after USB error (cmd=" + std::to_string(cmd) +
                                  " prev_seq=" + std::to_string(prev_seq) +
                                  " expected_seq=" + std::to_string(expected_seq) +
                                  ") [" + FormatStatus(ms) + "]";
                    if (out) *out = ms;
                    return false;
                }
            }
        }

        if (!have_status) {
            if (!MemWrite(MBOX_ADDR, mb, sizeof(mb))) {
                last_transport_err = last_error_;
                trigger_attempted = false;
                continue;
            }
            trigger_attempted = true;
            if (!MemWrite(TRIGGER_ADDR, trig, sizeof(trig))) {
                last_transport_err = last_error_;
                continue;
            }
            if (!ReadStatusWords(ms)) {
                last_transport_err = last_error_;
                continue;
            }
        }

        if (seq_known_ && ms.seq != expected_seq) {
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "Unexpected mailbox seq for cmd=" + std::to_string(cmd) +
                          " (expected=" + std::to_string(expected_seq) + ") [" + FormatStatus(ms) + "]";
            if (out) *out = ms;
            return false;
        }
        last_seq_ = ms.seq;
        seq_known_ = true;
        if (out) *out = ms;

        if (ms.last_cmd != cmd) {
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "Mailbox command mismatch (wanted=" + std::to_string(cmd) +
                          ") [" + FormatStatus(ms) + "]";
            return false;
        }
        if (ms.state == 2U) {
            if (cmd == 8U) {
                last_error_kind_ = HardwareError::MissedFrame;
                last_error_ = "Missed frame on cmd=8 [" + FormatStatus(ms) + "]";
            } else if (cmd == 9U) {
                last_error_kind_ = HardwareError::ArmMissed;
                last_error_ = "Arm missed on cmd=9 [" + FormatStatus(ms) + "]";
            } else {
                last_error_kind_ = HardwareError::Transport;
                last_error_ = "Mailbox error state=2 on cmd=" + std::to_string(cmd) +
                              " [" + FormatStatus(ms) + "]";
            }
            return false;
        }
        last_error_kind_ = HardwareError::None;
        return true;
    }

    last_error_kind_ = HardwareError::Transport;
    last_error_ = "Mailbox transport failed after " + std::to_string(MAX_MBOX_RETRIES) +
                  " retries (cmd=" + std::to_string(cmd) + "): " + last_transport_err +
                  " [last: " + FormatStatus(last_status_) + "]";
    return false;
}

bool D5100UsbHardware::DrainPendingFrame(bool discard_errors, MboxStatus* last_out) {
    const int64_t deadline = NowMsImpl() + 20000;
    for (;;) {
        MboxStatus st{};
        const bool ok = ExecReliable(8, 0, 0, &st);
        if (last_out) *last_out = st;
        if (!ok) {
            if (last_error_kind_ == HardwareError::MissedFrame && discard_errors) {
                // cmd8 already ran restore_frame + enter_ps06 before returning state=2.
                last_error_.clear();
                last_error_kind_ = HardwareError::None;
                return true;
            }
            return false;
        }
        if (st.state == 1U) {
            return true;
        }
        if (st.state != 3U) {
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "Unexpected state while draining frame [" + FormatStatus(st) + "]";
            return false;
        }
        if (NowMsImpl() > deadline) {
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "Timed out draining pending frame [" + FormatStatus(st) + "]";
            return false;
        }
    }
}

bool D5100UsbHardware::WaitOrAbort(int64_t ms, const std::function<bool()>& abort,
                                   const std::function<bool(int64_t)>& wait_fn) {
    if (ms <= 0) return abort && abort();
    if (wait_fn) return wait_fn(ms);

    const int64_t end = NowMsImpl() + ms;
    while (true) {
        if (abort && abort()) return true;
        const int64_t rem = end - NowMsImpl();
        if (rem <= 0) return false;
        SleepMsImpl(std::min<int64_t>(20, rem));
    }
}

bool D5100UsbHardware::Integrate(ShutterTiming timing, uint32_t apgc,
                                 const std::function<bool()>& abort,
                                 const std::function<bool(int64_t)>& wait_or_abort) {
    last_error_.clear();
    last_error_kind_ = HardwareError::None;
    if (!is_open_ || !timing.packet) {
        last_error_ = "Camera closed or invalid shutter timing";
        last_error_kind_ = HardwareError::InvalidArgument;
        return false;
    }
    if (abort && abort()) {
        last_error_ = "Exposure cancelled";
        last_error_kind_ = HardwareError::Cancelled;
        return false;
    }
    if (mock_mode_) return true;

    // ---- Short exposure (< 0.4 s): cmd7 + cmd8, auto-retry MissedFrame up to 2 times ----
    if (timing.hold_ms == 0) {
        for (int shot = 0; shot <= MAX_SHORT_MISSED_RETRIES; ++shot) {
            if (abort && abort()) {
                last_error_ = "Exposure cancelled";
                last_error_kind_ = HardwareError::Cancelled;
                return false;
            }
            MboxStatus start{};
            if (!ExecReliable(7, timing.packet, apgc, &start)) return false;
            if (start.state != 1U) {
                last_error_kind_ = HardwareError::Transport;
                last_error_ = "D5100 did not arm short exposure [" + FormatStatus(start) + "]";
                return false;
            }
            const int64_t t0 = NowMsImpl();
            bool cancelled = false;
            bool retry_shot = false;
            for (;;) {
                cancelled = cancelled || (abort && abort());
                MboxStatus st{};
                if (!ExecReliable(8, 0, 0, &st)) {
                    if (last_error_kind_ == HardwareError::MissedFrame) {
                        if (cancelled) {
                            last_error_ = "Exposure cancelled";
                            last_error_kind_ = HardwareError::Cancelled;
                            return false;
                        }
                        if (shot < MAX_SHORT_MISSED_RETRIES) {
                            retry_shot = true;
                            break;
                        }
                        return false;
                    }
                    return false;
                }
                const int64_t elapsed = NowMsImpl() - t0;
                if (st.state == 1U) {
                    if (cancelled) {
                        last_error_ = "Exposure cancelled";
                        last_error_kind_ = HardwareError::Cancelled;
                        return false;
                    }
                    if (elapsed + 100 < timing.seconds * 980.0) {
                        last_error_kind_ = HardwareError::Transport;
                        last_error_ = "Frame arrived too early for the requested integration [" +
                                      FormatStatus(st) + "]";
                        return false;
                    }
                    return true;
                }
                if (st.state != 3U) {
                    last_error_kind_ = HardwareError::Transport;
                    last_error_ = "Unexpected short-exposure state [" + FormatStatus(st) + "]";
                    return false;
                }
                if (elapsed > timing.seconds * 1020.0 + 5000.0) {
                    last_error_kind_ = HardwareError::Transport;
                    last_error_ = "Short exposure timed out [" + FormatStatus(st) + "]";
                    return false;
                }
            }
            if (!retry_shot) break;
        }
        return false;
    }

    // ---- Long exposure (>= 0.4 s): cmd9 + sparse cmd10 keepalive + final tight poll + cmd8 ----
    int64_t t_arm_start = 0;
    MboxStatus start{};
    for (int arm_try = 0; arm_try <= MAX_ARM_RETRIES; ++arm_try) {
        if (abort && abort()) {
            last_error_ = "Exposure cancelled";
            last_error_kind_ = HardwareError::Cancelled;
            return false;
        }
        t_arm_start = NowMsImpl();
        if (ExecReliable(9, timing.packet, apgc, &start)) {
            if (start.state == 1U) break;
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "D5100 did not arm long exposure [" + FormatStatus(start) + "]";
            return false;
        }
        if (last_error_kind_ == HardwareError::ArmMissed) {
            // DMA still points to MAIN_BUF and sensor is not in PS06. Drain via cmd8 before retrying.
            if (!DrainPendingFrame(/*discard_errors=*/true)) return false;
            if (abort && abort()) {
                last_error_ = "Exposure cancelled";
                last_error_kind_ = HardwareError::Cancelled;
                return false;
            }
            if (arm_try < MAX_ARM_RETRIES) continue;
            last_error_kind_ = HardwareError::ArmMissed;
            last_error_ = "D5100 arm_missed after retries [" + FormatStatus(start) + "]";
            return false;
        }
        return false;
    }

    const int64_t host_pause_ms = NowMsImpl();
    const int64_t fallback_final_ms =
        timing_cfg_.final_ms + static_cast<int64_t>(std::ceil(static_cast<double>(timing.hold_ms) * 0.002));

    bool use_cam_clock = false;
    uint32_t cam_pause_ts = 0;
    int64_t final_ms = fallback_final_ms;
    int64_t cam_left_cache_ms = static_cast<int64_t>(timing.hold_ms);
    int64_t cam_left_sample_host_ms = host_pause_ms;

    if (timing_cfg_.use_camera_clock) {
        uint32_t pause_ts = 0;
        uint32_t cam_now = 0;
        if (ReadBe32(CAM_PAUSE_TS_ADDR, pause_ts) && ReadBe32(CAM_CLOCK_ADDR, cam_now)) {
            const uint32_t init_elapsed = cam_now - pause_ts;
            if (init_elapsed < 5000U) {
                use_cam_clock = true;
                cam_pause_ts = pause_ts;
                final_ms = timing_cfg_.final_ms;
                cam_left_cache_ms = static_cast<int64_t>(timing.hold_ms) - static_cast<int64_t>(init_elapsed);
                cam_left_sample_host_ms = NowMsImpl();
            }
        }
    }

    auto sample_remaining_ms = [&](bool query_camera) -> int64_t {
        if (use_cam_clock && query_camera) {
            uint32_t cam_now = 0;
            if (ReadBe32(CAM_CLOCK_ADDR, cam_now)) {
                const uint32_t elapsed = cam_now - cam_pause_ts;
                if (elapsed <= timing.hold_ms + 60000U) {
                    cam_left_cache_ms = static_cast<int64_t>(timing.hold_ms) - static_cast<int64_t>(elapsed);
                    cam_left_sample_host_ms = NowMsImpl();
                    return cam_left_cache_ms;
                }
            }
            // Clock became unreadable or wrapped unexpectedly: fall back to host clock.
            use_cam_clock = false;
            final_ms = fallback_final_ms;
        }
        if (use_cam_clock) {
            return cam_left_cache_ms - (NowMsImpl() - cam_left_sample_host_ms);
        }
        return static_cast<int64_t>(timing.hold_ms) - (NowMsImpl() - host_pause_ms);
    };

    int64_t last_call_ms = host_pause_ms;
    bool in_final_phase = false;
    bool cancelled = false;
    bool resumed = false;
    MboxStatus st{};

    const int64_t max_total_ms = static_cast<int64_t>(timing.seconds * 1020.0 + 5000.0);

    for (;;) {
        cancelled = cancelled || (abort && abort());
        if (cancelled) {
            // Release PS06 immediately with target=0, then drain any pending readout frame.
            const bool ok = ExecReliable(10, 0, 0, &st);
            if (!ok) {
                if (last_error_kind_ == HardwareError::MissedFrame) {
                    last_error_ = "Exposure cancelled";
                    last_error_kind_ = HardwareError::Cancelled;
                    return false;
                }
                return false;
            }
            if (st.state == 3U) {
                if (!DrainPendingFrame(/*discard_errors=*/true, &st)) return false;
            } else if (st.state != 1U) {
                last_error_kind_ = HardwareError::Transport;
                last_error_ = "Unexpected state after cancel cmd=10(0) [" + FormatStatus(st) + "]";
                return false;
            }
            last_error_ = "Exposure cancelled";
            last_error_kind_ = HardwareError::Cancelled;
            return false;
        }

        if (NowMsImpl() - t_arm_start > max_total_ms) {
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "Long exposure timed out during hold [" + FormatStatus(last_status_) + "]";
            return false;
        }

        const int64_t left = sample_remaining_ms(/*query_camera=*/false);
        if (left <= final_ms) {
            in_final_phase = true;
        }

        if (in_final_phase || (NowMsImpl() - last_call_ms >= timing_cfg_.keepalive_ms)) {
            if (!ExecReliable(10, timing.hold_ms, 0, &st)) {
                return false;
            }
            last_call_ms = NowMsImpl();
            if (st.state == 1U) {
                if (cancelled || (abort && abort())) {
                    last_error_ = "Exposure cancelled";
                    last_error_kind_ = HardwareError::Cancelled;
                    return false;
                }
                const int64_t elapsed = NowMsImpl() - t_arm_start;
                if (elapsed + 100 < timing.seconds * 980.0) {
                    last_error_kind_ = HardwareError::Transport;
                    last_error_ = "Frame arrived too early for the requested integration [" +
                                  FormatStatus(st) + "]";
                    return false;
                }
                return true;
            }
            if (st.state == 3U) {
                resumed = true;
                break;
            }
            if (st.state != 5U) {
                last_error_kind_ = HardwareError::Transport;
                last_error_ = "Unexpected hold state on cmd=10 [" + FormatStatus(st) + "]";
                return false;
            }
            if (!in_final_phase) {
                // Re-sync remaining time from on-camera clock once per keepalive cycle.
                if (sample_remaining_ms(/*query_camera=*/true) <= final_ms) {
                    in_final_phase = true;
                }
            }
            continue;
        }

        const int64_t until_final = std::max<int64_t>(0, left - final_ms);
        const int64_t until_keepalive = std::max<int64_t>(0, timing_cfg_.keepalive_ms - (NowMsImpl() - last_call_ms));
        const int64_t sleep_ms = std::min(until_final, until_keepalive);
        if (sleep_ms > 0 && WaitOrAbort(sleep_ms, abort, wait_or_abort)) {
            cancelled = true;
        }
    }

    // ---- Readout loop (cmd8 only; never release cmd10 twice) ----
    if (!resumed) return false;
    for (;;) {
        cancelled = cancelled || (abort && abort());
        if (!ExecReliable(8, 0, 0, &st)) {
            if (last_error_kind_ == HardwareError::MissedFrame && cancelled) {
                last_error_ = "Exposure cancelled";
                last_error_kind_ = HardwareError::Cancelled;
            }
            return false;
        }
        const int64_t elapsed = NowMsImpl() - t_arm_start;
        if (st.state == 1U) {
            if (cancelled) {
                last_error_ = "Exposure cancelled";
                last_error_kind_ = HardwareError::Cancelled;
                return false;
            }
            if (elapsed + 100 < timing.seconds * 980.0) {
                last_error_kind_ = HardwareError::Transport;
                last_error_ = "Frame arrived too early for the requested integration [" +
                              FormatStatus(st) + "]";
                return false;
            }
            return true;
        }
        if (st.state != 3U) {
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "Unexpected readout state on cmd=8 [" + FormatStatus(st) + "]";
            return false;
        }
        if (elapsed > max_total_ms) {
            last_error_kind_ = HardwareError::Transport;
            last_error_ = "Long exposure timed out during readout [" + FormatStatus(st) + "]";
            return false;
        }
    }
}

bool D5100UsbHardware::ProbeClock(ClockProbeSample& out, bool send_heartbeat) {
    out = ClockProbeSample{};
    out.host_ms = NowMsImpl();
    if (!is_open_) {
        last_error_ = "Camera is not open";
        last_error_kind_ = HardwareError::InvalidArgument;
        return false;
    }
    if (mock_mode_) {
        out.cam_clock_ok = true;
        out.cam_clock = static_cast<uint32_t>(out.host_ms);
        out.pause_ts_ok = true;
        out.pause_ts = 0;
        out.lv_hold_ok = true;
        out.lv_hold_raw = 29995;
        out.status_ok = true;
        out.status = last_status_;
        return true;
    }

    if (send_heartbeat) {
        if (!ExecReliable(5, 0, 0, &out.status)) return false;
        out.status_ok = true;
    } else {
        out.status_ok = ReadStatusWords(out.status);
    }

    out.cam_clock_ok = ReadBe32(CAM_CLOCK_ADDR, out.cam_clock);
    out.pause_ts_ok = ReadBe32(CAM_PAUSE_TS_ADDR, out.pause_ts);

    std::vector<uint8_t> lv_buf;
    if (MemRead(LV_HOLD_ADDR, 2, lv_buf) && lv_buf.size() == 2) {
        out.lv_hold_ok = true;
        out.lv_hold_raw = Be16(lv_buf.data());
    }
    out.host_ms = NowMsImpl();
    return out.cam_clock_ok || out.lv_hold_ok || out.status_ok;
}

bool D5100UsbHardware::Open(int gain) {
    if (is_open_) return true;
    last_error_.clear();
    last_error_kind_ = HardwareError::None;
    seq_known_ = false;
    last_seq_ = 0;

    if (mock_mode_) {
        is_open_ = true;
        last_temp_c_ = 22.0;
        return true;
    }

    if (external_io_) {
        MboxStatus st{};
        if (!ExecReliable(1, 1, GainToApgc(gain), &st)) return false;
        resident_active_ = true;
        is_open_ = true;
        return true;
    }

#if defined(FRELIT_NO_LIBUSB)
    last_error_ = "Built without libusb support (provide CameraIO or use mock mode)";
    last_error_kind_ = HardwareError::Transport;
    return false;
#else
#if defined(FRELIT_ANDROID)
    {
        static_assert(sizeof(kBundledPayload) == PAYLOAD_SIZE, "Bundled payload size mismatch");
        payload_.assign(kBundledPayload, kBundledPayload + PAYLOAD_SIZE);
        if (crc32(0, payload_.data(), payload_.size()) != 0x3CA90A1AUL) {
            last_error_ = "D5100 payload version mismatch. Rebuild the driver and payload together.";
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
    }
#else
    std::string ppath = FindPayloadPath(payload_path_);
    if (ppath.empty()) {
        last_error_ = std::string("Cannot locate ") + PAYLOAD_NAME + " (set FRELIT_PAYLOAD or copy next to binary)";
        last_error_kind_ = HardwareError::Transport;
        return false;
    }
    {
        std::ifstream ifs(ppath, std::ios::binary);
        payload_.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        if (payload_.size() != PAYLOAD_SIZE) {
            last_error_ = "Invalid payload size (" + std::to_string(payload_.size()) + ") at " + ppath;
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
        // Guard against installing the older, same-sized payload without the timed hold commands.
        if (crc32(0, payload_.data(), payload_.size()) != 0x3CA90A1AUL) {
            last_error_ = "D5100 payload version mismatch. Rebuild the driver and payload together.";
            last_error_kind_ = HardwareError::Transport;
            return false;
        }
    }
#endif

    if (!UsbOpenDevice()) return false;

    try {
        uint16_t rc = 0;
        if (!PtpNoData(0x1002, {1U}, &rc) || (rc != 0x2001 && rc != 0x201E)) {
            if (last_error_.empty()) last_error_ = "OpenSession(0x1002) failed rc=" + Hex16(rc);
            Close();
            return false;
        }
        session_open_ = true;

        std::vector<uint8_t> lv_before;
        if (!GetProp(0x500E, orig_mode_) || !GetProp(0xD10B, orig_media_) || !GetProp(0xD1A2, lv_before)) {
            Close();
            return false;
        }

        if (!PtpNoData(0x90C2, {1U}, &rc) || (rc != 0x2001 && rc != 0xA003)) {
            if (last_error_.empty()) last_error_ = "ChangeCameraMode(1) failed rc=" + Hex16(rc);
            Close();
            return false;
        }
        pc_active_ = true;
        if (!DeviceReady()) { Close(); return false; }

        if (orig_mode_.size() >= 2 && Le16(orig_mode_.data()) != 1) {
            if (!SetProp(0x500E, {1, 0})) { Close(); return false; }
            mode_changed_ = true;
            SleepMsImpl(300);
            if (!DeviceReady()) { Close(); return false; }
        }
        if (!GetProp(0x500D, orig_shutter_)) { Close(); return false; }
        if (orig_shutter_.size() >= 4 && Le32(orig_shutter_.data()) == 0xFFFFFFFFU) {
            std::vector<uint8_t> s(4);
            PutLe32(s.data(), 1000U);
            if (!SetProp(0x500D, s)) { Close(); return false; }
            shutter_changed_ = true;
            SleepMsImpl(200);
            if (!DeviceReady()) { Close(); return false; }
        }
        if (!orig_media_.empty() && orig_media_[0] != 1) {
            if (!SetProp(0xD10B, {1})) { Close(); return false; }
            media_changed_ = true;
            SleepMsImpl(300);
            if (!DeviceReady()) { Close(); return false; }
        }
        if (lv_before.empty() || lv_before[0] != 1) {
            if (!PtpNoData(0x9201, {}, &rc) || rc != 0x2001) {
                if (last_error_.empty()) last_error_ = "StartLiveView(0x9201) failed rc=" + Hex16(rc);
                Close();
                return false;
            }
            lv_started_ = true;
            if (!DeviceReady()) { Close(); return false; }
            for (int i = 0; i < 20; ++i) {
                SleepMsImpl(100);
                std::vector<uint8_t> lv;
                if (GetProp(0xD1A2, lv) && !lv.empty() && lv[0] == 1) break;
            }
        }
        if (!SetProp(0xD1A3, {3})) { Close(); return false; }
        zoom_changed_ = true;
        if (!DeviceReady()) { Close(); return false; }
        SleepMsImpl(350);
        for (int i = 0; i < 10; ++i) {
            std::vector<uint8_t> jpeg;
            if (PtpReadData(0x9203, {}, jpeg)) break;
            SleepMsImpl(100);
        }

        if (!PtpNoData(0xFC01, {0U, 0U, 0U}, &rc) || (rc != 0x2001 && rc != 0x201E)) {
            if (last_error_.empty()) last_error_ = "Service mode 0xFC01 failed rc=" + Hex16(rc);
            Close();
            return false;
        }
        svc_active_ = true;

        std::vector<uint8_t> pb;
        if (!MemRead(0x8FEFB200U, 4, pb) || pb.size() < 4 || Be32(pb.data()) != PARAM_BASE) {
            last_error_ = "Firmware mismatch (requires Nikon D5100 v1.01b): " +
                          (pb.size() >= 4 ? Hex32(Be32(pb.data())) : "short read");
            Close();
            return false;
        }

        // Auto-recover if a previous session exited abnormally while resident MODE 0 was still active.
        std::vector<uint8_t> act;
        if (MemRead(MBOX_ADDR + 0x10CU, 4, act) && act.size() >= 4 && Be32(act.data()) == 1U) {
            std::fprintf(stderr, "[frelit] Stale resident MODE 0 session detected; running CMD_CLEANUP auto-recovery...\n");
            MboxStatus cst;
            if (ExecReliable(4, 0, 0, &cst)) {
                lv_started_ = true;
                SleepMsImpl(350);
                std::fprintf(stderr, "[frelit] Stale resident session recovered to MODE 1.\n");
            }
        }

        if (!MemRead(PAYLOAD_ADDR, PAYLOAD_SIZE, orig_staging_) || orig_staging_.size() != PAYLOAD_SIZE) {
            Close();
            return false;
        }
        if (!MemWrite(PAYLOAD_ADDR, payload_.data(), payload_.size())) {
            Close();
            return false;
        }
        std::vector<uint8_t> verify;
        if (!MemRead(PAYLOAD_ADDR, PAYLOAD_SIZE, verify) || verify != payload_) {
            last_error_ = "Payload RAM verification mismatch";
            Close();
            return false;
        }

        MboxStatus st;
        if (!ExecReliable(1, 1, GainToApgc(gain), &st)) {
            Close();
            return false;
        }
        resident_active_ = true;
        is_open_ = true;
        std::fprintf(stderr, "[frelit] Nikon D5100 native 14-bit MODE 0 READY (dt=%ums, temp=%.1fC, mirrorHold=%us)\n",
                     st.dt_ms, last_temp_c_, st.lv_rem_sec);
        return true;
    } catch (...) {
        last_error_ = "Unexpected exception in D5100UsbHardware::Open";
        last_error_kind_ = HardwareError::Transport;
        Close();
        return false;
    }
#endif
}

void D5100UsbHardware::Close() {
    if (mock_mode_) {
        is_open_ = false;
        return;
    }
    if (external_io_) {
        if (resident_active_) {
            MboxStatus st{};
            ExecReliable(4, 0, 0, &st);
            resident_active_ = false;
        }
        is_open_ = false;
        return;
    }
    if (transport_) {
        if (resident_active_) {
            MboxStatus st;
            if (ExecReliable(4, 0, 0, &st)) {
                resident_active_ = false;
                std::fprintf(stderr, "[frelit] CMD_CLEANUP ok (MODE 1 + EI_SEL2 + 6700 + IRQs restored).\n");
            } else {
                std::fprintf(stderr, "[frelit] CMD_CLEANUP error: %s\n", last_error_.c_str());
            }
        }
        if (!orig_staging_.empty() && !resident_active_ && svc_active_) {
            if (MemWrite(PAYLOAD_ADDR, orig_staging_.data(), orig_staging_.size())) {
                std::vector<uint8_t> chk;
                bool ok = MemRead(PAYLOAD_ADDR, PAYLOAD_SIZE, chk) && (chk == orig_staging_);
                std::fprintf(stderr, "[frelit] Staging restored=%s\n", ok ? "true" : "false");
            }
            orig_staging_.clear();
        }
        if (svc_active_) { PtpNoData(0xFC02, {0U, 0U, 0U}); svc_active_ = false; }
        if (zoom_changed_) { SetProp(0xD1A3, {0}); DeviceReady(); zoom_changed_ = false; }
        if (lv_started_) { PtpNoData(0x9202, {}); DeviceReady(); lv_started_ = false; }
        if (media_changed_ && !orig_media_.empty()) { SetProp(0xD10B, orig_media_); DeviceReady(); media_changed_ = false; }
        if (shutter_changed_ && !orig_shutter_.empty()) { SetProp(0x500D, orig_shutter_); DeviceReady(); shutter_changed_ = false; }
        if (mode_changed_ && !orig_mode_.empty()) { SetProp(0x500E, orig_mode_); DeviceReady(); mode_changed_ = false; }
        if (pc_active_) { PtpNoData(0x90C2, {0U}); pc_active_ = false; }
        {
            std::vector<uint8_t> lv;
            if (GetProp(0xD1A2, lv) && !lv.empty()) {
                std::fprintf(stderr, "[frelit] Camera standby verified: lv=%u\n", lv[0]);
            }
        }
        if (session_open_) { PtpNoData(0x1003, {}); session_open_ = false; }
        UsbCloseDevice();
    }
    is_open_ = false;
}

#if !defined(FRELIT_ANDROID)
void D5100UsbHardware::MakeMockFrame(int w, int h, double dur_sec, std::vector<uint16_t>& out) {
    out.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    ++mock_seq_;
    double scale = std::min(1.0, std::max(0.05, dur_sec / 2.0));
    uint32_t seed = static_cast<uint32_t>(mock_seq_ * 2654435761U + 101U);
    auto next_noise = [&]() -> int {
        seed = seed * 1664525U + 1013904223U;
        return static_cast<int>((seed >> 24) & 31) - 16;
    };
    const int bg = 420;
    for (int i = 0; i < w * h; ++i) {
        int v = bg + next_noise();
        out[i] = static_cast<uint16_t>(std::clamp(v, 0, 16383));
    }
    const int nstars = 24;
    for (int s = 0; s < nstars; ++s) {
        double cx = ((s * 977 + 313) % std::max(1, w - 80)) + 40.0;
        double cy = ((s * 571 + 73) % std::max(1, h - 40)) + 20.0;
        double peak = (3500.0 + (s % 5) * 2200.0) * scale;
        const double sigma = 2.4;
        int rad = static_cast<int>(sigma * 4.0) + 1;
        int x0 = std::max(0, static_cast<int>(cx) - rad);
        int x1 = std::min(w - 1, static_cast<int>(cx) + rad);
        int y0 = std::max(0, static_cast<int>(cy) - rad);
        int y1 = std::min(h - 1, static_cast<int>(cy) + rad);
        for (int y = y0; y <= y1; ++y) {
            double ry = y - cy;
            for (int x = x0; x <= x1; ++x) {
                double rx = x - cx;
                double g = peak * std::exp(-(rx * rx + ry * ry) / (2.0 * sigma * sigma));
                int v = static_cast<int>(out[static_cast<size_t>(y) * w + x]) + static_cast<int>(g);
                out[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(std::min(16383, v));
            }
        }
    }
}
#endif

bool D5100UsbHardware::ReadMainFrame(int start_x, int start_y, int num_x, int num_y, int bin,
                                     double mock_dur_sec, std::vector<uint16_t>& out,
                                     const std::function<bool()>& abort) {
    last_error_.clear();
    last_error_kind_ = HardwareError::None;
    if (bin < 1 || bin > MAIN_MAX_BIN || start_x < 0 || start_x >= MAIN_WIDTH ||
        start_y < 0 || start_y >= MAIN_HEIGHT || num_x < 1 || num_y < 1 ||
        num_x > (MAIN_WIDTH - start_x) / bin || num_y > (MAIN_HEIGHT - start_y) / bin) {
        last_error_ = "Main readout window is outside the active image area";
        last_error_kind_ = HardwareError::InvalidArgument;
        return false;
    }
    if (abort && abort()) {
        last_error_ = "Download cancelled";
        last_error_kind_ = HardwareError::Cancelled;
        return false;
    }
    if (mock_mode_) {
#if defined(FRELIT_ANDROID)
        return false;
#else
        MakeMockFrame(num_x, num_y, mock_dur_sec, out);
        return true;
#endif
    }

    const int raw_row_start = start_y;
    const int raw_row_count = num_y * bin;
    const uint32_t addr = MAIN_BUF + static_cast<uint32_t>(MAIN_ROW0 + raw_row_start) * RAW_STRIDE16;
    const uint32_t len = static_cast<uint32_t>(raw_row_count) * RAW_STRIDE16;

    std::vector<uint8_t> raw;
    if (!MemRead(addr, len, raw, abort)) return false;
    if (raw.size() < len) {
        last_error_ = "Short Main RAW readout: " + std::to_string(raw.size()) + " < " + std::to_string(len);
        last_error_kind_ = HardwareError::Transport;
        return false;
    }

#if defined(FRELIT_ANDROID)
    if (bin != 1) {
        last_error_ = "Android readout requires 1x1 binning";
        last_error_kind_ = HardwareError::InvalidArgument;
        return false;
    }
    out.resize(static_cast<size_t>(num_x) * static_cast<size_t>(num_y));
    if (!::frelit_unpack(raw.data(), raw.size(), static_cast<size_t>(start_x),
                         static_cast<size_t>(num_x), static_cast<size_t>(num_y),
                         out.data(), out.size())) {
        last_error_ = "Pixel unpack failed";
        last_error_kind_ = HardwareError::InvalidArgument;
        return false;
    }
    return true;
#else
    out.assign(static_cast<size_t>(num_x) * static_cast<size_t>(num_y), 0);
    if (bin == 1) {
        for (int y = 0; y < num_y; ++y) {
            const uint8_t* row = raw.data() + static_cast<size_t>(y) * RAW_STRIDE16;
            uint16_t* dst = out.data() + static_cast<size_t>(y) * num_x;
            for (int x = 0; x < num_x; ++x) {
                const int sx = MAIN_COL0 + start_x + x;
                dst[x] = static_cast<uint16_t>(((row[2 * sx] << 8) | row[2 * sx + 1]) & 0x3FFF);
            }
        }
    } else {
        const int area = bin * bin;
        for (int y = 0; y < num_y; ++y) {
            uint16_t* dst = out.data() + static_cast<size_t>(y) * num_x;
            for (int x = 0; x < num_x; ++x) {
                int sum = 0;
                for (int dy = 0; dy < bin; ++dy) {
                    const uint8_t* row = raw.data() + static_cast<size_t>(y * bin + dy) * RAW_STRIDE16;
                    for (int dx = 0; dx < bin; ++dx) {
                        const int sx = MAIN_COL0 + start_x + x * bin + dx;
                        sum += ((row[2 * sx] << 8) | row[2 * sx + 1]) & 0x3FFF;
                    }
                }
                dst[x] = static_cast<uint16_t>((sum + area / 2) / area);
            }
        }
    }
    return true;
#endif
}

} // namespace frelit
