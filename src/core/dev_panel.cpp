#include "core/hook_options.h"
#include "platform/paths.h"
#include "platform/process.h"
#include "postfx/postfx_runtime.h"
#include "core/dev_panel.h"
#include "render/world_post.h"
#include "render/modern_canopy.h"
#include "core/config.h"
#include "core/console.h"
#include "core/engine.h"
#include "core/frame_telemetry.h"
#include "core/timer.h"
#include "render/renderer.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "script/remote_debug.h"
#include "core/t2_version.h"
#include "game/eye_candy.h"
#include "won/cd_key.h"
#include "won/won_irc.h"
#include "won/won_runtime.h"
#include "vision/vision_service.h"
#include "vision/gl_stream.h"
#include <GL/glew.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string_view>
#include <functional>
#include <cerrno>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
constexpr int ScancodeLCtrl = 224, ScancodeRCtrl = 228, ScancodeLAlt = 226, ScancodeRAlt = 230;
constexpr int ScancodeV = 25;

// Dark theme.
struct Col { float r, g, b, a; };
constexpr Col kBg{0.110f, 0.118f, 0.137f, 1};
constexpr Col kPane{0.137f, 0.145f, 0.169f, 1};
constexpr Col kField{0.082f, 0.090f, 0.106f, 1};
constexpr Col kBorder{0.255f, 0.275f, 0.325f, 1};
constexpr Col kAccent{0.231f, 0.510f, 0.875f, 1};
constexpr Col kText{0.870f, 0.886f, 0.918f, 1};
constexpr Col kDim{0.553f, 0.580f, 0.643f, 1};
constexpr Col kHover{0.196f, 0.216f, 0.267f, 1};
constexpr Col kSelect{0.165f, 0.349f, 0.608f, 1};
constexpr Col kButton{0.220f, 0.243f, 0.302f, 1};
constexpr Col kButtonDown{0.165f, 0.184f, 0.231f, 1};

bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
}

uint32_t DevPanel::idOf(const char* s) {
    uint32_t h = 2166136261u;
    for (; *s; ++s) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h ? h : 1;
}

// ─── Primitives ──────────────────────────────────────────────────────────────

void DevPanel::fill(const Rect& a, float cr, float cg, float cb, float ca) {
    r->drawRectFill({a.x, a.y, 0}, {a.x + a.w, a.y + a.h, 0}, {cr, cg, cb, ca});
}

void DevPanel::outline(const Rect& a, float cr, float cg, float cb, float ca) {
    fill({a.x, a.y, a.w, 1}, cr, cg, cb, ca);
    fill({a.x, a.y + a.h - 1, a.w, 1}, cr, cg, cb, ca);
    fill({a.x, a.y, 1, a.h}, cr, cg, cb, ca);
    fill({a.x + a.w - 1, a.y, 1, a.h}, cr, cg, cb, ca);
}

float DevPanel::textWidth(Font* f, const std::string& s, float scale) {
    return f && !s.empty() ? f->measure(s.c_str(), scale).x : 0.0f;
}

void DevPanel::text(Font* f, const std::string& s, float x, float y, float cr, float cg, float cb, float ca,
                    float scale) {
    if (f && !s.empty()) f->render(s.c_str(), std::floor(x), std::floor(y), {cr, cg, cb, ca}, scale, true);
}

std::string DevPanel::fit(Font* f, const std::string& s, float maxW, float scale) {
    if (textWidth(f, s, scale) <= maxW) return s;
    std::string t = s;
    while (t.size() > 1 && textWidth(f, t + "...", scale) > maxW) t.pop_back();
    return t + "...";
}

void DevPanel::applyClip(const Rect& a) {
    glEnable(GL_SCISSOR_TEST);
    const int left = (int)std::floor(a.x * pxScale), right = (int)std::ceil(a.right() * pxScale);
    const int top = (int)std::floor(a.y * pxScale), bottom = (int)std::ceil(a.bottom() * pxScale);
    glScissor(left, winPxH - bottom, std::max(right - left, 0), std::max(bottom - top, 0));
}

void DevPanel::clipBegin(const Rect& a) {
    r->flushSpriteBatch();
    Rect clipped = a;
    if (!clipStack.empty()) {
        const auto& parent = clipStack.back();
        clipped.x = std::max(a.x, parent.x);
        clipped.y = std::max(a.y, parent.y);
        clipped.w = std::max(0.0f, std::min(a.right(), parent.right()) - clipped.x);
        clipped.h = std::max(0.0f, std::min(a.bottom(), parent.bottom()) - clipped.y);
    }
    clipStack.push_back(clipped);
    applyClip(clipped);
}

void DevPanel::clipEnd() {
    r->flushSpriteBatch();
    if (!clipStack.empty()) clipStack.pop_back();
    if (clipStack.empty()) glDisable(GL_SCISSOR_TEST);
    else applyClip(clipStack.back());
}

bool DevPanel::pointerIn(const Rect& a) const {
    return a.contains(in.mx, in.my) && (clipStack.empty() || clipStack.back().contains(in.mx, in.my));
}

void DevPanel::help(const Rect& a, const char* message) {
    if (pointerIn(a) && !in.down) hoverHelp = message;
}

void DevPanel::drawHelp(float width, float height) {
    if (hoverHelp.empty()) return;
    constexpr float inset = 7, margin = 4;
    const float maxLine = std::max(1.0f, std::min(420.0f, width - 2 * (inset + margin)));
    std::istringstream words(hoverHelp);
    std::vector<std::string> lines;
    std::string line, word;
    float longest = 0.0f;
    auto add = [&] {
        longest = std::max(longest, textWidth(ui, line));
        lines.push_back(std::move(line));
        line.clear();
    };
    while (words >> word) {
        auto candidate = line.empty() ? word : line + " " + word;
        if (!line.empty() && textWidth(ui, candidate) > maxLine) add();
        line = line.empty() ? fit(ui, word, maxLine) : std::move(candidate);
    }
    if (!line.empty()) add();
    if (lines.empty()) return;
    const float lineH = ui->charHeight + 3;
    const float w = longest + inset * 2, h = lineH * lines.size() + inset * 2;
    const float x = std::clamp(in.mx + 14, margin, std::max(margin, width - w - margin));
    const float below = in.my + 18;
    const float y = std::clamp(below + h + margin <= height ? below : in.my - h - 8,
                               margin, std::max(margin, height - h - margin));
    fill({x, y, w, h}, kBg.r, kBg.g, kBg.b);
    outline({x, y, w, h}, kDim.r, kDim.g, kDim.b);
    for (size_t i = 0; i < lines.size(); ++i)
        text(ui, lines[i], x + inset, y + inset + i * lineH, kText.r, kText.g, kText.b);
}

bool DevPanel::keyPressed(int scancode) const {
    return std::find(in.keys.begin(), in.keys.end(), scancode) != in.keys.end();
}

// ─── Widgets ─────────────────────────────────────────────────────────────────

bool DevPanel::button(const Rect& a, const char* label, bool enabled) {
    const uint32_t id = idOf(label) ^ (uint32_t)(a.x * 7.0f + a.y * 13.0f);
    const bool inside = pointerIn(a);
    if (enabled && inside && in.pressed) activeId = id;
    const bool held = activeId == id && in.down && inside;
    bool clicked = false;
    if (activeId == id && in.released) {
        clicked = enabled && inside;
        activeId = 0;
    }
    const Col c = !enabled ? kPane : held ? kButtonDown : (inside && enabled) ? kHover : kButton;
    fill(a, c.r, c.g, c.b);
    outline(a, kBorder.r, kBorder.g, kBorder.b);
    const float tw = textWidth(ui, label);
    const Col t = enabled ? kText : kDim;
    text(ui, label, a.x + (a.w - tw) * 0.5f, a.y + (a.h - ui->charHeight) * 0.5f, t.r, t.g, t.b);
    return clicked;
}

bool DevPanel::checkbox(const Rect& a, const char* label, bool& value) {
    const uint32_t id = idOf(label) ^ (uint32_t)(a.x * 7.0f + a.y * 13.0f);
    const bool inside = pointerIn(a);
    if (inside && in.pressed) activeId = id;
    bool toggled = false;
    if (activeId == id && in.released) {
        if (inside) { value = !value; toggled = true; }
        activeId = 0;
    }
    const float box = std::floor(ui->charHeight * 0.95f);
    const Rect b{a.x, a.y + (a.h - box) * 0.5f, box, box};
    fill(b, value ? kAccent.r : kField.r, value ? kAccent.g : kField.g, value ? kAccent.b : kField.b);
    outline(b, inside ? kAccent.r : kBorder.r, inside ? kAccent.g : kBorder.g, inside ? kAccent.b : kBorder.b);
    if (value) {
        // Check mark: a short stroke down then a long stroke up.
        const float u = box / 14.0f;
        auto dot = [&](float px, float py) { fill({b.x + std::floor(px * u), b.y + std::floor(py * u), std::max(1.0f, std::ceil(1.6f * u)), std::max(1.0f, std::ceil(1.6f * u))}, 1, 1, 1); };
        for (int i = 0; i < 4; ++i) dot(3 + i, 7 + i);
        for (int i = 0; i < 7; ++i) dot(6 + i, 10 - i);
    }
    text(ui, label, a.x + box + 8, a.y + (a.h - ui->charHeight) * 0.5f, kText.r, kText.g, kText.b);
    return toggled;
}

bool DevPanel::slider(const Rect& a, const char* idText, float& value, float minimum, float maximum, float step) {
    const uint32_t id = idOf(idText);
    const bool inside = pointerIn(a);
    if (inside && in.pressed) activeId = id;
    bool changed = false;
    if (activeId == id) {
        if (in.down) {
            const float t = std::clamp((in.mx - a.x) / std::max(a.w, 1.0f), 0.0f, 1.0f);
            float v = minimum + t * (maximum - minimum);
            if (step > 0.0f) v = std::round((v - minimum) / step) * step + minimum;
            v = std::clamp(v, minimum, maximum);
            if (v != value) { value = v; changed = true; }
        } else {
            activeId = 0;
        }
    }
    const float range = maximum - minimum;
    const float t = range > 0.0f ? std::clamp((value - minimum) / range, 0.0f, 1.0f) : 0.0f;
    const Rect track{a.x, a.y + a.h * 0.5f - 3, a.w, 6};
    fill(track, kField.r, kField.g, kField.b);
    outline(track, kBorder.r, kBorder.g, kBorder.b);
    fill({track.x, track.y, track.w * t, track.h}, kAccent.r, kAccent.g, kAccent.b, 0.7f);
    const bool hot = inside || activeId == id;
    fill({a.x + t * (a.w - 8), a.y + 2, 8, a.h - 4}, hot ? kAccent.r : kDim.r, hot ? kAccent.g : kDim.g,
         hot ? kAccent.b : kDim.b);
    return changed;
}

bool DevPanel::radio(const Rect& a, const char* label, int& value, int me) {
    const uint32_t id = idOf(label) ^ (uint32_t)(a.x * 7.0f + a.y * 13.0f);
    const bool inside = pointerIn(a);
    if (inside && in.pressed) activeId = id;
    bool picked = false;
    if (activeId == id && in.released) {
        if (inside && value != me) { value = me; picked = true; }
        activeId = 0;
    }
    const float d = std::floor(ui->charHeight * 0.95f);
    const float cx = a.x + d * 0.5f, cy = a.y + a.h * 0.5f;
    auto disc = [&](float rad, const Col& c) {
        for (float y = -rad; y <= rad; y += 1.0f) {
            const float half = std::sqrt(std::max(0.0f, rad * rad - y * y));
            fill({cx - half, cy + y, half * 2.0f, 1.0f}, c.r, c.g, c.b);
        }
    };
    const bool on = value == me;
    disc(d * 0.5f, inside || on ? kAccent : kBorder);
    disc(d * 0.5f - 1.5f, kField);
    if (on) disc(d * 0.5f - 4.0f, kAccent);
    text(ui, label, a.x + d + 8, a.y + (a.h - ui->charHeight) * 0.5f, kText.r, kText.g, kText.b);
    return picked;
}

int DevPanel::tabBar(const Rect& a, const std::vector<std::string>& names, int active) {
    fill(a, kBg.r, kBg.g, kBg.b);
    fill({a.x, a.bottom() - 1, a.w, 1}, kBorder.r, kBorder.g, kBorder.b);
    float x = a.x + 4;
    int result = active;
    float naturalWidth = 0.0f;
    for (const auto& name : names) naturalWidth += textWidth(uiBold, name) + 24;
    const float available = std::max(0.0f, a.w - 4 - 2 * (float)names.size());
    const float scale = naturalWidth > 0.0f ? std::min(1.0f, available / naturalWidth) : 1.0f;
    for (size_t i = 0; i < names.size(); ++i) {
        const float tw = (textWidth(uiBold, names[i]) + 24) * scale;
        const Rect t{x, a.y + 3, tw, a.h - 3};
        const bool inside = pointerIn(t);
        const bool on = (int)i == active;
        const Col bg = on ? kPane : inside ? kHover : kBg;
        fill(t, bg.r, bg.g, bg.b);
        if (on) {
            fill({t.x, t.y, t.w, 2}, kAccent.r, kAccent.g, kAccent.b);
            fill({t.x, t.bottom() - 1, t.w, 1}, kPane.r, kPane.g, kPane.b);
        }
        const Col tc = on ? kText : kDim;
        const std::string label = fit(uiBold, names[i], std::max(0.0f, tw - 6));
        text(uiBold, label, t.x + (tw - textWidth(uiBold, label)) * 0.5f,
             t.y + (t.h - uiBold->charHeight) * 0.5f + 1, tc.r, tc.g, tc.b);
        if (names[i] == "Settings")
            help(t, "Pause closes the Developer Panel. Hold Alt in game to use the pointer here.");
        if (inside && in.pressed) result = (int)i;
        x += tw + 2;
    }
    return result;
}

void DevPanel::group(const Rect& a, const char* title) {
    outline(a, kBorder.r, kBorder.g, kBorder.b, 0.8f);
    const float tw = textWidth(uiBold, title) + 10;
    fill({a.x + 8, a.y - 1, tw, 3}, kPane.r, kPane.g, kPane.b);
    text(uiBold, title, a.x + 13, a.y - uiBold->charHeight * 0.5f, kAccent.r, kAccent.g, kAccent.b);
}

