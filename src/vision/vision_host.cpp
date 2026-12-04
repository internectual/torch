#include "vision/vision_host.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace Vision {

namespace {

constexpr size_t kMaxRequest = 16 * 1024;
constexpr size_t kMaxSseBacklog = 8 * 1024 * 1024;
constexpr size_t kMaxChat = 200;
constexpr auto kFlushEvery = std::chrono::milliseconds(50);
constexpr auto kKeepAlive = std::chrono::seconds(15);

const char* mimeFor(const std::string& ext) {
    static const std::map<std::string, const char*> table = {
        {".html", "text/html; charset=utf-8"}, {".js", "text/javascript; charset=utf-8"},
        {".mjs", "text/javascript; charset=utf-8"}, {".css", "text/css"},
        {".json", "application/json"}, {".svg", "image/svg+xml"}, {".png", "image/png"},
        {".jpg", "image/jpeg"}, {".ico", "image/x-icon"}, {".wasm", "application/wasm"},
    };
    auto it = table.find(ext);
    return it == table.end() ? "application/octet-stream" : it->second;
}

std::string percentDecode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() + 0 && isxdigit((unsigned char)in[i + 1]) &&
            isxdigit((unsigned char)in[i + 2])) {
            out += (char)std::stoi(in.substr(i + 1, 2), nullptr, 16);
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

// A path segment that could step out of the web root or name a hidden thing.
bool unsafeSegment(const std::string& seg) {
    return seg == ".." || seg.find('\\') != std::string::npos ||
           seg.find('\0') != std::string::npos;
}

struct Conn {
    int fd = -1;
    std::string in;
    std::string out;
    bool sse = false;
    bool closeAfterWrite = false;
    std::chrono::steady_clock::time_point lastWrite = std::chrono::steady_clock::now();
};

} // namespace

struct Host::Impl {
    Options options;
    MapProvider mapProvider;
    int listenFd = -1;
    int wakeRead = -1, wakeWrite = -1;
    uint16_t boundPort = 0;
    std::thread thread;
    std::atomic<bool> stopFlag{false};
    std::atomic<bool> up{false};

    mutable std::mutex mutex;  // guards everything below
    std::vector<Conn> conns;
    std::map<std::string, std::string> hello;   // src/id -> json
    std::map<std::string, std::string> latest;  // src/id/kind -> json (state replay)
    std::map<std::string, std::string> pending; // coalesced states waiting for the next flush
    std::deque<std::string> chat;
    uint64_t messageCount = 0;
    std::chrono::steady_clock::time_point lastFlush = std::chrono::steady_clock::now();

    static std::string sseFrame(const std::string& json) { return "data: " + json + "\n\n"; }

    void broadcastLocked(const std::string& json) {
        const std::string frame = sseFrame(json);
        for (Conn& c : conns)
            if (c.sse) c.out += frame;
    }

    void wake() {
        if (wakeWrite >= 0) {
            char b = 1;
            (void)!write(wakeWrite, &b, 1);
        }
    }

    void respond(Conn& c, int status, const char* text, const std::string& mime,
                 const std::string& body, bool noCache = true) {
        std::ostringstream h;
        h << "HTTP/1.1 " << status << ' ' << text << "\r\nContent-Type: " << mime
          << "\r\nContent-Length: " << body.size()
          << "\r\nCache-Control: " << (noCache ? "no-cache" : "max-age=3600")
          << "\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
        c.out += h.str();
        c.out += body;
        c.closeAfterWrite = true;
    }

    void notFound(Conn& c) { respond(c, 404, "Not Found", "text/plain", "not found"); }

    void startEvents(Conn& c) {
        c.out +=
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
            "X-Accel-Buffering: no\r\nConnection: keep-alive\r\n\r\n: torch vision\r\n\r\n";
        c.sse = true;
        // Replay for a late page: hellos first so it knows the sources, then
        // the latest state of each, then the chat history.
        for (auto& [k, v] : hello) c.out += sseFrame(v);
        for (auto& [k, v] : latest) c.out += sseFrame(v);
        for (auto& v : chat) c.out += sseFrame(v);
    }

    std::string sourcesJson() {
        std::string s = "{\"hello\":[";
        bool first = true;
        for (auto& [k, v] : hello) {
            if (!first) s += ',';
            s += v;
            first = false;
        }
        s += "],\"messages\":" + std::to_string(messageCount) + "}";
        return s;
    }

