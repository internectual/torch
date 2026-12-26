#include "platform/windows_compat.h"
#include "platform/paths.h"
#include <cassert>
#include <filesystem>
#include <fnmatch.h>
#include <string>
#include <unistd.h>

int main() {
    assert(!torch_executable_path().empty());
    assert(fnmatch("missions/*.mis", "missions/test.mis", FNM_PATHNAME) == 0);
    assert(fnmatch("missions/*.mis", "missions/sub/test.mis", FNM_PATHNAME) != 0);
    addrinfo hints{}, *addresses = nullptr;
    hints.ai_family = AF_INET;
    assert(torch_getaddrinfo("127.0.0.1", "0", &hints, &addresses) == 0);
    freeaddrinfo(addresses);
    int wake[2];
    assert(torch_wake_pair(wake) == 0);
    assert(torch_wake_write(wake[1], "x", 1) == 1);
    pollfd ready{static_cast<decltype(pollfd::fd)>(wake[0]), POLLIN, 0};
    assert(poll(&ready, 1, 1000) == 1);
    char byte = 0;
    assert(torch_wake_read(wake[0], &byte, 1) == 1 && byte == 'x');
    torch_close_socket(wake[0]);
    torch_close_socket(wake[1]);
    std::string name = (std::filesystem::temp_directory_path() / "torch-port-XXXXXX").string();
    int fd = torch_mkstemp(name.data());
    assert(fd >= 0);
    close(fd);
    std::filesystem::remove(name);
}
