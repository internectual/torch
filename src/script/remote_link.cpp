#include "platform/windows_compat.h"
#include "script/remote_link.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <future>
#include <netdb.h>
#include <poll.h>
#include <sstream>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace RemoteDebug {
namespace {

using Clock = std::chrono::steady_clock;
constexpr size_t kMaxBuffer = 512 * 1024;
constexpr size_t kMaxHistory = 120;
constexpr size_t kMaxDisplayLine = 4096;
constexpr auto kTimeout = std::chrono::seconds(10);

struct Address {
    sockaddr_storage addr{};
    socklen_t length = 0;
    int family = 0;
};

std::vector<Address> resolve(const std::string& host, int port) {
    addrinfo hints{}, *result = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    const std::string service = std::to_string(port);
    if (torch_getaddrinfo(host.c_str(), service.c_str(), &hints, &result) != 0) return {};
    std::vector<Address> addresses;
    for (auto* p = result; p; p = p->ai_next) {
        if (p->ai_addrlen > sizeof(sockaddr_storage)) continue;
        Address& addr = addresses.emplace_back();
        std::memcpy(&addr.addr, p->ai_addr, p->ai_addrlen);
        addr.family = p->ai_family;
        addr.length = p->ai_addrlen;
    }
    freeaddrinfo(result);
    return addresses;
}

struct Link {
    enum class State { Idle, Resolving, Connecting, Banner, Authenticating, Ready };
    Interface protocol;
    State state = State::Idle;
    int fd = -1;
    size_t nextAddress = 0;
    std::future<std::vector<Address>> pending;
    std::vector<Address> addresses;
    Clock::time_point deadline;
    std::string password, incoming, outgoing;
    RemoteLinkView view;

    explicit Link(Interface kind) : protocol(kind) {}

    void closeSocket() {
        if (fd >= 0) torch_close_socket(fd);
        fd = -1;
    }

    void stop(const char* reason) {
        closeSocket();
        state = State::Idle;
        pending = {};
        addresses.clear();
        incoming.clear();
        outgoing.clear();
        password.clear();
        view.active = view.ready = view.paused = false;
        view.stack.clear();
        view.partial.clear();
        view.status = reason;
    }

    void start(std::string host, int port, const std::string& pass) {
        stop("Not connected");
        view = {};
        if (host.empty() || port <= 0 || port > 65535 || pass.empty() || pass.size() > 32 ||
            pass.find_first_of("\r\n\0", 0, 3) != std::string::npos) {
            view.status = "Enter a host, port (1–65535), and valid password (1–32 bytes)";
            return;
        }
        if (host.size() > 2 && host.front() == '[' && host.back() == ']')
            host = host.substr(1, host.size() - 2);
        password = pass;
        state = State::Resolving;
        view.active = true;
        view.status = "Connecting…";
        deadline = Clock::now() + kTimeout;
        // A packaged-task future can be discarded without blocking the UI on DNS.
        std::packaged_task<std::vector<Address>()> task([host, port] { return resolve(host, port); });
        pending = task.get_future();
        std::thread(std::move(task)).detach();
    }

    void ready() {
        state = State::Ready;
        view.ready = true;
        view.status = "Connected";
    }

    void authenticate() {
        state = State::Authenticating;
        view.status = "Authenticating…";
        outgoing += password + "\r\n";
        password.clear();
        deadline = Clock::now() + kTimeout;
    }

    void connected() {
        if (protocol == Interface::Debugger) {
            // Retail debugger does not send a login prompt.
            authenticate();
        } else {
            state = State::Banner;
            view.status = "Waiting for password prompt…";
            deadline = Clock::now() + kTimeout;
        }
    }

