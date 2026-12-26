#include "platform/windows_compat.h"
#include "vision/vision_host.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <functional>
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


// SHA-1 and base64 for the WebSocket handshake (RFC 6455 section 4.2.2).
std::string sha1(const std::string& data) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::string msg = data;
    const uint64_t bits = (uint64_t)data.size() * 8;
    msg.push_back((char)0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back((char)((bits >> (i * 8)) & 0xff));
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)(uint8_t)msg[off + i * 4] << 24) | ((uint32_t)(uint8_t)msg[off + i * 4 + 1] << 16) |
                   ((uint32_t)(uint8_t)msg[off + i * 4 + 2] << 8) | (uint32_t)(uint8_t)msg[off + i * 4 + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::string out;
    for (uint32_t v : h)
        for (int i = 3; i >= 0; --i) out.push_back((char)((v >> (i * 8)) & 0xff));
    return out;
}

std::string base64(const std::string& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8) | (uint8_t)in[i + 2];
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += t[v & 63];
    }
    if (i + 1 == in.size()) {
        const uint32_t v = (uint8_t)in[i] << 16;
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == in.size()) {
        const uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8);
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += '=';
    }
    return out;
}

std::string lowerCopy(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// Value of a request header (case-insensitive name), trimmed; empty when absent.
std::string headerValue(const std::string& head, const std::string& name) {
    const std::string lhead = lowerCopy(head);
    const std::string key = "\r\n" + lowerCopy(name) + ":";
    size_t at = lhead.find(key);
    if (at == std::string::npos) return "";
    at += key.size();
    size_t end = head.find("\r\n", at);
    std::string v = head.substr(at, end == std::string::npos ? std::string::npos : end - at);
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) v.pop_back();
    return v;
}

constexpr size_t kMaxWsMessage = 1u << 20;   // messages from the page are input events: small

struct Conn {
    int fd = -1;
    std::string in;
    std::string out;
    bool sse = false;
    bool ws = false;
    bool wsCloseNotified = false;
    std::string wsPath;
    uint64_t wsId = 0;
    std::string wsIn;         // undecoded bytes from the client
    std::string wsMessage;    // fragmented message being assembled
    bool wsMessageBinary = false;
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

