// memPatch: argument parsing, mode gating, checksum gating and the write itself.
#include "core/console.h"
#include "script/mem_patch.h"

#include <cassert>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

// Console stub: the real one pulls in the engine. Keeps the last message.
static std::string g_lastMessage;
Console::Console() {}
Console::~Console() {}
Console& Console::instance() {
    static Console console;
    return console;
}
void Console::printf(LogLevel, const char* fmt, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    g_lastMessage = buffer;
}

static void addressText(const void* p, char* out, size_t size) {
    std::snprintf(out, size, "%lx", reinterpret_cast<unsigned long>(p));
}

static unsigned char g_target[8] = {1, 2, 3, 4, 5, 6, 7, 8};
static const unsigned char g_readOnly[8] = {9, 9, 9, 9, 9, 9, 9, 9};

int main() {
    using namespace MemPatch;

    assert(parseMode("off") == Mode::Off);
    assert(parseMode("WRITE") == Mode::Write);
    assert(parseMode("enabled") == Mode::Write);
    assert(parseMode("warn") == Mode::Warn);
    assert(parseMode("yes") == Mode::Warn);
    assert(parseMode("") == Mode::Warn);
    assert(mode() == Mode::Warn);  // default

    uintptr_t address = 0;
    assert(parseAddress("6bb017", address) && address == 0x6bb017);
    assert(parseAddress("0x6BB017", address) && address == 0x6bb017);
    assert(parseAddress("00000000006bb017", address) && address == 0x6bb017);
    assert(!parseAddress("", address));
    assert(!parseAddress("0x", address));
    assert(!parseAddress("6bg017", address));
    assert(!parseAddress(std::string(sizeof(uintptr_t) * 2 + 1, 'f'), address));

    std::vector<uint8_t> bytes;
    assert(parseBytes("eb00", bytes) && bytes == (std::vector<uint8_t>{0xeb, 0x00}));
    assert(parseBytes("ABC", bytes) && bytes == (std::vector<uint8_t>{0x0a, 0xbc}));
    assert(!parseBytes("", bytes));
    assert(!parseBytes("zz", bytes));
    assert(!parseBytes(std::string(MaxBytes * 2 + 2, '0'), bytes));

    const std::string& digest = executableHash();
    assert(digest.size() == 64);
    assert(checksumMatches("sha256:" + digest, digest));
    std::string upper = digest;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    assert(checksumMatches("SHA256:" + upper, digest));
    assert(checksumMatches(digest, digest));
    assert(!checksumMatches("sha256:" + digest.substr(1), digest));
    std::string wrong = digest;
    wrong[0] = wrong[0] == '0' ? '1' : '0';
    assert(!checksumMatches(wrong, digest));

    char target[32], readOnly[32];
    addressText(g_target, target, sizeof(target));
    addressText(g_readOnly, readOnly, sizeof(readOnly));
    const std::string sum = "sha256:" + digest;

    // off: silent, nothing written.
    setMode(Mode::Off);
    g_lastMessage.clear();
    assert(run({target, "ff", sum}).empty());
    assert(g_lastMessage.empty() && g_target[0] == 1);

    // warn: refused, with the hash to copy.
    setMode(Mode::Warn);
    assert(run({target, "ff"}) == "warn-only");
    assert(g_lastMessage.find("legacy two-argument") != std::string::npos);
    assert(g_lastMessage.find(sum) != std::string::npos);
    assert(run({target, "ff", sum}) == "warn-only");
    assert(g_lastMessage.find("warn-only mode") != std::string::npos);
    assert(g_target[0] == 1);

    // write: checksum required and must match.
    setMode(Mode::Write);
    assert(run({target, "ff"}) == "checksum required");
    assert(run({target, "ff", sum, "x"}) == "invalid arguments");
    assert(run({target, "ff", wrong}) == "checksum mismatch");
    assert(run({"xyz", "ff", sum}) == "invalid patch");
    assert(run({target, "f g", sum}) == "invalid patch");
    assert(run({"10", "ff", sum}) == "patch refused");  // page zero is never mapped
    assert(g_target[0] == 1);

    assert(run({target, "aabbcc", sum}) == "ok");
    assert(g_target[0] == 0xaa && g_target[1] == 0xbb && g_target[2] == 0xcc && g_target[3] == 4);

    // Read-only data is made writable for the write, then restored.
    assert(run({readOnly, "0102", sum}) == "ok");
    // Through volatile: the compiler may otherwise fold reads of a const array.
    const volatile unsigned char* patched = g_readOnly;
    assert(patched[0] == 1 && patched[1] == 2 && patched[2] == 9);

    std::puts("mem_patch_test: all passed");
    return 0;
}
