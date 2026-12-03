#include "won/blowfish.h"

#include "won/blowfish_tables.h"

namespace won {

Blowfish::Blowfish(const Bytes& key) : Blowfish(key, false) {}

Blowfish::Blowfish(const Bytes& key, bool signExtendKeyBytes) {
    if (key.size() < 4 || key.size() > 56) throw WonError("Invalid WON Blowfish key length");
    for (int i = 0; i < 18; ++i) P[i] = kBlowfishInit[i];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 256; ++j) S[i][j] = kBlowfishInit[18 + i * 256 + j];
    size_t k = 0;
    for (int i = 0; i < 18; ++i) {
        uint32_t w = 0;
        for (int j = 0; j < 4; ++j) {
            w = (w << 8) | (signExtendKeyBytes ? (uint32_t)(int32_t)(int8_t)key[k] : (uint32_t)key[k]);
            k = (k + 1) % key.size();
        }
        P[i] ^= w;
    }
    uint32_t l = 0, r = 0;
    for (int i = 0; i < 18; i += 2) {
        encryptBlock(l, r);
        P[i] = l;
        P[i + 1] = r;
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 256; j += 2) {
            encryptBlock(l, r);
            S[i][j] = l;
            S[i][j + 1] = r;
        }
}

void Blowfish::encryptBlock(uint32_t& l, uint32_t& r) const {
    uint32_t a = l, b = r;
    for (int i = 0; i < 16; ++i) {
        a ^= P[i];
        b ^= f(a);
        std::swap(a, b);
    }
    std::swap(a, b);
    b ^= P[16];
    a ^= P[17];
    l = a;
    r = b;
}

void Blowfish::decryptBlock(uint32_t& l, uint32_t& r) const {
    uint32_t a = l, b = r;
    for (int i = 17; i > 1; --i) {
        a ^= P[i];
        b ^= f(a);
        std::swap(a, b);
    }
    std::swap(a, b);
    b ^= P[1];
    a ^= P[0];
    l = a;
    r = b;
}

Bytes blowfishCbc(const Bytes& key, const Bytes& data, const Bytes& iv, bool encrypt) {
    if (data.empty() || data.size() % 8) throw WonError("Invalid WON Blowfish ciphertext length");
    if (iv.size() != 8) throw WonError("WON Blowfish IV must be 8 bytes");
    Blowfish bf(key);
    auto rd = [](const uint8_t* p) {
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
    };
    auto wr = [](uint8_t* p, uint32_t v) {
        p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    };
    Bytes out(data.size());
    uint32_t cl = rd(iv.data()), cr = rd(iv.data() + 4);
    for (size_t off = 0; off < data.size(); off += 8) {
        uint32_t l = rd(&data[off]), r = rd(&data[off + 4]);
        if (encrypt) {
            l ^= cl; r ^= cr;
            bf.encryptBlock(l, r);
            cl = l; cr = r;
        } else {
            uint32_t pl = l, pr = r;
            bf.decryptBlock(l, r);
            l ^= cl; r ^= cr;
            cl = pl; cr = pr;
        }
        wr(&out[off], l);
        wr(&out[off + 4], r);
    }
    return out;
}

std::string t2SecureHttpToken(const Bytes& key, uint32_t counter) {
    uint8_t block[16] = {(uint8_t)counter, (uint8_t)(counter >> 8), (uint8_t)(counter >> 16), (uint8_t)(counter >> 24),
                         'T', 'r', 'I', 'b', 'E', 's', '2', 'R', '0', '0', 'L', 'Z'};
    Blowfish bf(key, true);
    auto rd = [](const uint8_t* p) {
        return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    };
    uint32_t cl = 0xFFFFFFFFu, cr = 0xFFFFFFFFu;
    std::string hex;
    static const char digits[] = "0123456789ABCDEF";
    for (int off = 0; off < 16; off += 8) {
        uint32_t l = rd(block + off) ^ cl, r = rd(block + off + 4) ^ cr;
        bf.encryptBlock(l, r);
        cl = l; cr = r;
        for (uint32_t word : {l, r})
            for (int b = 0; b < 4; ++b) {
                const uint8_t byte = (uint8_t)(word >> (8 * b));
                hex += digits[byte >> 4];
                hex += digits[byte & 15];
            }
    }
    return hex;
}

Bytes rc4Drop2048(const Bytes& key, const Bytes& data) {
    if (key.empty()) throw WonError("empty RC4 key");
    uint8_t s[256];
    for (int i = 0; i < 256; ++i) s[i] = (uint8_t)i;
    int j = 0;
    for (int i = 0; i < 256; ++i) {
        j = (j + s[i] + key[i % key.size()]) & 0xff;
        std::swap(s[i], s[j]);
    }
    int i = 0;
    j = 0;
    auto next = [&]() {
        i = (i + 1) & 0xff;
        j = (j + s[i]) & 0xff;
        std::swap(s[i], s[j]);
        return s[(s[i] + s[j]) & 0xff];
    };
    for (int n = 0; n < 2048; ++n) next();
    Bytes out(data.size());
    for (size_t n = 0; n < data.size(); ++n) out[n] = data[n] ^ next();
    return out;
}

}  // namespace won
