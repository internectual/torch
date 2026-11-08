#pragma once
// WON wire framing and socket helpers. Mirrors wonemu.py frame/recv_frame,
// Reader, wide() and torque_string(). TCP services speak
//   u32 LE length (including these 4 bytes) | payload
// with UTF-16LE counted strings (`wide`) inside payloads.
#include "won/bytes.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace won {

constexpr uint32_t kMaxFrame = 255999;  // RecvMsgOp's upper bound

Bytes frame(const Bytes& payload);

class Reader {
public:
    explicit Reader(const Bytes& data) : data_(data) {}
    Bytes take(size_t n);
    uint32_t u8() { return take(1)[0]; }
    uint32_t u16();
    uint32_t u32();
    std::string wide();           // u16 count + UTF-16LE -> UTF-8
    std::string torqueString();   // 7-bit length-prefixed UTF-8
    size_t offset() const { return off_; }
    size_t remaining() const { return data_.size() - off_; }
    bool atEnd() const { return off_ == data_.size(); }

private:
    Bytes data_;
    size_t off_ = 0;
};

void putWide(Bytes& b, const std::string& utf8);
void putTorqueString(Bytes& b, const std::string& s);
void putBE16(Bytes& b, uint32_t v);
std::string utf8FromUtf16le(const Bytes& b);
Bytes utf16leFromUtf8(const std::string& s);

// Blocking TCP connection carrying WON frames (used by the client and by the
// per-connection server handlers).
class FrameSocket {
public:
    FrameSocket() = default;
    explicit FrameSocket(int fd) : fd_(fd) {}
    FrameSocket(const FrameSocket&) = delete;
    FrameSocket& operator=(const FrameSocket&) = delete;
    FrameSocket(FrameSocket&& o) noexcept : tap(std::move(o.tap)), fd_(o.fd_) { o.fd_ = -1; }
    FrameSocket& operator=(FrameSocket&& o) noexcept {
        if (this != &o) {
            close();
            fd_ = o.fd_;
            tap = std::move(o.tap);
            o.fd_ = -1;
        }
        return *this;
    }
    ~FrameSocket() { close(); }

    // timeoutMs applies to connect and to each read/write.
    // localAddress binds the source address first (tests use 127.0.0.x to be distinct peers).
    static FrameSocket connectTo(const std::string& host, int port, int timeoutMs, const std::string& localAddress = "");
    bool valid() const { return fd_ >= 0; }
    void setTimeout(int ms);
    void close();
    // Throws WonError on I/O failure or a malformed length; returns false on a clean EOF.
    bool recvFrame(Bytes& payload);
    void sendFrame(const Bytes& payload) {
        if (tap) tap(true, payload);
        sendAll(frame(payload));
    }
    // Observes every frame (sent = true when we send it); the emulator's traffic log hangs here.
    std::function<void(bool sent, const Bytes& payload)> tap;
    void sendAll(const Bytes& data);
    // Raw read for line protocols: bytes read, 0 on EOF, -1 on timeout. Throws on I/O error.
    long recvSome(uint8_t* out, size_t n);
    // Raw line I/O for the IRC listener.
    std::string peerAddress() const;
    // True for a peer on this host: loopback, or this socket's own address.
    bool fromThisMachine() const;
    int fd() const { return fd_; }

private:
    int fd_ = -1;
};

// Accept loop with one thread per connection. The handler owns the socket for
// the connection's lifetime; stop() closes the listener and joins everything.
class TcpServer {
public:
    using Handler = std::function<void(FrameSocket&, const std::string& peerIp, int peerPort)>;
    ~TcpServer() { stop(); }
    // Binds host:port (port 0 picks one; see port()). Returns false and sets error() on failure.
    bool start(const std::string& host, int port, Handler handler);
    void stop();
    int port() const { return port_; }
    const std::string& error() const { return error_; }
    size_t activeConnections() const { return active_.load(); }

private:
    int listenFd_ = -1;
    int port_ = 0;
    std::string error_;
    std::atomic<bool> stopping_{false};
    std::atomic<size_t> active_{0};
    std::thread acceptor_;
    std::mutex mu_;
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> workers_;
    std::vector<int> openFds_;
    Handler handler_;
};

}  // namespace won
