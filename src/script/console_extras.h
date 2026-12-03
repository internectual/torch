#pragma once
#include <string>
class TorqueScript;
// console.cc expandEscape with T2's colour codes.
std::string consoleExpandEscape(const std::string& text);
// Registers the retail console functions kept in console_extras.cpp.
void registerConsoleExtras(TorqueScript& ts);
