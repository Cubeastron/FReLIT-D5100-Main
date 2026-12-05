// Verify one full-frame exposure through the Linux USB transport.
#include "d5100_ptp_usb.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2 || argc > 4 ||
        (std::string(argv[1]) != "--mock" && std::string(argv[1]) != "--live") ||
        (argc != 2 && (argc != 4 || std::string(argv[2]) != "--payload"))) {
        std::fprintf(stderr, "Usage: %s --mock | --live [--payload path]\n", argv[0]);
        return 2;
    }

    const bool mock = std::string(argv[1]) == "--mock";
    frelit::D5100UsbHardware hardware(mock);
    if (argc == 4)
        hardware.SetPayloadPath(argv[3]);

    constexpr int gain = 100;
    const uint32_t apgc = frelit::GainToApgc(gain);
    if (!hardware.Open(gain)) {
        std::fprintf(stderr, "Open failed: %s\n", hardware.LastError().c_str());
        return 1;
    }
    if (!hardware.ExecMbox(6, 1, apgc)) {
        std::fprintf(stderr, "Reset failed: %s\n", hardware.LastError().c_str());
        return 1;
    }
    const auto exposure = mock ? std::chrono::milliseconds(100) : std::chrono::milliseconds(2500);
    std::this_thread::sleep_for(exposure);

    constexpr int width = frelit::MAIN_WIDTH;
    constexpr int height = frelit::MAIN_HEIGHT;
    std::vector<uint16_t> pixels;
    if (!hardware.ExecMbox(3, 1, apgc) ||
        !hardware.ReadMainFrame(0, 0, width, height, 1, exposure.count() / 1000.0, pixels)) {
        std::fprintf(stderr, "Readout failed: %s\n", hardware.LastError().c_str());
        return 1;
    }

    if (pixels.size() != static_cast<size_t>(width) * height) {
        std::fprintf(stderr, "Unexpected pixel count: %zu\n", pixels.size());
        return 1;
    }
    const auto extrema = std::minmax_element(pixels.begin(), pixels.end());
    const double mean = std::accumulate(pixels.begin(), pixels.end(), 0.0) / pixels.size();
    const double top = std::accumulate(pixels.begin(), pixels.begin() + width, 0.0) / width;
    const double bottom = std::accumulate(pixels.end() - width, pixels.end(), 0.0) / width;
    std::printf("Main %dx%d, min=%u max=%u mean=%.1f top=%.1f bottom=%.1f\n",
                width, height, static_cast<unsigned>(*extrema.first), static_cast<unsigned>(*extrema.second),
                mean, top, bottom);
    return *extrema.second <= 16383 ? 0 : 1;
}
