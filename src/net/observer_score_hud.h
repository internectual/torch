#pragma once

#include <string_view>

namespace ObserverScoreHud {

// No other server HUD or argument is exposed to the observer connection.
inline bool allows(bool missionReady, std::string_view command,
                   std::string_view hud) {
    return missionReady && hud == "scoreScreen" &&
           (command == "ShowHud" || command == "HideHud");
}

} // namespace ObserverScoreHud