    std::map<std::string, WebSocketHandler> wsHandlers;
    uint64_t nextWsId = 1;
    std::vector<std::function<void()>> deferred;  // callbacks to run outside the lock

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
            (void)!torch_wake_write(wakeWrite, &b, 1);
        }
    }

    void respond(Conn& c, int status, const char* text, const std::string& mime,
                 const std::string& body, bool noCache = true, bool sendBody = true) {
        std::ostringstream h;
        h << "HTTP/1.1 " << status << ' ' << text << "\r\nContent-Type: " << mime
          << "\r\nContent-Length: " << body.size()
          << "\r\nCache-Control: " << (noCache ? "no-cache" : "max-age=3600")
          << "\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
        c.out += h.str();
        if (sendBody) c.out += body;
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
        {
            // WebSocket upgrade of the play endpoint.
            std::string upath = target.substr(0, target.find('?'));
            const auto route = wsHandlers.find(upath);
            if (route != wsHandlers.end() && method == "GET" &&
                lowerCopy(headerValue(conns[idx].in, "Upgrade")) == "websocket") {
                const std::string key = headerValue(conns[idx].in, "Sec-WebSocket-Key");
                const std::string origin = headerValue(conns[idx].in, "Origin");
                const std::string host = headerValue(conns[idx].in, "Host");
                const size_t q = target.find('?');
                const std::string query = q == std::string::npos ? "" : target.substr(q + 1);
                // A page from another site must not drive the game: the Origin has to be this host.
                const bool sameOrigin = origin.empty() ? false : origin == "http://" + host;
                if (key.empty() || !sameOrigin) {
                    respond(*c, 403, "Forbidden", "text/plain", "cross-site WebSocket refused");
                    return;
                }
                const auto& wsHandler = route->second;
                if (wsHandler.authorize && !wsHandler.authorize(query)) {
                    respond(*c, 401, "Unauthorized", "text/plain", "access token required");
                    return;
                }
                c->out += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                          "Sec-WebSocket-Accept: " + base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11")) + "\r\n\r\n";
                c->ws = true;
                c->wsPath = upath;
                c->wsId = nextWsId++;
                c->in.clear();
                const uint64_t id = c->wsId;
                if (wsHandler.onOpen) {
                    auto cb = wsHandler.onOpen;
                    deferred.push_back([cb, id, query] { cb(id, query); });
                }
                return;
            }
        }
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
        if (path == "/play-status") {
            const std::string body = std::string("{\"enabled\":") + (options.playEnabled ? "true" : "false")
                + ",\"tokenRequired\":" + (options.playTokenRequired ? "true" : "false") + "}";
            return respond(*c, 200, "OK", "application/json", body, true, method != "HEAD");
        }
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

    static std::string wsFrame(const std::string& payload, uint8_t opcode) {
        std::string f;
        f.push_back((char)(0x80 | opcode));
        if (payload.size() < 126) f.push_back((char)payload.size());
        else if (payload.size() < 65536) { f.push_back(126); f.push_back((char)(payload.size() >> 8)); f.push_back((char)(payload.size() & 0xff)); }
        else { f.push_back(127); for (int i = 7; i >= 0; --i) f.push_back((char)(((uint64_t)payload.size() >> (i * 8)) & 0xff)); }
        f += payload;
        return f;
    }

    // Consumes complete frames from c.wsIn; queues messages/pongs/close.
    void parseWs(Conn& c) {
        for (;;) {
            const std::string& b = c.wsIn;
            if (b.size() < 2) return;
            const uint8_t b0 = (uint8_t)b[0], b1 = (uint8_t)b[1];
            const bool fin = b0 & 0x80;
            const uint8_t opcode = b0 & 0x0f;
            const bool masked = b1 & 0x80;
            uint64_t len = b1 & 0x7f;
            size_t pos = 2;
            if (len == 126) { if (b.size() < 4) return; len = ((uint64_t)(uint8_t)b[2] << 8) | (uint8_t)b[3]; pos = 4; }
            else if (len == 127) {
                if (b.size() < 10) return;
                len = 0;
                for (int i = 0; i < 8; ++i) len = (len << 8) | (uint8_t)b[2 + i];
                pos = 10;
            }
            if (!masked || len > kMaxWsMessage) { c.closeAfterWrite = true; c.out += wsFrame("", 0x8); return; }  // clients must mask
            if (b.size() < pos + 4 + len) return;
            const uint8_t* mask = (const uint8_t*)b.data() + pos;
            std::string payload(b.data() + pos + 4, (size_t)len);
            for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= (char)mask[i & 3];
            c.wsIn.erase(0, pos + 4 + (size_t)len);
            if (opcode == 0x8) { c.out += wsFrame("", 0x8); c.closeAfterWrite = true; return; }
            if (opcode == 0x9) { c.out += wsFrame(payload, 0xA); continue; }
            if (opcode == 0xA) continue;
            if (opcode == 0x1 || opcode == 0x2) { c.wsMessage = payload; c.wsMessageBinary = opcode == 0x2; }
            else if (opcode == 0x0) c.wsMessage += payload;
            else continue;
            if (c.wsMessage.size() > kMaxWsMessage) { c.closeAfterWrite = true; return; }
            if (fin) {
                auto route = wsHandlers.find(c.wsPath);
                if (route != wsHandlers.end() && route->second.onMessage) {
                    auto cb = route->second.onMessage;
                    const uint64_t id = c.wsId;
                    std::string m = std::move(c.wsMessage);
                    const bool bin = c.wsMessageBinary;
                    deferred.push_back([cb, id, m = std::move(m), bin] { cb(id, m, bin); });
                }
                c.wsMessage.clear();
            }
        }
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
                while (torch_wake_read(wakeRead, buf, sizeof buf) > 0) {}
            }
            if (fds[0].revents & POLLIN) {
                for (;;) {
                    int fd = torch_accept(listenFd, nullptr, nullptr);
                    if (fd < 0) break;
                    torch_socket_fcntl(fd, F_SETFL, torch_socket_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
                    int one = 1;
                    torch_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    if (conns.size() >= 128) { torch_close_socket(fd); continue; }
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
                        ssize_t r = torch_recv(c.fd, buf, sizeof buf, 0);
                        if (r > 0 && c.ws) {
                            c.wsIn.append(buf, (size_t)r);
                            parseWs(c);
                            if (c.closeAfterWrite) break;
                            continue;
                        }
                        if (r > 0) {
                            if (!c.sse && !c.closeAfterWrite) c.in.append(buf, (size_t)r);
                            if (c.in.size() > kMaxRequest) { c.closeAfterWrite = true; c.out.clear(); break; }
                        } else if (r == 0) {
                            if (c.ws) { c.closeAfterWrite = true; c.out.clear(); break; }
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
                    ssize_t w = torch_send(d.fd, d.out.data(), d.out.size(), MSG_NOSIGNAL);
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
                if (c.closeAfterWrite && c.ws && !c.wsCloseNotified) {
                    c.wsCloseNotified = true;
                    auto route = wsHandlers.find(c.wsPath);
                    if (route != wsHandlers.end() && route->second.onClose) {
                        auto cb = route->second.onClose;
                        const uint64_t id = c.wsId;
                        deferred.push_back([cb, id] { cb(id); });
                    }
                }
                if (c.closeAfterWrite && c.out.empty()) {
                    torch_close_socket(c.fd);
                    conns.erase(conns.begin() + (long)i);
                } else {
                    ++i;
                }
            }
            if (!deferred.empty()) {
                std::vector<std::function<void()>> run;
                run.swap(deferred);
                lock.unlock();
                for (auto& f : run) f();
            }
        }
        std::lock_guard<std::mutex> lock(mutex);
        for (Conn& c : conns) torch_close_socket(c.fd);
        conns.clear();
    }
};

Host::Host() : impl(new Impl) {}
Host::~Host() { stop(); }

bool Host::start(const Options& options, std::string* error) {
    if (impl->up) return true;
    auto fail = [&](const char* what) {
        if (error) *error = std::string(what) + ": " + strerror(errno);
        if (impl->listenFd >= 0) torch_close_socket(impl->listenFd);
        impl->listenFd = -1;
        return false;
    };
    impl->options = options;
    impl->listenFd = torch_socket(AF_INET, SOCK_STREAM, 0);
    if (impl->listenFd < 0) return fail("socket");
    int one = 1;
    torch_setsockopt(impl->listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(options.port);
    addr.sin_addr.s_addr = htonl(options.loopbackOnly ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(impl->listenFd, (sockaddr*)&addr, sizeof addr) < 0) return fail("bind");
    if (listen(impl->listenFd, 16) < 0) return fail("listen");
    torch_socket_fcntl(impl->listenFd, F_SETFL, torch_socket_fcntl(impl->listenFd, F_GETFL, 0) | O_NONBLOCK);
    socklen_t len = sizeof addr;
    getsockname(impl->listenFd, (sockaddr*)&addr, &len);
    impl->boundPort = ntohs(addr.sin_port);
    int pipefd[2];
    if (torch_wake_pair(pipefd) < 0) return fail("pipe");
    impl->wakeRead = pipefd[0];
    impl->wakeWrite = pipefd[1];
    torch_socket_fcntl(impl->wakeRead, F_SETFL, O_NONBLOCK);
    torch_socket_fcntl(impl->wakeWrite, F_SETFL, O_NONBLOCK);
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
    torch_close_socket(impl->listenFd);
    torch_close_socket(impl->wakeRead);
    torch_close_socket(impl->wakeWrite);
    impl->listenFd = impl->wakeRead = impl->wakeWrite = -1;
}

bool Host::running() const { return impl->up; }
uint16_t Host::port() const { return impl->boundPort; }

void Host::setWebSocket(const std::string& path, WebSocketHandler handler) {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->wsHandlers.insert_or_assign(path, std::move(handler));
}

bool Host::wsSend(uint64_t id, const std::string& payload, bool binary) {
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        Conn* found = nullptr;
        for (Conn& c : impl->conns)
            if (c.ws && c.wsId == id && !c.closeAfterWrite) { found = &c; break; }
        if (!found) return false;
        found->out += Impl::wsFrame(payload, binary ? 0x2 : 0x1);
    }
    impl->wake();
    return true;
}

bool Host::wsClose(uint64_t id) {
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        auto it = std::find_if(impl->conns.begin(), impl->conns.end(), [id](const Conn& c) {
            return c.ws && c.wsId == id && !c.closeAfterWrite;
        });
        if (it == impl->conns.end()) return false;
        it->out += Impl::wsFrame("", 0x8);
        it->closeAfterWrite = true;
    }
    impl->wake();
    return true;
}

size_t Host::wsBacklog(uint64_t id) const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    for (const Conn& c : impl->conns)
        if (c.ws && c.wsId == id) return c.out.size();
    return 0;
}

size_t Host::wsClientCount() const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    size_t n = 0;
    for (const Conn& c : impl->conns) n += c.ws && !c.closeAfterWrite ? 1 : 0;
    return n;
}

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
