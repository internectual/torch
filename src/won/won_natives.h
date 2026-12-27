#pragma once
#include <string>
// TorqueScript bindings for the WON runtime (won_runtime.h): the console
// functions the retail executable implements natively.
class TorqueScript;

namespace won {
void registerWonNatives(TorqueScript& ts);
std::string authenticateMeshPeer(const std::string& peerId);
}
