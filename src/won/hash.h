#pragma once
// MD5 / SHA-1 / SHA-256, HMAC-SHA256 and PBKDF2-HMAC-SHA256. Small portable
// implementations so the emulator needs no system crypto library.
#include "won/bytes.h"

namespace won {

Bytes md5(const Bytes& data);
Bytes sha1(const Bytes& data);
Bytes sha256(const Bytes& data);
Bytes hmacSha256(const Bytes& key, const Bytes& data);
Bytes pbkdf2HmacSha256(const Bytes& password, const Bytes& salt, uint32_t iterations, size_t length);

// Cryptographically secure random bytes (getrandom / /dev/urandom).
Bytes randomBytes(size_t n);

}  // namespace won
