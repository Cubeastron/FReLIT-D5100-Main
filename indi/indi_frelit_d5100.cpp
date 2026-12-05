// FReLIT-CMOS native INDI camera driver (Nikon D5100 v1.01b / Sony IMX071)
// FRELIT_MAIN_ONLY exposes one 4928 x 3264 Full Frame camera.
// Exposes ONE USB-connected stock Nikon D5100 as TWO independent INDI::CCD devices:
//   - "FReLIT D5100 Main"  : 4928 x 2912 native 14-bit RGGB (4.78 um), long exposure + PS06 sleep
//   - "FReLIT D5100 Guide" : 2464 x 240  2x2 mono (9.56 um, default) or 4928 x 240 RGGB (FRELIT_RAW_GUIDE=1)
//
// Environment flags (optional):
//   FRELIT_MOCK=1       - Run offline synthetic star-field simulation without hardware
//   FRELIT_RAW_GUIDE=1  - Expose Guide band as full 4928 x 240 RGGB instead of 2464 x 240 2x2 mono
//   FRELIT_PAYLOAD=...  - Explicit path to vcmos_d5100_raw14.bin (1792 bytes)

#include "d5100_ptp_usb.h"

#include <indiccd.h>
#include <indipropertynumber.h>
#include <indiversion.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

static constexpr int GUIDE_PAD_Y = 60; // 120 active binned rows + 2*60 pad = 240 rows for guider star boxes

bool EnvFlag(const char* name) {
    const char* v = std::getenv(name);
    return v && (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0 || std::strcmp(v, "TRUE") == 0);
}

class FReLITCamera;

// Shared single-hardware arbiter running the verified FReLIT-CMOS timing state machine
class FReLITController {
public:
    static FReLITController& Instance() {
        static FReLITController inst;
        return inst;
    }

    bool RawGuide() const { return raw_guide_; }
    bool MockMode() const { return mock_mode_; }

    void RegisterCamera(bool is_main, FReLITCamera* cam) {
        std::lock_guard<std::mutex> lk(mu_);
        if (is_main) main_cam_ = cam;
        else guide_cam_ = cam;
    }

    bool AcquireHardware(bool is_main, std::string& err_out);
    void ReleaseHardware(bool is_main);

    void SetGain(bool is_main, int gain) {
        std::lock_guard<std::mutex> lk(mu_);
        if (is_main) main_gain_ = std::clamp(gain, 0, 300);
        else guide_gain_ = std::clamp(gain, 0, 300);
    }

    bool RequestMainExposure(double dur_sec, int sx, int sy, int nx, int ny, int bin);
    bool RequestGuideExposure(double dur_sec, int sx, int sy, int nx, int ny);
    void AbortExposure(bool is_main);

    double LastTempC() {
        std::lock_guard<std::mutex> lk(mu_);
        return hw_.LastTempC();
    }

    void Shutdown() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            running_ = false;
            main_connected_ = false;
            guide_connected_ = false;
            cv_.notify_all();
        }
        if (worker_.joinable()) worker_.join();
        hw_.Close();
    }

private:
    FReLITController()
        : mock_mode_(EnvFlag("FRELIT_MOCK")),
          raw_guide_(!frelit::MAIN_ONLY && EnvFlag("FRELIT_RAW_GUIDE")),
          hw_(mock_mode_) {
        worker_ = std::thread(&FReLITController::HardwareLoop, this);
    }

    ~FReLITController() {
        Shutdown();
    }

    void HardwareLoop();

    bool mock_mode_ = false;
    bool raw_guide_ = false;
    frelit::D5100UsbHardware hw_;

    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable conn_cv_;
    bool running_ = true;
    std::thread worker_;

    FReLITCamera* main_cam_ = nullptr;
    FReLITCamera* guide_cam_ = nullptr;

    bool main_connected_ = false;
    bool guide_connected_ = false;
    bool open_pending_ = false;
    bool open_done_ = false;
    bool open_ok_ = false;
    std::string open_err_;
    bool close_pending_ = false;
    bool close_done_ = false;

    int main_gain_ = 100;
    int guide_gain_ = 0;

    // Pending main request
    bool main_req_ = false;
    bool main_abort_ = false;
    double main_req_dur_ = 1.0;
    int main_sx_ = 0, main_sy_ = 0, main_nx_ = frelit::MAIN_WIDTH, main_ny_ = frelit::MAIN_HEIGHT, main_bin_ = 1;

    // Pending guide request
    bool guide_req_ = false;
    bool guide_abort_ = false;
    double guide_req_dur_ = 0.2;
    int guide_sx_ = 0, guide_sy_ = 0, guide_nx_ = frelit::MAIN_WIDTH / 2, guide_ny_ = frelit::GUIDE_ROWS;
};

