#include "net/upnp_hosting.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

extern char** environ;

namespace net {
namespace {
void closeFd(int& fd) {
    if (fd >= 0) close(fd);
    fd = -1;
}

std::string helperPath() {
    if (const char* path = std::getenv("TORCH_UPNP_HELPER"); path && *path) return path;
    std::error_code error;
    const auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) return {};
    for (const auto& candidate : {exe.parent_path() / "upnp_igd.py",
                                 exe.parent_path() / "../share/torch/upnp_igd.py"}) {
        if (std::filesystem::is_regular_file(candidate, error)) return candidate.string();
    }
    return {};
}
} // namespace

UpnpGameBinding UpnpGameBinding::fromSocket(int fd) {
    sockaddr_in local{};
    socklen_t length = sizeof local;
    char address[INET_ADDRSTRLEN];
    int type = 0;
    socklen_t typeLength = sizeof type;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &typeLength) != 0 || type != SOCK_DGRAM ||
        getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) != 0 ||
        local.sin_family != AF_INET || !local.sin_port ||
        !inet_ntop(AF_INET, &local.sin_addr, address, sizeof address)) return {};
    return {address, ntohs(local.sin_port)};
}

UpnpHosting::~UpnpHosting() {
    stop();
    reap();
}

bool UpnpHosting::start(const UpnpGameBinding& binding) {
    const std::string helper = helperPath();
    if (helper.empty()) {
        std::fprintf(stderr, "[torch] UPnP helper not found; set TORCH_UPNP_HELPER to its path\n");
        return false;
    }
    // Keep both pipes out of stdin/stdout/stderr even when a launcher closed one.
    int input[2] = {-1, -1}, output[2] = {-1, -1};
    auto pipeAboveStdio = [](int (&fds)[2], int flags) {
        if (pipe2(fds, flags | O_CLOEXEC) != 0) return false;
        for (int& fd : fds) {
            if (fd > STDERR_FILENO) continue;
            const int shifted = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            closeFd(fd);
            if (shifted < 0) return false;
            fd = shifted;
        }
        return true;
    };
    int error = 0;
    if (!pipeAboveStdio(input, 0) || !pipeAboveStdio(output, 0) ||
        fcntl(output[0], F_SETFL, O_NONBLOCK) != 0) {
        error = errno;
    } else {
        posix_spawn_file_actions_t actions;
        if ((error = posix_spawn_file_actions_init(&actions)) == 0) {
            error = posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO);
            if (!error) error = posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
#if defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
            if (!error) error = posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
#endif
#endif
            if (!error) {
                const std::string port = std::to_string(binding.port);
                const char* argv[] = {"python3", "-I", helper.c_str(), binding.address.c_str(), port.c_str(), nullptr};
                pid_t child;
                error = posix_spawnp(&child, argv[0], &actions, nullptr, const_cast<char* const*>(argv), environ);
                if (!error) worker_ = child;
            }
            posix_spawn_file_actions_destroy(&actions);
        }
    }
    closeFd(input[0]);
    closeFd(output[1]);
    if (error) {
        closeFd(input[1]);
        closeFd(output[0]);
        std::fprintf(stderr, "[torch] Unable to launch UPnP helper: %s\n", std::strerror(error));
        return false;
    }
    lifetime_ = input[1];
    output_ = output[0];
    return true;
}

bool UpnpHosting::pollAddress() {
    char bytes[256];
    // Bounded work per update; an overridden helper cannot stall the game.
    for (int pass = 0; pass < 4; ++pass) {
        const ssize_t count = read(output_, bytes, sizeof bytes);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return true;
        if (count <= 0) return false;
        for (ssize_t i = 0; i < count; ++i) {
            if (bytes[i] == '\n') {
                in_addr ip{};
                if (!discardLine_ && pending_ == "-") address_.clear();
                else if (!discardLine_ && pending_.find('\0') == std::string::npos &&
                         inet_pton(AF_INET, pending_.c_str(), &ip) == 1)
                    address_ = pending_;
                pending_.clear();
                discardLine_ = false;
            } else if (!discardLine_) {
                if (pending_.size() == INET_ADDRSTRLEN - 1) discardLine_ = true;
                else pending_ += bytes[i];
            }
        }
    }
    return true;
}

bool UpnpHosting::reap() {
    if (worker_ < 0) return false;
    const pid_t done = waitpid(worker_, nullptr, WNOHANG);
    if (done == 0 || (done < 0 && errno != ECHILD)) return false;
    worker_ = -1;
    return true;
}

void UpnpHosting::stop() {
    closeFd(lifetime_);
    closeFd(output_);
    binding_ = {};
    retry_ = 0;
    pending_.clear();
    discardLine_ = false;
    address_.clear();
}

void UpnpHosting::update(const UpnpGameBinding& desired, double now) {
    if (binding_ != desired) {
        stop();
        binding_ = desired;
    }
    if (output_ >= 0 && !pollAddress()) {
        closeFd(output_);
        closeFd(lifetime_);
        address_.clear();
        pending_.clear();
        discardLine_ = false;
        retry_ = now + 25;
    }
    if (reap() && output_ >= 0) {
        closeFd(output_);
        closeFd(lifetime_);
        address_.clear();
        pending_.clear();
        discardLine_ = false;
        retry_ = now + 25;
    }
    if (desired.port != 0 && worker_ < 0 && now >= retry_ && !start(desired))
        retry_ = now + 25;
}

} // namespace net
