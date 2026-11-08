#include "won/cd_key.h"

#include "won/hash.h"

#include <cstring>

namespace won {

namespace {

const char* const kPattern = "CVCNCVCNCVCNCVCNNNNN";
const char* alphabet(char kind) {
    return kind == 'C' ? "BCDFGJLMNPRSTWXZ" : kind == 'V' ? "AEUY" : "23456789";
}
int bitsOf(char kind) { return kind == 'C' ? 4 : kind == 'V' ? 2 : 3; }

uint16_t crc16(const uint8_t* data, size_t n, uint16_t crc) {
    for (size_t i = 0; i < n; ++i) {
        crc ^= (uint16_t)(data[i] << 8);
        for (int b = 0; b < 8; ++b) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x8005) : (uint16_t)(crc << 1);
    }
    return crc;
}

uint8_t checkByte(const uint8_t raw[8], const std::string& product) {
    uint16_t crc = crc16((const uint8_t*)product.data(), product.size(), 0);
    crc = crc16(raw, 3, crc);
    crc = crc16(raw + 4, 4, crc);
    return (uint8_t)((crc >> 4) & 0xff);
}

}  // namespace

std::string normalizeCdKey(const std::string& key) {
    std::string out;
    for (char c : key) {
        if (c == '-' || c == ' ' || c == '\t') continue;
        out.push_back((c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c);
    }
    return out;
}

CdKeyCheck checkCdKey(const std::string& key, const std::string& product) {
    const std::string text = normalizeCdKey(key);
    const size_t want = strlen(kPattern);
    if (text.size() != want)
        return {false, "expected " + std::to_string(want) + " characters, got " + std::to_string(text.size())};
    uint64_t value = 0;
    int position = 0;
    for (size_t i = 0; i < want; ++i) {
        const char* a = alphabet(kPattern[i]);
        const char* hit = text[i] ? strchr(a, text[i]) : nullptr;
        if (!hit)
            return {false, std::string("character ") + std::to_string(i + 1) + " ('" + text[i] +
                               "') is not allowed here"};
        value |= (uint64_t)(hit - a) << position;
        position += bitsOf(kPattern[i]);
    }
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i) raw[i] = (uint8_t)(value >> (8 * i));
    if (raw[3] != checkByte(raw, product)) return {false, "check byte does not match"};
    return {true, ""};
}

bool isValidCdKey(const std::string& key, const std::string& product) { return checkCdKey(key, product).valid; }

std::string generateCdKey(const std::string& product) {
    Bytes r = randomBytes(8);
    uint8_t raw[8];
    memcpy(raw, r.data(), 8);
    raw[3] = checkByte(raw, product);
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value |= (uint64_t)raw[i] << (8 * i);
    std::string text;
    for (size_t i = 0; i < strlen(kPattern); ++i) {
        const int bits = bitsOf(kPattern[i]);
        text.push_back(alphabet(kPattern[i])[value & ((1u << bits) - 1)]);
        value >>= bits;
    }
    std::string out;
    for (size_t i = 0; i < text.size(); i += 4) {
        if (i) out.push_back('-');
        out += text.substr(i, 4);
    }
    return out;
}

bool cdKeyAcceptable(CdKeyPolicy policy, const std::string& key, const std::string& product) {
    switch (policy) {
    case CdKeyPolicy::Off: return true;
    case CdKeyPolicy::Optional:
        if (normalizeCdKey(key).empty()) return true;
        return isValidCdKey(key, product);
    case CdKeyPolicy::Strict: return isValidCdKey(key, product);
    }
    return false;
}

CdKeyPolicy parseCdKeyPolicy(const std::string& s, CdKeyPolicy fallback) {
    if (s == "strict") return CdKeyPolicy::Strict;
    if (s == "optional") return CdKeyPolicy::Optional;
    if (s == "off") return CdKeyPolicy::Off;
    return fallback;
}

const char* cdKeyPolicyName(CdKeyPolicy p) {
    return p == CdKeyPolicy::Strict ? "strict" : p == CdKeyPolicy::Off ? "off" : "optional";
}

}  // namespace won
