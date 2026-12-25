// Verify full-frame exposure, shutter golden table, or Stage 0 camera clock probe through Linux USB.
#include "d5100_ptp_usb.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <numeric>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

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

int RunSelfTest(const std::string& golden_path) {
    std::ifstream ifs(golden_path);
    if (!ifs) {
        std::fprintf(stderr, "Cannot open golden table: %s\n", golden_path.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string json = ss.str();

    auto cases_pos = json.find("\"cases\"");
    if (cases_pos == std::string::npos) {
        std::fprintf(stderr, "Golden file missing cases array: %s\n", golden_path.c_str());
        return 1;
    }

    int checked = 0;
    size_t pos = json.find('[', cases_pos);
    while (pos != std::string::npos) {
        auto ob = json.find('{', pos);
        if (ob == std::string::npos) break;
        auto cb = json.find('}', ob);
        if (cb == std::string::npos) break;
        const std::string obj = json.substr(ob, cb - ob + 1);
        pos = cb + 1;

        std::string s_req, s_valid, s_pkt, s_hold, s_sec;
        if (!ExtractField(obj, "requested", s_req) || !ExtractField(obj, "valid", s_valid) ||
            !ExtractField(obj, "packet", s_pkt) || !ExtractField(obj, "hold_ms", s_hold) ||
            !ExtractField(obj, "seconds", s_sec)) {
            continue;
        }
        const double req = std::stod(s_req);
        const bool valid = (s_valid == "true");
        const uint32_t exp_pkt = static_cast<uint32_t>(std::stoul(s_pkt));
        const uint32_t exp_hold = static_cast<uint32_t>(std::stoul(s_hold));
        const double exp_sec = std::stod(s_sec);

        const auto got = frelit::ShutterFor(req);
        if (!valid) {
            if (got.packet != 0) {
                std::fprintf(stderr, "FAIL invalid req=%.6f produced packet=0x%08X\n", req, got.packet);
                return 1;
            }
        } else {
            if (got.packet != exp_pkt || got.hold_ms != exp_hold || std::abs(got.seconds - exp_sec) > 1e-9) {
                std::fprintf(stderr,
                             "FAIL req=%.6f: got (pkt=0x%08X hold=%u sec=%.9f) != exp (pkt=0x%08X hold=%u sec=%.9f)\n",
                             req, got.packet, got.hold_ms, got.seconds, exp_pkt, exp_hold, exp_sec);
                return 1;
            }
        }
        ++checked;
    }

    if (checked < 30) {
        std::fprintf(stderr, "Expected >= 30 golden cases, only checked %d\n", checked);
        return 1;
    }

    // Dense invariant sweep across 0.4 s .. 3600 s.
    for (int ms = 400; ms <= 3600000; ms += 37) {
        const auto timing = frelit::ShutterFor(ms / 1000.0);
        const auto shr = ((timing.packet & 255U) << 8) | ((timing.packet >> 8) & 255U);
        if ((timing.packet >> 16) != 0x0200 || shr < 1 || shr > 1000 ||
            std::abs(timing.hold_ms + (3 * frelit::FRAME_LINES - shr) * (frelit::LINE_US / 1000.0) +
                     (frelit::T0_US / 1000.0) - ms) > (frelit::LINE_US / 2000.0 + 0.001)) {
            std::fprintf(stderr, "FAIL invariant at %d ms\n", ms);
            return 1;
        }
    }

    std::printf("[PASS] C++ ShutterFor verified against %d golden cases + dense sweep\n", checked);
    return 0;
}

int RunProbe(bool mock, const std::string& payload_path, int duration_sec) {
    frelit::D5100UsbHardware hardware(mock);
    if (!payload_path.empty()) hardware.SetPayloadPath(payload_path);
    if (!hardware.Open(100)) {
        std::fprintf(stderr, "Open failed: %s\n", hardware.LastError().c_str());
        return 1;
    }

    std::printf("Probing D5100 clock and LV hold timer for %d s (mock=%s)...\n",
                duration_sec, mock ? "true" : "false");
    std::printf("t_s,host_ms,cam_clock_hex,cam_clock,pause_ts,lv_hold_raw,st_lv_rem\n");

    frelit::ClockProbeSample first{};
    frelit::ClockProbeSample last{};
    bool have_first = false;
    bool saw_gt_16bit = false;
    bool monotonic = true;
    uint32_t prev_clock = 0;

    // Sample 0 refreshes LV timer once so we start from a known 30000 baseline.
    for (int sec = 0; sec <= duration_sec; ++sec) {
        frelit::ClockProbeSample sample{};
        if (!hardware.ProbeClock(sample, /*send_heartbeat=*/(sec == 0))) {
            std::fprintf(stderr, "ProbeClock failed at %ds: %s\n", sec, hardware.LastError().c_str());
            return 1;
        }
        std::printf("%d,%lld,0x%08X,%u,0x%08X,%u,%u\n",
                    sec, static_cast<long long>(sample.host_ms),
                    sample.cam_clock, sample.cam_clock,
                    sample.pause_ts, static_cast<unsigned>(sample.lv_hold_raw),
                    sample.status.lv_rem_sec);
        std::fflush(stdout);

        if (sample.cam_clock_ok) {
            if (sample.cam_clock > 0xFFFFU) saw_gt_16bit = true;
            if (!have_first) {
                first = sample;
                have_first = true;
            } else {
                const uint32_t delta = sample.cam_clock - prev_clock;
                if (delta == 0 || delta > 60000U) monotonic = false;
            }
            prev_clock = sample.cam_clock;
            last = sample;
        }
        if (sec < duration_sec) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    if (have_first && last.host_ms > first.host_ms) {
        const double host_dt = static_cast<double>(last.host_ms - first.host_ms);
        const double cam_dt = static_cast<double>(static_cast<uint32_t>(last.cam_clock - first.cam_clock));
        const double ppm = ((cam_dt - host_dt) / host_dt) * 1e6;
        const int lv_drop = static_cast<int>(first.lv_hold_raw) - static_cast<int>(last.lv_hold_raw);
        const double lv_rate = lv_drop / (host_dt / 1000.0);
        std::printf("\nSummary:\n");
        std::printf("  cam_clock_readable : yes\n");
        std::printf("  cam_clock_32bit_ok : %s (max_seen_gt_0xFFFF=%s, monotonic=%s)\n",
                    (saw_gt_16bit && monotonic) ? "YES" : "CHECK",
                    saw_gt_16bit ? "yes" : "no", monotonic ? "yes" : "no");
        std::printf("  host_dt_ms         : %.1f\n", host_dt);
        std::printf("  cam_dt_ms          : %.1f\n", cam_dt);
        std::printf("  drift_ppm          : %+.2f ppm\n", ppm);
        std::printf("  lv_hold_drop       : %d ticks over %.1fs (%.3f ticks/s)\n",
                    lv_drop, host_dt / 1000.0, lv_rate);
        if (lv_rate > 0.0) {
            std::printf("  lv_hold_timeout_est: %.1f s (from 30000)\n", 30000.0 / lv_rate);
        }
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--selftest") {
        std::string golden = "../tests/shutter_golden.json";
        if (argc >= 3) golden = argv[2];
        return RunSelfTest(golden);
    }

    if (argc >= 2 && std::string(argv[1]) == "--probe") {
        bool mock = false;
        std::string payload;
        int duration = 75;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--mock") mock = true;
            else if (a == "--payload" && i + 1 < argc) payload = argv[++i];
            else if (a == "--duration" && i + 1 < argc) duration = std::atoi(argv[++i]);
        }
        return RunProbe(mock, payload, std::max(1, duration));
    }

    if (argc < 2 || argc > 4 ||
        (std::string(argv[1]) != "--mock" && std::string(argv[1]) != "--live") ||
        (argc != 2 && (argc != 4 || std::string(argv[2]) != "--payload"))) {
        std::fprintf(stderr,
                     "Usage:\n"
                     "  %s --mock | --live [--payload path]\n"
                     "  %s --selftest [tests/shutter_golden.json]\n"
                     "  %s --probe [--duration sec] [--mock] [--payload path]\n",
                     argv[0], argv[0], argv[0]);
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
