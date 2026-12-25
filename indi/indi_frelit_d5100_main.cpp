// Full-frame Nikon D5100 camera for INDI.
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
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int64_t HEARTBEAT_MS = frelit::IDLE_HEARTBEAT_MS;
constexpr int POLL_MS = 250;

std::atomic<bool> terminate_requested {false};
static_assert(std::atomic<bool>::is_always_lock_free);

void HandleSignal(int) {
    terminate_requested.store(true, std::memory_order_relaxed);
}

bool MockEnabled() {
    const char* value = std::getenv("FRELIT_MOCK");
    return value && (std::strcmp(value, "1") == 0 ||
                     std::strcmp(value, "true") == 0 ||
                     std::strcmp(value, "TRUE") == 0);
}

class FReLITCamera : public INDI::CCD {
public:
    FReLITCamera() {
        setVersion(1, 3);
        setDeviceName(getDefaultName());
        std::signal(SIGTERM, HandleSignal);
        std::signal(SIGINT, HandleSignal);
        worker_ = std::thread(&FReLITCamera::HardwareLoop, this);
    }

    ~FReLITCamera() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
        worker_.join();
    }

    const char* getDefaultName() override {
        return "FReLIT D5100 Full Frame";
    }

    bool initProperties() override {
        INDI::CCD::initProperties();
        SetCCDCapability(CCD_CAN_ABORT | CCD_CAN_SUBFRAME | CCD_CAN_BIN | CCD_HAS_BAYER);
        gain_property_.fill(getDeviceName(), "CCD_GAIN", "Gain", MAIN_CONTROL_TAB, IP_RW, 60, IPS_IDLE);
        gain_property_[0].fill("GAIN", "Gain (0-300)", "%.0f", 0, 300, 10, 100);
        addDebugControl();
        return true;
    }

    bool updateProperties() override {
        // The base class publishes CCD_EXPOSURE during updateProperties.
        if (isConnected())
            PrimaryCCD.setMinMaxStep("CCD_EXPOSURE", "CCD_EXPOSURE_VALUE",
                                     frelit::MIN_EXPOSURE, frelit::MAX_EXPOSURE, frelit::LINE_US / 1e6, false);
        INDI::CCD::updateProperties();
        if (isConnected()) {
            SetCCDParams(frelit::MAIN_WIDTH, frelit::MAIN_HEIGHT, 16, 4.78f, 4.78f);
            auto exposure = getNumber("CCD_EXPOSURE");
            if (exposure.isValid() && exposure.size() > 0) {
                exposure[0].setFormat("%.6f");
                exposure.define();
            }
            PrimaryCCD.setMinMaxStep("CCD_BINNING", "HOR_BIN", 1, frelit::MAIN_MAX_BIN, 1, false);
            PrimaryCCD.setMinMaxStep("CCD_BINNING", "VER_BIN", 1, frelit::MAIN_MAX_BIN, 1, false);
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
            PrimaryCCD.setNAxis(2);
            defineProperty(gain_property_);
            double temp;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                temp = temperature_;
            }
#if INDI_VERSION_MAJOR > 2 || (INDI_VERSION_MAJOR == 2 && INDI_VERSION_MINOR >= 1)
            TemperatureNP.setPermission(IP_RO);
            TemperatureNP[0].setValue(temp);
            TemperatureNP.setState(IPS_OK);
            defineProperty(TemperatureNP);
#else
            TemperatureNP.p = IP_RO;
            TemperatureN[0].value = temp;
            TemperatureNP.s = IPS_OK;
            defineProperty(&TemperatureNP);
#endif
        } else {
            deleteProperty(gain_property_);
#if INDI_VERSION_MAJOR > 2 || (INDI_VERSION_MAJOR == 2 && INDI_VERSION_MINOR >= 1)
            deleteProperty(TemperatureNP);
#else
            deleteProperty(TemperatureNP.name);
#endif
        }
        return true;
    }

    bool Connect() override {
        std::unique_lock<std::mutex> lock(mutex_);
        gain_ = static_cast<int>(gain_property_[0].getValue());
        connection_ = Connection::Opening;
        changed_.notify_all();
        changed_.wait(lock, [this] { return connection_ != Connection::Opening; });
        if (connection_ != Connection::Open) {
            LOGF_ERROR("Failed to open Nikon D5100: %s", open_error_.c_str());
            return false;
        }
        LOGF_INFO("%s connected (mock=%s, temp=%.1fC).",
                  getDeviceName(), mock_ ? "true" : "false", temperature_);
        timer_id_ = SetTimer(POLL_MS);
        return true;
    }

    bool Disconnect() override {
        RemoveTimer(timer_id_);
        AbortExposure();

        std::unique_lock<std::mutex> lock(mutex_);
        connection_ = Connection::Closing;
        changed_.notify_all();
        changed_.wait(lock, [this] { return connection_ == Connection::Closed; });
        LOGF_INFO("%s disconnected.", getDeviceName());
        return true;
    }

    bool ISNewNumber(const char* dev, const char* name, double values[], char* names[], int n) override {
        if (isConnected() && dev && std::strcmp(dev, getDeviceName()) == 0 && gain_property_.isNameMatch(name)) {
            gain_property_.update(values, names, n);
            const double value = gain_property_[0].getValue();
            int gain;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (std::isfinite(value))
                    gain_ = static_cast<int>(std::round(std::clamp(value, 0.0, 300.0)));
                gain = gain_;
            }
            gain_property_[0].setValue(gain);
            gain_property_.setState(IPS_OK);
            gain_property_.apply();
            return true;
        }
        return INDI::CCD::ISNewNumber(dev, name, values, names, n);
    }

    bool UpdateCCDFrame(int x, int y, int w, int h) override {
        if (InExposure)
            return false;
        if (w < 16 || h < 16 || x < 0 || y < 0 ||
            w > PrimaryCCD.getXRes() - x || h > PrimaryCCD.getYRes() - y) {
            LOGF_ERROR("Invalid subframe (%d,%d) %dx%d", x, y, w, h);
            return false;
        }
        // Keep the ROI on even Bayer coordinates.
        x &= ~1;
        y &= ~1;
        w &= ~1;
        h &= ~1;
        PrimaryCCD.setFrame(x, y, w, h);
        const int bin = std::max(1, PrimaryCCD.getBinX());
        PrimaryCCD.setFrameBufferSize((w / bin) * (h / bin) * sizeof(uint16_t));
        return true;
    }

    bool UpdateCCDBin(int binx, int /*biny*/) override {
        if (InExposure)
            return false;
        const int bin = std::clamp(binx, 1, frelit::MAIN_MAX_BIN);
        PrimaryCCD.setBin(bin, bin);
        PrimaryCCD.setFrameBufferSize((PrimaryCCD.getSubW() / bin) *
                                      (PrimaryCCD.getSubH() / bin) * sizeof(uint16_t));
        return true;
    }

    bool StartExposure(float duration) override {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto timing = frelit::ShutterFor(duration);
        if (connection_ != Connection::Open || InExposure || sensor_busy_ || !timing.packet)
            return false;

        const int bin = std::max(1, PrimaryCCD.getBinX());
        request_ = Exposure {++sequence_, timing, frelit::GainToApgc(gain_), PrimaryCCD.getSubX(), PrimaryCCD.getSubY(),
                             PrimaryCCD.getSubW() / bin, PrimaryCCD.getSubH() / bin, bin};
        PrimaryCCD.setExposureDuration(timing.seconds);
        InExposure = true;
        changed_.notify_all();
        return true;
    }

    bool AbortExposure() override {
        std::unique_lock<std::mutex> lock(mutex_);
        request_.reset();
        completed_.reset();
        deadline_ms_ = 0;
        InExposure = false;
        changed_.notify_all();
        return changed_.wait_for(lock, std::chrono::seconds(5), [this] { return !sensor_busy_; });
    }

    void TimerHit() override {
        if (!isConnected())
            return;

        // Only the INDI event loop updates properties and the CCD frame buffer.
        std::optional<Readout> readout;
        int64_t deadline;
        double temp;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            readout = std::exchange(completed_, std::nullopt);
            deadline = deadline_ms_;
            temp = temperature_;
        }
        UpdateTemperature(temp);
        if (readout) {
            InExposure = false;
            if (readout->error.empty()) {
                const int bytes = static_cast<int>(readout->pixels.size() * sizeof(uint16_t));
                if (PrimaryCCD.getFrameBufferSize() != bytes)
                    PrimaryCCD.setFrameBufferSize(bytes);
                std::memcpy(PrimaryCCD.getFrameBuffer(), readout->pixels.data(), bytes);
                PrimaryCCD.setExposureLeft(0.0);
                ExposureComplete(&PrimaryCCD);
            } else {
                LOGF_ERROR("%s exposure error: %s", getDeviceName(), readout->error.c_str());
                PrimaryCCD.setExposureFailed();
            }
        } else if (InExposure && deadline > 0) {
            PrimaryCCD.setExposureLeft(std::max(0.0, (deadline - frelit::NowMs()) / 1000.0));
        }
        timer_id_ = SetTimer(POLL_MS);
    }

