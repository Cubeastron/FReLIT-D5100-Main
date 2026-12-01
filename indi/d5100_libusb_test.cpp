// Standalone Linux libusb-1.0 verification tool for FReLIT-CMOS Nikon D5100
// Usage:
//   ./d5100_libusb_test --mock
//   ./d5100_libusb_test --live [--payload path/to/vcmos_d5100_raw14.bin]
#include "d5100_ptp_usb.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

static void PrintStats(const char* label, const std::vector<uint16_t>& img, int w, int h) {
    if (img.empty()) {
        std::printf("[FAIL] %s: empty\n", label);
        return;
    }
    uint16_t mn = 65535, mx = 0;
    double sum = 0.0;
    for (uint16_t v : img) {
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        sum += v;
    }
    double mean = sum / img.size();
    // Last row mean
    double lr = 0.0;
    size_t row_off = static_cast<size_t>(h - 1) * static_cast<size_t>(w);
    for (int x = 0; x < w; ++x) lr += img[row_off + x];
    lr /= w;
    std::printf("[FRAME] %-16s %dx%d mean=%.1f min=%u max=%u last_row_mean=%.1f\n",
                label, w, h, mean, mn, mx, lr);
}

int main(int argc, char** argv) {
    bool mock = false;
    std::string payload;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mock") == 0) mock = true;
        else if (std::strcmp(argv[i], "--live") == 0) mock = false;
        else if (std::strcmp(argv[i], "--payload") == 0 && i + 1 < argc) payload = argv[++i];
    }

    frelit::D5100UsbHardware hw(mock);
    if (!payload.empty()) hw.SetPayloadPath(payload);

    std::printf("[test] Opening D5100 (mock=%s)...\n", mock ? "true" : "false");
    if (!hw.Open(0, 100)) {
        std::fprintf(stderr, "[FAIL] Open failed: %s\n", hw.LastError().c_str());
        return 1;
    }

    // 1. Start concurrent 2.5 s Main exposure (CMD 6 FLUSH_ALL)
    frelit::MboxStatus st;
    int64_t t_main0 = frelit::NowMs();
    if (!hw.ExecMbox(6, 1, frelit::GainToApgc(0), frelit::GainToApgc(100), &st)) {
        std::fprintf(stderr, "[FAIL] CMD 6: %s\n", hw.LastError().c_str());
        hw.Close();
        return 1;
    }
    std::printf("[PASS] Main 2.5s started (temp=%.1fC, mirrorHold=%us)\n", hw.LastTempC(), st.lv_rem_sec);

    // 2. Take 2 concurrent 0.50 s Guide frames during Main integration
    for (int g = 1; g <= 2; ++g) {
        int64_t tf0 = frelit::NowMs();
        if (!hw.ExecMbox(2, 1, frelit::GainToApgc(0), frelit::GUIDE_FM, &st)) {
            std::fprintf(stderr, "[FAIL] Guide flush: %s\n", hw.LastError().c_str());
            hw.Close();
            return 1;
        }
        int64_t target = tf0 + 500;
        while (frelit::NowMs() < target) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        int64_t tr0 = frelit::NowMs();
        if (!hw.ExecMbox(2, 1, frelit::GainToApgc(0), frelit::GUIDE_FM, &st)) {
            std::fprintf(stderr, "[FAIL] Guide read: %s\n", hw.LastError().c_str());
            hw.Close();
            return 1;
        }
        std::vector<uint16_t> gimg;
        if (!hw.ReadGuideFrame(0, 0, frelit::MAIN_WIDTH / 2, frelit::GUIDE_ROWS / 2, false, 0.5, gimg)) {
            std::fprintf(stderr, "[FAIL] ReadGuideFrame: %s\n", hw.LastError().c_str());
            hw.Close();
            return 1;
        }
        char lbl[32];
        std::snprintf(lbl, sizeof(lbl), "Guide#%d(%lldms)", g, static_cast<long long>(tr0 - tf0));
        PrintStats(lbl, gimg, frelit::MAIN_WIDTH / 2, frelit::GUIDE_ROWS / 2);
    }

    // 3. Wait remainder of 2.5 s Main exposure and read full 4928 x 2912 14-bit Main frame
    while (frelit::NowMs() - t_main0 < 2500) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    int64_t tm_read = frelit::NowMs();
    if (!hw.ExecMbox(3, 1, frelit::GainToApgc(0), frelit::GainToApgc(100), &st)) {
        std::fprintf(stderr, "[FAIL] CMD 3: %s\n", hw.LastError().c_str());
        hw.Close();
        return 1;
    }
    std::vector<uint16_t> mimg;
    if (!hw.ReadMainFrame(0, 0, frelit::MAIN_WIDTH, frelit::MAIN_HEIGHT, 1, 2.5, mimg)) {
        std::fprintf(stderr, "[FAIL] ReadMainFrame: %s\n", hw.LastError().c_str());
        hw.Close();
        return 1;
    }
    std::printf("[PASS] Main readout+USB download took %lld ms\n", static_cast<long long>(frelit::NowMs() - tm_read));
    PrintStats("Main2.5s", mimg, frelit::MAIN_WIDTH, frelit::MAIN_HEIGHT);

    hw.Close();
    std::printf("[PASS] Cleanly closed and restored D5100.\n");
    return 0;
}
