#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
// Legacy Windows macros collide with ordinary C++ identifiers.
#undef near
#undef far
#include <algorithm>
#include <string>
#include <vector>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0x10000
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0x20000
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0x40000000
#endif
#ifndef F_GETFL
#define F_GETFL 1
#define F_SETFL 2
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif
#ifndef X_OK
#define X_OK 0
#endif
#ifndef WNOHANG
#define WNOHANG 1
#define WIFEXITED(s) true
#define WEXITSTATUS(s) (s)
#endif
inline int strcasecmp(const char* a, const char* b) { return _stricmp(a, b); }
inline int strncasecmp(const char* a, const char* b, size_t n) { return _strnicmp(a, b, n); }
inline std::tm* localtime_r(const std::time_t* t, std::tm* out) {
    return localtime_s(out, t) == 0 ? out : nullptr;
}
inline std::tm* gmtime_r(const std::time_t* t, std::tm* out) {
    return gmtime_s(out, t) == 0 ? out : nullptr;
}
inline int setenv(const char* name, const char* value, int overwrite) {
    if (!overwrite && std::getenv(name)) return 0;
    return _putenv_s(name, value);
}
inline int torch_mkstemp(char* name) {
    const size_t length = std::strlen(name);
    if (length < 6 || std::strcmp(name + length - 6, "XXXXXX")) { errno = EINVAL; return -1; }
    static volatile LONG sequence = 0;
    static constexpr char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int attempt = 0; attempt < 128; ++attempt) {
        unsigned long long value = GetTickCount64() ^ (static_cast<unsigned long long>(GetCurrentProcessId()) << 24) ^
                                   static_cast<unsigned long>(InterlockedIncrement(&sequence));
        for (size_t i = 0; i < 6; ++i) { name[length - 1 - i] = alphabet[value % 62]; value /= 62; }
        const int fd = _open(name, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    errno = EEXIST;
    return -1;
}
inline std::string torchExecutablePath() {
    std::vector<char> buffer(1024);
    for (;;) {
        const DWORD n = GetModuleFileNameA(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (!n) return {};
        if (n < buffer.size() - 1) return std::string(buffer.data(), n);
        if (buffer.size() >= 32768) return {};
        buffer.resize(buffer.size() * 2);
    }
}
inline int torchSocketError() {
    switch (WSAGetLastError()) {
        case WSAEWOULDBLOCK: return EAGAIN;
        case WSAEINPROGRESS: return EINPROGRESS;
        case WSAEINTR: return EINTR;
        case WSAECONNRESET: return ECONNRESET;
        case WSAECONNREFUSED: return ECONNREFUSED;
        case WSAEADDRINUSE: return EADDRINUSE;
        default: return EIO;
    }
}
inline bool torchWinsockReady() {
    struct Startup {
        bool ready;
        Startup() { WSADATA data{}; ready = WSAStartup(MAKEWORD(2, 2), &data) == 0; }
        ~Startup() { if (ready) WSACleanup(); }
    };
    static Startup startup;
    return startup.ready;
}
inline int torch_getaddrinfo(const char* host, const char* service, const addrinfo* hints, addrinfo** result) {
    if (!torchWinsockReady()) return EAI_FAIL;
    return ::getaddrinfo(host, service, hints, result);
}
inline int torchSocketHandle(SOCKET s) {
    if (s == INVALID_SOCKET) { errno = torchSocketError(); return -1; }
    if (s > static_cast<SOCKET>(INT_MAX)) { closesocket(s); errno = EMFILE; return -1; }
    return static_cast<int>(s);
}
inline int torch_socket(int family, int type, int protocol) {
    if (!torchWinsockReady()) { errno = EIO; return -1; }
    const bool nonblocking = (type & SOCK_NONBLOCK) != 0;
    const int fd = torchSocketHandle(::socket(family, type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC), protocol));
    if (fd >= 0 && nonblocking) {
        u_long on = 1;
        if (ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &on)) {
            errno = torchSocketError(); closesocket(static_cast<SOCKET>(fd)); return -1;
        }
    }
    return fd;
}
inline int torch_close_socket(int fd) { return closesocket(static_cast<SOCKET>(fd)); }
inline int torch_socket_fcntl(int fd, int command, int flags = 0) {
    if (command == F_GETFL) return 0;
    if (command != F_SETFL) { errno = EINVAL; return -1; }
    u_long on = (flags & O_NONBLOCK) ? 1 : 0;
    if (ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &on)) { errno = torchSocketError(); return -1; }
    return 0;
}
inline int torch_connect(int fd, const sockaddr* address, int size) {
    const int r = ::connect(static_cast<SOCKET>(fd), address, size);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
inline int torch_accept(int fd, sockaddr* address, int* size) {
    return torchSocketHandle(::accept(static_cast<SOCKET>(fd), address, size));
}
inline int torch_send(int fd, const void* data, size_t size, int flags) {
    const int r = ::send(static_cast<SOCKET>(fd), static_cast<const char*>(data), static_cast<int>(size), flags);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
inline int torch_recv(int fd, void* data, size_t size, int flags) {
    const int r = ::recv(static_cast<SOCKET>(fd), static_cast<char*>(data), static_cast<int>(size), flags);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
inline int torch_sendto(int fd, const void* data, size_t size, int flags, const sockaddr* address, int len) {
    const int r = ::sendto(static_cast<SOCKET>(fd), static_cast<const char*>(data), static_cast<int>(size), flags, address, len);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
inline int torch_recvfrom(int fd, void* data, size_t size, int flags, sockaddr* address, int* len) {
    const int r = ::recvfrom(static_cast<SOCKET>(fd), static_cast<char*>(data), static_cast<int>(size), flags, address, len);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
inline int torch_setsockopt(int fd, int level, int option, const void* value, int size) {
    const int r = ::setsockopt(static_cast<SOCKET>(fd), level, option, static_cast<const char*>(value), size);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
inline int torch_getsockopt(int fd, int level, int option, void* value, int* size) {
    const int r = ::getsockopt(static_cast<SOCKET>(fd), level, option, static_cast<char*>(value), size);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
inline int torch_wake_pair(int fds[2]) {
    fds[0] = fds[1] = -1;
    int listener = torch_socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof addr;
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), len) ||
        getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) || listen(listener, 1)) {
        torch_close_socket(listener); return -1;
    }
    fds[1] = torch_socket(AF_INET, SOCK_STREAM, 0);
    if (fds[1] < 0 || torch_connect(fds[1], reinterpret_cast<sockaddr*>(&addr), len)) {
        if (fds[1] >= 0) torch_close_socket(fds[1]);
        torch_close_socket(listener); return -1;
    }
    fds[0] = torch_accept(listener, nullptr, nullptr);
    torch_close_socket(listener);
    if (fds[0] < 0) { torch_close_socket(fds[1]); return -1; }
    torch_socket_fcntl(fds[0], F_SETFL, O_NONBLOCK);
    torch_socket_fcntl(fds[1], F_SETFL, O_NONBLOCK);
    return 0;
}
inline int torch_wake_read(int fd, void* data, size_t n) { return torch_recv(fd, data, n, 0); }
inline int torch_wake_write(int fd, const void* data, size_t n) { return torch_send(fd, data, n, 0); }
inline int poll(pollfd* fds, unsigned long count, int timeout) {
    const int r = WSAPoll(fds, count, timeout);
    if (r == SOCKET_ERROR) errno = torchSocketError();
    return r;
}
#else
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
inline int torch_mkstemp(char* name) { return ::mkstemp(name); }
inline int torch_getaddrinfo(const char* host, const char* service, const addrinfo* hints, addrinfo** result) {
    return ::getaddrinfo(host, service, hints, result);
}
inline int torch_wake_pair(int fds[2]) { return ::pipe(fds); }
inline ssize_t torch_wake_read(int fd, void* data, size_t n) { return ::read(fd, data, n); }
inline ssize_t torch_wake_write(int fd, const void* data, size_t n) { return ::write(fd, data, n); }
inline int torch_socket(int family, int type, int protocol) { return ::socket(family, type, protocol); }
inline int torch_close_socket(int fd) { return ::close(fd); }
inline int torch_socket_fcntl(int fd, int command, int flags = 0) { return ::fcntl(fd, command, flags); }
inline int torch_connect(int fd, const sockaddr* addr, socklen_t len) { return ::connect(fd, addr, len); }
inline int torch_accept(int fd, sockaddr* addr, socklen_t* len) { return ::accept(fd, addr, len); }
inline ssize_t torch_send(int fd, const void* data, size_t size, int flags) { return ::send(fd, data, size, flags); }
inline ssize_t torch_recv(int fd, void* data, size_t size, int flags) { return ::recv(fd, data, size, flags); }
inline ssize_t torch_sendto(int fd, const void* data, size_t size, int flags, const sockaddr* addr, socklen_t len) { return ::sendto(fd, data, size, flags, addr, len); }
inline ssize_t torch_recvfrom(int fd, void* data, size_t size, int flags, sockaddr* addr, socklen_t* len) { return ::recvfrom(fd, data, size, flags, addr, len); }
inline int torch_setsockopt(int fd, int level, int option, const void* value, socklen_t len) { return ::setsockopt(fd, level, option, value, len); }
inline int torch_getsockopt(int fd, int level, int option, void* value, socklen_t* len) { return ::getsockopt(fd, level, option, value, len); }
#endif
