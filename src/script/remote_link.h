#pragma once

#include <deque>
#include <string>
#include <vector>

namespace RemoteDebug {

enum class Interface { Telnet, Debugger };

struct RemoteFrame {
    std::string file;
    std::string line;
    std::string function;
};

struct RemoteLinkView {
    std::string status = "Not connected";
    bool active = false;
    bool ready = false;
    bool paused = false;
    std::deque<std::string> output;
    std::string partial;
    std::vector<RemoteFrame> stack;
};

// Outbound remote control sessions shared by the UI and main-loop pump.
const RemoteLinkView& remoteView(Interface protocol);
void connectRemote(Interface protocol, const std::string& host, int port, const std::string& password);
void disconnectRemote(Interface protocol);
bool sendRemoteCommand(Interface protocol, const std::string& command);
void pumpRemoteLinks();

} // namespace RemoteDebug
