#pragma once
// Frame / network pacing telemetry. Off by default; -frametiming (or the
// frametiming console command) records one sample per presented frame:
//   interval   present-to-present time (what the player feels as smoothness)
//   swap       time spent in the buffer swap (vsync wait shows up here)
//   events / net / update / render   per-stage cost inside the frame
//   ticks      server ticks run this frame (0,1,2... — bursts mean hitching)
//   pktRx/Tx   client data packets received / sent this frame
//   sinceRx/Tx ms since the last client packet was received / sent
//   lag        live playhead lag: delivered-data end minus playhead (ms)
// plus the inter-arrival gaps of packets, summarized as percentiles at exit.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct FrameSample {
    double t = 0;
    float interval = 0, swap = 0, events = 0, net = 0, update = 0, render = 0;
    float zones[6] = {};
    int ticks = 0, pktRx = 0, pktTx = 0;
    float sinceRx = -1, sinceTx = -1, lag = 0;
    double renderTime = -1; // the playhead the frame was drawn at (s), -1 when not playing
    float viewYaw = 0;      // the rendered view yaw (rad)
};

struct SeriesStats {
    size_t n = 0;
    double mean = 0, p50 = 0, p95 = 0, p99 = 0, max = 0;
};

inline SeriesStats summarizeSeries(std::vector<double> v) {
    SeriesStats s;
    s.n = v.size();
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto pct = [&](double p) {
        const size_t i = std::min(v.size() - 1, (size_t)std::floor(p * (double)(v.size() - 1) + 0.5));
        return v[i];
    };
    s.mean = sum / (double)v.size();
    s.p50 = pct(0.50);
    s.p95 = pct(0.95);
    s.p99 = pct(0.99);
    s.max = v.back();
    return s;
}

class FrameTelemetry {
public:
    enum Stage { Events, Net, Update, Render };
    // Phases inside the render stage, for finding where a slow frame goes.
    enum Zone { Shadow, World, DemoGhosts, LiveGhosts, Hud, Gui, ZoneCount };

    static FrameTelemetry& get() {
        static FrameTelemetry instance;
        return instance;
    }

    bool enabled() const { return on; }
    void enable(const std::string& csv) {
        csvPath = csv;
        on = true;
        samples.reserve(1 << 16);
    }
    void disable() { on = false; }
    const std::string& path() const { return csvPath; }

    void stage(Stage s, double ms) {
        if (!on) return;
        switch (s) {
            case Events: cur.events = (float)ms; break;
            case Net: cur.net = (float)ms; break;
            case Update: cur.update = (float)ms; break;
            case Render: cur.render = (float)ms; break;
        }
    }
    void zone(Zone z, double ms) { if (on) cur.zones[z] += (float)ms; }
    void serverTicks(int n) { if (on) cur.ticks += n; }
    void playheadLag(double ms) { if (on) cur.lag = (float)ms; }
    void view(double renderTime, float yaw) {
        if (!on) return;
        cur.renderTime = renderTime;
        cur.viewYaw = yaw;
    }

    // Client data packet accepted from the server.
    void clientPacketReceived(double now) {
        if (!on) return;
        if (lastRx >= 0) rxGaps.push_back((now - lastRx) * 1000.0);
        lastRx = now;
        ++cur.pktRx;
    }
    // Client packet sent to the server (isServer == false) or a server packet
    // sent to a client (isServer == true).
    void packetSent(bool isServer, double now) {
        if (!on) return;
        double& last = isServer ? lastServerTx : lastTx;
        if (last >= 0) (isServer ? serverTxGaps : txGaps).push_back((now - last) * 1000.0);
        last = now;
        if (!isServer) ++cur.pktTx;
    }

    // Called once per presented frame, right after the buffer swap.
    void frameEnd(double now, double swapMs) {
        if (!on) return;
        if (lastFrame >= 0) {
            cur.t = now - start;
            cur.interval = (float)((now - lastFrame) * 1000.0);
            cur.swap = (float)swapMs;
            cur.sinceRx = lastRx >= 0 ? (float)((now - lastRx) * 1000.0) : -1.0f;
            cur.sinceTx = lastTx >= 0 ? (float)((now - lastTx) * 1000.0) : -1.0f;
            if (samples.size() < kMaxSamples) samples.push_back(cur);
        } else {
            start = now;
        }
        lastFrame = now;
        cur = FrameSample{};
    }