bool DevPanel::textField(const Rect& a, const char* idText, std::string& value, const char* hint, bool masked, bool rightAligned) {
    const uint32_t id = idOf(idText);
    const bool inside = pointerIn(a);
    bool entered = false;
    auto textX = [&] {
        if (!rightAligned) return a.x + 6;
        const float tw = textWidth(ui, masked ? std::string(value.size(), '*') : value);
        return std::max(a.x + 6, a.right() - 6 - tw);
    };
    const float ty = a.y + (a.h - ui->charHeight) * 0.5f;
    if (in.pressed && inside) {
        pressClaimed = true;
        if (focusId != id) { focusId = id; Engine::instance().platform().startTextInput(); }
        // Put the caret at the click.
        caret = (int)value.size();
        for (size_t i = 0; i <= value.size(); ++i) {
            if (textX() + textWidth(ui, masked ? std::string(i, '*') : value.substr(0, i)) >= in.mx) { caret = (int)i; break; }
        }
        caretTime = in.time;
    }
    const bool focused = focusId == id;
    if (focused) {
        caret = std::clamp(caret, 0, (int)value.size());
        for (char c : in.text) {
            if (c >= 0x20 && c <= 0x7e && value.size() < 1000) { value.insert(value.begin() + caret, c); ++caret; }
        }
        if (!in.text.empty()) caretTime = in.time;
        for (int key : in.keys) {
            caretTime = in.time;
            if (key == SCANCODE_BACKSPACE && caret > 0) { value.erase(caret - 1, 1); --caret; }
            else if (key == SCANCODE_DELETE && caret < (int)value.size()) value.erase(caret, 1);
            else if (key == SCANCODE_LEFT) caret = std::max(0, caret - 1);
            else if (key == SCANCODE_RIGHT) caret = std::min((int)value.size(), caret + 1);
            else if (key == SCANCODE_HOME) caret = 0;
            else if (key == SCANCODE_END) caret = (int)value.size();
            else if (key == SCANCODE_RETURN) entered = true;
            else if (key == SCANCODE_ESCAPE) focusId = 0;
            else if (key == ScancodeV && in.ctrl) {
                if (char* clip = SDL_GetClipboardText()) {
                    for (const char* p = clip; *p; ++p)
                        if (*p >= 0x20 && *p <= 0x7e) { value.insert(value.begin() + caret, *p); ++caret; }
                    SDL_free(clip);
                }
            }
        }
    }
    fill(a, kField.r, kField.g, kField.b);
    outline(a, focused ? kAccent.r : inside ? kDim.r : kBorder.r, focused ? kAccent.g : inside ? kDim.g : kBorder.g,
            focused ? kAccent.b : inside ? kDim.b : kBorder.b);
    clipBegin({a.x + 1, a.y + 1, a.w - 2, a.h - 2});
    const float tx = textX();
    if (value.empty() && !focused) text(ui, hint, tx, ty, kDim.r, kDim.g, kDim.b, 0.8f);
    // Keep the caret in view for long values.
    const auto display = masked ? std::string(value.size(), '*') : value;
    float scrollX = 0;
    if (focused) {
        const float cw = textWidth(ui, display.substr(0, caret));
        scrollX = std::max(0.0f, cw - (a.w - 16));
    }
    text(ui, display, tx - scrollX, ty, kText.r, kText.g, kText.b);
    if (focused && std::fmod(in.time - caretTime, 1.0) < 0.6) {
        const float cx = tx - scrollX + textWidth(ui, display.substr(0, caret));
        fill({std::floor(cx), a.y + 4, 1, a.h - 8}, kText.r, kText.g, kText.b);
    }
    clipEnd();
    return entered;
}

void DevPanel::scrollBar(const Rect& track, float total, float visible, float& offset, const char* idText) {
    const float maxOff = std::max(0.0f, total - visible);
    offset = std::clamp(offset, 0.0f, maxOff);
    const uint32_t id = idOf(idText);
    if (maxOff <= 0 || track.h <= 0) {
        if (dragBar == id) dragBar = 0;
        return;
    }
    const Rect tr{track.right() - 10, track.y, 10, track.h};
    const float thumbH = std::min(track.h, std::max(28.0f, track.h * visible / total));
    const float travel = std::max(1.0f, track.h - thumbH);
    float thumbY = track.y + travel * offset / maxOff;
    if (in.pressed && pointerIn(tr)) {
        if (in.my >= thumbY && in.my < thumbY + thumbH) {
            dragBar = id;
            dragOffset = in.my - thumbY;
        } else {
            offset = std::clamp((in.my - thumbH * 0.5f - track.y) / travel * maxOff, 0.0f, maxOff);
            dragBar = id;
            dragOffset = thumbH * 0.5f;
        }
    }
    if (dragBar == id) {
        if (in.down) offset = std::clamp((in.my - dragOffset - track.y) / travel * maxOff, 0.0f, maxOff);
        else dragBar = 0;
    }
    thumbY = track.y + travel * offset / maxOff;
    fill(tr, kField.r, kField.g, kField.b, 0.6f);
    const bool hot = dragBar == id || Rect{tr.x, thumbY, tr.w, thumbH}.contains(in.mx, in.my);
    fill({tr.x + 2, thumbY, tr.w - 4, thumbH}, hot ? kAccent.r : kDim.r, hot ? kAccent.g : kDim.g,
         hot ? kAccent.b : kDim.b, hot ? 0.9f : 0.55f);
}

void DevPanel::keyValueRow(const Rect& a, const std::string& key, const std::string& value, bool stripe,
                           float keyW) {
    if (stripe) fill(a, 1, 1, 1, 0.025f);
    const float ty = a.y + (a.h - ui->charHeight) * 0.5f;
    text(ui, fit(ui, key, keyW - 12), a.x + 8, ty, kDim.r, kDim.g, kDim.b);
    text(ui, fit(ui, value, a.w - keyW - 12), a.x + keyW, ty, kText.r, kText.g, kText.b);
}

// ─── Object tree ─────────────────────────────────────────────────────────────

void DevPanel::buildTree() {
    auto& scr = Engine::instance().script();
    if (treeRevision != scr.objectTreeRevision) {
        treeRevision = scr.objectTreeRevision;
        treeDirty = true;
    }
    if (!treeDirty) return;
    treeChildren.clear();
    treeRoots.clear();
    treeMembers.clear();
    std::vector<std::string> allNames;
    for (auto& kv : scr.objects)
        if (kv.second && !kv.second->name.empty()) allNames.push_back(kv.first);
    // SimGroup membership is stored as __childN object ids.
    for (auto& kv : scr.objects) {
        if (!kv.second || kv.second->className != "SimGroup") continue;
        auto countIt = kv.second->internals.find("__childCount");
        if (countIt == kv.second->internals.end()) continue;
        const int childCount = std::max(0, countIt->second.toInt());
        for (int i = 0; i < childCount; ++i) {
            auto childIt = kv.second->internals.find("__child" + std::to_string(i));
            if (childIt == kv.second->internals.end()) continue;
            const std::string childKey = childIt->second.toString();
            if (!scr.objects.count(childKey)) continue;
            auto& children = treeChildren[kv.first];
            if (std::find(children.begin(), children.end(), childKey) == children.end()) children.push_back(childKey);
            treeMembers.insert(childKey);
        }
    }
    // GUI controls point at their parent.
    for (auto& kv : scr.objects) {
        if (!kv.second) continue;
        auto it = kv.second->internals.find("parent");
        if (it != kv.second->internals.end() && !it->second.toString().empty()) {
            const std::string parentName = it->second.toString();
            auto parent = scr.objects.find(parentName);
            if (parent != scr.objects.end() && parent->second) {
                auto& children = treeChildren[parentName];
                if (std::find(children.begin(), children.end(), kv.first) == children.end()) children.push_back(kv.first);
                treeMembers.insert(kv.first);
            }
        } else if (!treeMembers.count(kv.first) &&
                   (kv.second->className == "SimGroup" || kv.second->className.find("Sim") == 0)) {
            treeRoots.push_back(kv.first);
        }
    }
    // Any named object that is nobody's child is a root.
    for (auto& n : allNames) {
        auto it = scr.objects.find(n);
        if (it == scr.objects.end() || !it->second) continue;
        bool hasParent = false;
        auto pit = it->second->internals.find("parent");
        if (pit != it->second->internals.end() && !pit->second.toString().empty()) {
            auto parent = scr.objects.find(pit->second.toString());
            hasParent = parent != scr.objects.end() && parent->second;
        }
        if (!hasParent && !treeMembers.count(n) && std::find(treeRoots.begin(), treeRoots.end(), n) == treeRoots.end())
            treeRoots.push_back(n);
    }
    treeDirty = false;
}

void DevPanel::layoutRows() {
    auto& scr = Engine::instance().script();
    rows.clear();
    auto label = [&](ScriptObject* o) { return o->name + " " + o->className; };
    if (!treeFilter.empty()) {
        // A filter flattens the tree to the matching objects.
        std::string needle = treeFilter;
        std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
        std::vector<std::string> hits;
        for (auto& kv : scr.objects) {
            if (!kv.second) continue;
            std::string hay = label(kv.second);
            std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
            if (hay.find(needle) != std::string::npos) hits.push_back(kv.first);
        }
        std::sort(hits.begin(), hits.end());
        if (hits.size() > 2000) hits.resize(2000);
        for (auto& h : hits) rows.push_back({h, 0, false, false});
        return;
    }
    std::function<void(const std::string&, int)> add = [&](const std::string& key, int depth) {
        if (depth > 12) return;
        auto it = scr.objects.find(key);
        if (it == scr.objects.end() || !it->second) return;
        auto kids = treeChildren.find(key);
        const bool hasKids = kids != treeChildren.end() && !kids->second.empty();
        const bool open = hasKids && expanded.count(key);
        rows.push_back({key, depth, hasKids, open});
        if (open) for (auto& child : kids->second) add(child, depth + 1);
    };
    std::vector<std::string> roots = treeRoots;
    std::sort(roots.begin(), roots.end());
    for (auto& root : roots) add(root, 0);
}

// ─── Tabs ────────────────────────────────────────────────────────────────────

void DevPanel::drawObjectsTab(const Rect& area) {
    buildTree();
    layoutRows();
    auto& scr = Engine::instance().script();
    const float fieldH = rowH + 2;
    textField({area.x + pad, area.y + pad, area.w - pad * 2, fieldH}, "tree-filter", treeFilter, "Filter objects");
    const Rect list{area.x + pad, area.y + pad * 2 + fieldH, area.w - pad * 2, area.h - pad * 3 - fieldH};
    fill(list, kField.r, kField.g, kField.b);
    outline(list, kBorder.r, kBorder.g, kBorder.b);
    const float total = rows.size() * rowH;
    if (in.wheel && list.contains(in.mx, in.my)) treeScroll -= in.wheel * rowH * 3;
    scrollBar(list, total, list.h, treeScroll, "tree-scroll");
    const int first = std::max(0, (int)(treeScroll / rowH));
    clipBegin({list.x + 1, list.y + 1, list.w - 2, list.h - 2});
    static std::string lastClickKey;
    static double lastClickTime = 0;
    for (int i = first; i < (int)rows.size(); ++i) {
        const TreeRow& row = rows[i];
        const float y = list.y + i * rowH - treeScroll;
        if (y > list.bottom()) break;
        auto it = scr.objects.find(row.key);
        if (it == scr.objects.end() || !it->second) continue;
        ScriptObject* obj = it->second;
        const Rect line{list.x + 1, y, list.w - 12, rowH};
        const bool hot = line.contains(in.mx, in.my) && list.contains(in.mx, in.my);
        if (row.key == selected) fill(line, kSelect.r, kSelect.g, kSelect.b);
        else if (hot) fill(line, kHover.r, kHover.g, kHover.b);
        const float indent = 8 + row.depth * 16.0f;
        const float ty = y + (rowH - ui->charHeight) * 0.5f;
        const Rect arrow{list.x + indent - 2, y, 16, rowH};
        if (row.hasKids) {
            // Disclosure triangle: pointing down when open, right when closed.
            const float cx = arrow.x + 8, cy = y + rowH * 0.5f;
            for (int k = 0; k < 5; ++k) {
                const float len = 9.0f - 2.0f * k;
                if (row.open) fill({cx - len * 0.5f, cy - 2 + k, len, 1}, kText.r, kText.g, kText.b, 0.9f);
                else fill({cx - 2 + k, cy - len * 0.5f, 1, len}, kText.r, kText.g, kText.b, 0.9f);
            }
        }
        const std::string name = obj->name.empty() ? "<unnamed>" : obj->name;
        const float nx = list.x + indent + 16;
        text(ui, fit(ui, name, list.w - indent - 30), nx, ty, kText.r, kText.g, kText.b);
        if (!obj->className.empty()) {
            const float nw = textWidth(ui, name) + 8;
            if (nx + nw < list.right() - 24)
                text(ui, fit(ui, obj->className, list.right() - 24 - nx - nw), nx + nw, ty, kDim.r, kDim.g, kDim.b);
        }
        if (in.pressed && hot) {
            if (row.hasKids && arrow.contains(in.mx, in.my)) {
                if (expanded.count(row.key)) expanded.erase(row.key); else expanded.insert(row.key);
            } else {
                selected = row.key;
                bottomTab = 1;
                inspectScroll = 0;
                if (lastClickKey == row.key && in.time - lastClickTime < 0.35 && row.hasKids) {
                    if (expanded.count(row.key)) expanded.erase(row.key); else expanded.insert(row.key);
                }
                lastClickKey = row.key;
                lastClickTime = in.time;
            }
        }
    }
    clipEnd();
}

