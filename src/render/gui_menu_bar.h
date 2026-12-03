#pragma once
// GuiMenuBar (gui/editor/guiMenuBar.cc), the mission editor's menu bar.
#include <string>

class TorqueScript;

namespace GuiMenuBars {
// The GuiMenuBar console methods and control class.
void registerNatives(TorqueScript& ts);
// GuiCanvas accelerator keys: a key (ActionMap name) with its modifiers
// chooses the awake menu bar item it is the accelerator of.
bool acceleratorKey(const std::string& key, bool ctrl, bool shift, bool alt);
// A menu's item list is up (it owns the mouse and Escape).
bool menuOpen();
void closeMenus();
} // namespace GuiMenuBars
