#include "won/won_wire.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace won {

Bytes frame(const Bytes& payload) {
    const size_t length = payload.size() + 4;
    if (!(length > 4 && length <= kMaxFrame)) throw WonError("WON frame length out of range");
    Bytes out;
    putLE32(out, (uint32_t)length);
    putBytes(out, payload);
    return out;
}

Bytes Reader::take(size_t n) {
    if (n > data_.size() - off_) throw WonError("Truncated WON message");
    Bytes out(data_.begin() + off_, data_.begin() + off_ + n);
    off_ += n;
    return out;
}
uint32_t Reader::u16() {
    Bytes b = take(2);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8);
}
uint32_t Reader::u32() {
    Bytes b = take(4);
    return getLE32(b, 0);
}

std::string utf8FromUtf16le(const Bytes& b) {
    std::string out;
    for (size_t i = 0; i + 1 < b.size(); i += 2) {
        uint32_t cp = b[i] | (b[i + 1] << 8);
        if (cp >= 0xD800 && cp < 0xDC00 && i + 3 < b.size()) {
            uint32_t lo = b[i + 2] | (b[i + 3] << 8);
            if (lo >= 0xDC00 && lo < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

Bytes utf16leFromUtf8(const std::string& s) {
    Bytes out;
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = (uint8_t)s[i];
        size_t extra = 0;
        if (cp >= 0xF0) { cp &= 0x07; extra = 3; }
        else if (cp >= 0xE0) { cp &= 0x0F; extra = 2; }
        else if (cp >= 0xC0) { cp &= 0x1F; extra = 1; }
        ++i;
        for (size_t k = 0; k < extra && i < s.size(); ++k, ++i) cp = (cp << 6) | ((uint8_t)s[i] & 0x3F);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            putLE16(out, 0xD800 + (cp >> 10));
            putLE16(out, 0xDC00 + (cp & 0x3FF));
        } else {
            putLE16(out, cp);
        }
    }
    return out;
}

std::string Reader::wide() { return utf8FromUtf16le(take((size_t)u16() * 2)); }

std::string Reader::torqueString() {
    uint32_t length = 0, shift = 0;
    for (int i = 0; i < 5; ++i) {
        uint32_t v = u8();
        length |= (v & 0x7f) << shift;
        if (!(v & 0x80)) {
            if (length > kMaxFrame) throw WonError("Torque master string exceeds frame limit");
            return toString(take(length));
        }
        shift += 7;
    }
    throw WonError("Malformed Torque master string length");
}

void putWide(Bytes& b, const std::string& utf8) {
    Bytes w = utf16leFromUtf8(utf8);
    putLE16(b, (uint32_t)(w.size() / 2));
    putBytes(b, w);
}

void putTorqueString(Bytes& b, const std::string& s) {
    size_t length = s.size();
    while (length >= 0x80) {
        b.push_back((uint8_t)((length & 0x7f) | 0x80));
        length >>= 7;
    }
    b.push_back((uint8_t)length);
    b.insert(b.end(), s.begin(), s.end());
}

void putBE16(Bytes& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)v);
}

// ---------------- sockets ----------------

static void setNoSigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)fd;
#endif
}

void FrameSocket::setTimeout(int ms) {
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

void FrameSocket::close() {
    if (fd_ >= 0) {
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        fd_ = -1;
    }
}

FrameSocket FrameSocket::connectTo(const std::string& host, int port, int timeoutMs, const std::string& localAddress) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res)
        throw WonError("cannot resolve " + host);
    int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); throw WonError("socket failed"); }
    if (!localAddress.empty()) {
        sockaddr_in local{};
        local.sin_family = AF_INET;
        if (inet_pton(AF_INET, localAddress.c_str(), &local.sin_addr) != 1 ||
            ::bind(fd, (sockaddr*)&local, sizeof local) != 0) {
            ::close(fd);
            freeaddrinfo(res);
            throw WonError("cannot bind local address " + localAddress);
        }
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0 && errno == EINPROGRESS) {
        pollfd p{fd, POLLOUT, 0};
        rc = poll(&p, 1, timeoutMs) == 1 ? 0 : -1;
        if (rc == 0) {
            int err = 0;
            socklen_t len = sizeof err;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
            if (err) rc = -1;
        }
    }
    if (rc != 0) { ::close(fd); throw WonError("cannot connect to " + host + ":" + std::to_string(port)); }
    fcntl(fd, F_SETFL, flags);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setNoSigpipe(fd);
    FrameSocket s(fd);
    s.setTimeout(timeoutMs);
    return s;
}