class FReLITCamera : public INDI::CCD {
public:
    explicit FReLITCamera(bool is_main)
        : is_main_(is_main), raw_guide_(FReLITController::Instance().RawGuide()) {
        setVersion(1, 0);
        setDeviceName(getDefaultName());
        FReLITController::Instance().RegisterCamera(is_main_, this);
    }

    ~FReLITCamera() override = default;

    const char* getDefaultName() override {
        if (frelit::MAIN_ONLY) return "FReLIT D5100 Full Frame";
        return is_main_ ? "FReLIT D5100 Main" : "FReLIT D5100 Guide";
    }

    bool initProperties() override {
        INDI::CCD::initProperties();

        uint32_t cap = CCD_CAN_ABORT;
        if (is_main_) {
            cap |= CCD_CAN_SUBFRAME | CCD_CAN_BIN | CCD_HAS_BAYER;
        } else if (raw_guide_) {
            cap |= CCD_HAS_BAYER;
        }
        SetCCDCapability(cap);

        GainNP.fill(getDeviceName(), "CCD_GAIN", "Gain", MAIN_CONTROL_TAB, IP_RW, 60, IPS_IDLE);
        GainNP[0].fill("GAIN", "Gain (0-300)", "%.0f", 0, 300, 10, is_main_ ? 100 : 0);

        addDebugControl();
        return true;
    }

    bool updateProperties() override {
        INDI::CCD::updateProperties();
        if (isConnected()) {
            if (is_main_) {
                SetCCDParams(frelit::MAIN_WIDTH, frelit::MAIN_HEIGHT, 16, 4.78f, 4.78f);
                PrimaryCCD.setMinMaxStep("CCD_EXPOSURE", "CCD_EXPOSURE_VALUE", 0.1, 3600.0, 0.01, false);
                PrimaryCCD.setMinMaxStep("CCD_BINNING", "HOR_BIN", 1, frelit::MAIN_MAX_BIN, 1, false);
                PrimaryCCD.setMinMaxStep("CCD_BINNING", "VER_BIN", 1, frelit::MAIN_MAX_BIN, 1, false);
            } else if (raw_guide_) {
                SetCCDParams(frelit::MAIN_WIDTH, frelit::GUIDE_ROWS, 16, 4.78f, 4.78f);
                PrimaryCCD.setMinMaxStep("CCD_EXPOSURE", "CCD_EXPOSURE_VALUE", 0.1, 10.0, 0.01, false);
            } else {
                const int gw = frelit::MAIN_WIDTH / 2;
                const int gh = frelit::GUIDE_ROWS / 2 + 2 * GUIDE_PAD_Y; // 240
                SetCCDParams(gw, gh, 16, 9.56f, 9.56f);
                PrimaryCCD.setMinMaxStep("CCD_EXPOSURE", "CCD_EXPOSURE_VALUE", 0.1, 10.0, 0.01, false);
            }
            if (is_main_ || raw_guide_) {
#if INDI_VERSION_MAJOR > 2 || (INDI_VERSION_MAJOR == 2 && INDI_VERSION_MINOR >= 1)
                BayerTP[CFA_OFFSET_X].setText("0");
                BayerTP[CFA_OFFSET_Y].setText("0");
                BayerTP[CFA_TYPE].setText("RGGB");
                BayerTP.apply();
#else
                IUSaveText(&BayerT[0], "0");
                IUSaveText(&BayerT[1], "0");
                IUSaveText(&BayerT[2], "RGGB");
                IDSetText(&BayerTP, nullptr);
#endif
            }
            PrimaryCCD.setNAxis(2);
            defineProperty(GainNP);
#if INDI_VERSION_MAJOR > 2 || (INDI_VERSION_MAJOR == 2 && INDI_VERSION_MINOR >= 1)
            TemperatureNP.setPermission(IP_RO);
            TemperatureNP[0].setValue(FReLITController::Instance().LastTempC());
            TemperatureNP.setState(IPS_OK);
            defineProperty(TemperatureNP);
#else
            TemperatureNP.p = IP_RO;
            TemperatureN[0].value = FReLITController::Instance().LastTempC();
            TemperatureNP.s = IPS_OK;
            defineProperty(&TemperatureNP);
#endif
        } else {
            deleteProperty(GainNP);
#if INDI_VERSION_MAJOR > 2 || (INDI_VERSION_MAJOR == 2 && INDI_VERSION_MINOR >= 1)
            deleteProperty(TemperatureNP);
#else
            deleteProperty(TemperatureNP.name);
#endif
        }
        return true;
    }