private:
    enum class Connection { Closed, Opening, Open, Closing };

    struct Exposure {
        uint64_t id;
        frelit::ShutterTiming timing;
        uint32_t apgc;
        int x;
        int y;
        int width;
        int height;
        int bin;
    };

    struct Readout {
        std::vector<uint16_t> pixels;
        std::string error;
    };

    void UpdateTemperature(double temp) {
#if INDI_VERSION_MAJOR > 2 || (INDI_VERSION_MAJOR == 2 && INDI_VERSION_MINOR >= 1)
        if (std::fabs(TemperatureNP[0].getValue() - temp) >= 0.1) {
            TemperatureNP[0].setValue(temp);
            TemperatureNP.setState(IPS_OK);
            TemperatureNP.apply();
        }
#else
        if (std::fabs(TemperatureN[0].value - temp) >= 0.1) {
            TemperatureN[0].value = temp;
            TemperatureNP.s = IPS_OK;
            IDSetNumber(&TemperatureNP, nullptr);
        }
#endif
    }

    void HardwareLoop();

    INDI::PropertyNumber gain_property_ {1};
    int timer_id_ = 0;

    const bool mock_ = MockEnabled();
    frelit::D5100UsbHardware hardware_ {mock_};
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = false;
    bool sensor_busy_ = false;
    Connection connection_ = Connection::Closed;
    std::string open_error_;
    int gain_ = 100;
    double temperature_ = 22.0;
    uint64_t sequence_ = 0;
    int64_t deadline_ms_ = 0;
    std::optional<Exposure> request_;
    std::optional<Readout> completed_;
    std::thread worker_;
};

