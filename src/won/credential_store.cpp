#include "won/credential_store.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

namespace won {

namespace {

constexpr const char* kService = "torch-tribes2";
constexpr int kLookupTimeoutMs = 8000;  // runs on the main thread, so a stuck unlock prompt must not freeze the game for long
constexpr int kStoreTimeoutMs = 20000;
constexpr size_t kMaxOutput = 64 * 1024;

struct RunResult {
    bool started = false;
    int exitCode = -1;
    std::string out;
};

// Runs argv (no shell), feeds `input` to its standard input and returns what it prints. The
// password only ever travels through the pipe.
RunResult run(const std::vector<std::string>& argv, const std::string& input, int timeoutMs) {
    RunResult result;
    int in[2] = {-1, -1}, out[2] = {-1, -1};
    if (pipe2(in, O_CLOEXEC) != 0) return result;
    if (pipe2(out, O_CLOEXEC) != 0) {
        close(in[0]);
        close(in[1]);
        return result;
    }
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);

    // A helper that exits early must not kill us with SIGPIPE while we write its input.
    struct sigaction ignore {}, previous {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, &previous);

    const pid_t pid = fork();
    if (pid < 0) {
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        sigaction(SIGPIPE, &previous, nullptr);
        return result;
    }
    if (pid == 0) {
        dup2(in[0], STDIN_FILENO);
        dup2(out[1], STDOUT_FILENO);
        const int devNull = open("/dev/null", O_WRONLY);
        if (devNull >= 0) dup2(devNull, STDERR_FILENO);
        execvp(args[0], args.data());
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    result.started = true;
    fcntl(in[1], F_SETFL, fcntl(in[1], F_GETFL) | O_NONBLOCK);
    fcntl(out[0], F_SETFL, fcntl(out[0], F_GETFL) | O_NONBLOCK);

    size_t written = 0;
    if (input.empty()) { close(in[1]); in[1] = -1; }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool timedOut = false;
    bool outOpen = true;
    while (outOpen || in[1] >= 0) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) { timedOut = true; break; }
        pollfd fds[2];
        int count = 0;
        int outIndex = -1, inIndex = -1;
        if (outOpen) { outIndex = count; fds[count++] = {out[0], POLLIN, 0}; }
        if (in[1] >= 0) { inIndex = count; fds[count++] = {in[1], POLLOUT, 0}; }
        if (poll(fds, count, (int)std::min<long long>(left, 200)) < 0 && errno != EINTR) break;
        if (inIndex >= 0 && (fds[inIndex].revents & (POLLOUT | POLLERR | POLLHUP))) {
            const ssize_t n = write(in[1], input.data() + written, input.size() - written);
            if (n > 0) written += (size_t)n;
            if (n < 0 && errno != EAGAIN && errno != EINTR) written = input.size();
            if (written >= input.size()) { close(in[1]); in[1] = -1; }
        }
        if (outIndex >= 0 && (fds[outIndex].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buffer[1024];
            const ssize_t n = read(out[0], buffer, sizeof buffer);
            if (n > 0) {
                if (result.out.size() < kMaxOutput) result.out.append(buffer, (size_t)n);
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                outOpen = false;
            }
        }
    }
    if (in[1] >= 0) close(in[1]);
    close(out[0]);
    if (timedOut) kill(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    sigaction(SIGPIPE, &previous, nullptr);
    if (!timedOut && WIFEXITED(status)) result.exitCode = WEXITSTATUS(status);
    return result;
}

std::string base64Encode(const std::string& data) {
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        const unsigned v = ((unsigned char)data[i] << 16) | ((unsigned char)data[i + 1] << 8) | (unsigned char)data[i + 2];
        out += table[v >> 18]; out += table[(v >> 12) & 63]; out += table[(v >> 6) & 63]; out += table[v & 63];
    }
    if (i + 1 == data.size()) {
        const unsigned v = (unsigned char)data[i] << 16;
        out += table[v >> 18]; out += table[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == data.size()) {
        const unsigned v = ((unsigned char)data[i] << 16) | ((unsigned char)data[i + 1] << 8);
        out += table[v >> 18]; out += table[(v >> 12) & 63]; out += table[(v >> 6) & 63]; out += '=';
    }
    return out;
}

bool base64Decode(const std::string& text, std::string& out) {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.clear();
    unsigned buffer = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '=') break;
        const int v = value(c);
        if (v < 0) return false;
        buffer = (buffer << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += (char)((buffer >> bits) & 0xff);
        }
    }
    return true;
}

// WON account names are not case-sensitive, so "LouCypher" and "loucypher" are one account.
std::string accountKey(const std::string& user) {
    std::string key = user;
    for (char& c : key) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return key;
}

std::string hexEncode(const std::string& data) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (unsigned char c : data) { out += digits[c >> 4]; out += digits[c & 15]; }
    return out;
}

std::vector<std::string> splitTabs(const std::string& line) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        const size_t tab = line.find('\t', start);
        if (tab == std::string::npos) { parts.push_back(line.substr(start)); break; }
        parts.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
    return parts;
}

}  // namespace

CredentialStore::CredentialStore(std::string fileDir, std::string secretTool)
    : fileDir_(std::move(fileDir)), secretTool_(std::move(secretTool)) {}