    bool Connect() override {
        std::string err;
        if (!FReLITController::Instance().AcquireHardware(is_main_, err)) {
            LOGF_ERROR("Failed to open Nikon D5100: %s", err.c_str());
            return false;
        }
        FReLITController::Instance().SetGain(is_main_, static_cast<int>(GainNP[0].getValue()));
        LOGF_INFO("%s connected (mock=%s, temp=%.1fC).",
                  getDeviceName(),
                  FReLITController::Instance().MockMode() ? "true" : "false",
                  FReLITController::Instance().LastTempC());
        return true;
    }

    bool Disconnect() override {
        FReLITController::Instance().AbortExposure(is_main_);
        FReLITController::Instance().ReleaseHardware(is_main_);
        LOGF_INFO("%s disconnected.", getDeviceName());
        return true;
    }

    bool ISNewNumber(const char* dev, const char* name, double values[], char* names[], int n) override {
        if (dev != nullptr && std::strcmp(dev, getDeviceName()) == 0) {
            if (GainNP.isNameMatch(name)) {
                GainNP.update(values, names, n);
                int g = static_cast<int>(std::round(GainNP[0].getValue()));
                g = std::clamp(g, 0, 300);
                GainNP[0].setValue(g);
                FReLITController::Instance().SetGain(is_main_, g);
                GainNP.setState(IPS_OK);
                GainNP.apply();
                return true;
            }
        }
        return INDI::CCD::ISNewNumber(dev, name, values, names, n);
    }

    bool UpdateCCDFrame(int x, int y, int w, int h) override {
        if (!is_main_) {
            // Guide band always delivers full strip for maximum guide-star coverage
            return true;
        }
        if (w < 16 || h < 16 || x < 0 || y < 0 ||
            x + w > PrimaryCCD.getXRes() || y + h > PrimaryCCD.getYRes()) {
            LOGF_ERROR("Invalid subframe (%d,%d) %dx%d", x, y, w, h);
            return false;
        }
        // Keep even Bayer alignment
        x &= ~1; y &= ~1; w &= ~1; h &= ~1;
        PrimaryCCD.setFrame(x, y, w, h);
        int bin = std::max(1, PrimaryCCD.getBinX());
        PrimaryCCD.setFrameBufferSize((w / bin) * (h / bin) * 2);
        return true;
    }

    bool UpdateCCDBin(int binx, int /*biny*/) override {
        if (!is_main_) return true;
        int b = std::clamp(binx, 1, frelit::MAIN_MAX_BIN);
        PrimaryCCD.setBin(b, b);
        int subW = PrimaryCCD.getSubW();
        int subH = PrimaryCCD.getSubH();
        PrimaryCCD.setFrameBufferSize((subW / b) * (subH / b) * 2);
        return true;
    }

