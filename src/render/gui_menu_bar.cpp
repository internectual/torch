// GuiMenuBar (gui/editor/guiMenuBar.cc): the mission editor's menu bar.
// Menus and their items, drawn on the bar; a click (or a drag across the
// bar) opens a menu's item list below it, and choosing an item, or pressing
// its accelerator key, calls the bar's onMenuItemSelect.
#include "render/gui_menu_bar.h"
#include "render/gui_renderer.h"
#include "render/renderer.h"
#include "script/torquescript.h"
#include "script/script_engine.h"
#include "core/console.h"
#include "core/engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <sstream>
#include <strings.h>
#include <vector>

namespace {

struct BarItem {
    std::string text;
    int id = 0;
    std::string accelerator;
    int checkGroup = -1;
    int bitmapIndex = -1;   // 0: the check mark
    bool enabled = true;
    bool visible = true;
};

struct BarMenu {
    std::string text;
    int id = 0;
    bool visible = true;
    std::vector<BarItem> items;
    float boundsX = 0, boundsW = 0;   // on the bar, from onPreRender
};

class GuiMenuBarBehavior;

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

ColorF profileColor(const std::string& profile, const char* field, ColorF fallback) {
    ScriptObject* p = ScriptEngine::instance().findObject(profile.c_str());
    if (!p) return fallback;
    auto it = p->fields.find(field);
    if (it == p->fields.end()) return fallback;
    int r = 0, g = 0, b = 0, a = 255;
    if (std::sscanf(it->second.toString().c_str(), "%d %d %d %d", &r, &g, &b, &a) < 3) return fallback;
    return {r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
}

bool profileFlag(const std::string& profile, const char* field) {
    ScriptObject* p = ScriptEngine::instance().findObject(profile.c_str());
    if (!p) return false;
    auto it = p->fields.find(field);
    if (it == p->fields.end()) return false;
    const std::string v = it->second.toString();
    return v == "1" || strcasecmp(v.c_str(), "true") == 0;
}

void rectFill(float x0, float y0, float x1, float y1, const ColorF& c) {
    Engine::instance().renderer().drawRectFill({x0, y0, 0}, {x1, y1, 0}, c);
}

// renderSlightlyRaisedBox / renderSlightlyLoweredBox.
void bevel(float x, float y, float w, float h, bool raised) {
    const ColorF light{1, 1, 1, 1}, dark{0.5f, 0.5f, 0.5f, 1};
    const ColorF& tl = raised ? light : dark;
    const ColorF& br = raised ? dark : light;
    rectFill(x, y, x + w, y + 1, tl);
    rectFill(x, y, x + 1, y + h, tl);
    rectFill(x, y + h - 1, x + w, y + h, br);
    rectFill(x + w - 1, y, x + w, y + h, br);
}

class GuiMenuBarBehavior final : public GuiControlBehavior {
public:
    GuiControl* ctl = nullptr;
    std::vector<BarMenu> menus;
    bool dirty = true;
    int mouseOverMenu = -1;
    int mouseDownMenu = -1;
    bool open = false;          // the item list is up
    int selectedRow = -1;       // the list row under the mouse (visible items)
    float listX = 0, listY = 0, listW = 0, rowH = 16, textW = 0;

    BarMenu* findMenu(const std::string& key) {
        if (key.empty()) return nullptr;
        if (isdigit((unsigned char)key[0])) {
            const int id = atoi(key.c_str());
            for (BarMenu& m : menus) if (m.id == id) return &m;
            return nullptr;
        }
        for (BarMenu& m : menus) if (strcasecmp(m.text.c_str(), key.c_str()) == 0) return &m;
        return nullptr;
    }
    static BarItem* findItem(BarMenu& menu, const std::string& key) {
        if (key.empty()) return nullptr;
        if (isdigit((unsigned char)key[0])) {
            const int id = atoi(key.c_str());
            for (BarItem& i : menu.items) if (i.id == id) return &i;
            return nullptr;
        }
        for (BarItem& i : menu.items) if (strcasecmp(i.text.c_str(), key.c_str()) == 0) return &i;
        return nullptr;
    }

    Font* font() const { return ctl ? GuiShared::profileFont(ctl->profileName) : nullptr; }
    float fontHeight() const {
        Font* f = font();
        return f ? (float)f->charHeight : 14.0f;
    }
    float textWidth(const std::string& s) const {
        Font* f = font();
        return f ? f->measure(s.c_str()).x : (float)s.size() * 7.0f;
    }

    void onPreRender(GuiControl& c) override {
        ctl = &c;
        if (!dirty) return;
        dirty = false;
        float x = 0;
        for (BarMenu& m : menus) {
            if (!m.visible) continue;
            m.boundsX = x;
            m.boundsW = textWidth(m.text) + 12;
            x += m.boundsW;
        }
        mouseOverMenu = mouseDownMenu = -1;
        open = false;
    }

    int hitMenu(const GuiEvent& ev) const {
        if (!ctl) return -1;
        float cx = 0, cy = 0;
        GuiShared::canvasPosition(*ctl, cx, cy);
        const float lx = ev.x - cx, ly = ev.y - cy;
        if (ly < 1 || ly >= ctl->extentY - 1) return -1;
        for (size_t i = 0; i < menus.size(); ++i)
            if (menus[i].visible && lx >= menus[i].boundsX && lx < menus[i].boundsX + menus[i].boundsW)
                return (int)i;
        return -1;
    }

    std::vector<const BarItem*> visibleItems() const {
        std::vector<const BarItem*> out;
        if (mouseDownMenu < 0 || mouseDownMenu >= (int)menus.size()) return out;
        for (const BarItem& item : menus[(size_t)mouseDownMenu].items)
            if (item.visible) out.push_back(&item);
        return out;
    }

    int rowAt(const GuiEvent& ev) const {
        if (!open) return -1;
        const auto items = visibleItems();
        const float top = listY + 3;
        if (ev.x < listX + 3 || ev.x >= listX + 3 + listW || ev.y < top) return -1;
        const int row = (int)((ev.y - top) / rowH);
        return row >= 0 && row < (int)items.size() ? row : -1;
    }

    void callback(const char* name, std::vector<VMValue> args) {
        TorqueScript* ts = ScriptEngine::exists() ? ScriptEngine::instance().ts() : nullptr;
        if (ts && ctl) ts->callObjectMethod(ctl->name, name, args);
    }

    void itemSelected(int menuIndex, const BarItem& item) {
        if (!item.enabled || menuIndex < 0) return;
        const BarMenu& menu = menus[(size_t)menuIndex];
        callback("onMenuItemSelect", {VMValue(menu.id), VMValue(menu.text), VMValue(item.id), VMValue(item.text)});
    }

    // GuiMenuBar::onAction: the menu under the mouse opens.
    void onAction() {
        if (mouseDownMenu < 0) return;
        const BarMenu menu = menus[(size_t)mouseDownMenu];
        callback("onMenuSelect", {VMValue(menu.id), VMValue(menu.text)});
        if (mouseDownMenu < 0 || mouseDownMenu >= (int)menus.size()) return;
        const auto items = visibleItems();
        if (items.empty()) { mouseDownMenu = -1; return; }
        float tw = 0, aw = 0;
        for (const BarItem* item : items) {
            tw = std::max(tw, textWidth(item->text));
            aw = std::max(aw, item->accelerator.empty() ? 0.0f : textWidth(item->accelerator));
        }
        const float bitmapW = 12;   // the check mark's column
        textW = tw;
        listW = tw + aw + bitmapW * 2 + 2 + 4;
        rowH = fontHeight() + 3;
        float cx = 0, cy = 0;
        GuiShared::canvasPosition(*ctl, cx, cy);
        listX = cx + menus[(size_t)mouseDownMenu].boundsX;
        listY = cy + 1 + (ctl->extentY - 2) + 2;
        selectedRow = -1;
        open = true;
        GuiShared::mouseLock(ctl);
    }

    // GuiMenuBar::closeMenu: the selected row's item is chosen.
    void closeMenu() {
        const int row = selectedRow;
        const int menuIndex = mouseDownMenu;
        const auto items = visibleItems();
        open = false;
        selectedRow = -1;
        if (ctl) GuiShared::mouseUnlock(ctl);
        mouseDownMenu = -1;
        if (row >= 0 && row < (int)items.size()) {
            const BarItem item = *items[(size_t)row];
            if (item.text != "-") itemSelected(menuIndex, item);
        }
    }

    void onMouseDown(GuiControl& c, const GuiEvent& ev) override {
        ctl = &c;
        if (open) {
            // GuiMenuTextListCtrl / GuiMenuBackgroundCtrl.
            selectedRow = rowAt(ev);
            const auto items = visibleItems();
            if (selectedRow >= 0 && !items[(size_t)selectedRow]->enabled) selectedRow = -1;
            const int hit = hitMenu(ev);
            if (selectedRow < 0 && hit >= 0 && hit != mouseDownMenu) {
                closeMenu();
                mouseDownMenu = mouseOverMenu = hit;
                onAction();
                return;
            }
            closeMenu();
            return;
        }
        mouseDownMenu = mouseOverMenu = hitMenu(ev);
        onAction();
    }

    void onMouseUp(GuiControl& c, const GuiEvent& ev) override {
        ctl = &c;
        // A drag from the bar released over an item chooses it.
        if (open) {
            const int row = rowAt(ev);
            if (row >= 0) {
                const auto items = visibleItems();
                selectedRow = items[(size_t)row]->enabled ? row : -1;
                closeMenu();
            }
        }
    }

    void track(const GuiEvent& ev) {
        const int hit = hitMenu(ev);
        if (open) {
            // checkMenuMouseMove: another menu on the bar takes over.
            if (hit >= 0 && hit != mouseDownMenu) {
                selectedRow = -1;
                closeMenu();
                mouseOverMenu = mouseDownMenu = hit;
                onAction();
                return;
            }
            const int row = rowAt(ev);
            const auto items = visibleItems();
            selectedRow = row >= 0 && items[(size_t)row]->enabled && items[(size_t)row]->text != "-" ? row : -1;
            return;
        }
        mouseOverMenu = hit;
    }
    void onMouseMove(GuiControl& c, const GuiEvent& ev) override { ctl = &c; track(ev); }
    void onMouseDragged(GuiControl& c, const GuiEvent& ev) override { ctl = &c; track(ev); }
    void onMouseLeave(GuiControl& c, const GuiEvent&) override {
        ctl = &c;
        if (!open) mouseOverMenu = -1;
    }
    void onSleep(GuiControl& c) override {
        ctl = &c;
        if (open) { selectedRow = -1; closeMenu(); }
    }

    void onRender(GuiControl& c, float x, float y) override {
        ctl = &c;
        const std::string& profile = c.profileName;
        if (profileFlag(profile, "opaque"))
            rectFill(x, y, x + c.extentX, y + c.extentY, profileColor(profile, "fillColor", {0.75f, 0.75f, 0.75f, 1}));
        Font* f = font();
        const ColorF fontColor = GuiShared::profileFontColor(profile, 0);
        for (size_t i = 0; i < menus.size(); ++i) {
            const BarMenu& m = menus[i];
            if (!m.visible) continue;
            const float bx = x + m.boundsX, by = y + 1, bw = m.boundsW, bh = c.extentY - 2;
            if ((int)i == mouseDownMenu) bevel(bx, by, bw, bh, false);
            else if ((int)i == mouseOverMenu && mouseDownMenu < 0) bevel(bx, by, bw, bh, true);
            if (f) f->render(m.text.c_str(), bx + 6, by + (bh - (f->charHeight - 2)) * 0.5f, fontColor);
        }
        if (open) {
            // Drawn with the canvas's top-most layer (the menu's dialog).
            GuiMenuBarBehavior* self = this;
            GuiShared::deferOverlay([self, profile] { self->renderList(profile); });
        }
    }

    void renderList(const std::string& profile) {
        const auto items = visibleItems();
        if (items.empty()) return;
        Font* f = font();
        const float w = listW + 6, h = rowH * (float)items.size() + 6;
        rectFill(listX, listY, listX + w, listY + h, profileColor(profile, "fillColor", {0.75f, 0.75f, 0.75f, 1}));
        bevel(listX, listY, w, h, true);
        const ColorF text = GuiShared::profileFontColor(profile, 0);
        const ColorF textHL = GuiShared::profileFontColor(profile, 1);
        const ColorF textNA = GuiShared::profileFontColor(profile, 2);
        const ColorF fillHL = profileColor(profile, "fillColorHL", {0, 0, 0.375f, 1});
        const float bitmapW = 12;
        for (size_t row = 0; row < items.size(); ++row) {
            const BarItem& item = *items[row];
            const float rx = listX + 3, ry = listY + 3 + rowH * (float)row;
            if (item.text == "-") {
                const float my = ry + rowH * 0.5f;
                rectFill(rx, my, rx + listW, my + 1, {0.5f, 0.5f, 0.5f, 1});
                rectFill(rx, my + 1, rx + listW, my + 2, {1, 1, 1, 1});
                continue;
            }
            const bool selected = (int)row == selectedRow;
            if (selected) rectFill(rx, ry, rx + listW, ry + rowH, fillHL);
            const ColorF& color = !item.enabled ? textNA : selected ? textHL : text;
            if (item.bitmapIndex == 0) {
                // The check mark.
                const float cx = rx + 2, cy = ry + rowH * 0.5f;
                for (int i = 0; i < 3; ++i) rectFill(cx + i, cy + i - 1, cx + i + 2, cy + i + 1, color);
                for (int i = 0; i < 5; ++i) rectFill(cx + 3 + i, cy + 1 - i, cx + 5 + i, cy + 3 - i, color);
            }
            if (!f) continue;
            f->render(item.text.c_str(), rx + bitmapW + 1, ry + 1, color);
            if (!item.accelerator.empty())
                f->render(item.accelerator.c_str(), rx + bitmapW + 1 + textW + 4, ry + 1, color);
        }
    }

    // GuiMenuBar::acceleratorKeyPress.
    bool accelerator(const std::string& key, bool ctrl, bool shift, bool alt) {
        for (size_t m = 0; m < menus.size(); ++m) {
            if (!menus[m].visible) continue;
            for (const BarItem& item : menus[m].items) {
                if (item.accelerator.empty()) continue;
                std::istringstream in(lower(item.accelerator));
                std::vector<std::string> words;
                for (std::string w; in >> w;) words.push_back(w);
                if (words.empty()) continue;
                bool wantCtrl = false, wantShift = false, wantAlt = false;
                for (size_t i = 0; i + 1 < words.size(); ++i) {
                    if (words[i] == "ctrl" || words[i] == "control") wantCtrl = true;
                    else if (words[i] == "shift") wantShift = true;
                    else if (words[i] == "alt") wantAlt = true;
                }
                if (words.back() != lower(key) || wantCtrl != ctrl || wantShift != shift || wantAlt != alt) continue;
                const BarMenu menu = menus[m];
                const BarItem chosen = item;
                callback("onMenuSelect", {VMValue(menu.id), VMValue(menu.text)});
                if (chosen.visible) itemSelected((int)m, chosen);
                return true;
            }
        }
        return false;
    }
};

std::vector<std::weak_ptr<GuiMenuBarBehavior>>& liveBars() {
    static std::vector<std::weak_ptr<GuiMenuBarBehavior>> bars;
    return bars;
}

// The bar's state lives on its script object until the control (and its
// behavior) exists; natives find it through the renderer's control.
GuiMenuBarBehavior* barOf(const std::vector<VMValue>& args) {
    if (args.empty() || !Engine::instance().hasGuiRenderer()) return nullptr;
    GuiControl* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
    if (!ctl) {
        Engine::instance().guiRenderer().refresh();
        ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
    }
    if (!ctl) return nullptr;
    if (!ctl->behavior) ctl->behavior = GuiBehaviors::create("GuiMenuBar");
    auto* bar = dynamic_cast<GuiMenuBarBehavior*>(ctl->behavior.get());
    if (bar) bar->ctl = ctl;
    return bar;
}

std::string arg(const std::vector<VMValue>& a, size_t i) { return i < a.size() ? a[i].toString() : std::string(); }

bool truthy(const std::string& v) {
    return strcasecmp(v.c_str(), "true") == 0 || atoi(v.c_str()) != 0;
}

} // namespace

namespace GuiMenuBars {

bool acceleratorKey(const std::string& key, bool ctrl, bool shift, bool alt) {
    auto& bars = liveBars();
    bars.erase(std::remove_if(bars.begin(), bars.end(), [](const auto& w) { return w.expired(); }), bars.end());
    for (const auto& weak : bars) {
        auto bar = weak.lock();
        if (!bar || !bar->awake || !bar->ctl || !bar->ctl->visible) continue;
        if (bar->accelerator(key, ctrl, shift, alt)) return true;
    }
    return false;
}

bool menuOpen() {
    for (const auto& weak : liveBars())
        if (auto bar = weak.lock(); bar && bar->open) return true;
    return false;
}

void closeMenus() {
    for (const auto& weak : liveBars())
        if (auto bar = weak.lock(); bar && bar->open) { bar->selectedRow = -1; bar->closeMenu(); }
}

void registerNatives(TorqueScript& ts) {
    GuiBehaviors::registerClass("GuiMenuBar", [] {
        auto bar = std::make_shared<GuiMenuBarBehavior>();
        liveBars().push_back(bar);
        return bar;
    });
    using Args = std::vector<VMValue>;
    auto err = [](const char* fmt, const std::string& a) { Console::instance().printf(LogLevel::Error, fmt, a.c_str()); };
    ts.registerNative("GuiMenuBar::clearMenus", [](const Args& a) -> VMValue {
        if (auto* bar = barOf(a)) { bar->menus.clear(); bar->dirty = true; }
        return VMValue("");
    });
    ts.registerNative("GuiMenuBar::addMenu", [err](const Args& a) -> VMValue {
        const std::string text = arg(a, 1);
        if (!text.empty() && isdigit((unsigned char)text[0])) {
            Console::instance().printf(LogLevel::Error,
                "Cannot add menu %s (id = %s).  First character of a menu's text cannot be a digit.",
                text.c_str(), arg(a, 2).c_str());
            return VMValue("");
        }
        (void)err;
        if (auto* bar = barOf(a)) {
            BarMenu m;
            m.text = text;
            m.id = atoi(arg(a, 2).c_str());
            bar->menus.push_back(std::move(m));
            bar->dirty = true;
        }
        return VMValue("");
    });
    ts.registerNative("GuiMenuBar::addMenuItem", [err](const Args& a) -> VMValue {
        const std::string text = arg(a, 2);
        if (!text.empty() && isdigit((unsigned char)text[0])) {
            Console::instance().printf(LogLevel::Error,
                "Cannot add menu item %s (id = %s).  First character of a menu item's text cannot be a digit.",
                text.c_str(), arg(a, 3).c_str());
            return VMValue("");
        }
        auto* bar = barOf(a);
        if (!bar) return VMValue("");
        BarMenu* menu = bar->findMenu(arg(a, 1));
        if (!menu) { err("Cannot find menu %s for addMenuItem.", arg(a, 1)); return VMValue(""); }
        BarItem item;
        item.text = text;
        item.id = atoi(arg(a, 3).c_str());
        item.accelerator = arg(a, 4);
        item.checkGroup = a.size() > 5 ? atoi(arg(a, 5).c_str()) : -1;
        menu->items.push_back(std::move(item));
        return VMValue("");
    });
    // The item setters: (menu, item, value).
    auto itemSetter = [err](const char* name, auto apply) {
        return [err, name, apply](const Args& a) -> VMValue {
            auto* bar = barOf(a);
            if (!bar) return VMValue("");
            BarMenu* menu = bar->findMenu(arg(a, 1));
            if (!menu) { err((std::string("Cannot find menu %s for ") + name + ".").c_str(), arg(a, 1)); return VMValue(""); }
            BarItem* item = GuiMenuBarBehavior::findItem(*menu, arg(a, 2));
            if (!item) { err((std::string("Cannot find menu item %s for ") + name + ".").c_str(), arg(a, 2)); return VMValue(""); }
            apply(*bar, *menu, *item, arg(a, 3));
            return VMValue("");
        };
    };
    ts.registerNative("GuiMenuBar::setMenuItemEnable", itemSetter("setMenuItemEnable",
        [](GuiMenuBarBehavior&, BarMenu&, BarItem& item, const std::string& v) { item.enabled = truthy(v); }));
    ts.registerNative("GuiMenuBar::setMenuItemChecked", itemSetter("setMenuItemChecked",
        [](GuiMenuBarBehavior&, BarMenu& menu, BarItem& item, const std::string& v) {
            const bool checked = truthy(v);
            if (checked && item.checkGroup != -1)
                for (BarItem& other : menu.items)
                    if (other.checkGroup == item.checkGroup && other.bitmapIndex == 0) other.bitmapIndex = -1;
            item.bitmapIndex = checked ? 0 : -1;
        }));
    ts.registerNative("GuiMenuBar::setMenuItemText", itemSetter("setMenuItemText",
        [](GuiMenuBarBehavior&, BarMenu&, BarItem& item, const std::string& v) {
            if (!v.empty() && isdigit((unsigned char)v[0])) {
                Console::instance().printf(LogLevel::Error,
                    "Cannot name menu item %s to %s.  First character of a menu item's text cannot be a digit.",
                    item.text.c_str(), v.c_str());
                return;
            }
            item.text = v;
        }));
    ts.registerNative("GuiMenuBar::setMenuItemVisible", itemSetter("setMenuItemVisible",
        [](GuiMenuBarBehavior&, BarMenu&, BarItem& item, const std::string& v) { item.visible = truthy(v); }));
    ts.registerNative("GuiMenuBar::setMenuItemBitmap", itemSetter("setMenuItemBitmap",
        [](GuiMenuBarBehavior&, BarMenu&, BarItem& item, const std::string& v) { item.bitmapIndex = atoi(v.c_str()); }));
    ts.registerNative("GuiMenuBar::removeMenuItem", [err](const Args& a) -> VMValue {
        auto* bar = barOf(a);
        if (!bar) return VMValue("");
        BarMenu* menu = bar->findMenu(arg(a, 1));
        if (!menu) { err("Cannot find menu %s for removeMenuItem.", arg(a, 1)); return VMValue(""); }
        BarItem* item = GuiMenuBarBehavior::findItem(*menu, arg(a, 2));
        if (!item) { err("Cannot find menu item %s for removeMenuItem.", arg(a, 2)); return VMValue(""); }
        menu->items.erase(menu->items.begin() + (item - menu->items.data()));
        return VMValue("");
    });
    ts.registerNative("GuiMenuBar::clearMenuItems", [err](const Args& a) -> VMValue {
        auto* bar = barOf(a);
        if (!bar) return VMValue("");
        BarMenu* menu = bar->findMenu(arg(a, 1));
        if (!menu) { err("Cannot find menu %s for clearMenuItems.", arg(a, 1)); return VMValue(""); }
        menu->items.clear();
        return VMValue("");
    });
    ts.registerNative("GuiMenuBar::removeMenu", [err](const Args& a) -> VMValue {
        auto* bar = barOf(a);
        if (!bar) return VMValue("");
        BarMenu* menu = bar->findMenu(arg(a, 1));
        if (!menu) { err("Cannot find menu %s for removeMenu.", arg(a, 1)); return VMValue(""); }
        bar->menus.erase(bar->menus.begin() + (menu - bar->menus.data()));
        bar->dirty = true;
        return VMValue("");
    });
    ts.registerNative("GuiMenuBar::setMenuText", [err](const Args& a) -> VMValue {
        const std::string text = arg(a, 2);
        if (!text.empty() && isdigit((unsigned char)text[0])) {
            Console::instance().printf(LogLevel::Error,
                "Cannot name menu %s to %s.  First character of a menu's text cannot be a digit.",
                arg(a, 1).c_str(), text.c_str());
            return VMValue("");
        }
        auto* bar = barOf(a);
        if (!bar) return VMValue("");
        BarMenu* menu = bar->findMenu(arg(a, 1));
        if (!menu) { err("Cannot find menu %s for setMenuText.", arg(a, 1)); return VMValue(""); }
        menu->text = text;
        bar->dirty = true;
        return VMValue("");
    });
    ts.registerNative("GuiMenuBar::setMenuVisible", [err](const Args& a) -> VMValue {
        auto* bar = barOf(a);
        if (!bar) return VMValue("");
        BarMenu* menu = bar->findMenu(arg(a, 1));
        if (!menu) { err("Cannot find menu %s for setMenuVisible.", arg(a, 1)); return VMValue(""); }
        menu->visible = truthy(arg(a, 2));
        bar->dirty = true;
        return VMValue("");
    });
}

} // namespace GuiMenuBars
