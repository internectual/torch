// GuiInspector (gui/guiInspector.cc): the mission editor's field inspector.
// inspect(obj) fills the control with a row per field: the field's name in a
// GuiTextCtrl, and its value in a control named InspectStatic<field> (a text
// edit, or for the datablock a popup of the datablocks of its kind); the
// control grows to fit its rows. apply(newName) writes the rows back to the
// object and renames it.
#include "render/gui_inspector.h"
#include "render/gui_renderer.h"
#include "render/renderer.h"
#include "script/torquescript.h"
#include "script/script_engine.h"
#include "sim/engine_classes.h"
#include "core/console.h"
#include "core/engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <strings.h>
#include <string>
#include <vector>

namespace GuiInspectors {
namespace {

ScriptEngine& engine() { return ScriptEngine::instance(); }

std::string arg(const std::vector<VMValue>& a, size_t i) { return i < a.size() ? a[i].toString() : std::string(); }

// A TorqueScript string literal.
std::string quote(const std::string& text) {
    std::string out = "\"";
    for (char c : text) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += c;
        }
    }
    return out + "\"";
}

int intField(const GuiControl& ctl, const char* name, int fallback) {
    const std::string v = GuiShared::field(ctl, name);
    return v.empty() ? fallback : std::atoi(v.c_str());
}

std::vector<ScriptObject*> members(ScriptObject* set) {
    std::vector<ScriptObject*> out;
    if (!set) return out;
    const int count = std::clamp(set->internals["__childCount"].toInt(), 0, 65536);
    for (int i = 0; i < count; ++i)
        if (ScriptObject* child = engine().findObject(set->internals["__child" + std::to_string(i)].toString().c_str()))
            out.push_back(child);
    return out;
}

// The rows: the transform first, then the datablock, then the rest by name.
std::vector<std::pair<std::string, std::string>> rowsOf(ScriptObject* object) {
    std::vector<std::pair<std::string, std::string>> rows;
    for (const auto& [name, value] : object->fields) {
        if (strcasecmp(name.c_str(), "selected") == 0) continue;   // the editor's selection flag
        rows.emplace_back(name, value.toString());
    }
    auto rank = [](const std::string& name) {
        static const char* first[] = {"position", "rotation", "scale", "dataBlock"};
        for (int i = 0; i < 4; ++i) if (strcasecmp(name.c_str(), first[i]) == 0) return i;
        return 4;
    };
    std::sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) {
        const int ra = rank(a.first), rb = rank(b.first);
        return ra != rb ? ra < rb : strcasecmp(a.first.c_str(), b.first.c_str()) < 0;
    });
    return rows;
}

// The datablocks a datablock field may name: those of the current one's class.
std::vector<std::string> datablocksLike(const std::string& current) {
    std::vector<std::string> names;
    ScriptObject* block = engine().findObject(current.c_str());
    ScriptObject* group = engine().findObject("DataBlockGroup");
    if (!group) return names;
    for (ScriptObject* d : members(group))
        if (!d->name.empty() && (!block || strcasecmp(d->className.c_str(), block->className.c_str()) == 0))
            names.push_back(d->name);
    std::sort(names.begin(), names.end(),
              [](const std::string& a, const std::string& b) { return strcasecmp(a.c_str(), b.c_str()) < 0; });
    return names;
}

GuiControl* control(const std::string& name) {
    if (!Engine::instance().hasGuiRenderer()) return nullptr;
    GuiRenderer& gui = Engine::instance().guiRenderer();
    GuiControl* found = gui.findControl(name);
    if (!found && engine().findObject(name.c_str())) {
        gui.refresh();   // a control the script just made
        found = gui.findControl(name);
    }
    return found;
}

