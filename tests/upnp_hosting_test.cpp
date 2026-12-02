#include "core/hook_options.h"
#include "net/upnp_hosting.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

using namespace std::chrono_literals;

int main() {
    // These tests never contact a router. A scripted child simulates WAN
    // address discovery/loss and records its lifetime pipe's EOF.
    if (std::system("command -v python3 >/dev/null 2>&1") != 0) return 77;
    char tmp[] = "/tmp/torch-upnp-test.XXXXXX";
    assert(mkdtemp(tmp));
    const std::filesystem::path base(tmp), helper = base / "helper.py", log = base / "events";
    std::ofstream(helper) << R"PY(
import os
import pathlib
import select
import sys
bind, port = sys.argv[1:]
log = pathlib.Path(os.environ["TORCH_MOCK_UPNP_LOG"])
def append(text):
    with log.open("a") as out:
        print(f"{text} {bind} {port}", file=out)
append("start")
print("invalid", flush=True)
print("8.8.4.4\x00evil", flush=True)
if os.environ.get("TORCH_MOCK_UPNP_BAD") == "1":
    sys.exit(1)
print("8.8.4.4", flush=True)
while not select.select([sys.stdin], [], [], 0.02)[0]:
    flag = log.parent / "lose"
    if flag.exists():
        flag.unlink()
        print("-", flush=True)
assert not sys.stdin.read()
append("stop")
)PY";
    assert(setenv("TORCH_UPNP_HELPER", helper.c_str(), 1) == 0);
    assert(setenv("TORCH_MOCK_UPNP_LOG", log.c_str(), 1) == 0);

    using net::UpnpGameBinding;
    using net::UpnpHosting;
    auto bindUdp = [] {
        const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        assert(fd >= 0 && UpnpGameBinding::fromSocket(fd).port == 0);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        assert(bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof local) == 0);
        return fd;
    };
    const int udp1 = bindUdp(), udp2 = bindUdp();
    const int tcp = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(tcp >= 0 && UpnpGameBinding::fromSocket(tcp).port == 0);
    close(tcp);
    const auto first = UpnpGameBinding::fromSocket(udp1), second = UpnpGameBinding::fromSocket(udp2);
    assert(first.address == "0.0.0.0" && first.port && second.port && first.port != second.port);
    close(udp1);
    close(udp2);

    UpnpHosting hosting;
    auto& opts = HookOptions::instance();
    assert(!opts.getBool("server.upnp"));
    assert(opts.get("server.public_address").empty());
    const auto beginning = std::chrono::steady_clock::now();
    auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - beginning).count(); };
    auto readLog = [&] {
        std::ifstream in(log);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    auto pump = [&](const UpnpGameBinding& desired, const auto& condition) {
        for (int t = 0; t < 300; ++t) {
            hosting.update(desired, now());
            if (condition()) return true;
            std::this_thread::sleep_for(10ms);
        }
        return false;
    };
    hosting.update({}, now());
    assert(readLog().empty());

    assert(pump(first, [&] { return hosting.address() == "8.8.4.4"; }));
    opts.setMappedWanAddress(hosting.address());
    assert(opts.serverPublicAddress("").empty());  // still off
    opts.set("server.upnp", "1");
    assert(opts.serverPublicAddress("") == "8.8.4.4");
    assert(opts.serverPublicAddress("8.8.8.8") == "8.8.8.8");
    opts.set("server.public_address", "1.1.1.1");
    assert(opts.serverPublicAddress("8.8.8.8") == "1.1.1.1");

    std::ofstream(base / "lose").put('\n');
    assert(pump(first, [&] { return hosting.address().empty(); }));
    opts.setMappedWanAddress(hosting.address());
    opts.set("server.public_address", "");
    assert(opts.serverPublicAddress("").empty());

    const auto line = [](const char* type, const UpnpGameBinding& b) {
        return std::string(type) + " " + b.address + " " + std::to_string(b.port) + "\n";
    };
    assert(pump(second, [&] { return hosting.address() == "8.8.4.4"; }));
    assert(readLog() == line("start", first) + line("stop", first) + line("start", second));

    hosting.stop();
    assert(hosting.address().empty());
    assert(pump({}, [&] { return readLog().ends_with(line("stop", second)); }));

    assert(setenv("TORCH_MOCK_UPNP_BAD", "1", 1) == 0);
    assert(pump(first, [&] { return readLog().ends_with(line("start", first)); }));
    for (int t = 0; t < 25; ++t) {
        hosting.update(first, now());
        assert(hosting.address().empty());
        std::this_thread::sleep_for(10ms);
    }
    assert(readLog() == line("start", first) + line("stop", first) +
                        line("start", second) + line("stop", second) + line("start", first));
    hosting.stop();
    std::filesystem::remove_all(base);
}