    void serveStatic(Conn& c, const std::string& path) {
        if (options.webRoot.empty()) return notFound(c);
        std::string rel = path == "/" ? "index.html" : path.substr(1);
        std::error_code ec;
        fs::path root = fs::weakly_canonical(options.webRoot, ec);
        if (ec) return notFound(c);
        fs::path target = fs::weakly_canonical(root / rel, ec);
        if (ec) return notFound(c);
        auto rootStr = root.generic_string();
        auto tStr = target.generic_string();
        if (tStr.size() <= rootStr.size() || tStr.compare(0, rootStr.size(), rootStr) != 0 ||
            tStr[rootStr.size()] != '/' || !fs::is_regular_file(target, ec))
            return notFound(c);
        std::ifstream f(target, std::ios::binary);
        if (!f) return notFound(c);
        std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        respond(c, 200, "OK", mimeFor(target.extension().string()), body);
    }

    void serveMap(Conn& c, const std::string& rest) {
        size_t slash = rest.find('/');
        if (slash == std::string::npos) return notFound(c);
        std::string map = rest.substr(0, slash), what = rest.substr(slash + 1);
        if (map.empty() || map == "." || map == ".." || map.find('/') != std::string::npos ||
            map.find('\\') != std::string::npos || what.find('/') != std::string::npos ||
            !mapProvider)
            return notFound(c);
        // The provider may take time (terrain, interiors); it runs on the
        // server thread without the hub lock.
        std::string body, mime;
        MapProvider provider = mapProvider;
        mutex.unlock();
        bool ok = provider(map, what, body, mime);
        mutex.lock();
        if (!ok) return notFound(c);
        respond(c, 200, "OK", mime, body, false);
    }

    // Called with the lock held; the connection `idx` is complete up to its headers.
    void handleRequest(size_t idx) {
        std::string head = conns[idx].in.substr(0, conns[idx].in.find("\r\n"));
        std::istringstream line(head);
        std::string method, target, version;
        line >> method >> target >> version;
        Conn* c = &conns[idx];
        if (method != "GET" && method != "HEAD") {
            respond(*c, 405, "Method Not Allowed", "text/plain",
                    "Vision in torch is view-only: orders are not supported");
            return;
        }
        std::string path = target.substr(0, target.find('?'));
        path = percentDecode(path);
        if (path.empty() || path[0] != '/') return notFound(*c);
        {
            std::stringstream ss(path);
            std::string seg;
            while (std::getline(ss, seg, '/'))
                if (unsafeSegment(seg)) return notFound(*c);
        }
        if (path == "/events") return startEvents(*c);
        if (path == "/sources") return respond(*c, 200, "OK", "application/json", sourcesJson());
        if (path.rfind("/map/", 0) == 0) {
            // serveMap unlocks the mutex while the provider runs, so the
            // vector may be touched by publish(); address the connection by
            // fd afterwards.
            int fd = c->fd;
            serveMap(*c, path.substr(5));
            return (void)fd;
        }
        serveStatic(*c, path);
    }

    void flushPendingLocked() {
        auto now = std::chrono::steady_clock::now();
        if (now - lastFlush < kFlushEvery) return;
        lastFlush = now;
        for (auto& [k, v] : pending) broadcastLocked(v);
        pending.clear();
        for (Conn& c : conns)
            if (c.sse && c.out.empty() && now - c.lastWrite > kKeepAlive) c.out += ": keepalive\n\n";
    }

