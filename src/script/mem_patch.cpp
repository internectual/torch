#include "script/mem_patch.h"

#include "core/console.h"
#include "won/hash.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include "platform/paths.h"
#ifndef _WIN32
#include <sys/mman.h>
#endif
#include <unistd.h>

namespace MemPatch {

namespace {

std::atomic<Mode> g_mode{Mode::Warn};

int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

#ifndef _WIN32
// The protection of the mapping that wholly contains [address, address+length),
// from /proc/self/maps. Returns false when the range isn't one readable mapping.
bool mappingProtection(uintptr_t address, size_t length, int& protection) {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        unsigned long start = 0, end = 0;
        char perms[5] = {};
        if (std::sscanf(line.c_str(), "%lx-%lx %4s", &start, &end, perms) != 3) continue;
        if (address < start || address >= end) continue;
        if (address + length > end || perms[0] != 'r') return false;
        protection = PROT_READ;
        if (perms[1] == 'w') protection |= PROT_WRITE;
        if (perms[2] == 'x') protection |= PROT_EXEC;
        return true;
    }
    return false;
}

// 1 applied, 0 refused, -1 applied but the old protection couldn't be restored.
int write(uintptr_t address, const std::vector<uint8_t>& bytes, const char*& failure) {
    const size_t length = bytes.size();
    if (length == 0 || length > MaxBytes || address > UINTPTR_MAX - length) {
        failure = "invalid patch range or length";
        return 0;
    }
    int protection = 0;
    if (!mappingProtection(address, length, protection)) {
        failure = "target is not in a readable memory mapping";
        return 0;
    }
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0 || (pageSize & (pageSize - 1)) != 0) {
        failure = "invalid system page size";
        return 0;
    }
    const uintptr_t mask = static_cast<uintptr_t>(pageSize) - 1;
    const uintptr_t first = address & ~mask;
    const uintptr_t last = (address + length - 1) & ~mask;
    const size_t pages = (last - first) / static_cast<uintptr_t>(pageSize) + 1;
    if (pages > MaxPages) {
        failure = "patch spans too many pages";
        return 0;
    }
    for (size_t i = 0; i < pages; i++) {
        void* page = reinterpret_cast<void*>(first + i * pageSize);
        if (mprotect(page, pageSize, protection | PROT_WRITE) != 0) {
            for (size_t r = i; r > 0; r--)
                mprotect(reinterpret_cast<void*>(first + (r - 1) * pageSize), pageSize, protection);
            failure = "could not make target page writable";
            return 0;
        }
    }
    volatile uint8_t* destination = reinterpret_cast<volatile uint8_t*>(address);
    for (size_t i = 0; i < length; i++) destination[i] = bytes[i];
    __builtin___clear_cache(reinterpret_cast<char*>(address), reinterpret_cast<char*>(address + length));
    bool restored = true;
    for (size_t i = pages; i > 0; i--)
        if (mprotect(reinterpret_cast<void*>(first + (i - 1) * pageSize), pageSize, protection) != 0)
            restored = false;
    if (!restored) {
        failure = "patch applied, but original page permissions could not be restored";
        return -1;
    }
    return 1;
}

#else
// Preserve each page's original protection and reject uncommitted or guarded
// ranges before writing. The caller applies the same executable checksum gate.
int write(uintptr_t address, const std::vector<uint8_t>& bytes, const char*& failure) {
    const size_t length = bytes.size();
    if (!length || length > MaxBytes || address > UINTPTR_MAX - length) {
        failure = "invalid patch range or length";
        return 0;
    }
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const uintptr_t pageSize = info.dwPageSize;
    if (!pageSize || (pageSize & (pageSize - 1))) {
        failure = "invalid system page size";
        return 0;
    }
    const uintptr_t first = address & ~(pageSize - 1);
    const uintptr_t last = (address + length - 1) & ~(pageSize - 1);
    const size_t pages = (last - first) / pageSize + 1;
    if (pages > MaxPages) { failure = "patch spans too many pages"; return 0; }
    DWORD previous[MaxPages]{};
    DWORD writable[MaxPages]{};
    for (size_t i = 0; i < pages; ++i) {
        MEMORY_BASIC_INFORMATION region{};
        void* page = reinterpret_cast<void*>(first + i * pageSize);
        if (!VirtualQuery(page, &region, sizeof region) || region.State != MEM_COMMIT ||
            (region.Protect & PAGE_GUARD)) {
            failure = "target is not in a readable memory mapping";
            return 0;
        }
        const DWORD protection = region.Protect & 0xff;
        const bool executable = protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE ||
                                protection == PAGE_EXECUTE_WRITECOPY;
        if (!executable && protection != PAGE_READONLY && protection != PAGE_READWRITE &&
            protection != PAGE_WRITECOPY) {
            failure = "target is not in a readable memory mapping";
            return 0;
        }
        writable[i] = executable ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    }
    for (size_t i = 0; i < pages; ++i) {
        void* page = reinterpret_cast<void*>(first + i * pageSize);
        if (!VirtualProtect(page, pageSize, writable[i], &previous[i])) {
            for (size_t j = i; j > 0; --j) {
                DWORD ignored;
                VirtualProtect(reinterpret_cast<void*>(first + (j - 1) * pageSize), pageSize, previous[j - 1], &ignored);
            }
            failure = "could not make target page writable";
            return 0;
        }
    }
    volatile uint8_t* destination = reinterpret_cast<volatile uint8_t*>(address);
    for (size_t i = 0; i < length; ++i) destination[i] = bytes[i];
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(address), length);
    bool restored = true;
    for (size_t i = pages; i > 0; --i) {
        DWORD ignored;
        if (!VirtualProtect(reinterpret_cast<void*>(first + (i - 1) * pageSize), pageSize, previous[i - 1], &ignored))
            restored = false;
    }
    if (!restored) { failure = "patch applied, but original page permissions could not be restored"; return -1; }
    return 1;
}
#endif

