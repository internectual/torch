#include "core/frame_telemetry.h"

#include <cassert>
#include <cmath>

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
    t.frameEnd(10.0165, 1.25);
    t.frameEnd(10.033, 1.0);
    assert(t.sampleCount() == 2);
    const std::string text = t.summary();
    assert(text.find("Frame timing: 2 frames") != std::string::npos);
    assert(text.find("frames with 0 ticks=1") != std::string::npos);
    assert(text.find("with >=2 ticks=1") != std::string::npos);
    assert(text.find("rx gap") != std::string::npos);
    return 0;
}
