#pragma once
// WON ClientCDKey: the offline check the retail client runs before account
// creation (Loki #25034 parse 0x836bbf0 / check 0x836baac). Port of
// woncrypto.py cd_key_is_valid / generate_cd_key (CD_KEY_* at :403-462).
//
// Pattern CVCNCVCNCVCNCVCNNNNN: each letter encodes bits LSB-first into 8
// bytes (C consonant 4 bits, V vowel 2, N digit 2-9 3). Byte 3 must equal bits
// 4-11 of a CRC-16 (poly 0x8005, MSB first, init 0) over the product name,
// bytes 0-2, then bytes 4-7.
#include <string>

namespace won {

enum class CdKeyPolicy { Strict, Optional, Off };

struct CdKeyCheck {
    bool valid = false;
    std::string reason;  // empty when valid
};

// Strip separators ("- \t") and upper-case.
std::string normalizeCdKey(const std::string& key);
bool isValidCdKey(const std::string& key, const std::string& product = "Tribes2");
// Same check with a human-readable reason (length, bad character, check byte).
CdKeyCheck checkCdKey(const std::string& key, const std::string& product = "Tribes2");
// Random valid key in XXXX-XXXX-XXXX-XXXX-XXXX form.
std::string generateCdKey(const std::string& product = "Tribes2");

// Whether account creation may proceed with `key` under `policy`:
//   Strict   - must be a valid key.
//   Optional - empty is accepted; anything given must be valid.
//   Off      - never checked.
bool cdKeyAcceptable(CdKeyPolicy policy, const std::string& key, const std::string& product = "Tribes2");

CdKeyPolicy parseCdKeyPolicy(const std::string& s, CdKeyPolicy fallback = CdKeyPolicy::Optional);
const char* cdKeyPolicyName(CdKeyPolicy p);

}  // namespace won
