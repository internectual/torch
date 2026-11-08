#pragma once
// memPatch(address, bytes [, sha256:<hex>]): the TribesNEXT-era raw memory
// patch command, ported from t2launch's hook. Its addresses belong to a
// specific executable, so writes are gated twice: the torch.cfg setting
// memPatch must be "write", and the third argument must match the SHA-256 of
// the running executable. Retail Tribes 2 addresses therefore never match
// Torch; a script has to name this exact Torch build to patch it.
//
//   off   - calls are ignored silently.
//   warn  - (default) calls are refused; the console shows why and the
//           running executable's sha256: so a script author can copy it.
//   write - three-argument calls with a matching SHA-256 are applied.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace MemPatch {

enum class Mode { Off, Warn, Write };

// Unknown or malformed values fall back to Warn, never Write. "enabled"
// (t2launch's spelling of write) is accepted too.
Mode parseMode(const std::string& text);
const char* modeName(Mode mode);
void setMode(Mode mode);
Mode mode();

constexpr size_t MaxBytes = 4096;
constexpr size_t MaxPages = 16;

// Hex, optional 0x prefix.
bool parseAddress(const std::string& text, uintptr_t& address);
// Hex pairs; an odd leading nibble is padded on the left ("ABC" -> 0A BC),
// as in TribesNEXT.
bool parseBytes(const std::string& text, std::vector<uint8_t>& bytes);
// supplied is "sha256:<64 hex>" or bare hex, any case; actual is lowercase hex.
bool checksumMatches(const std::string& supplied, const std::string& actual);

// SHA-256 of /proc/self/exe as lowercase hex, cached; empty if unreadable.
const std::string& executableHash();

// The command itself. args are the script arguments (without the name).
// Returns the same strings as the t2launch hook: "" (off), "warn-only",
// "checksum required", "invalid arguments", "checksum unavailable",
// "checksum mismatch", "invalid patch", "patch refused",
// "applied; permission restore failed" or "ok".
std::string run(const std::vector<std::string>& args);

}  // namespace MemPatch