    void tryNext() {
        closeSocket();
        for (; nextAddress < addresses.size();) {
            const Address& address = addresses[nextAddress++];
            fd = torch_socket(address.family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (fd < 0) continue;
            const int result = torch_connect(fd, reinterpret_cast<const sockaddr*>(&address.addr), address.length);
            if (result == 0) { connected(); return; }
            if (errno == EINPROGRESS) { state = State::Connecting; return; }
            closeSocket();
        }
        stop("Connection refused or unreachable");
    }

    void addLine(std::string_view line) {
        if (line.empty()) return;
        if (view.output.size() >= kMaxHistory) view.output.pop_front();
        view.output.emplace_back(line.substr(0, kMaxDisplayLine));
    }

    void debuggerLine(std::string_view line) {
        if (state == State::Authenticating) {
            if (line == "PASS Connected.") ready();
            else if (line.starts_with("PASS ")) stop("Debugger rejected the password");
            return;
        }
        if (line == "RUNNING") {
            view.paused = false;
            view.stack.clear();
            view.status = "Connected";
        } else if (line == "BREAK" || line.starts_with("BREAK ")) {
            std::istringstream stack{std::string(line.substr(5))};
            RemoteFrame frame;
            view.stack.clear();
            while (stack >> frame.file >> frame.line >> frame.function)
                view.stack.push_back(frame);
            view.paused = true;
            view.status = "Paused at breakpoint";
        }
        if (line.starts_with("COUT ")) line.remove_prefix(5);
        addLine(line);
    }

    void consume(const char* bytes, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            // The stock telnet console includes NUL after its banner and each COUT.
            if (bytes[i] != '\0') incoming += bytes[i];
        }
        if (incoming.size() > kMaxBuffer) { stop("Remote response too large"); return; }
        if (state == State::Banner) {
            const size_t prompt = incoming.find("Enter Password:");
            if (prompt == std::string::npos) return;
            incoming.erase(0, prompt + sizeof("Enter Password:") - 1);
            authenticate();
        }
        if (protocol == Interface::Telnet && state == State::Authenticating) {
            if (incoming.find("Nope") != std::string::npos ||
                incoming.find("Too many tries") != std::string::npos) {
                stop("Telnet rejected the password");
                return;
            }
            // A full-access login replies with CRLF + the configurable prompt;
            // a monitor login replies with CRLF + Connected. No positive token
            // exists for full access, but both rejections begin with text.
            if (!incoming.starts_with("\r\n")) return;
            incoming.erase(0, 2);
            ready();
        }
        for (;;) {
            // Retail omits the terminator on this particular debugger error.
            constexpr std::string_view missingFile = "DBGERR No Such file!";
            if (protocol == Interface::Debugger && state == State::Ready && incoming.starts_with(missingFile)) {
                addLine(missingFile);
                incoming.erase(0, missingFile.size());
                continue;
            }
            const auto end = incoming.find('\n');
            if (end == std::string::npos) break;
            size_t len = end;
            if (len && incoming[len - 1] == '\r') --len;
            const std::string line = incoming.substr(0, len);
            incoming.erase(0, end + 1);
            if (protocol == Interface::Debugger) debuggerLine(line);
            else addLine(line);
            if (state == State::Idle) return;
        }
        if (state == State::Ready && protocol == Interface::Telnet)
            view.partial = incoming.substr(0, kMaxDisplayLine);
    }

    void pump() {
        if (state == State::Idle) return;
        if (state != State::Ready && Clock::now() >= deadline) {
            stop("Connection or login timed out");
            return;
        }
        if (state == State::Resolving) {
            if (pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            addresses = pending.get();
            nextAddress = 0;
            if (addresses.empty()) { stop("Host lookup failed"); return; }
            tryNext();
        }
        if (state == State::Connecting) {
            pollfd p{fd, POLLOUT, 0};
            if (poll(&p, 1, 0) <= 0) return;
            int error = 0;
            socklen_t size = sizeof(error);
            if (torch_getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) {
                tryNext();
                if (state == State::Connecting) return;
            } else connected();
        }
        if (fd < 0) return;
        if (!outgoing.empty()) {
            const ssize_t n = torch_send(fd, outgoing.data(), outgoing.size(), MSG_NOSIGNAL);
            if (n > 0) outgoing.erase(0, static_cast<size_t>(n));
            else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                stop("Connection closed");
                return;
            }
        }
        for (int remaining = 16; remaining > 0 && fd >= 0; --remaining) {
            char bytes[4096];
            const ssize_t n = torch_recv(fd, bytes, sizeof(bytes), 0);
            if (n > 0) consume(bytes, static_cast<size_t>(n));
            else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                if (!incoming.empty() && state == State::Ready) addLine(incoming);
                stop(state == State::Ready ? "Remote disconnected" : "Remote closed during login");
                break;
            } else break;
        }
    }

    bool submit(const std::string& command) {
        if (state != State::Ready || command.empty() || command.size() >=
            (protocol == Interface::Debugger ? 4096u : 512u) ||
            command.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
            outgoing.size() + command.size() + 2 > kMaxBuffer) return false;
        outgoing += command + "\r\n";
        if (protocol == Interface::Debugger) addLine("> " + command);
        return true;
    }
};

Link& link(Interface protocol) {
    static Link telnet(Interface::Telnet), debugger(Interface::Debugger);
    return protocol == Interface::Telnet ? telnet : debugger;
}

} // namespace

const RemoteLinkView& remoteView(Interface protocol) { return link(protocol).view; }
void connectRemote(Interface protocol, const std::string& host, int port, const std::string& password) {
    link(protocol).start(host, port, password);
}
void disconnectRemote(Interface protocol) { link(protocol).stop("Disconnected"); }
bool sendRemoteCommand(Interface protocol, const std::string& command) { return link(protocol).submit(command); }
void pumpRemoteLinks() {
    link(Interface::Telnet).pump();
    link(Interface::Debugger).pump();
}

} // namespace RemoteDebug
