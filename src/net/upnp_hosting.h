#pragma once

#include <cstdint>
#include <string>
#include <sys/types.h>

namespace net {

struct UpnpGameBinding {
    std::string address;
    uint16_t port = 0;
    static UpnpGameBinding fromSocket(int fd);
    bool operator==(const UpnpGameBinding&) const = default;
};

// Owns one helper process; it never performs router I/O on the game thread.
// Closing its stdin revokes the lease request, even on abrupt game exit.
class UpnpHosting {
public:
    UpnpHosting() = default;
    UpnpHosting(const UpnpHosting&) = delete;
    UpnpHosting& operator=(const UpnpHosting&) = delete;
    ~UpnpHosting();

    void update(const UpnpGameBinding& desired, double now);
    void stop();
    const std::string& address() const { return address_; }

private:
    bool start(const UpnpGameBinding& binding);
    bool pollAddress();
    bool reap();

    UpnpGameBinding binding_;
    int lifetime_ = -1, output_ = -1;
    #ifdef _WIN32
    intptr_t worker_ = -1;
#else
    pid_t worker_ = -1;
#endif
    double retry_ = 0;
    bool discardLine_ = false;
    std::string pending_, address_;
};

} // namespace net
