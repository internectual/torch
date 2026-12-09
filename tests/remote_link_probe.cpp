// Drive the same outbound transport as the Developer Panel against a real engine.
#include "script/remote_link.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

using namespace RemoteDebug;
using namespace std::chrono_literals;

template <typename F>
void waitFor(Interface kind, F check, const char* description) {
    const auto until = std::chrono::steady_clock::now() + 8s;
    do {
        pumpRemoteLinks();
        if (check(remoteView(kind))) return;
        std::this_thread::sleep_for(4ms);
    } while (std::chrono::steady_clock::now() < until);
    const auto& view = remoteView(kind);
    std::cerr << description << ": " << view.status << "\n";
    for (const auto& line : view.output) std::cerr << line.substr(0, 300) << "\n";
    std::cerr << view.partial << "\n";
    std::exit(1);
}

void expect(Interface kind, const std::string& needle) {
    waitFor(kind, [&](const auto& view) {
        for (const auto& s : view.output)
            if (!s.starts_with("> ") && s.find(needle) != std::string::npos) return true;
        return false;
    }, needle.c_str());
}

void command(Interface kind, const char* line) {
    if (sendRemoteCommand(kind, line)) return;
    std::cerr << "Cannot send " << line << "\n";
    std::exit(1);
}

int main(int argc, char** argv) {
    if (argc < 3 || argc > 4) return 2;
    const bool retail = argc == 4 && std::string(argv[3]) == "--retail";
    const auto tel = Interface::Telnet, dbg = Interface::Debugger;
    const int telPort = std::atoi(argv[1]), dbgPort = std::atoi(argv[2]);
    const auto ready = [](const auto& view) { return view.ready; };
    const auto rejected = [](const auto& view) { return !view.active && view.status.find("rejected") != std::string::npos; };

    connectRemote(tel, "localhost", telPort, "invalid");
    waitFor(tel, rejected, "Telnet wrong password");
    connectRemote(tel, "localhost", telPort, "torch-test");
    waitFor(tel, ready, "Telnet command login");
    command(tel, "exec(\"scripts/remoteprobe.cs\"); echo(\"TORCH_TELNET_\" @ \"OK\");");
    expect(tel, "TORCH_TELNET_OK");
    command(tel, "torchProbeOuter();");
    expect(tel, "TORCH_DEBUG_DONE");
    command(tel, ("dbgSetParameters(" + std::to_string(dbgPort) +
                  ", \"torch-test\"); echo(\"TORCH_DEBUG_\" @ \"READY\");").c_str());
    expect(tel, "TORCH_DEBUG_READY");

    connectRemote(dbg, "localhost", dbgPort, "invalid");
    waitFor(dbg, rejected, "Debugger wrong password");
    connectRemote(dbg, "localhost", dbgPort, "torch-test");
    waitFor(dbg, ready, "Debugger login");
    command(dbg, "FILELIST");
    expect(dbg, "FILELISTOUT ");
    command(dbg, "BREAKLIST scripts/remoteprobe.cs");
    expect(dbg, "BREAKLISTOUT scripts/remoteprobe.cs ");
    command(dbg, "BREAKLIST nonexistent.cs");
    expect(dbg, "DBGERR No Such file!");
    command(dbg, "EVAL math 0 1 + 2");
    expect(dbg, "EVALOUT math 3");
    command(dbg, "BRKSET scripts/remoteprobe.cs 7 false 0 true");
    command(dbg, "CEVAL torchProbeOuter();");
    waitFor(dbg, [](const auto& view) {
        if (!view.paused || view.stack.size() < 2) return false;
        return view.stack[0].line == "7";
    }, "Expected remote script breakpoint and two stack frames");
    command(dbg, "EVAL inner 0 %local");
    expect(dbg, "EVALOUT inner 13");
    command(dbg, "EVAL outer 1 %local");
    if (retail) {
        // The Loki 25034 build accepts the frame field but evaluates in the
        // current frame even when the caller's index was requested.
        waitFor(dbg, [](const auto& view) {
            for (const auto& line : view.output)
                if (line == "EVALOUT outer 31" || line == "EVALOUT outer 13") return true;
            return false;
        }, "Retail frame evaluation reply");
    } else expect(dbg, "EVALOUT outer 31");
    command(dbg, "STEPOUT");
    waitFor(dbg, [](const auto& view) {
        return view.paused && !view.stack.empty() && view.stack[0].line == "4";
    }, "Step out to caller");
    command(dbg, "CONTINUE");
    expect(dbg, "TORCH_DEBUG_DONE");
    if (remoteView(dbg).paused) return 1;
    disconnectRemote(dbg);
    disconnectRemote(tel);
}
