#include "core/frame_telemetry.h"

#include <cassert>
#include <cmath>
#include <fstream>
#include <unistd.h>

int main() {
    // Percentiles of 1..100: index = round(p * 99)
    std::vector<double> v;
    for (int i = 1; i <= 100; ++i) v.push_back(i);
    const SeriesStats s = summarizeSeries(v);
    assert(s.n == 100);
    assert(std::fabs(s.mean - 50.5) < 1e-9);
    assert(s.p50 == 51 || s.p50 == 50);
    assert(s.p95 == 95 || s.p95 == 96);
    assert(s.p99 == 99 || s.p99 == 100);
    assert(s.max == 100);
    assert(summarizeSeries({}).n == 0);

    // Disabled telemetry records nothing.
    auto& t = FrameTelemetry::get();
    t.frameEnd(1.0, 0.5);
    t.frameEnd(1.016, 0.5);
    assert(t.sampleCount() == 0);

    // Enabled: the first frameEnd only starts the clock; the next records the
    // interval, swap time, ticks and per-frame packet counts, then resets.
    t.enable("");
    t.frameEnd(10.0, 0.0);
    t.serverTicks(2);
    t.clientPacketReceived(10.010);
    t.clientPacketReceived(10.110);
    t.packetSent(false, 10.005);
    t.stage(FrameTelemetry::Render, 3.5);
    t.view(7.125, 0.5f);
    t.zone(FrameTelemetry::Shadow, 0.125);
    t.zone(FrameTelemetry::World, 0.25);
    t.zone(FrameTelemetry::World, 0.25);
    t.zone(FrameTelemetry::DemoGhosts, 0.75);
    t.zone(FrameTelemetry::LiveGhosts, 1.0);
    t.zone(FrameTelemetry::Hud, 0.25);
    t.zone(FrameTelemetry::Gui, 0.625);
    t.frameEnd(10.0165, 1.25);
    t.frameEnd(10.033, 1.0);
    assert(t.sampleCount() == 2);
    const std::string text = t.summary();
    assert(text.find("Frame timing: 2 frames") != std::string::npos);
    assert(text.find("frames with 0 ticks=1") != std::string::npos);
    assert(text.find("with >=2 ticks=1") != std::string::npos);
    assert(text.find("rx gap") != std::string::npos);

    char path[] = "/tmp/torch-frame-telemetry.XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    const bool wrote = t.writeCsv(path);
    std::ifstream csv(path);
    unlink(path);
    assert(wrote && csv);
    std::string header, active, next;
    std::getline(csv, header);
    std::getline(csv, active);
    std::getline(csv, next);
    const auto suffixAfterLag = [](const std::string& row) {
        size_t pos = 0;
        for (int column = 0; column < 13; ++column) {
            const auto comma = row.find(',', pos);
            assert(comma != std::string::npos);
            pos = comma + 1;
        }
        return row.substr(pos);
    };
    assert(suffixAfterLag(header) == "render_t,view_yaw,shadow_ms,world_ms,demo_ghosts_ms,live_ghosts_ms,hud_ms,gui_ms");
    assert(suffixAfterLag(active) == "7.12500,0.50000,0.125,0.500,0.750,1.000,0.250,0.625");
    assert(suffixAfterLag(next) == "-1.00000,0.00000,0.000,0.000,0.000,0.000,0.000,0.000");
    return 0;
}
