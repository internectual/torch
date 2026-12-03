#pragma once
// Blowfish block cipher and CBC mode, and RC4 with a dropped keystream prefix.
// WON uses Blowfish-CBC (IV = eight 0xFF bytes) for its "CryptTransform".
#include <string>
#include <utility>
#include "won/bytes.h"

namespace won {

class Blowfish {
public:
    // 4..56 byte key (the range WON accepts).
    explicit Blowfish(const Bytes& key);
    // Tribes 2's own copy (SecureHTTPObject): key bytes are sign-extended
    // chars when the key words are built, so bytes >= 0x80 set the high bits.
    Blowfish(const Bytes& key, bool signExtendKeyBytes);
    void encryptBlock(uint32_t& l, uint32_t& r) const;
    void decryptBlock(uint32_t& l, uint32_t& r) const;

private:
    uint32_t P[18];
    uint32_t S[4][256];
    uint32_t f(uint32_t x) const { return ((S[0][x >> 24] + S[1][(x >> 16) & 255]) ^ S[2][(x >> 8) & 255]) + S[3][x & 255]; }
};

// data length must be a non-zero multiple of 8; iv must be 8 bytes.
Bytes blowfishCbc(const Bytes& key, const Bytes& data, const Bytes& iv, bool encrypt);

// SecureHTTPObject's request token: the counter (little-endian) and
// "TrIbEs2R00LZ", Blowfish-CBC with Tribes 2's key schedule (an IV of eight
// 0xFF bytes, little-endian words), as 32 uppercase hex digits.
std::string t2SecureHttpToken(const Bytes& key, uint32_t counter);

// RC4 with the first 2048 keystream bytes discarded (TribesNext private.store).
Bytes rc4Drop2048(const Bytes& key, const Bytes& data);

}  // namespace won