static bool recvExact(int fd, uint8_t* out, size_t n, bool cleanEof) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = ::recv(fd, out + got, n - got, 0);
        if (r == 0) {
            if (got == 0 && cleanEof) return false;
            throw WonError("Connection closed in the middle of a frame");
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            throw WonError("socket read failed");
        }
        got += (size_t)r;
    }
    return true;
}

bool FrameSocket::recvFrame(Bytes& payload) {
    uint8_t prefix[4];
    if (!recvExact(fd_, prefix, 4, true)) return false;
    uint32_t length = prefix[0] | (prefix[1] << 8) | (prefix[2] << 16) | ((uint32_t)prefix[3] << 24);
    if (!(length > 4 && length <= kMaxFrame)) throw WonError("Invalid frame length");
    payload.assign(length - 4, 0);
    recvExact(fd_, payload.data(), payload.size(), false);
    if (tap) tap(false, payload);
    return true;
}

void FrameSocket::sendAll(const Bytes& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t r = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            throw WonError("socket write failed");
        }
        sent += (size_t)r;
    }
}

long FrameSocket::recvSome(uint8_t* out, size_t n) {
    for (;;) {
        ssize_t r = ::recv(fd_, out, n, 0);
        if (r >= 0) return (long)r;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
        throw WonError("socket read failed");
    }
}

std::string FrameSocket::peerAddress() const {
    sockaddr_in a{};
    socklen_t len = sizeof a;
    if (getpeername(fd_, (sockaddr*)&a, &len) != 0) return "";
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a.sin_addr, buf, sizeof buf);
    return buf;
}

bool FrameSocket::fromThisMachine() const {
    sockaddr_in peer{}, me{};
    socklen_t pl = sizeof peer, ml = sizeof me;
    if (getpeername(fd_, (sockaddr*)&peer, &pl) != 0 || getsockname(fd_, (sockaddr*)&me, &ml) != 0) return false;
    return (ntohl(peer.sin_addr.s_addr) >> 24) == 127 || peer.sin_addr.s_addr == me.sin_addr.s_addr;
}

// ---------------- TcpServer ----------------

bool TcpServer::start(const std::string& host, int port, Handler handler) {
    handler_ = std::move(handler);
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { error_ = "socket failed"; return false; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) {
        ::close(fd);
        error_ = "bad bind address " + host;
        return false;
    }
    if (::bind(fd, (sockaddr*)&a, sizeof a) != 0 || ::listen(fd, 32) != 0) {
        error_ = std::string("cannot listen on ") + host + ":" + std::to_string(port) + ": " + strerror(errno);
        ::close(fd);
        return false;
    }
    socklen_t len = sizeof a;
    getsockname(fd, (sockaddr*)&a, &len);
    port_ = ntohs(a.sin_port);
    listenFd_ = fd;
    stopping_ = false;
    acceptor_ = std::thread([this] {
        while (!stopping_) {
            pollfd p{listenFd_, POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) continue;
            sockaddr_in peer{};
            socklen_t pl = sizeof peer;
            int cfd = ::accept(listenFd_, (sockaddr*)&peer, &pl);
            if (cfd < 0) continue;
            int on = 1;
            setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
            const int peerPort = ntohs(peer.sin_port);
            std::lock_guard<std::mutex> lock(mu_);
            // Reap finished connection threads so a long-running server does not accumulate them.
            for (auto it = workers_.begin(); it != workers_.end();) {
                if (it->done->load()) {
                    it->thread.join();
                    it = workers_.erase(it);
                } else {
                    ++it;
                }
            }
            openFds_.push_back(cfd);
            ++active_;
            auto done = std::make_shared<std::atomic<bool>>(false);
            workers_.push_back({std::thread([this, cfd, ipStr = std::string(ip), peerPort, done] {
                {
                    FrameSocket s(cfd);
                    s.setTimeout(10000);
                    try {
                        handler_(s, ipStr, peerPort);
                    } catch (...) {
                    }
                    std::lock_guard<std::mutex> l(mu_);
                    openFds_.erase(std::remove(openFds_.begin(), openFds_.end(), cfd), openFds_.end());
                }
                --active_;
                done->store(true);
            }), done});
        }
    });
    return true;
}

void TcpServer::stop() {
    if (listenFd_ < 0) return;
    stopping_ = true;
    if (acceptor_.joinable()) acceptor_.join();
    ::close(listenFd_);
    listenFd_ = -1;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (int fd : openFds_) ::shutdown(fd, SHUT_RDWR);  // unblock handlers
    }
    std::vector<Worker> workers;
    {
        std::lock_guard<std::mutex> lock(mu_);
        workers.swap(workers_);
    }
    for (auto& w : workers) if (w.thread.joinable()) w.thread.join();
}

}  // namespace won
