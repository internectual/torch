#pragma once
// Shared byte-buffer helpers for the WON emulator (src/won). Little-endian
// readers/writers match the wire formats in t2launch's woncrypto.py.
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace won {

using Bytes = std::vector<uint8_t>;

// Python's ValueError in woncrypto.py.
struct WonError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline Bytes toBytes(const std::string& s) { return Bytes(s.begin(), s.end()); }
inline std::string toString(const Bytes& b) { return std::string(b.begin(), b.end()); }

inline void put8(Bytes& b, uint32_t v) { b.push_back((uint8_t)v); }
inline void putLE16(Bytes& b, uint32_t v) {
    b.push_back((uint8_t)v);
    b.push_back((uint8_t)(v >> 8));
}
inline void putLE32(Bytes& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(v >> (8 * i)));
}
inline void putBytes(Bytes& b, const Bytes& v) { b.insert(b.end(), v.begin(), v.end()); }

inline uint32_t getLE16(const Bytes& b, size_t off) {
    if (off + 2 > b.size()) throw WonError("short read");
    return (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8);
}
inline uint32_t getLE32(const Bytes& b, size_t off) {
    if (off + 4 > b.size()) throw WonError("short read");
    return (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8) | ((uint32_t)b[off + 2] << 16) |
           ((uint32_t)b[off + 3] << 24);
}
inline Bytes slice(const Bytes& b, size_t off, size_t len) {
    if (off > b.size() || len > b.size() - off) throw WonError("short slice");
    return Bytes(b.begin() + off, b.begin() + off + len);
}
inline Bytes slice(const Bytes& b, size_t off) { return slice(b, off, b.size() - off); }

std::string hexEncode(const Bytes& b);
// Throws WonError on odd length or a non-hex digit.
Bytes hexDecode(const std::string& s);

}  // namespace won