CredentialStore& CredentialStore::instance() {
    static CredentialStore store = [] {
        std::string dir;
        if (const char* override = std::getenv("TORCH_CREDENTIALS_DIR"); override && *override) dir = override;
        else if (const char* home = std::getenv("HOME"); home && *home) dir = std::string(home) + "/.torch";
        const char* keyring = std::getenv("TORCH_CREDENTIAL_KEYRING");
        const bool useKeyring = !(keyring && std::string(keyring) == "0");
        return CredentialStore(dir, useKeyring ? "secret-tool" : "");
    }();
    return store;
}

bool CredentialStore::validUser(const std::string& user) {
    if (user.empty() || user.size() > 64) return false;
    return user.find_first_of(std::string("\t\r\n\0", 4)) == std::string::npos;
}

bool CredentialStore::validPassword(const std::string& password) {
    return !password.empty() && password.size() <= 1024 && password.find('\0') == std::string::npos;
}

// secret-tool talks to the Secret Service over the session bus; without one it can only fail
// (or try to start a bus), so skip it.
bool CredentialStore::keyringUsable() const {
    if (secretTool_.empty()) return false;
    if (const char* bus = std::getenv("DBUS_SESSION_BUS_ADDRESS"); bus && *bus) return true;
    if (const char* runtime = std::getenv("XDG_RUNTIME_DIR"); runtime && *runtime)
        return std::filesystem::exists(std::string(runtime) + "/bus");
    return false;
}

bool CredentialStore::save(const std::string& rawUser, const std::string& password, std::string* where) {
    if (!validUser(rawUser) || !validPassword(password)) return false;
    const std::string user = accountKey(rawUser);
    if (keyringUsable()) {
        const RunResult r = run({secretTool_, "store", "--label=Tribes 2 (Torch) login: " + rawUser,
                                 "service", kService, "account", user}, password, kStoreTimeoutMs);
        if (r.started && r.exitCode == 0) {
            fileForget(user);  // never leave an older copy beside the keyring entry
            if (where) *where = "keyring";
            return true;
        }
    }
    if (!fileSave(user, password)) return false;
    if (where) *where = "file";
    return true;
}

std::optional<std::string> CredentialStore::load(const std::string& rawUser) {
    if (!validUser(rawUser)) return std::nullopt;
    const std::string user = accountKey(rawUser);
    if (keyringUsable()) {
        const RunResult r = run({secretTool_, "lookup", "service", kService, "account", user}, "", kLookupTimeoutMs);
        if (r.started && r.exitCode == 0 && validPassword(r.out)) return r.out;
    }
    return fileLoad(user);
}

void CredentialStore::forget(const std::string& rawUser) {
    if (!validUser(rawUser)) return;
    const std::string user = accountKey(rawUser);
    if (keyringUsable()) run({secretTool_, "clear", "service", kService, "account", user}, "", kLookupTimeoutMs);
    fileForget(user);
}

namespace {

// user (hex) -> password, in file order.
using Entries = std::vector<std::pair<std::string, std::string>>;

Entries readEntries(const std::filesystem::path& path) {
    Entries entries;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const std::vector<std::string> parts = splitTabs(line);
        if (parts.size() != 3 || parts[0] != "v1") continue;
        std::string password;
        if (!base64Decode(parts[2], password)) continue;
        entries.emplace_back(parts[1], password);
    }
    return entries;
}

bool writeEntries(const std::filesystem::path& dir, const std::filesystem::path& path, const Entries& entries) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        std::filesystem::create_directories(dir, ec);
        if (ec) return false;
        chmod(dir.c_str(), 0700);
    }
    if (entries.empty()) {
        std::filesystem::remove(path, ec);
        return true;
    }
    std::ostringstream body;
    for (const auto& [user, password] : entries) body << "v1\t" << user << '\t' << base64Encode(password) << '\n';
    const std::string text = body.str();
    const std::filesystem::path temp = path.string() + ".tmp." + std::to_string(getpid());
    const int fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t done = 0;
    bool ok = true;
    while (done < text.size()) {
        const ssize_t n = write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = false; break; }
        done += (size_t)n;
    }
    ok = ok && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(temp.c_str(), path.c_str()) != 0) {
        unlink(temp.c_str());
        return false;
    }
    return true;
}

}  // namespace

bool CredentialStore::fileSave(const std::string& user, const std::string& password) {
    if (fileDir_.empty()) return false;
    const std::filesystem::path dir(fileDir_), path = dir / "credentials";
    Entries entries = readEntries(path);
    const std::string key = hexEncode(user);
    bool replaced = false;
    for (auto& entry : entries)
        if (entry.first == key) { entry.second = password; replaced = true; }
    if (!replaced) entries.emplace_back(key, password);
    return writeEntries(dir, path, entries);
}

std::optional<std::string> CredentialStore::fileLoad(const std::string& user) {
    if (fileDir_.empty()) return std::nullopt;
    const std::filesystem::path path = std::filesystem::path(fileDir_) / "credentials";
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return std::nullopt;
    if (st.st_mode & (S_IRWXG | S_IRWXO)) chmod(path.c_str(), 0600);  // tighten a loosened file before using it
    const std::string key = hexEncode(user);
    for (const auto& [entryUser, password] : readEntries(path))
        if (entryUser == key && validPassword(password)) return password;
    return std::nullopt;
}

void CredentialStore::fileForget(const std::string& user) {
    if (fileDir_.empty()) return;
    const std::filesystem::path dir(fileDir_), path = dir / "credentials";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return;
    Entries entries = readEntries(path);
    const std::string key = hexEncode(user);
    const size_t before = entries.size();
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const auto& entry) { return entry.first == key; }),
                  entries.end());
    if (entries.size() != before) writeEntries(dir, path, entries);
}

}  // namespace won
