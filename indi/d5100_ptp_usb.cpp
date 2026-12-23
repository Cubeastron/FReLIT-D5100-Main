// Full-frame Nikon D5100 (v1.01b / Sony IMX071) PTP over libusb.
#include "d5100_ptp_usb.h"

#include <libusb-1.0/libusb.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <zlib.h>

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

void SleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool FileExists(const std::string& p) {
    return !p.empty() && ::access(p.c_str(), R_OK) == 0;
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

} // namespace

ShutterTiming ShutterFor(double seconds) {
    // Match the Alpaca driver. Avoid SHR=0 and round across the gap at wraps.
    if (!std::isfinite(seconds) || seconds < 0 || seconds > MAX_EXPOSURE)
        return {0, 0};
    auto total = std::max(MIN_LINES, static_cast<int>(std::lround(seconds * 1e6 / LINE_US)));
    // Transfer whole 1000-line blocks (29 ms) into the interruptible hold.
    // SVR=2 and SHR=1..1000 keep all active rows integrating at pause time.
    const int blocks = seconds < 0.4 ? 0 : (total - (3 * FRAME_LINES - 1) + 999) / 1000;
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
    return {(word(svr) << 16) | word(FRAME_LINES - fine),
            (blocks * 1000 + svr * FRAME_LINES + fine) * static_cast<double>(LINE_US) / 1e6,
            static_cast<uint32_t>(blocks * LINE_US)};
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

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string D5100UsbHardware::FindPayloadPath(const std::string& explicit_path) {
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
}

D5100UsbHardware::D5100UsbHardware(bool mock_mode) : mock_mode_(mock_mode) {}

D5100UsbHardware::~D5100UsbHardware() {
    Close();
}

bool D5100UsbHardware::UsbOpenDevice() {
    if (libusb_init(&usb_ctx_) != 0) {
        last_error_ = "libusb_init failed";
        return false;
    }
    usb_dev_ = libusb_open_device_with_vid_pid(usb_ctx_, NIKON_VID, D5100_PID);
    if (!usb_dev_) {
        last_error_ = "Nikon D5100 (VID_04B0:PID_0429) not found on USB";
        UsbCloseDevice();
        return false;
    }

    libusb_device* dev = libusb_get_device(usb_dev_);
    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &cfg) != 0 || !cfg) {
        last_error_ = "libusb_get_active_config_descriptor failed";
        UsbCloseDevice();
        return false;
    }

    usb_iface_ = -1;
    ep_in_ = 0;
    ep_out_ = 0;
    for (int i = 0; i < cfg->bNumInterfaces && usb_iface_ < 0; ++i) {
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
                    usb_iface_ = alt.bInterfaceNumber;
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

    if (usb_iface_ < 0) {
        last_error_ = "PTP Still Image interface (class 0x06) not found on D5100";
        UsbCloseDevice();
        return false;
    }

    if (libusb_kernel_driver_active(usb_dev_, usb_iface_) == 1) {
        if (libusb_detach_kernel_driver(usb_dev_, usb_iface_) == 0) {
            kernel_detached_ = true;
        }
    }
    int rc = libusb_claim_interface(usb_dev_, usb_iface_);
    if (rc != 0) {
        last_error_ = std::string("libusb_claim_interface failed: ") + libusb_strerror(static_cast<libusb_error>(rc));
        UsbCloseDevice();
        return false;
    }
    libusb_clear_halt(usb_dev_, ep_in_);
    libusb_clear_halt(usb_dev_, ep_out_);
    return true;
}

void D5100UsbHardware::UsbCloseDevice() {
    if (usb_dev_) {
        if (usb_iface_ >= 0) {
            libusb_release_interface(usb_dev_, usb_iface_);
            if (kernel_detached_) {
                libusb_attach_kernel_driver(usb_dev_, usb_iface_);
                kernel_detached_ = false;
            }
            usb_iface_ = -1;
        }
        libusb_close(usb_dev_);
        usb_dev_ = nullptr;
    }
    if (usb_ctx_) {
        libusb_exit(usb_ctx_);
        usb_ctx_ = nullptr;
    }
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
        int chunk = static_cast<int>(std::min<size_t>(65536, total - sent));
        int xfer = 0;
        int rc = libusb_bulk_transfer(usb_dev_, ep_out_, buf.data() + sent, chunk, &xfer, 10000);
        if (rc != 0) {
            last_error_ = std::string("USB bulk OUT failed: ") + libusb_strerror(static_cast<libusb_error>(rc));
            return false;
        }
        sent += static_cast<size_t>(xfer);
    }
    // USB PTP ZLP if total is exact multiple of max packet size
    if (total > 0 && (total % max_pkt_out_) == 0) {
        int xfer = 0;
        libusb_bulk_transfer(usb_dev_, ep_out_, nullptr, 0, &xfer, 2000);
    }
    return true;
}

