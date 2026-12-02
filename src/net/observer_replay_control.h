#pragma once

#include <charconv>
#include <string_view>

namespace ObserverReplayControl {

// Shazbot replay navigation via the retail MessageSent command. This does
// not enable general chat or arbitrary server commands on an observer.
inline bool allows(bool missionReady, std::string_view command, std::string_view text) {
    if (!missionReady || (command != "MessageSent" && command != "messageSent")) return false;
    if (text == "!free" || text == "!players") return true;
    if (!text.starts_with("!follow ")) return false;
    const auto index = text.substr(8);
    if (index.empty() || index.size() > 4) return false;
    unsigned ghost = 0;
    const auto parsed = std::from_chars(index.data(), index.data() + index.size(), ghost);
    return parsed.ec == std::errc{} && parsed.ptr == index.data() + index.size() && ghost < 1024;
}

} // namespace ObserverReplayControl
