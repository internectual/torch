#include "won/tribesnext_native.h"

#include <cstdio>
#include <cstring>

namespace won {

Bytes nativeAuthBlob(const AccountCertificate& c) {
    if (c.guid == 0 || c.guid > 0x7fffffffull || c.username.empty() || c.username.size() >= 64) return {};
    const Bytes exponent = c.exponent.toBytesBE();
    const Bytes modulus = c.modulus.toBytesBE();
    if (exponent.empty() || modulus.empty() || c.signature.isZero()) return {};
    Bytes signature;
    try {
        signature = c.signature.toBytesBE(kNativeAuthSignatureBytes);  // left-padded with zeros
    } catch (const WonError&) {
        return {};
    }
    char header[160];
    const int n = snprintf(header, sizeof header, "%s\t%llu\t%zu\t%zu\t", c.username.c_str(), (unsigned long long)c.guid,
                           exponent.size(), modulus.size() + 1);
    if (n <= 0 || (size_t)n >= sizeof header) return {};
    Bytes blob(header, header + n);
    blob.insert(blob.end(), exponent.begin(), exponent.end());
    blob.push_back(0);
    blob.insert(blob.end(), modulus.begin(), modulus.end());
    blob.insert(blob.end(), signature.begin(), signature.end());
    if (blob.size() < kNativeAuthBlobMin || blob.size() > kNativeAuthBlobMax) return {};
    return blob;
}

bool nativeAuthFindBlock(const Bytes& plain, const uint8_t nonce[8], uint8_t block[64]) {
    for (size_t i = 0; i < plain.size(); ++i) {
        if (plain[i] == 0) continue;
        if (i + 64 > plain.size()) return false;
        if (memcmp(plain.data() + i, nonce, 8) == 0) {
            memcpy(block, plain.data() + i, 64);
            return true;
        }
    }
    return false;
}

bool nativeAuthAnswer(const AccountCredentials& credentials, const Bytes& cipher, const uint8_t nonce[8], uint8_t block[64]) {
    const BigInt& modulus = credentials.certificate.modulus;
    const size_t keyBytes = (modulus.bitLength() + 7) / 8;
    if (cipher.size() < 64 || cipher.size() > keyBytes) return false;
    const BigInt c = BigInt::fromBytesBE(cipher);
    if (c >= modulus) return false;
    Bytes plain;
    try {
        plain = BigInt::powMod(c, credentials.privateExponent, modulus).toBytesBE(keyBytes);
    } catch (const WonError&) {
        return false;
    }
    return nativeAuthFindBlock(plain, nonce, block);
}

}  // namespace won
