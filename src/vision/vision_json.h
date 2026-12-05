#pragma once
// Minimal JSON text builder for the Vision telemetry messages (Shazbot Vision
// protocol v1: one JSON object per message, fields src/id/kind/t plus payload).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace Vision {

inline void jsonEscape(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
        }
    }
    out += '"';
}

// Builds `{...}` / `[...]` text. Commas are inserted automatically.
class Json {
public:
    Json& beginObject() { sep(); s += '{'; fresh = true; return *this; }
    Json& endObject() { s += '}'; fresh = false; return *this; }
    Json& beginArray() { sep(); s += '['; fresh = true; return *this; }
    Json& endArray() { s += ']'; fresh = false; return *this; }
    Json& key(const char* k) { sep(); jsonEscape(s, k); s += ':'; fresh = true; return *this; }
    Json& str(const std::string& v) { sep(); jsonEscape(s, v); return *this; }
    Json& num(double v) {
        sep();
        if (!std::isfinite(v)) { s += "null"; return *this; }
        char buf[40];
        snprintf(buf, sizeof buf, "%.6g", v);
        s += buf;
        return *this;
    }
    // Epoch seconds: %.6g would keep six digits (a 1.8e9 timestamp off by hours).
    Json& time(double v) {
        sep();
        char buf[40];
        snprintf(buf, sizeof buf, "%.3f", v);
        s += buf;
        return *this;
    }
    Json& integer(int64_t v) { sep(); s += std::to_string(v); return *this; }
    Json& boolean(bool v) { sep(); s += v ? "true" : "false"; return *this; }
    Json& null() { sep(); s += "null"; return *this; }
    Json& raw(const std::string& v) { sep(); s += v; return *this; }
    Json& vec3(double x, double y, double z) {
        beginArray(); num(x); num(y); num(z); return endArray();
    }
    const std::string& text() const { return s; }

private:
    void sep() { if (!fresh) s += ','; fresh = false; }
    std::string s;
    bool fresh = true;
};

} // namespace Vision
