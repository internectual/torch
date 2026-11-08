#pragma once
// Diagnostic traffic log (wonemu.py CaptureLog): one JSON object per line in
// traffic.jsonl, owner-only, rotated at 5 MB keeping one previous generation.
// Frames are logged as size + SHA-256, never as bytes; credentials never appear.
#include "won/won_json.h"

#include <mutex>
#include <string>

namespace won {

class TrafficLog {
public:
    static constexpr size_t kMaxBytes = 5 * 1024 * 1024;
    TrafficLog() = default;
    ~TrafficLog() { close(); }
    // path "" disables logging. Creates the directory (0700) and rotates an oversized log.
    void open(const std::string& path);
    void close();
    void event(const std::string& name, Json fields = Json::object());
    bool enabled() const { return file_ != nullptr; }

private:
    std::mutex mu_;
    FILE* file_ = nullptr;
};

// {"bytes": n, "sha256": "..."} for a frame.
Json frameDigest(const Bytes& data);

}  // namespace won