bool D5100UsbHardware::RecvContainer(uint16_t& out_type, uint16_t& out_code, uint32_t& out_txid,
                                     std::vector<uint8_t>& out_payload, int timeout_ms) {
    std::vector<uint8_t> first(65536);
    int xfer = 0;
    int rc = 0;
    // Skip any stray 0-byte ZLP before header
    for (int attempt = 0; attempt < 3; ++attempt) {
        rc = libusb_bulk_transfer(usb_dev_, ep_in_, first.data(), static_cast<int>(first.size()), &xfer, timeout_ms);
        if (rc != 0) {
            last_error_ = std::string("USB bulk IN header failed: ") + libusb_strerror(static_cast<libusb_error>(rc));
            return false;
        }
        if (xfer > 0) break;
    }
    if (xfer < 12) {
        last_error_ = "Short PTP container header: " + std::to_string(xfer) + " bytes";
        return false;
    }

    uint32_t total = Le32(first.data() + 0);
    out_type = Le16(first.data() + 4);
    out_code = Le16(first.data() + 6);
    out_txid = Le32(first.data() + 8);
    if (total < 12) {
        last_error_ = "Invalid PTP container length: " + std::to_string(total);
        return false;
    }

    size_t payload_len = static_cast<size_t>(total) - 12;
    out_payload.resize(payload_len);
    size_t got_payload = std::min<size_t>(payload_len, static_cast<size_t>(xfer - 12));
    if (got_payload > 0) {
        std::memcpy(out_payload.data(), first.data() + 12, got_payload);
    }

    size_t total_received = static_cast<size_t>(xfer);
    while (got_payload < payload_len) {
        int want = static_cast<int>(std::min<size_t>(65536, payload_len - got_payload));
        int n = 0;
        rc = libusb_bulk_transfer(usb_dev_, ep_in_, out_payload.data() + got_payload, want, &n, timeout_ms);
        if (rc != 0) {
            last_error_ = std::string("USB bulk IN data failed: ") + libusb_strerror(static_cast<libusb_error>(rc));
            return false;
        }
        got_payload += static_cast<size_t>(n);
        total_received += static_cast<size_t>(n);
    }

    // Consume trailing ZLP if the last bulk transfer filled an exact multiple of max_pkt_in_
    if (total > 0 && (total % max_pkt_in_) == 0 && total_received == total) {
        // Only consume if the camera actually sends a ZLP (very short timeout? NO:
        // Nikon D5100 PTP does NOT always send ZLP on exact multiples of 512 when container header carries exact length;
        // and our top loop already skips a 0-byte read before the next RESP container!).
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
        // Camera returned RESP without DATA (error response)
        data_out.clear();
        if (rc_out) *rc_out = code;
        if (code != 0x2001) {
            last_error_ = "PTP ReadData " + Hex16(op) + " returned rc=" + Hex16(code);
            return false;
        }
        return true;
    }
    if (type != 2) {
        last_error_ = "Expected PTP DATA (2) for " + Hex16(op) + ", got type=" + std::to_string(type);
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
        return false;
    }
    return true;
}

bool D5100UsbHardware::MemRead(uint32_t addr, uint32_t len, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(len);
    uint32_t off = 0;
    while (off < len) {
        uint32_t chunk = std::min<uint32_t>(96U * RAW_STRIDE16, len - off); // 958,464 B < 1 MiB
        std::vector<uint8_t> part;
        if (!PtpReadData(0xFE34, {addr + off, chunk, 0U}, part)) return false;
        out.insert(out.end(), part.begin(), part.end());
        off += chunk;
    }
    return true;
}

bool D5100UsbHardware::MemWrite(uint32_t addr, const uint8_t* data, size_t len) {
    uint32_t rel = addr - PARAM_BASE; // unsigned 32-bit wraparound per hardware contract
    return PtpWriteData(0xFD31, {rel, static_cast<uint32_t>(len), 0U}, data, len);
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
            return false;
        }
        SleepMs(50);
    }
    last_error_ = "DeviceReady timeout";
    return false;
}

