#pragma once
// GuiTreeView (the mission editor's object tree, EditorTree): a SimSet's
// hierarchy, one row per object ("id: name - class"), sets expanding and
// collapsing, objects selected by clicking (the editor's selection flag),
// with the onSelect / onUnselect / onInspect / onContextMenu callbacks.
#include <string>

struct GuiControl;
struct Font;
class TorqueScript;

namespace ObjectTree {
// The control shows an object hierarchy (GuiTreeView::open ran on it).
bool isObjectTree(const GuiControl& ctl);
void render(GuiControl& ctl, float x, float y);
// Mouse buttons at a canvas point inside the control.
bool mouseDown(GuiControl& ctl, float x, float y);
bool rightMouseDown(GuiControl& ctl, float x, float y);
// open, isSelectionEmpty, deleteSelection, fillSelectionFromWorldEditor.
void registerNatives(TorqueScript& ts);
} // namespace ObjectTree
