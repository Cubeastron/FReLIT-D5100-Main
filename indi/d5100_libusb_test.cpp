// Verify one full-frame exposure through the Linux USB transport.
#include "d5100_ptp_usb.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2 || argc > 4 ||
        (std::string(argv[1]) != "--mock" && std::string(argv[1]) != "--live") ||
        (argc != 2 && (argc != 4 || std::string(argv[2]) != "--payload"))) {
        std::fprintf(stderr, "Usage: %s --mock | --live [--payload path]\n", argv[0]);
        return 2;
    }

    const bool mock = std::string(argv[1]) == "--mock";
    for (const auto& example : std::vector<std::pair<double, double>>{
            {0.00025, 0.000261}, {0.1, 0.099992}, {0.10005, 0.100021},
            {1, 1.000007}, {30, 30.000007}, {3600, 3599.999999}}) {
        const auto timing = frelit::ShutterFor(example.first);
        if (std::abs(timing.seconds - example.second) > 1e-9 ||
            (example.first == 30 && (timing.packet != 0x02006303U || timing.hold_ms != 29725))) {
            std::fprintf(stderr, "Invalid timing %.6f => %.6f, packet %08x\n",
                         example.first, timing.seconds, timing.packet);
            return 1;
        }
    }
    for (int ms = 400; ms <= 3600000; ms += 37) {
        const auto timing = frelit::ShutterFor(ms / 1000.0);
        const auto shr = ((timing.packet & 255U) << 8) | ((timing.packet >> 8) & 255U);
        if ((timing.packet >> 16) != 0x0200 || shr < 1 || shr > 1000 ||
            std::abs(timing.hold_ms + (3 * frelit::FRAME_LINES - shr) * 0.029 - ms) > 0.015)
            return 1;
    }
    frelit::D5100UsbHardware hardware(mock);
    if (argc == 4)
        hardware.SetPayloadPath(argv[3]);

    constexpr int gain = 100;
    const uint32_t apgc = frelit::GainToApgc(gain);
    if (!hardware.Open(gain)) {
        std::fprintf(stderr, "Open failed: %s\n", hardware.LastError().c_str());
        return 1;
    }
    const auto exposure = frelit::ShutterFor(mock ? 0.1 : 2.5);
    constexpr int width = frelit::MAIN_WIDTH;
    constexpr int height = frelit::MAIN_HEIGHT;
    std::vector<uint16_t> pixels;
    if (!hardware.Integrate(exposure, apgc) ||
        !hardware.ReadMainFrame(0, 0, width, height, 1, exposure.seconds, pixels)) {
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