    bool StartExposure(float duration) override {
        double dur = std::max<double>(0.1, duration);
        PrimaryCCD.setExposureDuration(dur);
        InExposure = true;

        if (is_main_) {
            int bin = std::max(1, PrimaryCCD.getBinX());
            int sx = PrimaryCCD.getSubX();
            int sy = PrimaryCCD.getSubY();
            int nx = PrimaryCCD.getSubW() / bin;
            int ny = PrimaryCCD.getSubH() / bin;
            if (!FReLITController::Instance().RequestMainExposure(dur, sx, sy, nx, ny, bin)) {
                InExposure = false;
                return false;
            }
        } else {
            int nx = PrimaryCCD.getXRes();
            int ny = PrimaryCCD.getYRes();
            if (!FReLITController::Instance().RequestGuideExposure(dur, 0, 0, nx, ny)) {
                InExposure = false;
                return false;
            }
        }
        return true;
    }

    bool AbortExposure() override {
        FReLITController::Instance().AbortExposure(is_main_);
        InExposure = false;
        return true;
    }

    void OnExposureProgress(double remaining_sec) {
        if (isConnected() && InExposure) {
            PrimaryCCD.setExposureLeft(std::max(0.0, remaining_sec));
        }
    }

    void OnTemperatureUpdate(double temp_c) {
        if (isConnected()) {
#if INDI_VERSION_MAJOR > 2 || (INDI_VERSION_MAJOR == 2 && INDI_VERSION_MINOR >= 1)
            if (std::fabs(TemperatureNP[0].getValue() - temp_c) >= 0.1) {
                TemperatureNP[0].setValue(temp_c);
                TemperatureNP.setState(IPS_OK);
                TemperatureNP.apply();
            }
#else
            if (std::fabs(TemperatureN[0].value - temp_c) >= 0.1) {
                TemperatureN[0].value = temp_c;
                TemperatureNP.s = IPS_OK;
                IDSetNumber(&TemperatureNP, nullptr);
            }
#endif
        }
    }

    void OnFrameReady(const std::vector<uint16_t>& pixels, int w, int h) {
        if (!isConnected()) return;
        size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * sizeof(uint16_t);
        if (static_cast<size_t>(PrimaryCCD.getFrameBufferSize()) != bytes) {
            PrimaryCCD.setFrameBufferSize(static_cast<int>(bytes));
        }
        uint8_t* dst = PrimaryCCD.getFrameBuffer();
        if (dst && pixels.size() * sizeof(uint16_t) >= bytes) {
            std::memcpy(dst, pixels.data(), bytes);
        }
        InExposure = false;
        PrimaryCCD.setExposureLeft(0.0);
        ExposureComplete(&PrimaryCCD);
    }

    void OnExposureError(const std::string& msg) {
        if (!isConnected()) return;
        LOGF_ERROR("%s exposure error: %s", getDeviceName(), msg.c_str());
        InExposure = false;
        PrimaryCCD.setExposureFailed();
    }

private:
    bool is_main_ = true;
    bool raw_guide_ = false;
    INDI::PropertyNumber GainNP {1};
};

bool FReLITController::AcquireHardware(bool is_main, std::string& err_out) {
    std::unique_lock<std::mutex> lk(mu_);
    if (is_main) main_connected_ = true;
    else guide_connected_ = true;

    if (hw_.IsOpen()) return true;

    open_pending_ = true;
    open_done_ = false;
    cv_.notify_all();
    conn_cv_.wait(lk, [&]() { return open_done_ || !running_; });
    if (!open_ok_) {
        if (is_main) main_connected_ = false;
        else guide_connected_ = false;
        err_out = open_err_;
        return false;
    }
    return true;
}

void FReLITController::ReleaseHardware(bool is_main) {
    std::unique_lock<std::mutex> lk(mu_);
    if (is_main) {
        main_connected_ = false;
        main_req_ = false;
        main_abort_ = true;
    } else {
        guide_connected_ = false;
        guide_req_ = false;
        guide_abort_ = true;
    }
    if (!main_connected_ && !guide_connected_ && hw_.IsOpen()) {
        close_pending_ = true;
        close_done_ = false;
        cv_.notify_all();
        conn_cv_.wait_for(lk, std::chrono::seconds(15), [&]() { return close_done_ || !running_; });
    } else {
        cv_.notify_all();
    }
}