bool D5100UsbHardware::ExecMbox(uint32_t cmd, uint32_t count, uint32_t apgc, MboxStatus* out) {
    if (mock_mode_) {
        if (out) {
            out->state = (cmd == 4) ? 4U : 1U;
            out->last_cmd = cmd;
            out->dt_ms = 120U;
            out->therm_raw = 0x01E0;
            out->lv_rem_sec = 30000U;
        }
        last_temp_c_ = 22.0;
        return true;
    }
    uint8_t mb[16];
    PutBe32(mb + 0, cmd);
    PutBe32(mb + 4, count);
    // Keep both gain fields in the on-camera mailbox ABI.
    PutBe32(mb + 8, apgc);
    PutBe32(mb + 12, apgc);
    if (!MemWrite(MBOX_ADDR, mb, sizeof(mb))) return false;

    uint8_t trig[4];
    PutBe32(trig, PAYLOAD_ADDR);
    if (!MemWrite(TRIGGER_ADDR, trig, sizeof(trig))) return false;

    std::vector<uint8_t> st;
    if (!MemRead(MBOX_ADDR + 0x20U, 32, st)) return false;
    if (st.size() < 32) {
        last_error_ = "Short mailbox status readback";
        return false;
    }

    MboxStatus ms;
    ms.state      = Be32(st.data() + 0);
    ms.seq        = Be32(st.data() + 4);
    ms.last_cmd   = Be32(st.data() + 8);
    ms.dt_ms      = Be32(st.data() + 12);
    ms.irq53      = Be32(st.data() + 16);
    ms.irq31      = Be32(st.data() + 20);
    ms.therm_raw  = Be32(st.data() + 24);
    ms.lv_rem_sec = Be32(st.data() + 28);
    last_temp_c_ = ThermToC(ms.therm_raw);
    if (out) *out = ms;
    if (ms.state == 2U || (cmd >= 7 && cmd <= 10 && ms.last_cmd != cmd)) {
        last_error_ = "Mailbox did not acknowledge cmd=" + std::to_string(cmd);
        return false;
    }
    return true;
}

bool D5100UsbHardware::Integrate(ShutterTiming timing, uint32_t apgc, const std::function<bool()>& abort) {
    if (!is_open_ || !timing.packet) {
        last_error_ = "Camera closed or invalid shutter timing";
        return false;
    }
    if (mock_mode_) return true;
    MboxStatus status;
    const uint32_t arm = timing.hold_ms ? 9 : 7;
    if (!ExecMbox(arm, timing.packet, apgc, &status)) return false;
    if (status.state != 1) {
        last_error_ = "D5100 did not arm the exposure";
        return false;
    }
    const int64_t start = NowMs();
    uint32_t seq = status.seq;
    uint32_t cmd = timing.hold_ms ? 10 : 8;
    bool cancelled = false;
    for (;;) {
        cancelled = cancelled || (abort && abort());
        const uint32_t target = cmd == 10 && !cancelled ? timing.hold_ms : 0;
        if (!ExecMbox(cmd, target, 0, &status)) return false;
        const auto elapsed = NowMs() - start;
        if (status.seq != ++seq || elapsed > timing.seconds * 1020 + 5000) {
            last_error_ = "Stale or late shutter response";
            return false;
        }
        if (status.state == 1U) {
            if (!cancelled && elapsed + 100 < timing.seconds * 980) {
                last_error_ = "Frame arrived too early for the requested integration";
                return false;
            }
            return true;
        }
        if (status.state == 5 && target) continue;
        if (status.state != 3) {
            last_error_ = "Unexpected shutter state";
            return false;
        }
        cmd = 8;
    }
}