void inspect(const std::string& inspectorName, ScriptObject* target) {
    TorqueScript* ts = engine().ts();
    ScriptObject* inspectorObject = engine().findObject(inspectorName.c_str());
    GuiControl* inspector = control(inspectorName);
    if (!ts || !inspectorObject || !inspector) return;
    // The old rows go.
    for (ScriptObject* child : members(inspectorObject))
        ts->callObjectMethod(std::to_string(engine().objectId(child)), "delete", {});
    const int spacing = intField(*inspector, "entrySpacing", 2);
    const int entryHeight = intField(*inspector, "entryHeight", 16);
    const int textExtent = intField(*inspector, "textExtent", 80);
    const int editOffset = intField(*inspector, "editControlOffset", 5);
    const int maxMenu = intField(*inspector, "maxMenuExtent", 80);
    const int width = (int)inspector->extentX;
    int y = spacing;
    std::string fields;
    if (target) {
        Font* font = Engine::instance().hasRenderer() ? GuiShared::profileFont("GuiTextProfile") : nullptr;
        const std::string self = std::to_string(engine().objectId(inspectorObject));
        std::string code;
        for (const auto& [name, value] : rowsOf(target)) {
            const int labelWidth = font ? (int)font->measure(name.c_str()).x : (int)name.size() * 7;
            const int editX = labelWidth < editOffset + spacing + textExtent ? spacing + textExtent
                                                                             : editOffset + labelWidth;
            const int editWidth = std::max(8, width - editX - spacing);
            const std::string at = quote(std::to_string(editX) + " " + std::to_string(y));
            code += self + ".add(new GuiTextCtrl() { profile = \"GuiTextProfile\"; text = " + quote(name) +
                    "; position = " + quote(std::to_string(spacing) + " " + std::to_string(y)) +
                    "; extent = " + quote(std::to_string(labelWidth) + " " + std::to_string(entryHeight)) + "; });\n";
            const std::string editName = "InspectStatic" + name;
            if (strcasecmp(name.c_str(), "dataBlock") == 0) {
                code += self + ".add(new GuiPopUpMenuCtrl(" + editName + ") { profile = \"GuiPopUpMenuProfile\"; position = " +
                        at + "; extent = " + quote(std::to_string(std::min(maxMenu, editWidth)) + " " +
                        std::to_string(entryHeight)) + "; });\n";
                code += editName + ".add(\"<NULL>\", -1);\n";
                for (const std::string& block : datablocksLike(value)) code += editName + ".add(" + quote(block) + ", 0);\n";
                code += editName + ".setText(" + quote(value.empty() ? std::string("<NULL>") : value) + ");\n";
            } else {
                code += self + ".add(new GuiTextEditCtrl(" + editName + ") { profile = \"GuiInspectorTextEditProfile\"; text = " +
                        quote(value) + "; position = " + at + "; extent = " +
                        quote(std::to_string(editWidth) + " " + std::to_string(entryHeight)) + "; });\n";
            }
            fields += (fields.empty() ? "" : "\t") + name;
            y += entryHeight + spacing;
        }
        ts->execute(code, "eval");
    }
    inspector->fields["inspectedObject"] = target ? std::to_string(engine().objectId(target)) : std::string();
    inspector->fields["inspectorFields"] = fields;
    // The control is as tall as its rows (inside its scroll control).
    inspector->extentY = (float)std::max(y, entryHeight);
    engine().setObjectField(inspectorObject, "extent",
                            VMValue(std::to_string(width) + " " + std::to_string((int)inspector->extentY)));
}

} // namespace

void registerNatives(TorqueScript& ts) {
    using Args = std::vector<VMValue>;
    ts.registerNative("GuiInspector::inspect", [](const Args& a) -> VMValue {
        ScriptObject* target = engine().findObject(arg(a, 1).c_str());
        if (!target && !arg(a, 1).empty() && arg(a, 1) != "0")
            Console::instance().printf(LogLevel::Warn, "inspect(): invalid object: %s", arg(a, 1).c_str());
        inspect(arg(a, 0), target);
        return VMValue("");
    });
    ts.registerNative("GuiInspector::apply", [](const Args& a) -> VMValue {
        GuiControl* inspector = control(arg(a, 0));
        if (!inspector) return VMValue("");
        ScriptObject* target = engine().findObject(GuiShared::field(*inspector, "inspectedObject").c_str());
        if (!target) return VMValue("");
        const std::string list = GuiShared::field(*inspector, "inspectorFields");
        size_t start = 0;
        while (start <= list.size() && !list.empty()) {
            size_t end = list.find('\t', start);
            if (end == std::string::npos) end = list.size();
            const std::string name = list.substr(start, end - start);
            start = end + 1;
            GuiControl* edit = control("InspectStatic" + name);
            if (!edit) continue;
            std::string value = edit->text;
            if (EngineClasses::isA(edit->className, "GuiCheckBoxCtrl")) value = edit->checked ? "1" : "0";
            if (value == "<NULL>") value.clear();
            auto existing = target->fields.find(name);
            VMValue typed(value);
            if (existing != target->fields.end()) {
                if (existing->second.type == VMValue::Int) typed = VMValue(std::atoi(value.c_str()));
                else if (existing->second.type == VMValue::Float) typed = VMValue(std::strtof(value.c_str(), nullptr));
            }
            engine().setObjectField(target, name, std::move(typed));
            if (end == list.size()) break;
        }
        // SceneObject::inspectPostApply: the object takes its new transform
        // (and GameBase its datablock).
        if (EngineClasses::isA(target->className, "SceneObject")) {
            TorqueScript* ts = engine().ts();
            const std::string id = std::to_string(engine().objectId(target));
            auto field = [&](const char* name) {
                auto it = target->fields.find(name);
                return it == target->fields.end() ? std::string() : it->second.toString();
            };
            if (ts) {
                const std::string position = field("position"), rotation = field("rotation"), scale = field("scale");
                if (!position.empty()) {
                    // The rotation field is in degrees; setTransform takes radians.
                    float axis[4] = {1, 0, 0, 0};
                    std::sscanf(rotation.c_str(), "%f %f %f %f", &axis[0], &axis[1], &axis[2], &axis[3]);
                    char rot[96];
                    std::snprintf(rot, sizeof(rot), "%g %g %g %g", axis[0], axis[1], axis[2], axis[3] * 3.14159265f / 180.0f);
                    ts->callObjectMethod(id, "setTransform", {VMValue(position + " " + rot)});
                }
                if (!scale.empty()) ts->callObjectMethod(id, "setScale", {VMValue(scale)});
                const std::string block = field("dataBlock");
                if (!block.empty() && EngineClasses::isA(target->className, "GameBase") && engine().findObject(block.c_str()))
                    ts->callObjectMethod(id, "setDataBlock", {VMValue(block)});
            }
        }
        const std::string newName = arg(a, 1);
        if (!newName.empty() && newName != target->name) engine().setObjectName(target, newName);
        inspect(arg(a, 0), target);
        return VMValue("");
    });
}

} // namespace GuiInspectors