void report(const char* reason, const std::string& digest) {
    if (digest.empty())
        Console::instance().printf(LogLevel::Warn,
            "memPatch: %s Current executable SHA-256 unavailable", reason);
    else
        Console::instance().printf(LogLevel::Warn,
            "memPatch: %s Current executable SHA-256: sha256:%s", reason, digest.c_str());
}

}  // namespace

Mode parseMode(const std::string& text) {
    const std::string value = lower(text);
    if (value == "off") return Mode::Off;
    if (value == "write" || value == "enabled") return Mode::Write;
    return Mode::Warn;
}

const char* modeName(Mode mode) {
    switch (mode) {
        case Mode::Off: return "off";
        case Mode::Write: return "write";
        default: return "warn";
    }
}

void setMode(Mode mode) { g_mode = mode; }
Mode mode() { return g_mode; }

bool parseAddress(const std::string& input, uintptr_t& address) {
    std::string text = input;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text.erase(0, 2);
    if (text.empty()) return false;
    // Leading zeros are fine; more significant digits than a pointer holds aren't.
    const size_t significant = text.find_first_not_of('0');
    if (significant != std::string::npos && text.size() - significant > sizeof(uintptr_t) * 2)
        return false;
    uintptr_t value = 0;
    for (char c : text) {
        const int n = nibble(c);
        if (n < 0) return false;
        value = (value << 4) | static_cast<uintptr_t>(n);
    }
    address = value;
    return true;
}

bool parseBytes(const std::string& text, std::vector<uint8_t>& bytes) {
    bytes.clear();
    if (text.empty() || text.size() > MaxBytes * 2) return false;
    size_t at = 0;
    if (text.size() & 1) {
        const int n = nibble(text[at++]);
        if (n < 0) return false;
        bytes.push_back(static_cast<uint8_t>(n));
    }
    while (at < text.size()) {
        const int high = nibble(text[at++]);
        const int low = nibble(text[at++]);
        if (high < 0 || low < 0) return false;
        bytes.push_back(static_cast<uint8_t>((high << 4) | low));
    }
    return !bytes.empty();
}

bool checksumMatches(const std::string& supplied, const std::string& actual) {
    std::string hex = supplied;
    if (hex.size() >= 7 && lower(hex.substr(0, 7)) == "sha256:") hex.erase(0, 7);
    if (hex.size() != 64 || actual.size() != 64) return false;
    for (size_t i = 0; i < 64; i++)
        if (nibble(hex[i]) < 0 || std::tolower(static_cast<unsigned char>(hex[i])) != actual[i]) return false;
    return true;
}

const std::string& executableHash() {
    // The running image, not argv[0]: symlinks and the working directory can't
    // pick a different file. The executable can't change under the process.
    static const std::string digest = [] {
        std::ifstream exe(torch_executable_path(), std::ios::binary);
        if (!exe) return std::string();
        won::Bytes data((std::istreambuf_iterator<char>(exe)), std::istreambuf_iterator<char>());
        if (exe.bad()) return std::string();
        const won::Bytes hash = won::sha256(data);
        std::string hex;
        char pair[3];
        for (uint8_t b : hash) {
            std::snprintf(pair, sizeof(pair), "%02x", b);
            hex += pair;
        }
        return hex;
    }();
    return digest;
}

std::string run(const std::vector<std::string>& args) {
    const Mode current = mode();
    if (current == Mode::Off) return "";

    const std::string& digest = executableHash();
    if (current == Mode::Warn) {
        report(args.size() < 3 ? "legacy two-argument call refused; add the third SHA-256 argument."
                               : "warn-only mode; memory patch refused.", digest);
        return "warn-only";
    }
    if (args.size() < 3) {
        report("legacy two-argument call refused; add the third SHA-256 argument.", digest);
        return "checksum required";
    }
    if (args.size() != 3) {
        report("expected address, patch bytes, and one SHA-256 argument; patch refused.", digest);
        return "invalid arguments";
    }
    if (digest.empty()) {
        report("executable checksum unavailable; patch refused.", digest);
        return "checksum unavailable";
    }
    if (!checksumMatches(args[2], digest)) {
        report("executable checksum mismatch; patch refused.", digest);
        return "checksum mismatch";
    }
    uintptr_t address = 0;
    std::vector<uint8_t> bytes;
    if (!parseAddress(args[0], address) || !parseBytes(args[1], bytes)) {
        report("invalid hexadecimal address or patch; patch refused.", digest);
        return "invalid patch";
    }
    const char* failure = "patch refused";
    const int status = write(address, bytes, failure);
    if (status <= 0) {
        report(failure, digest);
        return status < 0 ? "applied; permission restore failed" : "patch refused";
    }
    Console::instance().printf(LogLevel::Info, "memPatch: applied %zu bytes at 0x%08lx",
                               bytes.size(), static_cast<unsigned long>(address));
    return "ok";
}

}  // namespace MemPatch