bool D5100UsbHardware::Open(int gain) {
    if (is_open_) return true;
    last_error_.clear();

    if (mock_mode_) {
        is_open_ = true;
        last_temp_c_ = 22.0;
        return true;
    }

    std::string ppath = FindPayloadPath(payload_path_);
    if (ppath.empty()) {
        last_error_ = std::string("Cannot locate ") + PAYLOAD_NAME + " (set FRELIT_PAYLOAD or copy next to binary)";
        return false;
    }
    {
        std::ifstream ifs(ppath, std::ios::binary);
        payload_.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        if (payload_.size() != PAYLOAD_SIZE) {
            last_error_ = "Invalid payload size (" + std::to_string(payload_.size()) + ") at " + ppath;
            return false;
        }
        // Guard against installing the older, same-sized payload without the timed hold commands.
        if (crc32(0, payload_.data(), payload_.size()) != 0x3CA90A1AUL) {
            last_error_ = "D5100 payload version mismatch. Rebuild the driver and payload together.";
            return false;
        }
    }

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
            SleepMs(300);
            if (!DeviceReady()) { Close(); return false; }
        }
        if (!GetProp(0x500D, orig_shutter_)) { Close(); return false; }
        if (orig_shutter_.size() >= 4 && Le32(orig_shutter_.data()) == 0xFFFFFFFFU) {
            std::vector<uint8_t> s(4);
            PutLe32(s.data(), 1000U);
            if (!SetProp(0x500D, s)) { Close(); return false; }
            shutter_changed_ = true;
            SleepMs(200);
            if (!DeviceReady()) { Close(); return false; }
        }
        if (!orig_media_.empty() && orig_media_[0] != 1) {
            if (!SetProp(0xD10B, {1})) { Close(); return false; }
            media_changed_ = true;
            SleepMs(300);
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
                SleepMs(100);
                std::vector<uint8_t> lv;
                if (GetProp(0xD1A2, lv) && !lv.empty() && lv[0] == 1) break;
            }
        }
        if (!SetProp(0xD1A3, {3})) { Close(); return false; }
        zoom_changed_ = true;
        if (!DeviceReady()) { Close(); return false; }
        SleepMs(350);
        for (int i = 0; i < 10; ++i) {
            std::vector<uint8_t> jpeg;
            if (PtpReadData(0x9203, {}, jpeg)) break;
            SleepMs(100);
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

        // Auto-recover if a previous session exited abnormally while resident MODE 0 was still active
        std::vector<uint8_t> act;
        if (MemRead(MBOX_ADDR + 0x10CU, 4, act) && act.size() >= 4 && Be32(act.data()) == 1U) {
            std::fprintf(stderr, "[frelit] Stale resident MODE 0 session detected; running CMD_CLEANUP auto-recovery...\n");
            MboxStatus cst;
            if (ExecMbox(4, 0, 0, &cst)) {
                lv_started_ = true;
                SleepMs(350);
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
        if (!ExecMbox(1, 1, GainToApgc(gain), &st)) {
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
        Close();
        return false;
    }
}

void D5100UsbHardware::Close() {
    if (mock_mode_) {
        is_open_ = false;
        return;
    }
    if (usb_dev_) {
        if (resident_active_) {
            MboxStatus st;
            if (ExecMbox(4, 0, 0, &st)) {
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

bool D5100UsbHardware::ReadMainFrame(int start_x, int start_y, int num_x, int num_y, int bin,
                                     double mock_dur_sec, std::vector<uint16_t>& out) {
    if (bin < 1 || bin > MAIN_MAX_BIN || start_x < 0 || start_x >= MAIN_WIDTH ||
        start_y < 0 || start_y >= MAIN_HEIGHT || num_x < 1 || num_y < 1 ||
        num_x > (MAIN_WIDTH - start_x) / bin || num_y > (MAIN_HEIGHT - start_y) / bin) {
        last_error_ = "Main readout window is outside the active image area";
        return false;
    }
    if (mock_mode_) {
        MakeMockFrame(num_x, num_y, mock_dur_sec, out);
        return true;
    }
    std::vector<uint8_t> raw;
    uint32_t addr = MAIN_BUF + static_cast<uint32_t>(MAIN_ROW0 + start_y) * RAW_STRIDE16;
    if (!MemRead(addr, static_cast<uint32_t>(num_y * bin) * RAW_STRIDE16, raw)) return false;

    out.assign(static_cast<size_t>(num_x) * static_cast<size_t>(num_y), 0);
    if (bin == 1) {
        for (int y = 0; y < num_y; ++y) {
            const uint8_t* row = raw.data() + static_cast<size_t>(y) * RAW_STRIDE16;
            uint16_t* dst = out.data() + static_cast<size_t>(y) * num_x;
            for (int x = 0; x < num_x; ++x) {
                int sx = MAIN_COL0 + start_x + x;
                dst[x] = static_cast<uint16_t>(((row[2 * sx] << 8) | row[2 * sx + 1]) & 0x3FFF);
            }
        }
    } else {
        for (int y = 0; y < num_y; ++y) {
            uint16_t* dst = out.data() + static_cast<size_t>(y) * num_x;
            for (int x = 0; x < num_x; ++x) {
                int sum = 0;
                int bx = MAIN_COL0 + start_x + x * bin;
                int by = y * bin;
                for (int dy = 0; dy < bin; ++dy) {
                    const uint8_t* row = raw.data() + static_cast<size_t>(by + dy) * RAW_STRIDE16;
                    for (int dx = 0; dx < bin; ++dx) {
                        int sx = bx + dx;
                        sum += ((row[2 * sx] << 8) | row[2 * sx + 1]) & 0x3FFF;
                    }
                }
                dst[x] = static_cast<uint16_t>(sum / (bin * bin));
            }
        }
    }
    return true;
}

} // namespace frelit