    std::string summary() const {
        auto col = [&](float FrameSample::*m) {
            std::vector<double> v;
            v.reserve(samples.size());
            for (auto& s : samples) v.push_back(s.*m);
            return summarizeSeries(std::move(v));
        };
        std::string out;
        char line[256];
        auto row = [&](const char* name, const SeriesStats& s, const char* unit) {
            snprintf(line, sizeof(line), "  %-12s n=%-7zu mean=%7.2f p50=%7.2f p95=%7.2f p99=%7.2f max=%8.2f %s\n",
                     name, s.n, s.mean, s.p50, s.p95, s.p99, s.max, unit);
            out += line;
        };
        snprintf(line, sizeof(line), "Frame timing: %zu frames over %.1fs\n", samples.size(),
                 samples.empty() ? 0.0 : samples.back().t);
        out += line;
        row("interval", col(&FrameSample::interval), "ms");
        row("swap", col(&FrameSample::swap), "ms");
        row("events", col(&FrameSample::events), "ms");
        row("net", col(&FrameSample::net), "ms");
        row("update", col(&FrameSample::update), "ms");
        row("render", col(&FrameSample::render), "ms");
        row("playhead lag", col(&FrameSample::lag), "ms");
        row("rx gap", summarizeSeries(rxGaps), "ms (client packets in)");
        row("tx gap", summarizeSeries(txGaps), "ms (client packets out)");
        row("srv tx gap", summarizeSeries(serverTxGaps), "ms (server packets out)");
        // Hitches: frames > 1.5x the median interval, and tick bursts.
        std::vector<double> iv;
        for (auto& s : samples) iv.push_back(s.interval);
        const double med = summarizeSeries(iv).p50;
        size_t hitches = 0, bursts = 0, idle = 0;
        for (auto& s : samples) {
            if (med > 0 && s.interval > med * 1.5) ++hitches;
            if (s.ticks >= 2) ++bursts;
            if (s.ticks == 0) ++idle;
        }
        snprintf(line, sizeof(line),
                 "  hitches(>1.5x median %.2fms)=%zu  frames with 0 ticks=%zu  with >=2 ticks=%zu\n",
                 med, hitches, idle, bursts);
        out += line;
        // Render-clock pacing: how far the drawn playhead moved each frame. A smooth clock moves
        // about one frame interval every frame; stalls (no advance) and jumps show as judder.
        std::vector<double> advance;
        size_t stalled = 0;
        for (size_t i = 1; i < samples.size(); ++i) {
            const auto& a = samples[i - 1];
            const auto& b = samples[i];
            if (a.renderTime < 0 || b.renderTime < 0) continue;
            const double d = (b.renderTime - a.renderTime) * 1000.0;
            advance.push_back(d);
            if (d < 0.05) ++stalled;
        }
        if (!advance.empty()) {
            row("render dt", summarizeSeries(advance), "ms (playhead advance per frame)");
            snprintf(line, sizeof(line), "  render clock stalled frames=%zu of %zu\n", stalled, advance.size());
            out += line;
        }
        return out;
    }

    bool writeCsv(const std::string& path) const {
        FILE* f = fopen(path.c_str(), "w");
        if (!f) return false;
        fprintf(f, "t,interval_ms,swap_ms,events_ms,net_ms,update_ms,render_ms,ticks,pkt_rx,pkt_tx,since_rx_ms,since_tx_ms,lag_ms,render_t,view_yaw"
                   ",shadow_ms,world_ms,demo_ghosts_ms,live_ghosts_ms,hud_ms,gui_ms\n");
        for (auto& s : samples)
            fprintf(f, "%.4f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%.2f,%.2f,%.2f,%.5f,%.5f"
                       ",%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n", s.t, s.interval, s.swap,
                    s.events, s.net, s.update, s.render, s.ticks, s.pktRx, s.pktTx, s.sinceRx, s.sinceTx, s.lag,
                    s.renderTime, s.viewYaw, s.zones[Shadow], s.zones[World], s.zones[DemoGhosts],
                    s.zones[LiveGhosts], s.zones[Hud], s.zones[Gui]);
        const bool wrote = !ferror(f);
        return fclose(f) == 0 && wrote;
    }

    size_t sampleCount() const { return samples.size(); }

    // Means and worst frame of the samples since the last call, for a once-a-second trace line.
    std::string takeWindow() {
        FrameSample sum, worst;
        float zones[ZoneCount] = {};
        size_t n = 0;
        for (size_t i = windowFrom; i < samples.size(); ++i, ++n) {
            const FrameSample& s = samples[i];
            sum.events += s.events; sum.net += s.net; sum.update += s.update; sum.render += s.render;
            sum.swap += s.swap;
            for (int z = 0; z < ZoneCount; ++z) zones[z] += s.zones[z];
            if (s.interval >= worst.interval) worst = s;
        }
        windowFrom = samples.size();
        if (!n) return {};
        char line[460];
        snprintf(line, sizeof(line),
                 "mean ms: events %.2f net %.2f update %.2f render %.2f swap %.2f, worst interval %.1f; "
                 "render parts: shadow %.2f world %.2f demoGhosts %.2f liveGhosts %.2f hud %.2f gui %.2f; "
                 "worst frame ms: events %.1f net %.1f update %.1f render %.1f (shadow %.1f world %.1f demoGhosts %.1f hud %.1f gui %.1f) swap %.1f",
                 sum.events / n, sum.net / n, sum.update / n, sum.render / n, sum.swap / n, worst.interval,
                 zones[Shadow] / n, zones[World] / n, zones[DemoGhosts] / n, zones[LiveGhosts] / n, zones[Hud] / n,
                 zones[Gui] / n, worst.events, worst.net, worst.update, worst.render, worst.zones[Shadow],
                 worst.zones[World], worst.zones[DemoGhosts], worst.zones[Hud], worst.zones[Gui], worst.swap);
        return line;
    }

private:
    static constexpr size_t kMaxSamples = 2000000;
    bool on = false;
    std::string csvPath;
    FrameSample cur;
    std::vector<FrameSample> samples;
    std::vector<double> rxGaps, txGaps, serverTxGaps;
    size_t windowFrom = 0;
    double start = 0, lastFrame = -1, lastRx = -1, lastTx = -1, lastServerTx = -1;
};
