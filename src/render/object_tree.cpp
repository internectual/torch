// GuiTreeView (tribes2 gui/guiTreeView): the mission editor's object tree.
// Rows are rebuilt from the opened set every frame: the set, then each
// expanded set's members, depth first. The expanded and selected states
// belong to the objects (SimObject flags), so the World Editor and the tree
// share the selection.
#include "render/object_tree.h"
#include "render/gui_renderer.h"
#include "render/renderer.h"
#include "script/torquescript.h"
#include "script/script_engine.h"
#include "sim/engine_classes.h"
#include "core/console.h"
#include "core/engine.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <strings.h>
#include <vector>

namespace ObjectTree {
namespace {

struct Row {
    int depth = 0;
    ScriptObject* object = nullptr;
    bool last = true;
    int parent = -1;
};

ScriptEngine& engine() { return ScriptEngine::instance(); }

bool truthy(const std::string& v) { return v == "1" || strcasecmp(v.c_str(), "true") == 0; }

std::string objectField(ScriptObject* o, const char* name) {
    auto it = o->fields.find(name);
    return it == o->fields.end() ? std::string() : it->second.toString();
}

std::vector<ScriptObject*> members(ScriptObject* set) {
    std::vector<ScriptObject*> out;
    if (!set || !engine().isSimSet(set)) return out;
    const int count = std::clamp(set->internals["__childCount"].toInt(), 0, 65536);
    for (int i = 0; i < count; ++i) {
        ScriptObject* child = engine().findObject(set->internals["__child" + std::to_string(i)].toString().c_str());
        if (child) out.push_back(child);
    }
    return out;
}

bool expanded(ScriptObject* o) { return o->internals["__treeExpanded"].toInt() != 0; }
bool selected(ScriptObject* o) { return truthy(objectField(o, "selected")); }
void setSelected(ScriptObject* o, bool on) { engine().setObjectField(o, "selected", VMValue(on ? 1 : 0)); }

ScriptObject* rootOf(const GuiControl& ctl) {
    const std::string root = GuiShared::field(ctl, "treeRoot");
    return root.empty() ? nullptr : engine().findObject(root.c_str());
}

std::vector<Row> buildRows(const GuiControl& ctl) {
    std::vector<Row> rows;
    ScriptObject* root = rootOf(ctl);
    if (!root) return rows;
    rows.push_back({0, root, true, -1});
    std::function<void(ScriptObject*, int, int)> add = [&](ScriptObject* set, int depth, int parentRow) {
        if (depth > 64) return;
        const auto kids = members(set);
        for (size_t i = 0; i < kids.size(); ++i) {
            rows.push_back({depth, kids[i], i + 1 == kids.size(), parentRow});
            if (engine().isSimSet(kids[i]) && expanded(kids[i])) add(kids[i], depth + 1, (int)rows.size() - 1);
        }
    };
    if (engine().isSimSet(root) && expanded(root)) add(root, 1, 0);
    return rows;
}

Font* fontOf(const GuiControl& ctl) { return GuiShared::profileFont(ctl.profileName); }
float rowHeight(const GuiControl& ctl) {
    Font* f = fontOf(ctl);
    return f ? (float)f->charHeight + 2.0f : 15.0f;
}

void callback(const GuiControl& ctl, const char* name, std::vector<VMValue> args) {
    TorqueScript* ts = ScriptEngine::exists() ? engine().ts() : nullptr;
    if (ts) ts->callObjectMethod(ctl.name, name, args);
}

bool recurseSets(const GuiControl& ctl) { return truthy(GuiShared::field(ctl, "recurseSets", "0")); }

// addSelection: the object (and, recursing sets, its members) selected.
void addSelection(const GuiControl& ctl, ScriptObject* o) {
    if (recurseSets(ctl) && engine().isSimSet(o))
        for (ScriptObject* child : members(o)) addSelection(ctl, child);
    setSelected(o, true);
    callback(ctl, "onSelect", {VMValue(engine().objectId(o))});
}

void removeSelection(const GuiControl& ctl, ScriptObject* o) {
    if (recurseSets(ctl) && engine().isSimSet(o))
        for (ScriptObject* child : members(o)) removeSelection(ctl, child);
    setSelected(o, false);
    callback(ctl, "onUnselect", {VMValue(engine().objectId(o))});
}

// Everything under the root, depth first (a SimSet iterator).
void forEachBelow(ScriptObject* set, const std::function<void(ScriptObject*)>& fn, int depth = 0) {
    if (depth > 64) return;
    for (ScriptObject* child : members(set)) {
        fn(child);
        if (engine().isSimSet(child)) forEachBelow(child, fn, depth + 1);
    }
}

void clearSelection(const GuiControl& ctl) {
    ScriptObject* root = rootOf(ctl);
    if (!root) return;
    for (ScriptObject* child : members(root)) removeSelection(ctl, child);
    removeSelection(ctl, root);
}

void selectOnly(const GuiControl& ctl, ScriptObject* o) {
    clearSelection(ctl);
    addSelection(ctl, o);
}

bool shiftDown() {
    auto& in = Engine::instance().platform().input();
    return in.keysDown[SCANCODE_LSHIFT] || in.keysDown[SCANCODE_RSHIFT];
}
bool ctrlDown() {
    auto& in = Engine::instance().platform().input();
    return in.keysDown[SCANCODE_LCTRL] || in.keysDown[SCANCODE_RCTRL];
}
bool altDown() {
    auto& in = Engine::instance().platform().input();
    return in.keysDown[SCANCODE_LALT] || in.keysDown[SCANCODE_RALT];
}

void rectFill(float x0, float y0, float x1, float y1, const ColorF& c) {
    Engine::instance().renderer().drawRectFill({x0, y0, 0}, {x1, y1, 0}, c);
}

// The row under a canvas point, and its left edge.
const Row* rowAt(const GuiControl& ctl, const std::vector<Row>& rows, float x, float y, float& localX) {
    float cx = 0, cy = 0;
    GuiShared::canvasPosition(ctl, cx, cy);
    localX = x - cx;
    const int row = (int)((y - cy) / rowHeight(ctl));
    if (y < cy || row < 0 || row >= (int)rows.size() || localX < 0 || localX >= ctl.extentX) return nullptr;
    return &rows[(size_t)row];
}

std::string arg(const std::vector<VMValue>& a, size_t i) { return i < a.size() ? a[i].toString() : std::string(); }

GuiControl* treeOf(const std::vector<VMValue>& a) {
    if (a.empty() || !Engine::instance().hasGuiRenderer()) return nullptr;
    GuiRenderer& gui = Engine::instance().guiRenderer();
    GuiControl* tree = gui.findControl(a[0].toString());
    if (!tree && engine().findObject(a[0].toString().c_str())) {
        gui.refresh();   // a control the script just made
        tree = gui.findControl(a[0].toString());
    }
    return tree;
}

} // namespace

bool isObjectTree(const GuiControl& ctl) { return !GuiShared::field(ctl, "treeRoot").empty(); }

void render(GuiControl& ctl, float x, float y) {
    const std::vector<Row> rows = buildRows(ctl);
    const float h = rowHeight(ctl);
    // GuiArrayCtrl::setSize: the control is as tall as its rows, inside the
    // scroll control.
    ctl.extentY = std::max(h, h * (float)rows.size());
    Font* font = fontOf(ctl);
    const float indent = h;
    const ColorF text = GuiShared::profileFontColor(ctl.profileName, 0);
    const ColorF textHL = GuiShared::profileFontColor(ctl.profileName, 1);
    const ColorF lines{0.5f, 0.5f, 0.5f, 1};
    ScriptObject* instant = engine().findObject(
        ScriptEngine::exists() && engine().ts() ? engine().ts()->getGlobal("$instantGroup").toString().c_str() : "");
    for (size_t i = 0; i < rows.size(); ++i) {
        const Row& row = rows[i];
        ScriptObject* o = row.object;
        const float ry = y + h * (float)i;
        const bool sel = selected(o);
        // The selected object's bar, and the instant group's.
        const bool isInstant = instant && instant == o && EngineClasses::isA(o->className, "SimGroup");
        if (sel || isInstant)
            rectFill(x + 2, ry, x + ctl.extentX - 2, ry + h,
                     {isInstant ? 1.0f : 0.0f, 0.0f, sel ? 1.0f : 0.0f, 1.0f});
        // The branch lines and the set's expand box.
        const float bx = x + indent * (float)row.depth;
        if (row.depth > 0) {
            rectFill(bx + indent * 0.5f, ry, bx + indent * 0.5f + 1, row.last ? ry + h * 0.5f : ry + h, lines);
            rectFill(bx + indent * 0.5f, ry + h * 0.5f, bx + indent, ry + h * 0.5f + 1, lines);
        }
        for (int p = row.parent; p >= 0; p = rows[(size_t)p].parent) {
            const Row& ancestor = rows[(size_t)p];
            if (ancestor.depth > 0 && !ancestor.last) {
                const float ax = x + indent * (float)ancestor.depth + indent * 0.5f;
                rectFill(ax, ry, ax + 1, ry + h, lines);
            }
        }
        if (engine().isSimSet(o) && !members(o).empty()) {
            const float s = std::min(9.0f, indent - 4), bxx = bx + (indent - s) * 0.5f, byy = ry + (h - s) * 0.5f;
            rectFill(bxx, byy, bxx + s, byy + s, {1, 1, 1, 1});
            rectFill(bxx, byy, bxx + s, byy + 1, lines);
            rectFill(bxx, byy + s - 1, bxx + s, byy + s, lines);
            rectFill(bxx, byy, bxx + 1, byy + s, lines);
            rectFill(bxx + s - 1, byy, bxx + s, byy + s, lines);
            rectFill(bxx + 2, byy + s * 0.5f - 0.5f, bxx + s - 2, byy + s * 0.5f + 0.5f, {0, 0, 0, 1});
            if (!expanded(o)) rectFill(bxx + s * 0.5f - 0.5f, byy + 2, bxx + s * 0.5f + 0.5f, byy + s - 2, {0, 0, 0, 1});
        }
        if (!font) continue;
        const char* format = truthy(objectField(o, "hidden")) ? "(H) %d: %s - %s"
                           : truthy(objectField(o, "locked")) ? "(L) %d: %s - %s" : "%d: %s - %s";
        char label[256];
        std::snprintf(label, sizeof(label), format, engine().objectId(o), o->name.c_str(), o->className.c_str());
        font->render(label, x + indent * (float)(row.depth + 1), ry + 1, sel ? textHL : text);
    }
}

bool mouseDown(GuiControl& ctl, float x, float y) {
    const std::vector<Row> rows = buildRows(ctl);
    float localX = 0;
    const Row* row = rowAt(ctl, rows, x, y, localX);
    if (!row) return true;
    const float indent = rowHeight(ctl);
    ScriptObject* o = row->object;
    // The expand box toggles the set open or closed.
    if (localX >= indent * row->depth && localX <= indent * row->depth + indent &&
        engine().isSimSet(o) && !members(o).empty()) {
        o->internals["__treeExpanded"] = VMValue(expanded(o) ? 0 : 1);
        return true;
    }
    if (localX < indent + 2 + indent * row->depth) return true;
    if (!truthy(GuiShared::field(ctl, "allowMultipleSelections", "0"))) {
        selectOnly(ctl, o);
        return true;
    }
    if (ctrlDown()) {
        if (selected(o)) removeSelection(ctl, o);
        else addSelection(ctl, o);
    } else if (shiftDown()) {
        addSelection(ctl, o);
    } else if (altDown()) {
        // Alt-click makes a group the one new objects go in.
        if (EngineClasses::isA(o->className, "SimGroup"))
            if (TorqueScript* ts = engine().ts())
                ts->setGlobal("$instantGroup", VMValue(std::to_string(engine().objectId(o))));
    } else {
        selectOnly(ctl, o);
    }
    callback(ctl, "onInspect", {VMValue(engine().objectId(o))});
    return true;
}

bool rightMouseDown(GuiControl& ctl, float x, float y) {
    const std::vector<Row> rows = buildRows(ctl);
    float localX = 0;
    const Row* row = rowAt(ctl, rows, x, y, localX);
    if (!row || localX < (row->depth + 1) * rowHeight(ctl) + 2) return true;
    callback(ctl, "onContextMenu",
             {VMValue(std::to_string((int)x) + " " + std::to_string((int)y)), VMValue(engine().objectId(row->object))});
    return true;
}

void registerNatives(TorqueScript& ts) {
    using Args = std::vector<VMValue>;
    // treeView.open(obj): the set to show (the root group when obj is not one).
    ts.registerNative("GuiTreeView::open", [](const Args& a) -> VMValue {
        GuiControl* tree = treeOf(a);
        if (!tree) return VMValue("");
        ScriptObject* set = engine().findObject(arg(a, 1).c_str());
        if (!set || !engine().isSimSet(set)) set = engine().findObject("RootGroup");
        tree->fields["treeRoot"] = set ? std::to_string(engine().objectId(set)) : std::string();
        tree->treeItems.clear();
        return VMValue("");
    });
    ts.registerNative("GuiTreeView::isSelectionEmpty", [](const Args& a) -> VMValue {
        GuiControl* tree = treeOf(a);
        ScriptObject* root = tree ? rootOf(*tree) : nullptr;
        bool empty = true;
        if (root) forEachBelow(root, [&](ScriptObject* o) { if (selected(o)) empty = false; });
        return VMValue(empty ? 1 : 0);
    });
    // Deletes every selected object under the root.
    ts.registerNative("GuiTreeView::deleteSelection", [](const Args& a) -> VMValue {
        GuiControl* tree = treeOf(a);
        ScriptObject* root = tree ? rootOf(*tree) : nullptr;
        if (!root) return VMValue("");
        std::vector<int> doomed;
        forEachBelow(root, [&](ScriptObject* o) { if (selected(o)) doomed.push_back(engine().objectId(o)); });
        TorqueScript* t = engine().ts();
        for (auto it = doomed.rbegin(); it != doomed.rend() && t; ++it)
            if (engine().findObject(std::to_string(*it).c_str()))
                t->callObjectMethod(std::to_string(*it), "delete", {});
        return VMValue("");
    });
    // The tree's selection becomes the World Editor's.
    ts.registerNative("GuiTreeView::fillSelectionFromWorldEditor", [](const Args& a) -> VMValue {
        GuiControl* tree = treeOf(a);
        ScriptObject* root = tree ? rootOf(*tree) : nullptr;
        GuiControl* editor = a.size() > 1 && Engine::instance().hasGuiRenderer()
            ? Engine::instance().guiRenderer().findControl(arg(a, 1)) : nullptr;
        if (!root || !editor) return VMValue("");
        forEachBelow(root, [](ScriptObject* o) { if (selected(o)) setSelected(o, false); });
        if (selected(root)) setSelected(root, false);
        const int count = std::clamp(std::atoi(GuiShared::field(*editor, "worldEditorSelectionCount").c_str()), 0, 65536);
        for (int i = 0; i < count; ++i) {
            const std::string id = GuiShared::field(*editor, ("worldEditorSelection" + std::to_string(i)).c_str());
            if (ScriptObject* o = engine().findObject(id.c_str())) setSelected(o, true);
        }
        return VMValue("");
    });
}

} // namespace ObjectTree
