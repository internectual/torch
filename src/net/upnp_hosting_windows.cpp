#include "net/upnp_hosting.h"
#include "platform/windows_compat.h"
#include "platform/paths.h"
#include "platform/process.h"
#include <filesystem>

// The helper owns the lease until its stdin closes. Retain the process and pipe
// handles in the same fields as the POSIX implementation.
namespace net {
UpnpGameBinding UpnpGameBinding::fromSocket(int fd) {
    sockaddr_in local{};
    int length = sizeof local, type = 0, typeLength = sizeof type;
    char address[INET_ADDRSTRLEN];
    if (torch_getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &typeLength) || type != SOCK_DGRAM ||
        getsockname(static_cast<SOCKET>(fd), reinterpret_cast<sockaddr*>(&local), &length) ||
        local.sin_family != AF_INET || !local.sin_port ||
        !inet_ntop(AF_INET, &local.sin_addr, address, sizeof address)) return {};
    return {address, ntohs(local.sin_port)};
}
UpnpHosting::~UpnpHosting() { stop(); reap(); }
bool UpnpHosting::start(const UpnpGameBinding& binding) {
    namespace fs = std::filesystem;
    fs::path helper;
    if (const char* overridePath = std::getenv("TORCH_UPNP_HELPER"); overridePath && *overridePath)
        helper = overridePath;
    else {
        fs::path exe(torch_executable_path());
        for (const auto& path : {exe.parent_path() / "upnp_igd.py",
                                  exe.parent_path() / "../share/torch/upnp_igd.py"}) {
            std::error_code error;
            if (fs::is_regular_file(path, error)) { helper = path; break; }
        }
    }
    if (helper.empty()) return false;
    SECURITY_ATTRIBUTES security{sizeof security, nullptr, TRUE};
    HANDLE inputRead = nullptr, inputWrite = nullptr, outputRead = nullptr, outputWrite = nullptr;
    auto cleanup = [&] {
        for (HANDLE h : {inputRead, inputWrite, outputRead, outputWrite}) if (h) CloseHandle(h);
    };
    if (!CreatePipe(&inputRead, &inputWrite, &security, 0) ||
        !CreatePipe(&outputRead, &outputWrite, &security, 0) ||
        !SetHandleInformation(inputWrite, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(outputRead, HANDLE_FLAG_INHERIT, 0)) { cleanup(); return false; }
    STARTUPINFOA startup{};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = inputRead;
    startup.hStdOutput = outputWrite;
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION process{};
    std::string command = "python " + torch_quote_arg("-I") + " " + torch_quote_arg(helper.string()) +
        " " + torch_quote_arg(binding.address) + " " + std::to_string(binding.port);
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process)) { cleanup(); return false; }
    CloseHandle(process.hThread);
    CloseHandle(inputRead);
    CloseHandle(outputWrite);
    lifetime_ = static_cast<int>(_open_osfhandle(reinterpret_cast<intptr_t>(inputWrite), _O_WRONLY | _O_BINARY));
    output_ = static_cast<int>(_open_osfhandle(reinterpret_cast<intptr_t>(outputRead), _O_RDONLY | _O_BINARY));
    worker_ = reinterpret_cast<intptr_t>(process.hProcess);
    if (lifetime_ < 0 || output_ < 0) { stop(); return false; }
    return true;
}
bool UpnpHosting::pollAddress() {
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(output_));
    DWORD available = 0;
    if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr)) return false;
    if (!available) return true;
    char bytes[256];
    const int count = _read(output_, bytes, std::min<DWORD>(available, sizeof bytes));
    if (count <= 0) return false;
    for (int i = 0; i < count; ++i) {
        if (bytes[i] == '\n') {
            in_addr ip{};
            if (!discardLine_ && pending_ == "-") address_.clear();
            else if (!discardLine_ && inet_pton(AF_INET, pending_.c_str(), &ip) == 1) address_ = pending_;
            pending_.clear();
            discardLine_ = false;
        } else if (pending_.size() >= INET_ADDRSTRLEN - 1) discardLine_ = true;
        else pending_ += bytes[i];
    }
    return true;
}
bool UpnpHosting::reap() {
    if (worker_ == -1) return false;
    HANDLE process = reinterpret_cast<HANDLE>(worker_);
    if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) return false;
    CloseHandle(process);
    worker_ = -1;
    return true;
}
void UpnpHosting::stop() {
    if (lifetime_ >= 0) _close(lifetime_);
    if (output_ >= 0) _close(output_);
    lifetime_ = output_ = -1;
    binding_ = {};
    retry_ = 0;
    pending_.clear();
    discardLine_ = false;
    address_.clear();
    reap();
}
void UpnpHosting::update(const UpnpGameBinding& desired, double now) {
    if (binding_ != desired) { stop(); binding_ = desired; }
    if (output_ >= 0 && !pollAddress()) {
        _close(output_); output_ = -1;
        if (lifetime_ >= 0) _close(lifetime_);
        lifetime_ = -1;
        address_.clear();
    }
    reap();
    if (desired.port && worker_ == -1 && now >= retry_) {
        start(desired);
        retry_ = now + 10.0;
    }
}
}
