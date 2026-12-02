#pragma once
// Shareable "watch this moment" links, using MapGenius' query style:
//   demo=<file name>&t=<seconds>[&cam=x,y,z,tx,ty,tz]
// A full URL or a leading '?' is accepted when parsing. The demo is a file name
// only; paths are rejected so a link cannot point playback at arbitrary files.
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

namespace SpectatorLink {

struct Link {
    std::string demo;
    float timeSeconds = 0.0f;
    bool hasCamera = false;
    float cam[6]{};
};

inline std::string encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out.push_back((char)c);
        else { out.push_back('%'); out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
    }
    return out;
}

inline std::optional<std::string> decode(const std::string& s) {
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%') {
            if (i + 2 >= s.size()) return std::nullopt;  // needs two hex digits
            const int hi = nibble(s[i + 1]), lo = nibble(s[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            out.push_back((char)(hi * 16 + lo));
            i += 2;
        } else if (s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

// A demo name is a bare file name: no separators, no "..", no control bytes.
inline bool validDemoName(const std::string& name) {
    if (name.empty() || name.size() > 200 || name == "." || name == "..") return false;
    for (unsigned char c : name)
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' ) return false;
    return name.find("..") == std::string::npos;
}

inline std::string format(const Link& link) {
    std::string out = "demo=" + encode(link.demo);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "&t=%.1f", link.timeSeconds);
    out += buf;
    if (link.hasCamera) {
        char cam[160];
        std::snprintf(cam, sizeof(cam), "&cam=%.2f,%.2f,%.2f,%.2f,%.2f,%.2f", link.cam[0], link.cam[1],
                      link.cam[2], link.cam[3], link.cam[4], link.cam[5]);
        out += cam;
    }
    return out;
}

inline std::optional<Link> parse(std::string text) {
    const size_t q = text.find('?');
    if (q != std::string::npos) text = text.substr(q + 1);
    const size_t hash = text.find('#');
    if (hash != std::string::npos) text.resize(hash);
    Link link;
    bool haveDemo = false;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t amp = text.find('&', pos);
        if (amp == std::string::npos) amp = text.size();
        const std::string pair = text.substr(pos, amp - pos);
        pos = amp + 1;
        const size_t eq = pair.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = pair.substr(0, eq);
        const auto value = decode(pair.substr(eq + 1));
        if (!value) return std::nullopt;
        if (key == "demo") {
            if (!validDemoName(*value)) return std::nullopt;
            link.demo = *value;
            haveDemo = true;
        } else if (key == "t") {
            char* end = nullptr;
            const float t = std::strtof(value->c_str(), &end);
            if (value->empty() || *end || !std::isfinite(t) || t < 0.0f || t > 86400.0f) return std::nullopt;
            link.timeSeconds = t;
        } else if (key == "cam") {
            float v[6];
            int used = 0;
            std::string c = *value;
            for (char& ch : c) if (ch == ',') ch = ' ';
            if (std::sscanf(c.c_str(), "%f %f %f %f %f %f%n", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                            &used) != 6)
                return std::nullopt;
            for (size_t i = (size_t)used; i < c.size(); ++i)
                if (!std::isspace((unsigned char)c[i])) return std::nullopt;
            for (float f : v) if (!std::isfinite(f)) return std::nullopt;
            for (int i = 0; i < 6; ++i) link.cam[i] = v[i];
            link.hasCamera = true;
        }
    }
    if (!haveDemo) return std::nullopt;
    return link;
}

} // namespace SpectatorLink
