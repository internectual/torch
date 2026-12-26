#pragma once
#include <string>
#ifdef _WIN32
#include "platform/windows_compat.h"
inline std::string torch_executable_path() { return torchExecutablePath(); }
#else
#include <unistd.h>
#include <vector>
inline std::string torch_executable_path() {
    std::vector<char> buffer(1024);
    for (;;) {
        const ssize_t n = readlink("/proc/self/exe", buffer.data(), buffer.size());
        if (n <= 0) return {};
        if (static_cast<size_t>(n) < buffer.size()) return std::string(buffer.data(), n);
        if (buffer.size() >= 65536) return {};
        buffer.resize(buffer.size() * 2);
    }
}
#endif