void FReLITCamera::HardwareLoop() {
    int64_t last_heartbeat = 0;
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_ && !terminate_requested.load(std::memory_order_relaxed)) {
        if (connection_ == Connection::Opening) {
            const int gain = gain_;
            lock.unlock();
            const bool ok = hardware_.Open(gain);
            lock.lock();
            temperature_ = hardware_.LastTempC();
            open_error_ = hardware_.LastError();
            connection_ = ok ? Connection::Open : Connection::Closed;
            last_heartbeat = frelit::NowMs();
            changed_.notify_all();
            continue;
        }
        if (connection_ == Connection::Closing) {
            lock.unlock();
            hardware_.Close();
            lock.lock();
            connection_ = Connection::Closed;
            changed_.notify_all();
            continue;
        }
        if (connection_ == Connection::Closed) {
            changed_.wait_for(lock, std::chrono::milliseconds(50));
            continue;
        }

        const int64_t now = frelit::NowMs();
        if (request_) {
            const auto exposure = *request_;
            const auto ms = std::llround(exposure.timing.seconds * 1000.0);
            deadline_ms_ = now + ms;
            sensor_busy_ = true;
            auto cancelled = [&] {
                return stopping_ || terminate_requested.load(std::memory_order_relaxed) ||
                       connection_ != Connection::Open || !request_ || request_->id != exposure.id;
            };
            Readout readout;
            bool ok = true;
            if (mock_) {
                while (!cancelled() && frelit::NowMs() < deadline_ms_)
                    changed_.wait_for(lock, std::chrono::milliseconds(
                        std::min<int64_t>(50, deadline_ms_ - frelit::NowMs())));
            } else {
                auto is_cancelled = [&] {
                    std::lock_guard<std::mutex> guard(mutex_);
                    return cancelled();
                };
                auto wait_or_abort = [&](int64_t wait_ms) {
                    std::unique_lock<std::mutex> guard(mutex_);
                    return changed_.wait_for(guard, std::chrono::milliseconds(wait_ms), cancelled);
                };
                lock.unlock();
                ok = hardware_.Integrate(exposure.timing, exposure.apgc, is_cancelled, wait_or_abort);
                lock.lock();
            }
            if (ok && !cancelled()) {
                auto is_cancelled = [&] {
                    std::lock_guard<std::mutex> guard(mutex_);
                    return cancelled();
                };
                lock.unlock();
                ok = hardware_.ReadMainFrame(exposure.x, exposure.y, exposure.width, exposure.height,
                                             exposure.bin, exposure.timing.seconds, readout.pixels, is_cancelled);
                lock.lock();
            }
            sensor_busy_ = false;
            changed_.notify_all();
            last_heartbeat = frelit::NowMs();
            temperature_ = hardware_.LastTempC();
            deadline_ms_ = 0;
            if (!cancelled() && hardware_.LastErrorKind() != frelit::HardwareError::Cancelled) {
                if (!ok)
                    readout.error = hardware_.LastError().empty() ? "Camera command failed" : hardware_.LastError();
                completed_ = std::move(readout);
                request_.reset();
            }
            continue;
        }

        if (now - last_heartbeat >= HEARTBEAT_MS) {
            lock.unlock();
            hardware_.ExecMbox(5, 0, 0);
            lock.lock();
            temperature_ = hardware_.LastTempC();
            last_heartbeat = frelit::NowMs();
        }

        changed_.wait_for(lock, std::chrono::milliseconds(50));
    }

    lock.unlock();
    hardware_.Close();
    if (terminate_requested.load(std::memory_order_relaxed))
        std::_Exit(0);
}

FReLITCamera camera;

} // namespace