    void run() {
        while (!stopFlag) {
            std::vector<pollfd> fds;
            {
                std::lock_guard<std::mutex> lock(mutex);
                flushPendingLocked();
                fds.push_back({listenFd, POLLIN, 0});
                fds.push_back({wakeRead, POLLIN, 0});
                for (Conn& c : conns)
                    fds.push_back({c.fd, (short)(POLLIN | (c.out.empty() ? 0 : POLLOUT)), 0});
            }
            int n = poll(fds.data(), fds.size(), 50);
            if (n < 0 && errno != EINTR) break;
            if (stopFlag) break;
            std::unique_lock<std::mutex> lock(mutex);
            if (fds[1].revents & POLLIN) {
                char buf[64];
                while (read(wakeRead, buf, sizeof buf) > 0) {}
            }
            if (fds[0].revents & POLLIN) {
                for (;;) {
                    int fd = accept(listenFd, nullptr, nullptr);
                    if (fd < 0) break;
                    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
                    int one = 1;
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    if (conns.size() >= 128) { close(fd); continue; }
                    Conn c;
                    c.fd = fd;
                    conns.push_back(std::move(c));
                }
            }
            // Walk by fd: serveMap drops the lock, so indexes may shift under
            // concurrent accepts (none: only this thread accepts) or closes (none).
            // publish() only appends to out buffers, never reorders conns.
            const size_t polled = fds.size() - 2;
            for (size_t i = 0; i < polled && i < conns.size(); ++i) {
                const pollfd& p = fds[i + 2];
                if (conns[i].fd != p.fd) continue;
                Conn& c = conns[i];
                if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) { c.closeAfterWrite = true; c.out.clear(); c.sse = false; }
                if ((p.revents & POLLIN) && !c.closeAfterWrite) {
                    char buf[4096];
                    for (;;) {
                        ssize_t r = recv(c.fd, buf, sizeof buf, 0);
                        if (r > 0) {
                            if (!c.sse && !c.closeAfterWrite) c.in.append(buf, (size_t)r);
                            if (c.in.size() > kMaxRequest) { c.closeAfterWrite = true; c.out.clear(); break; }
                        } else if (r == 0) {
                            if (!c.sse || c.out.empty()) c.closeAfterWrite = true;
                            c.sse = false;
                            c.out.clear();
                            break;
                        } else {
                            break;
                        }
                    }
                    if (!c.sse && !c.closeAfterWrite && c.out.empty() &&
                        c.in.find("\r\n\r\n") != std::string::npos)
                        handleRequest(i);
                }
                Conn& d = conns[i];
                if (!d.out.empty()) {
                    ssize_t w = send(d.fd, d.out.data(), d.out.size(), MSG_NOSIGNAL);
                    if (w > 0) {
                        d.out.erase(0, (size_t)w);
                        d.lastWrite = std::chrono::steady_clock::now();
                    } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                        d.out.clear();
                        d.closeAfterWrite = true;
                        d.sse = false;
                    }
                }
                if (d.sse && d.out.size() > kMaxSseBacklog) { d.out.clear(); d.sse = false; d.closeAfterWrite = true; }
            }
            for (size_t i = 0; i < conns.size();) {
                Conn& c = conns[i];
                if (c.closeAfterWrite && c.out.empty()) {
                    close(c.fd);
                    conns.erase(conns.begin() + (long)i);
                } else {
                    ++i;
                }
            }
        }
        std::lock_guard<std::mutex> lock(mutex);
        for (Conn& c : conns) close(c.fd);
        conns.clear();
    }
};

Host::Host() : impl(new Impl) {}
Host::~Host() { stop(); }

bool Host::start(const Options& options, std::string* error) {
    if (impl->up) return true;
    auto fail = [&](const char* what) {
        if (error) *error = std::string(what) + ": " + strerror(errno);
        if (impl->listenFd >= 0) close(impl->listenFd);
        impl->listenFd = -1;
        return false;
    };
    impl->options = options;
    impl->listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (impl->listenFd < 0) return fail("socket");
    int one = 1;
    setsockopt(impl->listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(options.port);
    addr.sin_addr.s_addr = htonl(options.loopbackOnly ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(impl->listenFd, (sockaddr*)&addr, sizeof addr) < 0) return fail("bind");
    if (listen(impl->listenFd, 16) < 0) return fail("listen");
    fcntl(impl->listenFd, F_SETFL, fcntl(impl->listenFd, F_GETFL, 0) | O_NONBLOCK);
    socklen_t len = sizeof addr;
    getsockname(impl->listenFd, (sockaddr*)&addr, &len);
    impl->boundPort = ntohs(addr.sin_port);
    int pipefd[2];
    if (pipe(pipefd) < 0) return fail("pipe");
    impl->wakeRead = pipefd[0];
    impl->wakeWrite = pipefd[1];
    fcntl(impl->wakeRead, F_SETFL, O_NONBLOCK);
    fcntl(impl->wakeWrite, F_SETFL, O_NONBLOCK);
    impl->stopFlag = false;
    impl->up = true;
    impl->thread = std::thread([this] { impl->run(); });
    return true;
}

void Host::stop() {
    if (!impl->up.exchange(false)) return;
    impl->stopFlag = true;
    impl->wake();
    if (impl->thread.joinable()) impl->thread.join();
    close(impl->listenFd);
    close(impl->wakeRead);
    close(impl->wakeWrite);
    impl->listenFd = impl->wakeRead = impl->wakeWrite = -1;
}

bool Host::running() const { return impl->up; }
uint16_t Host::port() const { return impl->boundPort; }

size_t Host::clientCount() const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    size_t n = 0;
    for (const Conn& c : impl->conns) n += c.sse ? 1 : 0;
    return n;
}

void Host::setMapProvider(MapProvider provider) {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->mapProvider = std::move(provider);
}

void Host::publish(const std::string& src, const std::string& id, const std::string& kind,
                   const std::string& json) {
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        ++impl->messageCount;
        const std::string key = src + "/" + id;
        if (kind == "hello") {
            impl->hello[key] = json;
        } else if (kind == "state") {
            impl->latest[key + "/state"] = json;
            impl->pending[key + "/state"] = json;
            return;  // flushed by the server thread at 20 Hz
        } else if (kind == "chat") {
            impl->chat.push_back(json);
            if (impl->chat.size() > kMaxChat) impl->chat.pop_front();
        }
        impl->broadcastLocked(json);
    }
    impl->wake();
}

} // namespace Vision