void DevPanel::drawSessionTab(const Rect& area) {
    const float fieldH = rowH + 2;
    float y = area.y + pad * 2;
    // Launch
    const float buttonH = rowH + 4;
    const float launchH = (pad + 4) + 2 * (fieldH + pad) + buttonH + pad;
    group({area.x + pad, y, area.w - pad * 2, launchH}, "Launch");
    float iy = y + pad + 4;
    const float labelW = std::max(textWidth(ui, "Init script"), textWidth(ui, "Arguments")) + 12;
    const float fx = area.x + pad * 2 + labelW, fw = area.w - pad * 4 - labelW;
    if (focusId != idOf("init-path")) initPath = Console::instance().getStringVariable("initScript", "");
    text(ui, "Init script", area.x + pad * 2, iy + (fieldH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
    const bool enter = textField({fx, iy, fw, fieldH}, "init-path", initPath, "scripts/startup.cs");
    iy += fieldH + pad;
    if (focusId != idOf("init-args") && hooks.cmdArgs) argsText = *hooks.cmdArgs;
    text(ui, "Arguments", area.x + pad * 2, iy + (fieldH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
    textField({fx, iy, fw, fieldH}, "init-args", argsText, "launch arguments");
    if (hooks.cmdArgs && focusId == idOf("init-args")) *hooks.cmdArgs = argsText;
    iy += fieldH + pad;
    help({fx, iy, 96, buttonH}, "Run the selected initialization script with these arguments.");
    const bool launch = button({fx, iy, 96, buttonH}, "Launch", !initPath.empty());
    if (launch || (enter && focusId == idOf("init-path"))) {
        Console::instance().setVariable("initScript", initPath.c_str());
        if (hooks.launchScript) hooks.launchScript(initPath);
    }
    y += launchH + pad * 2;

    // Status
    const Stats& s = stats;
    std::vector<std::pair<std::string, std::string>> items;
    char buf[96];
    snprintf(buf, sizeof(buf), "%d  (%.1f ms)", s.fps, s.frameMs);
    items.push_back({"Frame rate", buf});
    items.push_back({"GUI dialogs", std::to_string(s.guiDialogs)});
    items.push_back({"Game state", std::to_string(s.gameState)});
    items.push_back({"Demo", s.demoPlaying ? "playing" : "idle"});
    if (s.demoPlaying) {
        snprintf(buf, sizeof(buf), "%d / %d", s.demoBlocksDone, s.demoBlocksTotal);
        items.push_back({"Demo blocks", buf});
    }
    if (!s.protocol.empty()) items.push_back({"Protocol", s.protocol});
    if (!s.mission.empty()) items.push_back({"Mission", s.mission});
    items.push_back({"Data dir", Console::instance().getStringVariable("dataDir", ".")});
    const float statusH = pad * 2 + items.size() * rowH;
    group({area.x + pad, y, area.w - pad * 2, statusH}, "Status");
    float ry = y + pad;
    const float keyW = std::min(120.0f, area.w * 0.35f);
    bool stripe = false;
    for (auto& kv : items) {
        keyValueRow({area.x + pad + 1, ry, area.w - pad * 2 - 2, rowH}, kv.first, kv.second, stripe, keyW);
        ry += rowH;
        stripe = !stripe;
    }
}

// ─── Vision tab ──────────────────────────────────────────────────────────────

void DevPanel::drawVisionTab(const Rect& area) {
    auto& svc = Vision::Service::instance();
    auto& options = HookOptions::instance();
    const float total = pad * 17 + rowH * (21 + !svc.lastError().empty() + svc.hasFrame()) + 12;
    if (in.wheel && pointerIn(area)) visionScroll -= in.wheel * rowH * 3;
    scrollBar(area, total, area.h, visionScroll, "vision-scroll");
    const float gx = area.x + pad, gw = area.w - pad * 2 - (total > area.h ? 12 : 0);
    float y = area.y + pad * 2 - visionScroll;
    const float fieldH = rowH + 2;

    // Serving
    {
        const float h = pad * 2 + rowH * 5 + 4;
        group({gx, y, gw, h}, "Torch Vision");
        const float rx = gx + pad, rw = gw - pad * 2;
        float ry = y + pad + 2;
        bool on = options.getBool("vision.enable");
        if (checkbox({rx, ry, rw, rowH}, "Serve the Vision page and publish this session", on))
            applyHookOption("vision.enable", on ? "1" : "0");
        ry += rowH;
        bool all = options.getBool("vision.bind_all");
        help({rx, ry, rw, rowH}, "Allow connections from other machines. By default Vision listens on this machine only.");
        if (checkbox({rx, ry, rw, rowH}, "Allow remote access", all))
            applyHookOption("vision.bind_all", all ? "1" : "0");
        ry += rowH;
        const float labelW = textWidth(ui, "Port") + 12;
        text(ui, "Port", rx, ry + (fieldH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
        if (focusId != idOf("vision-port")) visionPort = options.get("vision.port");
        if (textField({rx + labelW, ry, 90, fieldH}, "vision-port", visionPort, "28998") && !visionPort.empty())
            applyHookOption("vision.port", visionPort);
        ry += fieldH + 2;
        const std::string url = svc.url();
        const float bw = 120;
        if (button({rx, ry, bw, rowH + 2}, "Open Vision", svc.running()))
            SDL_OpenURL(url.c_str());
        if (button({rx + bw + 6, ry, bw, rowH + 2}, "Copy address", svc.running()) && hooks.copyText) hooks.copyText(url);
        y += h + pad;
    }

    // View chooser
    {
        const float h = pad * 2 + rowH * 4;
        group({gx, y, gw, h}, "In-window view");
        const float rx = gx + pad, rw = gw - pad * 2;
        float ry = y + pad + 2;
        const std::string current = svc.view();
        int mode = current == "canvas" ? 1 : 0;
        const int before = mode;
        radio({rx, ry, rw, rowH}, "Game canvas", mode, 0);
        ry += rowH;
        help({rx, ry, rw, rowH}, "Show Vision in this window and the game canvas in the browser.");
        radio({rx, ry, rw, rowH}, "Vision", mode, 1);
        if (mode != before) applyHookOption("vision.view", mode ? "canvas" : "off");
        y += h + pad;
    }

    // Browser permissions are independent of which surface is in the window.
    {
        const float h = pad * 2 + rowH * 5 + 4;
        group({gx, y, gw, h}, "Game in browser");
        const float rx = gx + pad, rw = gw - pad * 2;
        float ry = y + pad + 2;
        const std::string value = svc.playMode();
        int mode = value == "off" ? 0 : value == "control" ? 2 : 1;
        const int before = mode;
        radio({rx, ry, rw, rowH}, "Off", mode, 0); ry += rowH;
        radio({rx, ry, rw, rowH}, "Watch only", mode, 1); ry += rowH;
        radio({rx, ry, rw, rowH}, "Allow browser play", mode, 2); ry += rowH;
        if (mode != before) applyHookOption("vision.play", mode == 0 ? "off" : mode == 2 ? "control" : "view");
        const float bw = std::min(118.0f, (rw - 6) * 0.5f);
        if (button({rx, ry, bw, rowH + 2}, "Watch game", svc.running() && mode != 0))
            SDL_OpenURL(svc.playUrl().c_str());
        if (button({rx + bw + 6, ry, bw, rowH + 2}, "Play game", svc.running() && mode == 2))
            SDL_OpenURL(svc.playUrl(true).c_str());
        y += h + pad;
    }

    {
        const float h = pad * 2 + rowH * 2 + 4;
        group({gx, y, gw, h}, "Browser settings");
        const float rx = gx + pad, rw = gw - pad * 2;
        float ry = y + pad;
        const float label = 90;
        text(ui, "Assets", rx, ry + 4, kDim.r, kDim.g, kDim.b);
        if (focusId != idOf("vision-root")) visionRoot = options.get("vision.web_root");
        help({rx, ry, rw, rowH}, "Folder containing the Vision page. Leave blank for bundled assets. Press Enter to apply.");
        if (textField({rx + label, ry, rw - label, rowH}, "vision-root", visionRoot, "Bundled"))
            applyHookOption("vision.web_root", visionRoot);
        ry += rowH;
        text(ui, "Game token", rx, ry + 4, kDim.r, kDim.g, kDim.b);
        if (focusId != idOf("vision-token")) visionToken = options.get("vision.token");
        help({rx, ry, rw, rowH}, "Optional game access token. If remote access is enabled, a blank token is generated automatically. Press Enter to apply.");
        if (textField({rx + label, ry, rw - label, rowH}, "vision-token", visionToken, "Optional", true))
            applyHookOption("vision.token", visionToken);
        y += h + pad;
    }

    // Status
    {
        std::vector<std::pair<std::string, std::string>> items;
        items.push_back({"State", svc.running() ? "serving" : svc.enabled() ? (svc.lastError().empty() ? "starting" : "failed") : "off"});
        if (!svc.lastError().empty()) items.push_back({"Error", svc.lastError()});
        items.push_back({"Address", svc.running() ? svc.url() : "-"});
        items.push_back({"Browsers", std::to_string(svc.clients())});
        items.push_back({"Source", svc.hasFrame() ? svc.frame().map + (svc.frame().replay ? "  (recording)" : "  (live)") : "none: join a server or play a demo"});
        if (svc.hasFrame()) items.push_back({"Players", std::to_string(svc.frame().players.size())});
        items.push_back({"Page files", svc.hasWebRoot() ? svc.webRoot() : "not found (hook.vision.web_root)"});
        const float h = pad * 2 + rowH * (float)items.size();
        group({gx, y, gw, h}, "Status");
        float ry = y + pad;
        bool stripe = false;
        const float keyW = std::min(100.0f, area.w * 0.3f);
        for (auto& kv : items) {
            keyValueRow({gx + 1, ry, gw - 2, rowH}, kv.first, kv.second, stripe, keyW);
            ry += rowH;
            stripe = !stripe;
        }
    }
}

void DevPanel::applyHookOption(const std::string& key, const std::string& value) {
    auto& options = HookOptions::instance();
    if (!options.set(key, value)) return;
    if (key == "postfx.enabled")
        PostFx::Runtime::instance().setEnabled(options.getBool(key));
    if (key == "postfx.shader_path" || key == "postfx.texture_path" || key == "postfx.preset_path") {
        const std::string base = std::string(Console::instance().getStringVariable("outputDir", "")) + "/reshade-shaders";
        const auto pick = [&](const char* name, const std::string& fallback) {
            const auto value = options.get(name);
            return value.empty() ? fallback : value;
        };
        auto& fx = PostFx::Runtime::instance();
        fx.setPaths(pick("postfx.shader_path", base + "/Shaders"),
                    pick("postfx.texture_path", base + "/Textures"),
                    pick("postfx.preset_path", base + "/Presets"));
        if (fx.hasPreset()) fx.reload();
    }
    if (key == "postfx.preset" && !options.get(key).empty()) PostFx::Runtime::instance().loadPreset(options.get(key));
    if (hooks.saveConfig) hooks.saveConfig("hook." + key, options.get(key));
}

void DevPanel::drawEffectsTab(const Rect& area) {
    auto& fx = PostFx::Runtime::instance();
    if (in.wheel && area.contains(in.mx, in.my)) effectsScroll -= in.wheel * rowH * 3;
    const float gx = area.x + pad, gw = area.w - pad * 2 - 12;
    float y = area.y + pad * 2 - effectsScroll;
    const float top = y;

    auto& options = HookOptions::instance();
    {
        const float h = pad * 2 + rowH * 4;
        group({gx, y, gw, h}, "ReShade files and folders");
        constexpr const char* labels[] = {"Preset file", "Shaders", "Textures", "Presets"};
        constexpr const char* keys[] = {"postfx.preset", "postfx.shader_path", "postfx.texture_path", "postfx.preset_path"};
        float ry = y + pad;
        for (int i = 0; i < 4; ++i, ry += rowH) {
            const float rx = gx + pad, nameWidth = 88;
            text(ui, labels[i], rx, ry + 4, kDim.r, kDim.g, kDim.b);
            if (focusId != idOf(keys[i])) effectPaths[i] = options.get(keys[i]);
            help({rx, ry, gw - 2 * pad, rowH}, i == 0
                 ? "Preset name or file path. Press Enter to load, or clear it and press Enter to unload."
                 : "Folder path. Leave blank to use the default, and press Enter to apply.");
            if (textField({rx + nameWidth, ry, gw - 2 * pad - nameWidth, rowH},
                          keys[i], effectPaths[i], i == 0 ? "None" : "Default")) {
                if (i == 0 && effectPaths[i].empty()) fx.unload();
                applyHookOption(keys[i], effectPaths[i]);
            }
        }
        y += h + pad;
    }
    if (!fx.available()) {
        const float h = pad * 2 + rowH * 2;
        group({gx, y, gw, h}, "Post-processing effects");
        text(ui, "Unavailable: ReShade effects need OpenGL 4.3.", gx + pad, y + pad + 2, kDim.r, kDim.g, kDim.b);
        scrollBar(area, y - top + h + pad * 3, area.h, effectsScroll, "fx-scroll");
        return;
    }
    const auto presets = fx.listPresets();
    const auto techniques = fx.techniques();
    const auto uniforms = fx.uniforms();
    const std::string current = fx.presetName();
    const std::string currentName = current.empty() ? "(none)" : current.substr(current.find_last_of('/') + 1);

    // Preset controls.
    {
        const float h = pad * 2 + rowH * 6 + 4;
        group({gx, y, gw, h}, "Preset");
        float ry = y + pad;
        const float rx = gx + pad, rw = gw - pad * 2;
        bool on = options.getBool("postfx.enabled");
        if (checkbox({rx, ry, rw, rowH}, "Apply effects", on)) applyHookOption("postfx.enabled", on ? "1" : "0");
        ry += rowH;
        // One-click cel-shade look: installs the bundled effect and preset on first use.
        {
            const bool celLoaded = currentName == "Torch-Cel.ini";
            bool cel = celLoaded && options.getBool("postfx.enabled");
            help({rx, ry, rw, rowH}, "Load the bundled Torch Cel preset. This affects your client only.");
            if (checkbox({rx, ry, rw, rowH}, "Cel-shade look", cel)) {
                if (cel) {
                    if (fx.installBundled("Torch-Cel.ini") && fx.loadPreset("Torch-Cel.ini")) {
                        applyHookOption("postfx.preset", "Torch-Cel.ini");
                        applyHookOption("postfx.enabled", "1");
                    }
                } else if (celLoaded) {
                    fx.unload();
                    applyHookOption("postfx.preset", "");
                }
            }
        }
        ry += rowH;
        keyValueRow({rx, ry, rw, rowH}, "Loaded", currentName, false, 90);
        ry += rowH;
        if (GLS::Stream::get().recordingFrame())
            text(ui, "Effects paused while game is streamed.", rx, ry + 4, kDim.r, kDim.g, kDim.b);
        ry += rowH;
        const float bw = 110;
        if (button({rx, ry, bw, rowH}, "Reload effects", fx.hasPreset())) fx.reload();
        if (button({rx + bw + 6, ry, 70, rowH}, "Save", fx.hasPreset())) fx.savePreset(current);
        if (button({rx + bw + 82, ry, 70, rowH}, "Unload", fx.hasPreset())) {
            fx.unload();
            applyHookOption("postfx.preset", "");
        }
        ry += rowH + 4;
        text(ui, "Save as", rx, ry + (rowH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
        const float labelW = 64, saveW = 70;
        const bool entered = textField({rx + labelW, ry, rw - labelW - saveW - 6, rowH}, "fx-save-name", fxSaveName, "preset name");
        const bool clicked = button({rx + rw - saveW, ry, saveW, rowH}, "Save as", !fxSaveName.empty());
        if ((entered || clicked) && !fxSaveName.empty()) {
            std::string name = fxSaveName;
            if (name.size() < 4 || name.substr(name.size() - 4) != ".ini") name += ".ini";
            if (fx.savePreset(name)) {
                applyHookOption("postfx.preset", name);
                fxSaveName.clear();
            }
        }
        y += h + pad;
    }

    // Presets found in the presets folder.
    {
        const size_t rows = std::max<size_t>(presets.size(), 1);
        group({gx, y, gw, pad * 2 + rowH * (float)rows}, "Presets");
        float ry = y + pad;
        if (presets.empty()) {
            text(ui, ("No .ini files in " + fx.presetDirectory()).c_str(), gx + pad, ry + (rowH - ui->charHeight) * 0.5f,
                 kDim.r, kDim.g, kDim.b);
        }
        for (const auto& name : presets) {
            const bool active = !current.empty() && current.size() >= name.size() &&
                                current.compare(current.size() - name.size(), name.size(), name) == 0;
            if (button({gx + pad, ry, gw - pad * 2, rowH - 2}, ((active ? "> " : "   ") + name).c_str())) {
                if (fx.loadPreset(name)) applyHookOption("postfx.preset", name);
            }
            ry += rowH;
        }
        y += pad * 2 + rowH * (float)rows + pad;
    }

    // Techniques of the loaded effect files.
    if (!techniques.empty()) {
        group({gx, y, gw, pad * 2 + rowH * (float)techniques.size()}, "Techniques");
        float ry = y + pad;
        for (const auto& t : techniques) {
            bool on = t.enabled;
            if (checkbox({gx + pad, ry, gw - pad * 2, rowH}, (t.name + "  (" + t.effect + ")").c_str(), on))
                fx.setTechniqueEnabled(t.name, on);
            ry += rowH;
        }
        y += pad * 2 + rowH * (float)techniques.size() + pad;
    }

    // Uniforms, grouped by effect file; one row per component.
    if (!uniforms.empty()) {
        float rows = 0;
        std::string lastEffect;
        for (const auto& u : uniforms) {
            if (u.effect != lastEffect) { rows += 1; lastEffect = u.effect; }
            rows += u.isBool ? 1 : (float)u.components;
        }
        group({gx, y, gw, pad * 2 + rowH * rows}, "Settings");
        float ry = y + pad;
        lastEffect.clear();
        for (const auto& u : uniforms) {
            if (u.effect != lastEffect) {
                text(ui, u.effect.c_str(), gx + pad, ry + (rowH - ui->charHeight) * 0.5f, kAccent.r, kAccent.g, kAccent.b);
                ry += rowH;
                lastEffect = u.effect;
            }
            const float rx = gx + pad, rw = gw - pad * 2;
            if (u.isBool) {
                bool on = u.value[0] != 0.0f;
                if (checkbox({rx, ry, rw, rowH}, u.label.c_str(), on)) {
                    float v = on ? 1.0f : 0.0f;
                    fx.setUniform(u.effect, u.name, &v, 1);
                }
                ry += rowH;
                continue;
            }
            static const char* kComponent[4] = {".x", ".y", ".z", ".w"};
            const float lo = u.minimum, hi = u.maximum > u.minimum ? u.maximum : u.minimum + 1.0f;
            const float step = u.isInt ? 1.0f : u.step;
            for (int c = 0; c < u.components; ++c, ry += rowH) {
                std::string label = u.label + (u.components > 1 ? kComponent[c] : "");
                const float labelW = std::min(200.0f, rw * 0.38f), valueW = 60;
                text(ui, fit(ui, label, labelW - 8), rx, ry + (rowH - ui->charHeight) * 0.5f, kText.r, kText.g, kText.b);
                float v = u.value[c];
                if (slider({rx + labelW, ry, rw - labelW - valueW, rowH}, (u.effect + "/" + u.name + kComponent[c]).c_str(),
                           v, lo, hi, step)) {
                    float next[4] = {u.value[0], u.value[1], u.value[2], u.value[3]};
                    next[c] = v;
                    fx.setUniform(u.effect, u.name, next, u.components);
                }
                char value[32];
                snprintf(value, sizeof(value), "%.3g", u.value[c]);
                text(ui, value, rx + rw - valueW + 6, ry + (rowH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
            }
        }
        y += pad * 2 + rowH * rows + pad;
    }
    // Effect files in the shaders folder that can be added to the chain.
    {
        const auto available = fx.availableEffects();
        if (!available.empty()) {
            group({gx, y, gw, pad * 2 + rowH * (float)available.size()}, "Effect files");
            float ry = y + pad;
            for (const auto& [file, loaded] : available) {
                const float btnW = 60;
                text(ui, fit(ui, file, gw - pad * 2 - btnW - 8), gx + pad, ry + (rowH - ui->charHeight) * 0.5f,
                     loaded ? kText.r : kDim.r, loaded ? kText.g : kDim.g, loaded ? kText.b : kDim.b);
                if (button({gx + gw - pad - btnW, ry, btnW, rowH - 2}, loaded ? "Loaded" : "Add", !loaded))
                    fx.addEffect(file);
                ry += rowH;
            }
            y += pad * 2 + rowH * (float)available.size() + pad;
        }
    }

    scrollBar({area.x, area.y, area.w, area.h}, y - top + pad, area.h, effectsScroll, "fx-scroll");
}

void DevPanel::drawSettingsTab(const Rect& area) {
    static const auto groups = [] {
        using Rows = std::vector<const HookOptionInfo*>;
        std::vector<std::pair<std::string_view, Rows>> result;
        for (const auto& info : HookOptions::table()) {
            const std::string_view key(info.key);
            if (key.starts_with("vision.") || key.starts_with("postfx.") ||
                key.starts_with("render.view_screen")) continue;
            if (result.empty() || result.back().first != info.group)
                result.emplace_back(info.group, Rows{});
            result.back().second.push_back(&info);
        }
        return result;
    }();
    const auto sectionAdvance = [this](size_t rows) { return pad * 4 + rowH * (float)rows; };
    float total = pad * 3 + sectionAdvance(3) * 2 + sectionAdvance(5);
    for (const auto& [groupName, rows] : groups)
        total += sectionAdvance(rows.size());
    if (in.wheel && pointerIn(area)) settingsScroll -= in.wheel * rowH * 3;
    // Resolve the wheel and thumb position before drawing or hit-testing rows.
    scrollBar(area, total, area.h, settingsScroll, "settings-scroll");
    float y = area.y + pad * 2 - settingsScroll;
    const float groupW = area.w - pad * 2 - (total > area.h ? 12 : 0);
    // Display
    group({area.x + pad, y, groupW, pad * 2 + rowH * 3}, "Display");
    float ry = y + pad;
    auto& renderer = Engine::instance().renderer();
    if (hooks.showMinimap) checkbox({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Show minimap", *hooks.showMinimap);
    ry += rowH;
    bool vsync = renderer.config().vsync;
    if (checkbox({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Vertical sync", vsync))
        Console::instance().execute(vsync ? "setVerticalSync(1);" : "setVerticalSync(0);");
    ry += rowH;
    bool timing = FrameTelemetry::get().enabled();
    if (checkbox({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Frame timing log", timing))
        Console::instance().execute(timing ? "frametiming(\"on\");" : "frametiming(\"off\");");
    y += sectionAdvance(3);
    // All-player wireframes and the observed player's monitor are independent.
    {
        auto& options = HookOptions::instance();
        group({area.x + pad, y, groupW, pad * 2 + rowH * 5}, "Third-person HUD monitor");
        const float x = area.x + pad * 2, w = groupW - pad * 2;
        float oy = y + pad;
        for (const auto& [key, label] : {
                std::pair{"render.view_screens", "Wireframes for visible players"},
                std::pair{"render.view_screen_picture", "Full HUD for the observed player"},
                std::pair{"render.view_screen_lines", "Draw the monitor frame and aim lines"}}) {
            bool on = options.getBool(key);
            if (checkbox({x, oy, w, rowH}, label, on)) applyHookOption(key, on ? "1" : "0");
            oy += rowH;
        }
        for (const auto& [key, label] : {
                std::pair{"render.view_screen_width", "Monitor width"},
                std::pair{"render.view_screen_distance", "From player's camera"}}) {
            if (const auto* info = HookOptions::find(key)) {
                float value = options.getFloat(key);
                const float labelW = w * 0.47f, valueW = 53;
                text(ui, fit(ui, label, labelW - 7), x, oy + 4, kText.r, kText.g, kText.b);
                if (slider({x + labelW, oy, w - labelW - valueW, rowH}, key,
                           value, info->minimum, info->maximum, 0.25f))
                    applyHookOption(key, std::to_string(value));
                char units[24];
                snprintf(units, sizeof(units), "%.3g m", value);
                text(ui, units, x + w - valueW + 5, oy + 4, kDim.r, kDim.g, kDim.b);
            }
            oy += rowH;
        }
        y += sectionAdvance(5);
    }
    // Hook options (same keys as t2launch's Hook tab), grouped as there.
    {
        auto& options = HookOptions::instance();
        for (const auto& [groupName, rows] : groups) {
            const size_t rowCount = rows.size();
            const float h = pad * 2 + rowH * (float)rowCount;
            group({area.x + pad, y, groupW, h}, groupName.data());
            float oy = y + pad;
            for (const HookOptionInfo* option : rows) {
                const HookOptionInfo& info = *option;
                const Rect row{area.x + pad * 2, oy, groupW - pad * 2, rowH};
                if (info.type == HookOptionInfo::Bool) {
                    const bool cull = std::string_view(info.key) == "render.object_cull";
                    if (cull) help(row, "Skip off-screen static shapes. Experimental performance option.");
                    bool on = options.getBool(info.key);
                    if (checkbox(row, cull ? "Skip off-screen static shapes" : info.label, on))
                        applyHookOption(info.key, on ? "1" : "0");
                } else {
                    // Path options are edited in torch.cfg (hook.<key>); show the current value.
                    const std::string v = options.get(info.key);
                    keyValueRow(row, info.label, v.empty() ? "(none)" : v, false, std::min(220.0f, row.w * 0.45f));
                }
                oy += rowH;
            }
            y += sectionAdvance(rowCount);
        }
    }
    // Panel text size
    group({area.x + pad, y, groupW, pad * 2 + rowH * 3}, "Panel text size");
    ry = y + pad;
    radio({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Automatic", uiSizeMode, 0);
    ry += rowH;
    radio({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Small", uiSizeMode, 1);
    ry += rowH;
    radio({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Large", uiSizeMode, 2);
}

void DevPanel::drawMapGeniusTab(const Rect& area) {
    static float scroll = 0.0f;
    constexpr const char* revision = "5078235411d1e85b015407b9ac4ae8027e629e36";
    constexpr const char* repository = "https://github.com/exogen/t2-mapper";
    constexpr const char* commit = "https://github.com/exogen/t2-mapper/commit/5078235411d1e85b015407b9ac4ae8027e629e36";
    constexpr size_t rows =
#ifdef TORCH_HAVE_KTX2
        44;
#else
        43;
#endif
    const float headerH = pad * 2 + rowH * 3;
    const float contentH = pad * 4 + rowH * (float)rows + headerH + pad;
    if (in.wheel && pointerIn(area)) scroll -= in.wheel * rowH * 3;
    scrollBar(area, contentH, area.h, scroll, "mapgenius-scroll");
    const float groupW = area.w - pad * 2 - (contentH > area.h ? 12 : 0);
    float y = area.y + pad - scroll;
    group({area.x + pad, y, groupW, headerH}, "Source");
    const float x = area.x + pad * 2, w = groupW - pad * 2;
    const Rect repositoryLink{x, y + pad, std::min(w, textWidth(ui, "MapGenius")), rowH};
    const uint32_t linkId = idOf("mapgenius-repository-link");
    const bool linkHovered = pointerIn(repositoryLink);
    if (linkHovered && in.pressed) activeId = linkId;
    if (activeId == linkId && in.released) {
        if (linkHovered) SDL_OpenURL(repository);
        activeId = 0;
    }
    text(ui, "MapGenius", x, y + pad + (rowH - ui->charHeight) * 0.5f,
         linkHovered ? kText.r : kAccent.r, linkHovered ? kText.g : kAccent.g,
         linkHovered ? kText.b : kAccent.b);
    fill({x, y + pad + rowH - 2, repositoryLink.w, 1}, kAccent.r, kAccent.g, kAccent.b);
    help(repositoryLink, "Open the MapGenius repository.");
    const std::string shortRevision = std::string("Commit ") + std::string(revision, 12);
    if (button({x, y + pad + rowH, std::min(w, 170.0f), rowH}, shortRevision.c_str())) SDL_OpenURL(commit);
    help({x, y + pad + rowH, std::min(w, 170.0f), rowH}, revision);
    if (button({x, y + pad + 2 * rowH, std::min(w, 112.0f), rowH}, "Copy commit") && hooks.copyText)
        hooks.copyText(revision);
    y += headerH + pad;
    group({area.x + pad, y, groupW, pad * 2 + rowH * (float)rows}, "MapGenius rendering");
    const float oy = y + pad;
    auto& renderer = Engine::instance().renderer();
                constexpr const char* pref = "$pref::skyRotationSpeed";
                constexpr const char* editId = "sky-rotation-speed";
                const Rect row{area.x + pad * 2, oy, groupW - pad * 2, rowH};
                auto* ts = Engine::instance().script().ts();
                const std::string current = ts ? ts->getGlobal(pref).toString() : std::string();
                const float speed = EyeCandy::skyRotationSpeed(current);
                if (speed != 0.0f) lastSkySpeed = speed;
                if (focusId != idOf(editId)) {
                    skySpeedInput = current.empty() ? "0" : current;
                    skySpeedInvalid = false;
                }
                const float fieldW = std::min(74.0f, row.w * 0.24f);
                const float fieldX = row.right() - fieldW;
                const float toggleW = std::min(textWidth(ui, "Rotate the sky") + ui->charHeight + 10, row.w - fieldW - 9);
                const float nameMax = std::max(0.0f, fieldX - (row.x + toggleW) - 10);
                if (nameMax >= 12.0f) {
                    const float nameScale = std::clamp(nameMax / textWidth(ui, pref), 0.72f, 1.0f);
                    const auto name = fit(ui, pref, nameMax, nameScale);
                    text(ui, name, fieldX - 5 - textWidth(ui, name, nameScale),
                         oy + (rowH - ui->charHeight * nameScale) * 0.5f, kDim.r, kDim.g, kDim.b, 1, nameScale);
                }
                bool on = speed != 0.0f;
                if (checkbox({row.x, oy, toggleW, rowH}, "Rotate the sky", on) && ts) {
                    ts->setGlobal(pref, VMValue(on ? lastSkySpeed : 0.0f));
                    skySpeedInput = ts->getGlobal(pref).toString();
                }
                if (textField({fieldX, oy + 1, fieldW, rowH - 2}, editId, skySpeedInput, "", false, true) && ts) {
                    float edited = 0.0f;
                    skySpeedInvalid = !EyeCandy::parseSkyRotationSpeed(skySpeedInput, edited);
                    if (!skySpeedInvalid) {
                        ts->setGlobal(pref, VMValue(edited));
                        focusId = 0;
                    }
                }
                help(row, skySpeedInvalid
                    ? "Invalid sky rotation speed. Enter a number from -20 to 20."
                    : "Sky rotation speed (radians/sec): $pref::skyRotationSpeed. Zero stops rotation; negative reverses it. Enter a value from -20 to 20. Saved on exit.");

                constexpr const char* lightingPref = "$pref::Torch::ModernLighting";
                bool modern = ts && ts->getGlobal(lightingPref).toBool();
                const Rect lightingRow{row.x, row.y + rowH, row.w, rowH};
                const float modernW = textWidth(ui, "Modern lighting") + ui->charHeight + 10;
                if (checkbox({lightingRow.x, lightingRow.y, modernW, rowH}, "Modern lighting", modern) && ts)
                    ts->setGlobal(lightingPref, VMValue((int32_t)modern));
                const char* mode = modern ? "Modern" : "Classic";
                text(ui, mode, lightingRow.right() - textWidth(ui, mode), lightingRow.y + 4,
                     kDim.r, kDim.g, kDim.b);
                help(lightingRow, "$pref::Torch::ModernLighting: opt-in sky and terrain lighting, optional terrain surface maps, and water reflections and shallows, and DIF lighting. Classic is the default. Saved on exit.");
                auto modifierOption = [&](float dy, const char* label, const char* key, const char* tip,
                                          bool defaultEnabled = false) {
                    const Rect bounds{row.x, row.y + rowH * dy, row.w, rowH};
                    const auto value = ts ? ts->getGlobal(key) : VMValue();
                    bool enabled = ts && (value.toString().empty() ? defaultEnabled : value.toBool());
                    if (checkbox(bounds, label, enabled) && ts)
                        ts->setGlobal(key, VMValue((int32_t)enabled));
                    help(bounds, tip);
                };
                modifierOption(2, "Shadowed fog", "$pref::Torch::ShadowedFog",
                    "Sample air lighting along the view ray from the sun shadow map. Fog range and density stay stock. Requires Modern lighting and dynamic shadows.", true);
                modifierOption(3, "Weather surfaces", "$pref::Torch::WeatherSurfaces",
                    "Master switch for modern rain and lightning. Requires Modern lighting. Saved on exit.", true);
                modifierOption(4, "Modern water", "$pref::Torch::ModernWater",
                    "Use modern reflections, shoreline shallows, and water effects. Requires Modern lighting. Saved on exit.", true);
                modifierOption(5, "Modern trees and plants", "$pref::Torch::ModernTrees",
                    "Use declared modern GLB tree assets and enable supported modern tree rendering. Requires Modern lighting; reload the map to refresh loaded shapes. Saved on exit.", true);
                modifierOption(6, "Modern rain", "$pref::Torch::ModernRain",
                    "Add wet highlights to terrain and outside-facing surfaces during rain. Requires Weather surfaces and Modern lighting. Saved on exit.", true);
                modifierOption(7, "Modern lightning", "$pref::Torch::ModernLightning",
                    "Add short lighting pulses from storms and lightning strikes. Requires Weather surfaces and Modern lighting. Saved on exit.", true);
                modifierOption(8, "Ground cover", "$pref::Torch::GroundCover",
                    "Adds grass tufts and small stones in offline maps and recordings. Render-only; disabled in live matches and the commander view. Requires Modern lighting.", true);
                modifierOption(9, "World post-processing", WorldPost::preference,
                    "Applies a small exposure lift, highlight rolloff and soft bloom to the world before the HUD and menus. Requires Modern lighting. Saved on exit.");
                modifierOption(10, "Modern tree canopies", ModernCanopy::preference,
                    "Adds wind sway and softer backlit leaves to supported stock lush trees. Offline maps and recordings only. Requires Modern lighting. Saved on exit.", true);
                struct TerrainSlider { const char* label; const char* key; float initial, minimum, maximum, step; const char* unit; };
                static constexpr TerrainSlider terrainSliders[] = {
                    {"Terrain normal strength", "$pref::Torch::TerrainNormalStrength", 1.0f, 0.0f, 2.0f, 0.05f, ""},
                    {"Terrain parallax strength", "$pref::Torch::TerrainParallaxStrength", 0.5f, 0.0f, 2.0f, 0.05f, ""},
                    {"Terrain close-up detail", "$pref::Torch::TerrainDetailStrength", 0.5f, 0.0f, 1.0f, 0.05f, ""},
                    {"Terrain detail relief", "$pref::Torch::TerrainCrackStrength", 0.5f, 0.0f, 2.0f, 0.05f, ""},
                    {"Terrain macro normal", "$pref::Torch::TerrainMacroNormalStrength", 1.0f, 0.0f, 2.0f, 0.05f, ""},
                    {"Macro normal tiling", "$pref::Torch::TerrainMacroNormalTiling", 4.0f, 0.25f, 16.0f, 0.25f, "x"},
                    {"Stock detail reach", "$pref::Torch::TerrainStockReach", 1.0f, 0.25f, 4.0f, 0.05f, "x"},
                    {"Stock fade start", "$pref::Torch::TerrainStockStart", 0.0f, 0.0f, 0.9f, 0.05f, "%"},
                    {"Relief reach", "$pref::Torch::TerrainReliefReach", 40.0f, 8.0f, 160.0f, 2.0f, "m"},
                    {"Relief fade start", "$pref::Torch::TerrainReliefStart", 0.25f, 0.0f, 0.9f, 0.05f, "%"},
                };
                auto* terrainTs = Engine::instance().script().ts();
                for (size_t i = 0; i < std::size(terrainSliders); ++i) {
                    const auto& setting = terrainSliders[i];
                    const Rect sliderRow{row.x, row.y + rowH * (11.0f + (float)i), row.w, rowH};
                    const auto stored = terrainTs ? terrainTs->getGlobal(setting.key) : VMValue();
                    float value = stored.toString().empty() ? setting.initial : stored.toFloat();
                    value = std::clamp(value, setting.minimum, setting.maximum);
                    const float labelW = sliderRow.w * 0.46f, valueW = 45.0f;
                    text(ui, fit(ui, setting.label, labelW - 7), sliderRow.x,
                         sliderRow.y + 4, kText.r, kText.g, kText.b);
                    if (slider({sliderRow.x + labelW, sliderRow.y,
                                sliderRow.w - labelW - valueW, rowH}, setting.key,
                               value, setting.minimum, setting.maximum, setting.step) && terrainTs)
                        terrainTs->setGlobal(setting.key, VMValue(value));
                    char valueText[16];
                    if (std::strcmp(setting.unit, "%") == 0)
                        snprintf(valueText, sizeof(valueText), "%.0f%%", value * 100.0f);
                    else if (std::strcmp(setting.unit, "m") == 0)
                        snprintf(valueText, sizeof(valueText), "%.0fm", value);
                    else if (std::strcmp(setting.unit, "x") == 0)
                        snprintf(valueText, sizeof(valueText), "%.2fx", value);
                    else
                        snprintf(valueText, sizeof(valueText), "%.2f", value);
                    text(ui, valueText, sliderRow.right() - valueW + 4, sliderRow.y + 4,
                         kDim.r, kDim.g, kDim.b);
                    help(sliderRow, "MapGenius terrain control. Values and defaults match its Graphics settings.");
                }
                const Rect webpRow{row.x, row.y + rowH * 21, row.w, rowH};
                const auto webpSetting = ts ? ts->getGlobal("$pref::Torch::LoadWebPTextures") : VMValue();
                const bool webpDefault = webpSetting.toString().empty();
                bool webp = ts && (webpDefault || webpSetting.toBool());
                if (checkbox(webpRow, "Load WebP textures", webp) && ts) {
                    ts->setGlobal("$pref::Torch::LoadWebPTextures", VMValue((int32_t)webp));
                    renderer.reloadTextureCache();
                }
                help(webpRow, "Prefer generated WebP texture companions when available. Enabled by default, matching t2-mapper. Cached textures reload now; reload the map to refresh terrain and material assets.");
#ifdef TORCH_HAVE_KTX2
                const Rect ktxRow{row.x, row.y + rowH * 22, row.w, rowH};
                const auto ktxSetting = ts ? ts->getGlobal("$pref::Torch::LoadKTX2Textures") : VMValue();
                bool ktx = ts && (ktxSetting.toString().empty() || ktxSetting.toBool());
                if (checkbox(ktxRow, "Load KTX2 textures", ktx) && ts) {
                    ts->setGlobal("$pref::Torch::LoadKTX2Textures", VMValue((int32_t)ktx));
                    renderer.reloadTextureCache();
                }
                help(ktxRow, "Prefer GPU-compressed KTX2 companions when available. Enabled by default, matching t2-mapper. Cached textures reload now; reload the map to refresh terrain and material assets.");
#endif
                struct LightingSlider { const char* label; const char* key; float initial, maximum; };
                static constexpr LightingSlider lightingSliders[] = {
                    {"Exterior lightmap fill", "$pref::Torch::ExteriorLightmapFill", 1.0f, 2.0f},
                    {"Exterior fixture glow", "$pref::Torch::ExteriorFixtureGlow", 0.5f, 2.0f},
                    {"Sun strength", "$pref::Torch::SunStrength", 1.5f, 2.0f},
                    {"Sky fill", "$pref::Torch::SkyStrength", 1.5f, 2.0f},
                    {"Horizon atmosphere", "$pref::Torch::HorizonAtmosphere", 0.5f, 1.0f},
                    {"Cloud shadows", "$pref::Torch::CloudShadowStrength", 0.5f, 1.0f},
                    {"Sunlit haze", "$pref::Torch::SunHazeStrength", 0.5f, 1.0f},
                    {"Fog shadow strength", "$pref::Torch::FogShadowStrength", 0.5f, 1.0f},
                    {"Fog variation", "$pref::Torch::FogVariation", 0.5f, 1.0f},
                };
                for (size_t i = 0; i < std::size(lightingSliders); ++i) {
                    const auto& setting = lightingSliders[i];
                    const size_t index =
#ifdef TORCH_HAVE_KTX2
                        23 + i;
#else
                        22 + i;
#endif
                    const Rect sliderRow{row.x, row.y + rowH * (float)index, row.w, rowH};
                    const auto stored = ts ? ts->getGlobal(setting.key) : VMValue();
                    float value = stored.toString().empty() ? setting.initial : stored.toFloat();
                    value = std::clamp(value, 0.0f, setting.maximum);
                    const float labelW = sliderRow.w * 0.46f, valueW = 45.0f;
                    text(ui, fit(ui, setting.label, labelW - 7), sliderRow.x,
                         sliderRow.y + 4, kText.r, kText.g, kText.b);
                    if (slider({sliderRow.x + labelW, sliderRow.y,
                                sliderRow.w - labelW - valueW, rowH}, setting.key,
                               value, 0.0f, setting.maximum, 0.05f) && ts)
                        ts->setGlobal(setting.key, VMValue(value));
                    char valueText[16];
                    snprintf(valueText, sizeof(valueText), "%.0f%%", value * 100.0f);
                    text(ui, valueText, sliderRow.right() - valueW + 4, sliderRow.y + 4,
                         kDim.r, kDim.g, kDim.b);
                    help(sliderRow, "MapGenius lighting control. Defaults and ranges match its Graphics settings.");
                }
                const size_t skyModeRowIndex =
#ifdef TORCH_HAVE_KTX2
                    32;
#else
                    31;
#endif
                static constexpr const char* skyModeValues[] = {"original", "exposure", "lit"};
                static constexpr const char* skyModeLabels[] = {"Original", "Exposure only", "Exposure + lit clouds"};
                const auto storedSkyMode = ts ? ts->getGlobal("$pref::Torch::SkyRendering").toString() : std::string();
                int skyModeIndex = storedSkyMode == "original" ? 0 : storedSkyMode == "exposure" ? 1 : 2;
                std::string skyModeLabel = "Sky rendering: " + std::string(skyModeLabels[skyModeIndex]);
                const Rect skyModeRow{row.x, row.y + rowH * (float)skyModeRowIndex, row.w, rowH};
                if (button(skyModeRow, skyModeLabel.c_str()) && ts) {
                    skyModeIndex = (skyModeIndex + 1) % 3;
                    ts->setGlobal("$pref::Torch::SkyRendering", VMValue(skyModeValues[skyModeIndex]));
                }
                help(skyModeRow, "Cycles MapGenius sky rendering: Original, Exposure only, and Exposure + lit clouds. Default: Exposure + lit clouds.");
                const size_t rockRowIndex = skyModeRowIndex + 1;
                const Rect rockRow{row.x, row.y + rowH * (float)rockRowIndex, row.w, rowH};
                const auto rockValue = ts ? ts->getGlobal("$pref::Torch::RockEdgeBlending") : VMValue();
                bool rockEnabled = ts && (rockValue.toString().empty() || rockValue.toBool());
                if (checkbox(rockRow, "Rock edge blending", rockEnabled) && ts)
                    ts->setGlobal("$pref::Torch::RockEdgeBlending", VMValue((int32_t)rockEnabled));
                help(rockRow, "Blend declared MapGenius rock faces and smooth compatible rock normals during Modern lighting. Reload the map after changing Modern lighting, this toggle, or the angle.");
                struct RockSlider { const char* label; const char* key; float initial, maximum, step; const char* unit; };
                static constexpr RockSlider rockSliders[] = {
                    {"Rock edge angle", "$pref::Torch::RockEdgeAngle", 150.0f, 179.0f, 1.0f, "°"},
                    {"Rock edge width", "$pref::Torch::RockEdgeWidthCm", 50.0f, 50.0f, 1.0f, "cm"},
                };
                for (size_t i = 0; i < std::size(rockSliders); ++i) {
                    const auto& setting = rockSliders[i];
                    const Rect sliderRow{row.x, row.y + rowH * (float)(rockRowIndex + 1 + i), row.w, rowH};
                    const auto stored = ts ? ts->getGlobal(setting.key) : VMValue();
                    float value = stored.toString().empty() ? setting.initial : stored.toFloat();
                    value = std::clamp(value, 1.0f, setting.maximum);
                    const float labelW = sliderRow.w * 0.46f, valueW = 45.0f;
                    text(ui, fit(ui, setting.label, labelW - 7), sliderRow.x,
                         sliderRow.y + 4, kText.r, kText.g, kText.b);
                    if (slider({sliderRow.x + labelW, sliderRow.y,
                                sliderRow.w - labelW - valueW, rowH}, setting.key,
                               value, 1.0f, setting.maximum, setting.step) && ts)
                        ts->setGlobal(setting.key, VMValue(value));
                    char valueText[16];
                    snprintf(valueText, sizeof(valueText), "%.0f%s", value, setting.unit);
                    text(ui, valueText, sliderRow.right() - valueW + 4, sliderRow.y + 4,
                         kDim.r, kDim.g, kDim.b);
                    help(sliderRow, "MapGenius rock edge control. Defaults and ranges match its Graphics settings; reload the map to apply.");
                }
                struct ExposureSlider { const char* label; const char* key; float initial, lo, hi, step; bool ev; };
                static constexpr ExposureSlider exposureSliders[] = {
                    {"DIF lightmap exposure", "$pref::Torch::DIFLightmapExposure", 0, -2, 2, 0.1f, true},
                    {"DIF sun exposure", "$pref::Torch::DIFSunExposure", 0, -2, 2, 0.1f, true},
                    {"DIF sky exposure", "$pref::Torch::DIFSkyExposure", 0, -2, 2, 0.1f, true},
                    {"Sky gain", "$pref::Torch::SkyGain", 1, 0, 1, 0.05f, false},
                };
                for (size_t i = 0; i < std::size(exposureSliders); ++i) {
                    const auto& setting = exposureSliders[i];
                    const Rect bounds{row.x, row.y + rowH * (float)(rockRowIndex + 3 + i), row.w, rowH};
                    const auto stored = ts ? ts->getGlobal(setting.key) : VMValue();
                    float value = stored.toString().empty() ? setting.initial : stored.toFloat();
                    value = std::clamp(value, setting.lo, setting.hi);
                    const float labelW = bounds.w * 0.46f, valueW = 45.0f;
                    text(ui, fit(ui, setting.label, labelW - 7), bounds.x, bounds.y + 4,
                         kText.r, kText.g, kText.b);
                    if (slider({bounds.x + labelW, bounds.y, bounds.w - labelW - valueW, rowH},
                               setting.key, value, setting.lo, setting.hi, setting.step) && ts)
                        ts->setGlobal(setting.key, VMValue(value));
                    char valueText[24];
                    if (setting.ev) snprintf(valueText, sizeof(valueText), "%+.1f EV", value);
                    else snprintf(valueText, sizeof(valueText), "%.0f%%", value * 100.0f);
                    text(ui, valueText, bounds.right() - valueW + 4, bounds.y + 4,
                         kDim.r, kDim.g, kDim.b);
                    help(bounds, "MapGenius lighting control. Changes apply with Modern lighting.");
                }
                modifierOption((float)(rockRowIndex + 7), "Modern snow", "$pref::Torch::ModernSnow",
                    "Accumulate and melt snow on exposed surfaces during snowfall. Requires Weather surfaces.", true);
                modifierOption((float)(rockRowIndex + 8), "Emissive texture list", "$pref::Torch::UseEmissiveTextureList",
                    "Use the MapGenius emissive material list for interior probe lighting. Turn off to use the neutral probe data when available.", true);
                auto mapViewOption = [&](float dy, const char* key, const char* title,
                                         const int* values, const char* const* labels, size_t count) {
                    const Rect bounds{row.x, row.y + rowH * dy, row.w, rowH};
                    const int value = ts ? (int)ts->getGlobal(key).toFloat() : 0;
                    size_t index = 0;
                    while (index + 1 < count && values[index] != value) ++index;
                    if (values[index] != value) index = 0;
                    const std::string label = std::string(title) + ": " + labels[index];
                    if (button(bounds, label.c_str()) && ts)
                        ts->setGlobal(key, VMValue((int32_t)values[(index + 1) % count]));
                    help(bounds, "Cycle the MapGenius inspection views.");
                };
                static constexpr int terrainViews[] = {0, 1, 2, 3, 8, 4, 5, 6, 7};
                static constexpr const char* terrainLabels[] = {
                    "Shaded", "Albedo", "Detail", "Normals", "Macro normals",
                    "Height", "Roughness", "Occlusion", "Crack depth"};
                static constexpr int difViews[] = {0, 1, 2, 3, 4, 5};
                static constexpr const char* difLabels[] = {
                    "Shaded", "Original lightmap", "Final lightmap", "Ambient sky",
                    "Overhead sky", "Sky comparison"};
                mapViewOption((float)(rockRowIndex + 9), "$pref::Torch::TerrainMapView", "Terrain view",
                              terrainViews, terrainLabels, modern ? 9 : 3);
                mapViewOption((float)(rockRowIndex + 10), "$pref::Torch::DIFMapView", "DIF view",
                              difViews, difLabels, modern ? 6 : 2);
}

void DevPanel::drawConsoleTab(const Rect& area) {
    auto& console = Console::instance();
    const auto& log = console.getLog();
    // Toolbar
    const float barH = rowH + pad;
    float x = area.x + pad;
    const float cy = area.y + (barH - rowH) * 0.5f + 2;
    checkbox({x, cy, textWidth(ui, "Error") + 30, rowH}, "Error", showError);
    x += textWidth(ui, "Error") + 40;
    checkbox({x, cy, textWidth(ui, "Warn") + 30, rowH}, "Warn", showWarn);
    x += textWidth(ui, "Warn") + 40;
    checkbox({x, cy, textWidth(ui, "Info") + 30, rowH}, "Info", showInfo);
    x += textWidth(ui, "Info") + 40;
    checkbox({x, cy, textWidth(ui, "Debug") + 30, rowH}, "Debug", showDebug);
    if (button({area.right() - pad - 72, cy, 72, rowH}, "Clear")) {
        logBase = log.size();
        scanned = logBase;
        filtered.clear();
    }
    fill({area.x, area.y + barH, area.w, 1}, kBorder.r, kBorder.g, kBorder.b);

    // Input line
    const float inputH = rowH + 6;
    const Rect input{area.x + pad, area.bottom() - pad - inputH, area.w - pad * 2, inputH};
    text(uiBold, ">", input.x + 2, input.y + (inputH - uiBold->charHeight) * 0.5f, kAccent.r, kAccent.g, kAccent.b);
    Rect field{input.x + 16, input.y, input.w - 16, inputH};
    help(field, "Enter a console command. Start with @ to ask the AI helper.");
    const bool entered = textField(field, "console-input", consoleInput, "Console command");
    if (focusId == idOf("console-input")) {
        for (int key : in.keys) {
            if (key == SCANCODE_UP && !history.empty()) {
                historyPos = historyPos < 0 ? (int)history.size() - 1 : std::max(0, historyPos - 1);
                consoleInput = history[historyPos];
                caret = (int)consoleInput.size();
            } else if (key == SCANCODE_DOWN && historyPos >= 0) {
                ++historyPos;
                if (historyPos >= (int)history.size()) { historyPos = -1; consoleInput.clear(); }
                else consoleInput = history[historyPos];
                caret = (int)consoleInput.size();
            }
        }
    }
    if (entered && !consoleInput.empty()) {
        const std::string cmd = consoleInput;
        consoleInput.clear();
        caret = 0;
        history.push_back(cmd);
        historyPos = -1;
        console.printf(LogLevel::Info, "==> %s", cmd.c_str());
        if (cmd[0] == '@') {
            std::string query = cmd.substr(1);
            while (!query.empty() && query[0] == ' ') query.erase(0, 1);
            if (!query.empty()) {
                std::ofstream qf(torchTempDir() + "/torch_ai_query.txt");
                if (qf) qf << query;
                console.printf(LogLevel::Info, "[AI] %s", query.c_str());
            }
        } else {
            console.execute(cmd.c_str());
        }
        consoleFollow = true;
    }

    // Log
    const Rect list{area.x + pad, area.y + barH + pad * 0.5f, area.w - pad * 2,
                    input.y - pad * 0.5f - (area.y + barH + pad * 0.5f)};
    fill(list, kField.r, kField.g, kField.b);
    outline(list, kBorder.r, kBorder.g, kBorder.b);
    const int bits = (showError ? 1 : 0) | (showWarn ? 2 : 0) | (showInfo ? 4 : 0) | (showDebug ? 8 : 0);
    if (bits != filterBits || scanned > log.size()) {
        filterBits = bits;
        filtered.clear();
        scanned = logBase;
    }
    auto levelOf = [](const std::string& l) {
        if (startsWith(l, "[ERROR]")) return 0;
        if (startsWith(l, "[WARN]")) return 1;
        if (startsWith(l, "[DEBUG]")) return 3;
        return 2;
    };
    for (; scanned < log.size(); ++scanned) {
        const int lv = levelOf(log[scanned]);
        if ((bits >> lv) & 1) filtered.push_back((uint32_t)scanned);
    }
    const float lineH = std::floor(mono->charHeight * monoScale) + 2;
    const float total = filtered.size() * lineH;
    const float maxOff = std::max(0.0f, total - list.h + 4);
    if (in.wheel && list.contains(in.mx, in.my)) {
        consoleScroll -= in.wheel * lineH * 3;
        consoleFollow = false;
    }
    if (consoleFollow) consoleScroll = maxOff;
    float before = consoleScroll;
    scrollBar(list, total + 4, list.h, consoleScroll, "console-scroll");
    if (consoleScroll != before) consoleFollow = false;
    if (consoleScroll >= maxOff - 1) consoleFollow = true;
    clipBegin({list.x + 1, list.y + 1, list.w - 2, list.h - 2});
    const int firstLine = std::max(0, (int)(consoleScroll / lineH));
    for (int i = firstLine; i < (int)filtered.size(); ++i) {
        const float y = list.y + 2 + i * lineH - consoleScroll;
        if (y > list.bottom()) break;
        const std::string& line = log[filtered[i]];
        const int lv = levelOf(line);
        Col c = lv == 0 ? Col{1.0f, 0.42f, 0.42f, 1} : lv == 1 ? Col{1.0f, 0.80f, 0.35f, 1}
                : lv == 3 ? Col{0.50f, 0.53f, 0.60f, 1} : Col{0.74f, 0.82f, 0.94f, 1};
        text(mono, line, list.x + 6, y, c.r, c.g, c.b, 1.0f, monoScale);
    }
    clipEnd();
}

void DevPanel::drawInspectorTab(const Rect& area) {
    auto& scr = Engine::instance().script();
    auto it = selected.empty() ? scr.objects.end() : scr.objects.find(selected);
    if (it == scr.objects.end() || !it->second) {
        text(ui, selected.empty() ? "Select an object in the Objects tab to inspect it."
                                  : "That object no longer exists.",
             area.x + pad + 2, area.y + pad + 2, kDim.r, kDim.g, kDim.b);
        return;
    }
    ScriptObject* obj = it->second;
    const float barH = rowH + pad;
    text(uiBold, (obj->name.empty() ? "<unnamed>" : obj->name) + "  " + obj->className, area.x + pad + 2,
         area.y + (barH - uiBold->charHeight) * 0.5f + 1, kText.r, kText.g, kText.b);
    checkbox({area.right() - pad - textWidth(ui, "Internals") - 30, area.y + (barH - rowH) * 0.5f + 2,
              textWidth(ui, "Internals") + 30, rowH}, "Internals", showInternals);
    fill({area.x, area.y + barH, area.w, 1}, kBorder.r, kBorder.g, kBorder.b);

    std::vector<std::pair<std::string, std::string>> items;
    items.push_back({"className", obj->className});
    items.push_back({"name", obj->name});
    if (showInternals)
        for (auto& f : obj->internals) items.push_back({f.first, f.second.toString()});
    for (auto& f : obj->fields) items.push_back({f.first, f.second.toString()});

    const Rect list{area.x + pad, area.y + barH + pad * 0.5f, area.w - pad * 2, area.h - barH - pad * 1.5f};
    fill(list, kField.r, kField.g, kField.b);
    outline(list, kBorder.r, kBorder.g, kBorder.b);
    // Header
    const float keyW = std::min(list.w * 0.35f, 260.0f);
    fill({list.x + 1, list.y + 1, list.w - 2, rowH}, kBg.r, kBg.g, kBg.b);
    text(uiBold, "Property", list.x + 8, list.y + 1 + (rowH - uiBold->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
    text(uiBold, "Value", list.x + keyW, list.y + 1 + (rowH - uiBold->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
    const Rect body{list.x, list.y + rowH + 1, list.w, list.h - rowH - 1};
    const float total = items.size() * rowH;
    if (in.wheel && list.contains(in.mx, in.my)) inspectScroll -= in.wheel * rowH * 3;
    scrollBar(body, total, body.h, inspectScroll, "inspect-scroll");
    clipBegin({body.x + 1, body.y, body.w - 2, body.h - 1});
    const int first = std::max(0, (int)(inspectScroll / rowH));
    for (int i = first; i < (int)items.size(); ++i) {
        const float y = body.y + i * rowH - inspectScroll;
        if (y > body.bottom()) break;
        keyValueRow({body.x + 1, y, body.w - 14, rowH}, items[i].first, items[i].second, i % 2 == 1, keyW);
    }
    clipEnd();
}

void DevPanel::drawLinkOptions(const Rect& area, int which) {
    const auto protocol = which == 0 ? RemoteDebug::Interface::Telnet : RemoteDebug::Interface::Debugger;
    const float fieldH = rowH + 2;
    const float groupW = area.w - pad * 2;
    float y = area.y + pad * 2;
    group({area.x + pad, y, groupW, pad * 2 + rowH * 2}, "Mode");
    float ry = y + pad;
    help({area.x + pad * 2, ry, groupW - pad * 2, rowH},
         "Accept a connection to Torch on localhost. The legacy protocol is plaintext; use SSH forwarding for remote access.");
    radio({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Listen", linkMode[which], 0);
    ry += rowH;
    help({area.x + pad * 2, ry, groupW - pad * 2, rowH},
         "Attach to a Tribes 2 server or client. The legacy protocol is plaintext; use a trusted network or SSH forwarding.");
    radio({area.x + pad * 2, ry, groupW - pad * 2, rowH}, "Connect", linkMode[which], 1);
    y += pad * 2 + rowH * 2 + pad * 2;

    const bool connect = linkMode[which] == 1;
    const bool telnet = which == 0;
    const int fields = (connect || telnet) ? 3 : 2;
    const float boxH = pad * 2 + fields * (fieldH + pad) + rowH + 4;
    group({area.x + pad, y, groupW, boxH}, connect ? "Connect" : "Listen on localhost");
    const float labelW = textWidth(ui, "Read-only") + 14;
    const float fx = area.x + pad * 2 + labelW, fw = groupW - pad * 2 - labelW;
    float iy = y + pad + 4;
    char id[48];
    auto row = [&](const char* label, const char* key, std::string& value, const char* hint, bool mask = false) {
        text(ui, label, area.x + pad * 2, iy + (fieldH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
        snprintf(id, sizeof(id), "link%d-%s", which, key);
        textField({fx, iy, fw, fieldH}, id, value, hint, mask);
        iy += fieldH + pad;
    };
    if (connect) row("Host", "host", linkHost[which], "127.0.0.1");
    row("Port", "port", linkPort[which], "1–65535");
    row("Password", "pass", linkPass[which], "Password", true);
    if (telnet && !connect) row("Read-only", "readpass", linkReadPass, "Optional monitor password", true);

    const auto& view = RemoteDebug::remoteView(protocol);
    const std::string address = RemoteDebug::listenerAddress(protocol);
    const bool active = connect ? view.active : !address.empty();
    if (button({fx, iy, 150, rowH + 4}, active ? (connect ? "Disconnect" : "Stop listening")
                                            : (connect ? "Connect" : "Start listening"))) {
        int port = 0;
        const auto& value = linkPort[which];
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), port);
        const auto validPassword = [](const std::string& pass) {
            return !pass.empty() && pass.size() <= 32 && pass.find_first_of("\r\n\0", 0, 3) == std::string::npos;
        };
        linkError[which].clear();
        if (active) {
            if (connect) RemoteDebug::disconnectRemote(protocol);
            else if (telnet) RemoteDebug::setTelnetParameters(0, "", "", true);
            else RemoteDebug::setDebugParameters(0, "", true);
        } else if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || port < 1 || port > 65535) {
            linkError[which] = "Enter a port between 1 and 65535.";
        } else if (!validPassword(linkPass[which]) &&
                   !(telnet && !connect && linkPass[which].empty() && validPassword(linkReadPass))) {
            linkError[which] = "Enter a password (1–32 bytes).";
        } else if (telnet && !connect &&
                   (!linkReadPass.empty() && (!validPassword(linkReadPass) || linkReadPass == linkPass[which]))) {
            linkError[which] = "Use a distinct, valid read-only password.";
        } else if (connect) {
            RemoteDebug::connectRemote(protocol, linkHost[which].empty() ? "127.0.0.1" : linkHost[which],
                                       port, linkPass[which]);
        } else {
            if (telnet) RemoteDebug::setTelnetParameters(port, linkPass[which], linkReadPass, true);
            else RemoteDebug::setDebugParameters(port, linkPass[which], true);
            if (RemoteDebug::listenerAddress(protocol).empty())
                linkError[which] = "Could not bind port. See Console for details.";
        }
    }
    y += boxH + pad * 2;
    const std::string listening = RemoteDebug::listenerAddress(protocol);
    const std::string status = connect ? view.status : (listening.empty() ? "Not listening" : "Listening on " + listening);
    help({area.x + pad, y, groupW, rowH}, "The legacy protocol is plaintext. Use a trusted network or SSH forwarding.");
    text(ui, "Status: " + status, area.x + pad + 2, y, kText.r, kText.g, kText.b);
    y += rowH;
    if (!linkError[which].empty())
        text(ui, linkError[which], area.x + pad + 2, y, kDim.r, kDim.g, kDim.b, 0.9f);
}

void DevPanel::drawLinkView(const Rect& area, int which) {
    const bool telnet = which == 0;
    const auto protocol = telnet ? RemoteDebug::Interface::Telnet : RemoteDebug::Interface::Debugger;
    const auto& view = RemoteDebug::remoteView(protocol);
    const float barH = rowH + pad;
    const std::string listener = RemoteDebug::listenerAddress(protocol);
    const std::string status = linkMode[which] == 1 || listener.empty() ? view.status : "Listening on " + listener;
    text(uiBold, "Status: " + status, area.x + pad + 2, area.y + (barH - uiBold->charHeight) * 0.5f + 1,
         kText.r, kText.g, kText.b);
    fill({area.x, area.y + barH, area.w, 1}, kBorder.r, kBorder.g, kBorder.b);
    float y = area.y + barH + pad * 0.5f;
    if (!telnet && view.ready) {
        float x = area.x + pad;
        for (const auto& [label, command] :
             {std::pair{"Continue", "CONTINUE"}, {"Step in", "STEPIN"}, {"Step over", "STEPOVER"}, {"Step out", "STEPOUT"}}) {
            const float width = textWidth(ui, label) + 20;
            if (button({x, y, width, rowH}, label, view.paused))
                RemoteDebug::sendRemoteCommand(protocol, command);
            x += width + 4;
        }
        y += rowH + 3;
        const int frames = std::min<int>(view.stack.size(), std::max(0, (int)(area.h / rowH) / 3));
        for (int i = 0; i < frames; ++i) {
            const auto& frame = view.stack[i];
            text(ui, std::to_string(i) + "  " + frame.function + "   " + frame.file + ":" + frame.line,
                 area.x + pad + 5, y + 2, kText.r, kText.g, kText.b, 0.85f);
            y += rowH;
        }
    }
    const float inputH = rowH + 6;
    const Rect input{area.x + pad, area.bottom() - pad - inputH, area.w - pad * 2, inputH};
    const Rect list{area.x + pad, y, area.w - pad * 2, std::max(0.0f, input.y - pad * 0.5f - y)};
    fill(list, kField.r, kField.g, kField.b);
    outline(list, kBorder.r, kBorder.g, kBorder.b);
    if (list.h > 0) {
        const int count = static_cast<int>(view.output.size()) + !view.partial.empty();
        const float content = count * rowH;
        float& offset = linkScroll[which];
        if (linkOutput[which] != content || offset < 0) {
            if (offset < 0 || offset >= std::max(0.0f, linkOutput[which] - list.h - rowH))
                offset = std::max(0.0f, content - list.h);
            linkOutput[which] = content;
        }
        if (in.wheel && list.contains(in.mx, in.my)) offset -= in.wheel * rowH * 3;
        const char* id = telnet ? "link-telnet-log" : "link-debugger-log";
        scrollBar(list, content, list.h, offset, id);
        clipBegin({list.x + 1, list.y + 1, list.w - 14, list.h - 2});
        if (!count)
            text(ui, "Remote output will appear here.", list.x + 6, list.y + 3, kDim.r, kDim.g, kDim.b);
        for (int i = std::max(0, (int)(offset / rowH)); i < count; ++i) {
            const float ty = list.y + i * rowH - offset;
            if (ty >= list.bottom()) break;
            const auto& line = i < (int)view.output.size() ? view.output[i] : view.partial;
            text(ui, line, list.x + 6, ty + 2, kText.r, kText.g, kText.b, 0.86f);
        }
        clipEnd();
    }
    if (view.ready) {
        const char* id = telnet ? "link-telnet-input" : "link-debugger-input";
        if (textField(input, id, linkInput[which], telnet ? "TorqueScript command"
                                                         : "Debugger command (FILELIST, BRKSET, EVAL, CEVAL…)") &&
            RemoteDebug::sendRemoteCommand(protocol, linkInput[which])) {
            linkInput[which].clear();
            caret = 0;
            linkScroll[which] = -1;
        }
    }
}

// The bottom tab pages this view: Console shows the session and settings,
// Inspector the object tree, Telnet and Debugger their link options.
void DevPanel::drawRight(const Rect& area) {
    fill(area, kPane.r, kPane.g, kPane.b);
    const float barH = rowH + 8;
    const Rect tabArea{area.x, area.y, area.w, barH};
    switch (bottomTab) {
        case 0:
            rightTab = std::clamp(rightTab, 0, 5);
            rightTab = tabBar(tabArea, {"Session", "Settings", "Effects", "WON", "Vision", "MapGenius"}, rightTab);
            break;
        case 1: tabBar(tabArea, {"Objects"}, 0); break;
        case 2: tabBar(tabArea, {"Telnet"}, 0); break;
        default: tabBar(tabArea, {"Debugger"}, 0); break;
    }
    const Rect body{area.x, area.y + barH, area.w, area.h - barH};
    clipBegin(body);
    switch (bottomTab) {
        case 0:
            if (rightTab == 0) drawSessionTab(body);
            else if (rightTab == 1) drawSettingsTab(body);
            else if (rightTab == 2) drawEffectsTab(body);
            else if (rightTab == 3) drawWonTab(body);
            else if (rightTab == 4) drawVisionTab(body);
            else drawMapGeniusTab(body);
            break;
        case 1: drawObjectsTab(body); break;
        case 2: drawLinkOptions(body, 0); break;
        default: drawLinkOptions(body, 1); break;
    }
    clipEnd();

    // Keep the tab strip in the foreground after scrollable pages (especially
    // WON's long settings form) draw their content.
    const bool pressed = in.pressed;
    in.pressed = false;
    switch (bottomTab) {
        case 0: tabBar(tabArea, {"Session", "Settings", "Effects", "WON", "Vision", "MapGenius"}, rightTab); break;
        case 1: tabBar(tabArea, {"Objects"}, 0); break;
        case 2: tabBar(tabArea, {"Telnet"}, 0); break;
        default: tabBar(tabArea, {"Debugger"}, 0); break;
    }
    in.pressed = pressed;
}

void DevPanel::drawBottom(const Rect& area) {
    fill(area, kPane.r, kPane.g, kPane.b);
    const float barH = rowH + 8;
    bottomTab = tabBar({area.x, area.y, area.w, barH}, {"Console", "Inspector", "Telnet", "Debugger"}, bottomTab);
    const Rect body{area.x, area.y + barH, area.w, area.h - barH};
    clipBegin(body);
    if (bottomTab == 0) drawConsoleTab(body);
    else if (bottomTab == 1) drawInspectorTab(body);
    else drawLinkView(body, bottomTab == 2 ? 0 : 1);
    clipEnd();
}

// ─── WON tab ─────────────────────────────────────────────────────────────────

constexpr Col kOk{0.36f, 0.78f, 0.46f, 1};
constexpr Col kBad{0.92f, 0.42f, 0.40f, 1};

struct DevPanel::WonUi {
    bool init = false;
    int mode = 0;      // 0 off, 1 local, 2 remote
    int policy = 1;    // 0 strict, 1 optional, 2 off
    bool autoEnroll = true, refreshTn = true, allowCreate = false, serverAuth = false;
    std::string storeDirs, endpoint, verifier, bind, advertise, basePort, sources, tnUrl, product, motdEditors;
    bool meshAuth = false, meshMaster = false, meshCommunity = false, meshGameAuth = false;
    std::string meshSidecar, meshBootstrap;
    std::string build, demoTag, dsoMarker;
    std::string cdKey, message;
    float scroll = 0;
};

DevPanel::DevPanel() = default;
DevPanel::~DevPanel() = default;

static bool openMeshProfiles(int port) {
#ifdef _WIN32
    const auto executable = torch_executable_path();
    return !executable.empty() &&
        torch_spawn({executable, "--mesh-profiles", "--port", std::to_string(port)}, false) == 0;
#else
    char program[] = "torch";
    char panel[] = "--mesh-profiles";
    char flag[] = "--port";
    std::string number = std::to_string(port);
    char* args[] = {program, panel, flag, number.data(), nullptr};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return false;
    int error = posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
    pid_t child;
    if (!error) error = posix_spawn(&child, "/proc/self/exe", &actions, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error) return false;
    std::thread([child] {
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
    }).detach();
    return true;
#endif
}

static std::string hex32(uint32_t v) {
    char b[16];
    snprintf(b, sizeof b, "0x%x", (unsigned)v);
    return b;
}

void DevPanel::drawWonTab(const Rect& area) {
    if (!won) won = std::make_unique<WonUi>();
    WonUi& u = *won;
    won::WonRuntime& rt = won::WonRuntime::instance();
    if (!u.init) {
        const won::WonSettings& s = rt.settings();
        u.mode = s.mode == won::WonSettings::Mode::Local ? 1 : s.mode == won::WonSettings::Mode::Remote ? 2 : 0;
        u.policy = s.cdKeyPolicy == won::CdKeyPolicy::Strict ? 0 : s.cdKeyPolicy == won::CdKeyPolicy::Off ? 2 : 1;
        u.autoEnroll = s.autoEnroll;
        u.refreshTn = s.refreshTribesnext;
        u.serverAuth = s.tribesnextServerAuth;
        for (size_t i = 1; i < s.storeDirs.size(); ++i) u.storeDirs += (i > 1 ? ", " : "") + s.storeDirs[i];
        u.allowCreate = s.accountCreation;
        u.endpoint = s.directoryHost + ":" + std::to_string(s.directoryPort);
        u.verifier = s.verifierPath;
        u.bind = s.bind;
        u.advertise = s.advertise;
        u.basePort = std::to_string(s.basePort);
        u.sources = s.masterSources;
        u.meshAuth = s.meshAuth;
        u.meshMaster = s.meshMaster;
        u.meshCommunity = s.meshCommunity;
        u.meshGameAuth = s.meshGameAuth;
        u.meshSidecar = s.meshSidecar;
        u.meshBootstrap = s.meshBootstrap;
        u.tnUrl = s.tribesnextMasterUrl;
        u.product = s.cdKeyProduct;
        for (const std::string& e : s.motdEditors) u.motdEditors += (u.motdEditors.empty() ? "" : ",") + e;
        u.build = std::to_string(T2Version::build());
        u.demoTag = hex32(T2Version::demoTag());
        u.dsoMarker = hex32(T2Version::dsoMarker());
        u.init = true;
    }
    if (in.wheel && pointerIn(area)) u.scroll = std::max(0.0f, u.scroll - in.wheel * rowH * 3);

    const float fieldH = rowH + 2, fieldStep = fieldH + 4, radioStep = rowH + 8;
    const float gx = area.x + pad, gw = area.w - pad * 2 - 12;
    const float top = area.y + pad * 2 - u.scroll;
    float y = top;

    auto field = [&](float& cy, const char* label, const char* id, std::string& value, const char* hint,
                     float labelW) {
        text(ui, label, gx + pad, cy + (fieldH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
        textField({gx + pad + labelW, cy, gw - pad * 2 - labelW, fieldH}, id, value, hint);
        cy += fieldStep;
    };
    auto persist = [&](const char* key, const std::string& value) {
        if (hooks.saveConfig) hooks.saveConfig(key, value);
    };

    // ---- Emulator ----
    {
        const float labelW = 112;
        const float h = pad * 2 + radioStep * 14 + fieldStep * 12 + 6;
        group({gx, y, gw, h}, "WON emulator");
        float cy = y + pad + 6;
        const float third = (gw - pad * 2) / 3.0f;
        radio({gx + pad, cy, third, rowH}, "Off", u.mode, 0);
        radio({gx + pad + third, cy, third, rowH}, "Local", u.mode, 1);
        radio({gx + pad + third * 2, cy, third, rowH}, "Remote", u.mode, 2);
        cy += radioStep;
        field(cy, "Directory", "won-endpoint", u.endpoint, "host:port (remote)", labelW);
        field(cy, "Verifier file", "won-verifier", u.verifier, "verifier.der (remote)", labelW);
        field(cy, "Bind address", "won-bind", u.bind, "127.0.0.1", labelW);
        field(cy, "Advertise", "won-advertise", u.advertise, "address clients are told", labelW);
        field(cy, "Base port", "won-baseport", u.basePort, "15104", labelW);
        field(cy, "Master sources", "won-sources", u.sources, "tribesnext,lan,torque=host:port", labelW);
        field(cy, "TribesNext URL", "won-tnurl", u.tnUrl, "http://master.tribesnext.com", labelW);
        field(cy, "CD key product", "won-product", u.product, "Tribes2", labelW);
        field(cy, "MOTD editors", "won-motd", u.motdEditors, "names, comma separated", labelW);
        field(cy, "Store folders", "won-stores", u.storeDirs, "more folders with public/private.store", labelW);
        help({gx + pad, cy, gw - pad * 2, rowH}, "Automatically enroll unknown logins when the local emulator is active.");
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Enroll unknown logins", u.autoEnroll);
        cy += radioStep;
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Fetch/refresh TribesNext accounts on login", u.refreshTn);
        cy += radioStep;
        help({gx + pad, cy, gw - pad * 2, rowH}, "Allow account creation. TribesNext account creations are permanent.");
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Allow account creation", u.allowCreate);
        cy += radioStep;
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Hosted servers require a TribesNext login (T2CSRI)", u.serverAuth);
        cy += radioStep;
        text(ui, "CD key", gx + pad, cy + (rowH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
        const float pw = (gw - pad * 2 - labelW) / 3.0f;
        radio({gx + pad + labelW, cy, pw, rowH}, "Strict", u.policy, 0);
        radio({gx + pad + labelW + pw, cy, pw, rowH}, "Optional", u.policy, 1);
        radio({gx + pad + labelW + pw * 2, cy, pw, rowH}, "Off", u.policy, 2);
        cy += radioStep;
        text(ui, "P2P mesh backend (Local WON)", gx + pad, cy, kDim.r, kDim.g, kDim.b);
        cy += radioStep;
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Auth: local mesh identity sign-in", u.meshAuth);
        cy += radioStep;
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Master: discover and advertise mesh games", u.meshMaster);
        cy += radioStep;
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Community: mesh IRC and local database", u.meshCommunity);
        cy += radioStep;
        checkbox({gx + pad, cy, gw - pad * 2, rowH}, "Hosted servers require mesh identity proof", u.meshGameAuth);
        cy += radioStep;
        field(cy, "won-mesh", "won-mesh-sidecar", u.meshSidecar, "bundled binary or won-mesh on PATH", labelW);
        field(cy, "Bootstrap peers", "won-mesh-peers", u.meshBootstrap, "peer multiaddresses, comma separated", labelW);
        const std::string ticket = rt.meshLoginTicketPath();
        if (!ticket.empty())
            text(ui, fit(ui, "Private sign-in ticket: " + ticket, gw - pad * 2),
                 gx + pad, cy, kDim.r, kDim.g, kDim.b);
        cy += radioStep;
        if (button({gx + pad, cy, 130, rowH + 4}, "Apply and save")) {
            won::WonSettings s = rt.settings();
            s.mode = u.mode == 1 ? won::WonSettings::Mode::Local : u.mode == 2 ? won::WonSettings::Mode::Remote
                                                                              : won::WonSettings::Mode::Off;
            const size_t colon = u.endpoint.rfind(':');
            s.directoryHost = colon == std::string::npos ? u.endpoint : u.endpoint.substr(0, colon);
            s.directoryPort = colon == std::string::npos ? 15104 : atoi(u.endpoint.c_str() + colon + 1);
            s.verifierPath = u.verifier;
            s.stateDir = std::string(Console::instance().getStringVariable("outputDir", "")) + "/won";
            s.bind = u.bind.empty() ? "127.0.0.1" : u.bind;
            s.advertise = u.advertise.empty() ? s.bind : u.advertise;
            s.basePort = atoi(u.basePort.c_str());
            s.masterSources = u.sources.empty() ? "lan" : u.sources;
            s.meshSettings = true;
            s.meshAuth = u.meshAuth;
            s.meshMaster = u.meshMaster;
            s.meshCommunity = u.meshCommunity;
            s.meshGameAuth = u.meshGameAuth;
            s.meshSidecar = u.meshSidecar;
            s.meshBootstrap = u.meshBootstrap;
            s.tribesnextMasterUrl = u.tnUrl.empty() ? won::kTribesNextMasterUrl : u.tnUrl;
            s.cdKeyProduct = u.product.empty() ? "Tribes2" : u.product;
            s.cdKeyPolicy = u.policy == 0 ? won::CdKeyPolicy::Strict : u.policy == 2 ? won::CdKeyPolicy::Off
                                                                                    : won::CdKeyPolicy::Optional;
            s.autoEnroll = u.autoEnroll;
            if (s.storeDirs.size() > 1) s.storeDirs.resize(1);  // the first is the output folder's mod folder
            for (size_t q = 0; q <= u.storeDirs.size() && !u.storeDirs.empty();) {
                size_t c = u.storeDirs.find(',', q);
                std::string dir = u.storeDirs.substr(q, c == std::string::npos ? std::string::npos : c - q);
                while (!dir.empty() && dir.front() == ' ') dir.erase(dir.begin());
                while (!dir.empty() && dir.back() == ' ') dir.pop_back();
                if (!dir.empty()) s.storeDirs.push_back(dir);
                if (c == std::string::npos) break;
                q = c + 1;
            }
            s.refreshTribesnext = u.refreshTn;
            s.tribesnextServerAuth = u.serverAuth;
            s.accountCreation = u.allowCreate;
            s.motdEditors.clear();
            for (size_t p = 0; p <= u.motdEditors.size();) {
                size_t c = u.motdEditors.find(',', p);
                std::string name = u.motdEditors.substr(p, c == std::string::npos ? std::string::npos : c - p);
                while (!name.empty() && name.front() == ' ') name.erase(name.begin());
                while (!name.empty() && name.back() == ' ') name.pop_back();
                if (!name.empty()) s.motdEditors.push_back(name);
                if (c == std::string::npos) break;
                p = c + 1;
            }
            std::string err;
            const auto previous = rt.settings();
            if (rt.configure(s, &err)) {
                u.message = u.mode == 0 ? "WON emulator off" : "Applied";
                persist("wonMode", u.mode == 1 ? "local" : u.mode == 2 ? "remote" : "off");
                persist("wonEndpoint", u.endpoint);
                if (!u.verifier.empty()) persist("wonVerifier", u.verifier);
                persist("wonBind", s.bind);
                persist("wonAdvertise", s.advertise);
                persist("wonBasePort", u.basePort);
                persist("wonMasterSources", s.masterSources);
                persist("wonTribesNextMasterUrl", s.tribesnextMasterUrl);
                persist("wonCdKeyProduct", s.cdKeyProduct);
                persist("wonCdKeyPolicy", won::cdKeyPolicyName(s.cdKeyPolicy));
                persist("wonAutoEnroll", u.autoEnroll ? "1" : "0");
                persist("wonRefreshTribesnext", u.refreshTn ? "1" : "0");
                persist("wonServerTribesNextAuth", u.serverAuth ? "1" : "0");
                persist("wonAccountCreation", u.allowCreate ? "1" : "0");
                persist("wonMotdEditors", u.motdEditors);
                persist("wonStoreDirs", u.storeDirs);
                persist("wonMeshAuth", u.meshAuth ? "1" : "0");
                persist("wonMeshMaster", u.meshMaster ? "1" : "0");
                persist("wonMeshCommunity", u.meshCommunity ? "1" : "0");
                persist("wonMeshGameAuth", u.meshGameAuth ? "1" : "0");
                persist("wonMeshSidecar", u.meshSidecar);
                persist("wonMeshBootstrap", u.meshBootstrap);
            } else {
                std::string restored;
                const bool ok = rt.configure(previous, &restored);
                u.message = "Failed: " + err + (ok ? "" : "; previous settings: " + restored);
            }
        }
        if (!u.message.empty()) {
            const bool failed = u.message.rfind("Failed", 0) == 0;
            text(ui, fit(ui, u.message, gw - pad * 2 - 150), gx + pad + 140, cy + (rowH - ui->charHeight) * 0.5f + 2,
                 failed ? kBad.r : kOk.r, failed ? kBad.g : kOk.g, failed ? kBad.b : kOk.b);
        }
        cy += radioStep;
        const auto& active = rt.settings();
        const bool profilesAvailable = active.mode == won::WonSettings::Mode::Local &&
                                       active.meshCommunity && active.directoryPort > 0;
        if (button({gx + pad, cy, 155, rowH + 4}, "Mesh Profiles...", profilesAvailable) &&
            !openMeshProfiles(active.directoryPort))
            u.message = "Failed to open Mesh Profiles.";
        y += h + pad;
    }

    // ---- CD key tools: only while the policy checks keys (Strict or Optional) ----
    if (u.policy != 2) {
        const std::string product = u.product.empty() ? "Tribes2" : u.product;
        const float h = pad * 2 + fieldStep + rowH + 6 + radioStep + 6;
        group({gx, y, gw, h}, "CD key");
        float cy = y + pad + 6;
        textField({gx + pad, cy, gw - pad * 2, fieldH}, "won-cdkey", u.cdKey, "XXXX-XXXX-XXXX-XXXX-XXXX");
        cy += fieldStep;
        help({gx + pad, cy - fieldStep, gw - pad * 2, fieldH}, "Enter a CD key to validate it, or use Generate.");
        if (!u.cdKey.empty()) {
            const won::CdKeyCheck c = won::checkCdKey(u.cdKey, product);
            text(ui, c.valid ? "Valid for " + product : "Invalid: " + c.reason, gx + pad, cy,
                 c.valid ? kOk.r : kBad.r, c.valid ? kOk.g : kBad.g, c.valid ? kOk.b : kBad.b);
        }
        cy += rowH + 6;
        if (button({gx + pad, cy, 90, rowH + 4}, "Generate")) u.cdKey = won::generateCdKey(product);
        if (button({gx + pad + 98, cy, 70, rowH + 4}, "Copy", !u.cdKey.empty() && hooks.copyText)) hooks.copyText(u.cdKey);
        cy += radioStep;
        y += h + pad;
    }

    // ---- Targeted release ----
    {
        const float labelW = 128;
        const float h = pad * 2 + fieldStep * 3 + radioStep + 6;
        group({gx, y, gw, h}, "Targeted Tribes 2 release");
        help({gx + pad, y - ui->charHeight * 0.5f, gw - pad * 2, rowH},
             "Sets the identifiers Torch reports and checks. It does not add support for other builds' formats.");
        float cy = y + pad + 6;
        field(cy, "Build identifier", "t2-build", u.build, "25034", labelW);
        field(cy, "Demo header tag", "t2-demotag", u.demoTag, "0x00330004", labelW);
        field(cy, "DSO marker", "t2-dso", u.dsoMarker, "0xae", labelW);
        float bx = gx + pad;
        for (const T2Version::Target& t : T2Version::kPresets) {
            const std::string label = std::to_string(t.build);
            if (button({bx, cy, 70, rowH + 4}, label.c_str())) {
                u.build = std::to_string(t.build);
                u.demoTag = hex32(t.demoTag);
                u.dsoMarker = hex32(t.dsoMarker);
            }
            bx += 78;
        }
        if (button({bx + 8, cy, 120, rowH + 4}, "Apply and save")) {
            char* end = nullptr;
            const unsigned long b = strtoul(u.build.c_str(), &end, 0);
            const bool okBuild = !u.build.empty() && !*end;
            const unsigned long tag = strtoul(u.demoTag.c_str(), &end, 0);
            const bool okTag = !u.demoTag.empty() && !*end;
            const unsigned long marker = strtoul(u.dsoMarker.c_str(), &end, 0);
            const bool okMarker = !u.dsoMarker.empty() && !*end;
            if (okBuild && okTag && okMarker) {
                T2Version::set((uint32_t)b, (uint32_t)tag, (uint32_t)marker);
                persist("t2Build", std::to_string(b));
                persist("t2DemoTag", hex32((uint32_t)tag));
                persist("t2DsoMarker", hex32((uint32_t)marker));
                u.message = "Targeting build " + std::to_string(b);
            } else {
                u.message = "Failed: build, tag and marker must be numbers";
            }
        }
        y += h + pad;
    }

    // ---- Services ----
    won::Emulator* emu = rt.emulator();
    {
        std::vector<std::pair<std::string, std::string>> items;
        items.push_back({"Mode", rt.mode() == won::WonSettings::Mode::Local    ? "local (embedded emulator)"
                                 : rt.mode() == won::WonSettings::Mode::Remote ? "remote"
                                                                               : "off"});
        if (rt.enabled()) {
            items.push_back({"Directory", rt.settings().directoryHost + ":" + std::to_string(rt.settings().directoryPort)});
            items.push_back({"Logged in", rt.loggedIn() ? rt.lastLogin().name : "no"});
        }
        if (emu) {
            const won::ServicePorts p = emu->ports();
            const std::string host = emu->config().bind;
            items.push_back({"Auth", host + ":" + std::to_string(p.auth)});
            items.push_back({"DBProxy", host + ":" + std::to_string(p.dbproxy)});
            items.push_back({"IRC", host + ":" + std::to_string(p.irc) + "  (" + std::to_string(emu->irc().clientCount()) + " online)"});
            items.push_back({"Master (UDP)", host + ":" + std::to_string(p.master)});
            items.push_back({"Master sources", won::formatMasterSources(emu->master().sources())});
            items.push_back({"Accounts", std::to_string(emu->community()->localAccountUsernames().size())});
        }
        const float h = pad * 2 + items.size() * rowH + 4;
        group({gx, y, gw, h}, "Status");
        float ry = y + pad + 4;
        bool stripe = false;
        for (auto& kv : items) {
            keyValueRow({gx + 1, ry, gw - 2, rowH}, kv.first, kv.second, stripe, std::min(120.0f, gw * 0.35f));
            ry += rowH;
            stripe = !stripe;
        }
        y += h + pad;
    }
    if (emu) {
        const auto servers = emu->master().liveServers();
        const auto sessions = emu->authSessions();
        const size_t nServers = std::min<size_t>(servers.size(), 8), nSessions = std::min<size_t>(sessions.size(), 6);
        {
            const float h = pad * 2 + std::max<size_t>(nServers, 1) * rowH + 4;
            group({gx, y, gw, h}, "Game servers heartbeating to this master");
            float ry = y + pad + 4;
            if (servers.empty()) text(ui, "none", gx + pad, ry + (rowH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
            bool stripe = false;
            for (size_t i = 0; i < nServers; ++i) {
                char buf[128];
                snprintf(buf, sizeof buf, "%s  %u/%u  %.0fs", servers[i].info.missionType.c_str(),
                         (unsigned)servers[i].info.playerCount, (unsigned)servers[i].info.maxPlayers, servers[i].ageSeconds);
                keyValueRow({gx + 1, ry, gw - 2, rowH}, servers[i].address.toString(), buf, stripe, std::min(150.0f, gw * 0.4f));
                ry += rowH;
                stripe = !stripe;
            }
            y += h + pad;
        }
        {
            const float h = pad * 2 + std::max<size_t>(nSessions, 1) * rowH + 4;
            group({gx, y, gw, h}, "Auth sessions");
            float ry = y + pad + 4;
            if (sessions.empty()) text(ui, "none", gx + pad, ry + (rowH - ui->charHeight) * 0.5f, kDim.r, kDim.g, kDim.b);
            bool stripe = false;
            for (size_t i = 0; i < nSessions; ++i) {
                const double age = std::chrono::duration<double>(std::chrono::steady_clock::now() - sessions[i].second.created).count();
                char buf[96];
                snprintf(buf, sizeof buf, "%s  %.0fs", sessions[i].second.provider.c_str(), age);
                keyValueRow({gx + 1, ry, gw - 2, rowH}, sessions[i].second.username + " @ " + sessions[i].first, buf, stripe,
                            std::min(190.0f, gw * 0.55f));
                ry += rowH;
                stripe = !stripe;
            }
            y += h + pad;
        }
    }

    scrollBar({area.x, area.y, area.w, area.h}, y - top + pad, area.h, u.scroll, "won-scroll");
}

// ─── Frame hooks ─────────────────────────────────────────────────────────────

void DevPanel::toggle(Platform& plat) {
    if (!shown) {
        plat.setDevPanelEnabled(true);
        shown = plat.devPanelEnabled();
    } else {
        plat.setDevPanelEnabled(false);
        plat.setDevPanelPointerFree(false);
        shown = false;
        focusId = 0;
        activeId = 0;
    }
}

void DevPanel::update(Platform& plat) {
    InputState& is = plat.localUiInput();
    Input n;
    n.time = Timer::now();
    // Poll the AI helper's reply file.
    if (n.time - lastAiCheck > 1.0) {
        lastAiCheck = n.time;
        const std::string path = torchTempDir() + "/torch_ai_response.txt";
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
            std::ifstream rf(path);
            std::string resp;
            if (rf) {
                std::getline(rf, resp, '\0');
                if (!resp.empty()) Console::instance().printf(LogLevel::Info, "[AI] %s", resp.c_str());
            }
            rf.close();
            unlink(path.c_str());
        }
    }
    if (!shown) {
        in = n;
        prevLeft = is.physicalMouseButtons[1];
        return;
    }
    const bool alt = is.keysDown[ScancodeLAlt] || is.keysDown[ScancodeRAlt];
    plat.setDevPanelPointerFree(alt);
    const int glW = plat.width(), glH = plat.height();
    const int winW = plat.windowWidth(), winH = plat.windowHeight();
    n.mx = (float)is.mouseX;
    n.my = (float)is.mouseY;
    n.over = n.mx >= glW && n.mx < winW && n.my >= 0 && n.my < winH;
    n.over = n.over || (n.my >= glH && n.my < winH && n.mx >= 0 && n.mx < winW);
    plat.setDevPanelPointerOver(n.over);
    n.ctrl = is.keysDown[ScancodeLCtrl] || is.keysDown[ScancodeRCtrl];
    const bool left = is.physicalMouseButtons[1];
    const bool edge = left && !prevLeft;
    prevLeft = left;
    n.pressed = edge && n.over;
    if (n.pressed) pointerHeld = true;
    n.down = pointerHeld && left;
    n.released = pointerHeld && !left;
    if (!left) pointerHeld = false;
    n.wheel = n.over ? is.mouseWheel : 0;
    if (n.over || pointerHeld || n.released) {
        for (int b = 1; b < 8; ++b) is.mouseButtons[b] = false;
        is.mouseWheel = 0;
    }
    if (n.over || pointerHeld || alt) {
        is.mouseDeltaX = 0;
        is.mouseDeltaY = 0;
    }
    if (focusId) {
        // A focused text field owns the keyboard.
        n.text = is.textInput;
        n.keys = is.keyPressQueue;
        is.textInput.clear();
        is.keyPressQueue.clear();
        std::fill(std::begin(is.keysDown), std::end(is.keysDown), false);
    }
    if (!n.down) dragBar = 0;
    in = std::move(n);
}

void DevPanel::draw(Renderer& rend, Platform& plat, int32_t winW, int32_t winH, int32_t pxW, int32_t pxH) {
    if (!shown) return;
    r = &rend;
    winPxH = pxH;
    pxScale = winW > 0 ? (float)pxW / (float)winW : 1.0f;
    pressClaimed = false;
    clipStack.clear();
    hoverHelp.clear();

    // Fonts
    int sz = pxH < 900 ? 12 : pxH < 1200 ? 13 : pxH < 1500 ? 14 : 16;
    if (uiSizeMode == 1) sz = 12;
    else if (uiSizeMode == 2) sz = 16;
    Font* fallback = rend.getFont();
    ui = rend.getFont("Verdana", sz);
    uiBold = rend.getFont("Verdana Bold", sz);
    mono = rend.getFont("Lucida Console", 12);
    if (!ui) ui = fallback;
    if (!uiBold) uiBold = ui;
    if (!mono) mono = ui;
    if (!ui) return;
    monoScale = mono->fontSize > 0 ? (float)(sz + 1) / 12.0f : 1.0f;
    if (mono == ui) monoScale = 1.0f;
    rowH = std::floor(ui->charHeight * 1.0f) + 8;
    pad = std::floor(rowH * 0.45f);

    // 2D state in window units.
    MatrixF ortho;
    ortho.identity();
    ortho.m[0][0] = 2.0f / winW;
    ortho.m[1][1] = -2.0f / winH;
    ortho.m[0][3] = -1.0f;
    ortho.m[1][3] = 1.0f;
    rend.setViewport(0, 0, pxW, pxH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    rend.setProjection(ortho);
    rend.setView(MatrixF{});

    const float glW = (float)plat.width(), glH = (float)plat.height();
    drawRight({glW, 0, winW - glW, glH});
    drawBottom({0, glH, (float)winW, winH - glH});
    // Frame around the game view.
    fill({glW - 1, 0, 1, glH}, kAccent.r, kAccent.g, kAccent.b, 0.8f);
    fill({0, glH, glW + 1, 1}, kAccent.r, kAccent.g, kAccent.b, 0.8f);
    drawHelp((float)winW, (float)winH);
    rend.flushSpriteBatch();

    if (in.pressed && !pressClaimed) focusId = 0;
    if (in.released) activeId = 0;
}