bool FReLITController::RequestMainExposure(double dur_sec, int sx, int sy, int nx, int ny, int bin) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!hw_.IsOpen()) return false;
    main_req_dur_ = dur_sec;
    main_sx_ = sx; main_sy_ = sy; main_nx_ = nx; main_ny_ = ny; main_bin_ = bin;
    main_abort_ = false;
    main_req_ = true;
    cv_.notify_all();
    return true;
}

bool FReLITController::RequestGuideExposure(double dur_sec, int sx, int sy, int nx, int ny) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!hw_.IsOpen()) return false;
    guide_req_dur_ = dur_sec;
    guide_sx_ = sx; guide_sy_ = sy; guide_nx_ = nx; guide_ny_ = ny;
    guide_abort_ = false;
    guide_req_ = true;
    cv_.notify_all();
    return true;
}

void FReLITController::AbortExposure(bool is_main) {
    std::lock_guard<std::mutex> lk(mu_);
    if (is_main) {
        main_abort_ = true;
        main_req_ = false;
    } else {
        guide_abort_ = true;
        guide_req_ = false;
    }
    cv_.notify_all();
}

void FReLITController::HardwareLoop() {
    int64_t last_hb_ms = frelit::NowMs();
    int64_t last_prog_ms = last_hb_ms;
    int64_t guide_reset_start_ms = last_hb_ms;
    bool guide_armed = false;
    int64_t guide_read_start_ms = 0;
    bool main_active = false;
    int64_t main_end_ms = 0;
    double main_dur_active = 0.0;
    int m_sx = 0, m_sy = 0, m_nx = frelit::MAIN_WIDTH, m_ny = frelit::MAIN_HEIGHT, m_bin = 1;

    while (true) {
        bool do_open = false, do_close = false;
        int init_gg = 0, init_mg = 100;
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (!running_) break;
            if (open_pending_) {
                do_open = true;
                open_pending_ = false;
                init_mg = main_gain_;
                init_gg = frelit::MAIN_ONLY ? init_mg : guide_gain_;
            } else if (close_pending_) {
                do_close = true;
                close_pending_ = false;
            } else if (!hw_.IsOpen()) {
                cv_.wait_for(lk, std::chrono::milliseconds(50));
                continue;
            }
        }

        if (do_open) {
            bool ok = hw_.Open(init_gg, init_mg);
            {
                std::lock_guard<std::mutex> lk(mu_);
                open_ok_ = ok;
                open_err_ = hw_.LastError();
                open_done_ = true;
            }
            conn_cv_.notify_all();
            if (ok) {
                last_hb_ms = frelit::NowMs();
                guide_reset_start_ms = last_hb_ms;
                guide_armed = false;
                main_active = false;
            }
            continue;
        }
        if (do_close) {
            hw_.Close();
            guide_armed = false;
            main_active = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                close_done_ = true;
            }
            conn_cv_.notify_all();
            continue;
        }

        // 1. Check Main abort / start
        bool start_main = false;
        int mg = 100, gg = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            mg = main_gain_;
            gg = frelit::MAIN_ONLY ? mg : guide_gain_;
            if (main_abort_) {
                main_abort_ = false;
                main_req_ = false;
                main_active = false;
            }
            if (!main_active && main_req_) {
                main_req_ = false;
                start_main = true;
                main_dur_active = main_req_dur_;
                m_sx = main_sx_; m_sy = main_sy_; m_nx = main_nx_; m_ny = main_ny_; m_bin = main_bin_;
            }
        }

        if (start_main) {
            int64_t tm0 = frelit::NowMs();
            frelit::MboxStatus st;
            bool ok = hw_.ExecMbox(6, 1, frelit::GainToApgc(gg), frelit::GainToApgc(mg), &st);
            if (!ok) {
                if (main_cam_) main_cam_->OnExposureError(hw_.LastError());
            } else {
                int64_t now = frelit::NowMs();
                guide_reset_start_ms = tm0;
                guide_armed = false;
                last_hb_ms = now;
                main_active = true;
                main_end_ms = now + static_cast<int64_t>(std::llround(main_dur_active * 1000.0));
                std::fprintf(stderr, "[frelit][main] START dur=%.2fs gain=%d (APGC=0x%02X) %dx%d bin=%d\n",
                             main_dur_active, mg, frelit::GainToApgc(mg), m_nx, m_ny, m_bin);
            }
        }

        // 2. Finish Main exposure when due (highest priority)
        int64_t now = frelit::NowMs();
        if (main_active && now >= main_end_ms) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                mg = main_gain_;
                gg = frelit::MAIN_ONLY ? mg : guide_gain_;
            }
            int64_t t0 = frelit::NowMs();
            frelit::MboxStatus st;
            bool ok = hw_.ExecMbox(3, 1, frelit::GainToApgc(gg), frelit::GainToApgc(mg), &st);
            // Invalidate Guide arming BEFORE USB download so ReadMainFrame never leaks into next Guide frame
            guide_reset_start_ms = t0;
            guide_armed = false;

            std::vector<uint16_t> frame;
            if (ok) {
                ok = hw_.ReadMainFrame(m_sx, m_sy, m_nx, m_ny, m_bin, main_dur_active, frame);
            }
            int64_t dt = frelit::NowMs() - t0;
            main_active = false;
            last_hb_ms = frelit::NowMs();

            if (ok && main_cam_) {
                main_cam_->OnTemperatureUpdate(hw_.LastTempC());
                main_cam_->OnFrameReady(frame, m_nx, m_ny);
                std::fprintf(stderr, "[frelit][main] DONE %dx%d 14-bit (read+dl=%lldms)\n",
                             m_nx, m_ny, static_cast<long long>(dt));
            } else if (!ok && main_cam_) {
                main_cam_->OnExposureError(hw_.LastError());
            }
            continue;
        }

        // 3. Service Guide exposure (exact row-to-row self-canceling flush + readout)
        bool want_guide = false;
        double g_dur = 0.2;
        int gsx = 0, gsy = 0, gnx = 0, gny = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            gg = guide_gain_;
            if (guide_abort_) {
                guide_abort_ = false;
                guide_req_ = false;
                guide_armed = false;
            } else if (guide_req_) {
                want_guide = true;
                g_dur = guide_req_dur_;
                gsx = guide_sx_; gsy = guide_sy_; gnx = guide_nx_; gny = guide_ny_;
            }
        }

        if (want_guide) {
            int64_t g_exp_ms = static_cast<int64_t>(std::llround(g_dur * 1000.0));
            now = frelit::NowMs();
            if (!guide_armed) {
                bool main_would_clobber = main_active && (main_end_ms - now) < (g_exp_ms + 150);
                if (!main_would_clobber) {
                    int64_t tf0 = frelit::NowMs();
                    frelit::MboxStatus st;
                    if (!hw_.ExecMbox(2, 1, frelit::GainToApgc(gg), frelit::GUIDE_FM, &st)) {
                        {
                            std::lock_guard<std::mutex> lk(mu_);
                            guide_req_ = false;
                        }
                        if (guide_cam_) guide_cam_->OnExposureError(hw_.LastError());
                    } else {
                        guide_reset_start_ms = tf0;
                        guide_read_start_ms = tf0 + g_exp_ms;
                        guide_armed = true;
                        last_hb_ms = frelit::NowMs();
                    }
                }
            }
            if (guide_armed) {
                now = frelit::NowMs();
                if (now >= guide_read_start_ms) {
                    int64_t tr0 = frelit::NowMs();
                    int64_t hw_exp_ms = tr0 - guide_reset_start_ms;
                    frelit::MboxStatus st;
                    bool ok = hw_.ExecMbox(2, 1, frelit::GainToApgc(gg), frelit::GUIDE_FM, &st);
                    guide_reset_start_ms = tr0;
                    guide_armed = false;

                    std::vector<uint16_t> gframe;
                    if (ok) {
                        if (raw_guide_) {
                            ok = hw_.ReadGuideFrame(gsx, gsy, gnx, gny, true, g_dur, gframe);
                        } else {
                            // Read 2464 x 120 native 2x2 mono and pad top/bottom by GUIDE_PAD_Y to 2464 x 240
                            const int act_w = frelit::MAIN_WIDTH / 2;
                            const int act_h = frelit::GUIDE_ROWS / 2;
                            std::vector<uint16_t> active;
                            ok = hw_.ReadGuideFrame(0, 0, act_w, act_h, false, g_dur, active);
                            if (ok) {
                                uint16_t pad_val = active.empty() ? 0 : active[act_w / 2];
                                gframe.assign(static_cast<size_t>(gnx) * static_cast<size_t>(gny), pad_val);
                                int copy_w = std::min(act_w, gnx);
                                int copy_h = std::min(act_h, std::max(0, gny - GUIDE_PAD_Y));
                                for (int y = 0; y < copy_h; ++y) {
                                    std::memcpy(gframe.data() + static_cast<size_t>(y + GUIDE_PAD_Y) * gnx,
                                                active.data() + static_cast<size_t>(y) * act_w,
                                                static_cast<size_t>(copy_w) * sizeof(uint16_t));
                                }
                            }
                        }
                    }
                    int64_t dt = frelit::NowMs() - tr0;
                    last_hb_ms = frelit::NowMs();
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        guide_req_ = false;
                    }
                    if (ok && guide_cam_) {
                        guide_cam_->OnTemperatureUpdate(hw_.LastTempC());
                        guide_cam_->OnFrameReady(gframe, gnx, gny);
                        std::fprintf(stderr, "[frelit][guide] DONE %dx%d 14-bit (hw_exp=%lldms, cmd2=%ums, read+dl=%lldms)\n",
                                     gnx, gny, static_cast<long long>(hw_exp_ms), st.dt_ms, static_cast<long long>(dt));
                    } else if (!ok && guide_cam_) {
                        guide_cam_->OnExposureError(hw_.LastError());
                    }
                    continue;
                }
            }
        }

        // 4. Periodic progress update (250 ms) + mirror-hold keep-alive heartbeat (60 s)
        now = frelit::NowMs();
        if (now - last_prog_ms >= 250) {
            last_prog_ms = now;
            if (main_active && main_cam_) {
                main_cam_->OnExposureProgress(std::max(0.0, (main_end_ms - now) / 1000.0));
            }
            if (guide_armed && guide_cam_) {
                guide_cam_->OnExposureProgress(std::max(0.0, (guide_read_start_ms - now) / 1000.0));
            }
        }
        if (now - last_hb_ms >= 60000) {
            frelit::MboxStatus st;
            if (hw_.ExecMbox(5, 0, 0, 0, &st)) {
                last_hb_ms = frelit::NowMs();
                if (main_cam_) main_cam_->OnTemperatureUpdate(hw_.LastTempC());
                if (guide_cam_) guide_cam_->OnTemperatureUpdate(hw_.LastTempC());
            }
        }

        // Compute tight wait timeout until next deadline
        int64_t wait_ms = 50;
        if (main_active) wait_ms = std::min(wait_ms, std::max<int64_t>(1, main_end_ms - now));
        if (guide_armed) wait_ms = std::min(wait_ms, std::max<int64_t>(1, guide_read_start_ms - now));
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(wait_ms));
        }
    }
}

void HandleSignal(int) {
    FReLITController::Instance().Shutdown();
    std::_Exit(0);
}

struct SignalRegistrar {
    SignalRegistrar() {
        std::signal(SIGTERM, HandleSignal);
        std::signal(SIGINT, HandleSignal);
    }
};
static SignalRegistrar g_sig_reg;

// Register the devices exposed by this executable.
static std::unique_ptr<FReLITCamera> g_main_camera(new FReLITCamera(true));
#ifndef FRELIT_MAIN_ONLY
static std::unique_ptr<FReLITCamera> g_guide_camera(new FReLITCamera(false));
#endif

} // namespace
