#pragma once
// Hook options shared with t2launch (t2options.py). Same keys and defaults, so
// a script that asks hook_option("ui.vertical_fill") behaves the same in both
// engines. Only options torch can honor are listed. Stored in torch.cfg as
// "hook.<key>"; the dev panel Settings tab edits them.
#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

struct HookOptionInfo {
    enum Type { Bool, Float, Text };
    const char* key;
    const char* group;
    const char* label;
    Type type;
    const char* defaultValue;
    float minimum, maximum;  // Float only
};

class HookOptions {
public:
    static HookOptions& instance() {
        static HookOptions options;
        return options;
    }

    static const std::vector<HookOptionInfo>& table() {
        static const std::vector<HookOptionInfo> t = {
            {"server.upnp", "Server hosting", "Forward the hosted UDP port with UPnP", HookOptionInfo::Bool, "0", 0, 0},
            {"server.public_address", "Server hosting", "Manual public IPv4 address", HookOptionInfo::Text, "", 0, 0},
            {"ui.hud_get_value", "Interface", "HUD bars report their value", HookOptionInfo::Bool, "1", 0, 0},
            {"ui.vertical_fill", "Interface", "HUD bars honour verticalFill", HookOptionInfo::Bool, "1", 0, 0},
            {"ui.bar_flip", "Interface", "HUD bars honour flipVertical and flipHorizontal", HookOptionInfo::Bool, "1", 0, 0},
            {"render.datablock_rules_enabled", "Render modifiers", "Apply datablock modifier rules", HookOptionInfo::Bool, "1", 0, 0},
            {"render.datablock_rules", "Render modifiers", "Datablock rules file", HookOptionInfo::Text, "config/render-modifiers.datablocks.cfg", 0, 0},
            {"render.object_rules_enabled", "Render modifiers", "Apply object modifier rules", HookOptionInfo::Bool, "1", 0, 0},
            {"render.object_rules", "Render modifiers", "Object rules file", HookOptionInfo::Text, "config/render-modifiers.objects.cfg", 0, 0},
            {"render.sky_rotation", "Render modifiers", "Rotate the sky", HookOptionInfo::Bool, "1", 0, 0},
            {"render.sky_rotation_speed", "Render modifiers", "Sky rotation speed (radians/sec, used when $pref::skyRotationSpeed is unset)", HookOptionInfo::Float,
             "0", -20.0f, 20.0f},
            {"render.view_screens", "Rendering", "Draw each visible player's first-person view as a screen in the world, with a reticle where they aim", HookOptionInfo::Bool, "0", 0, 0},
            {"render.view_screen_picture", "Rendering", "Show the followed player's world view on their screen (renders the scene a second time)", HookOptionInfo::Bool, "1", 0, 0},
            {"render.view_screen_distance", "Rendering", "Distance from a player's eye to its view screen (metres)", HookOptionInfo::Float, "4", 1.0f, 30.0f},
            {"render.object_cull", "Rendering", "Skip off-screen static shapes (experimental performance option)", HookOptionInfo::Bool, "0", 0, 0},
            {"vision.enable", "Vision", "Serve the Shazbot Vision page and publish this session to it", HookOptionInfo::Bool, "0", 0, 0},
            {"vision.port", "Vision", "Vision HTTP port", HookOptionInfo::Float, "28998", 1024.0f, 65535.0f},
            {"vision.bind_all", "Vision", "Reachable from other machines (default: this machine only)", HookOptionInfo::Bool, "0", 0, 0},
            {"vision.view", "Vision", "In-window view: off, web (status card) or canvas (native Vision)", HookOptionInfo::Text, "off", 0, 0},
            {"vision.play", "Vision", "Web player (/play) for the game canvas: off, view (watch only) or control (keyboard and mouse from the browser)", HookOptionInfo::Text, "view", 0, 0},
            {"vision.token", "Vision", "Access token for the web player when reachable from other machines (blank: made at start)", HookOptionInfo::Text, "", 0, 0},
            {"vision.web_root", "Vision", "Folder with the Vision page (blank: find assets/vision/web)", HookOptionInfo::Text, "", 0, 0},
            {"postfx.enabled", "Post-processing", "ReShade-compatible effects", HookOptionInfo::Bool, "1", 0, 0},
            {"postfx.preset", "Post-processing", "Preset (name or path)", HookOptionInfo::Text, "", 0, 0},
            {"postfx.shader_path", "Post-processing", "Shaders folder", HookOptionInfo::Text, "", 0, 0},
            {"postfx.texture_path", "Post-processing", "Textures folder", HookOptionInfo::Text, "", 0, 0},
            {"postfx.preset_path", "Post-processing", "Presets folder", HookOptionInfo::Text, "", 0, 0},
        };
        return t;
    }

    static const HookOptionInfo* find(const std::string& key) {
        for (const auto& info : table())
            if (key == info.key) return &info;
        return nullptr;
    }

    bool known(const std::string& key) const { return find(key) != nullptr; }

    // True once the option has been given a value (even one equal to its default).
    bool isSet(const std::string& key) const {
        const HookOptionInfo* info = find(key);
        return info && set_[static_cast<size_t>(info - table().data())];
    }

    std::string get(const std::string& key) const {
        const HookOptionInfo* info = find(key);
        if (!info) return std::string();
        const size_t i = static_cast<size_t>(info - table().data());
        return set_[i] ? values_[i] : std::string(info->defaultValue);
    }
    bool getBool(const std::string& key) const {
        const std::string v = get(key);
        return v == "1" || v == "true" || v == "on";
    }
    float getFloat(const std::string& key) const { return static_cast<float>(atof(get(key).c_str())); }

    // Validate and store. Returns false for an unknown key. The stored value
    // is normalized: bools to 0/1, floats clamped to the option's range.
    bool set(const std::string& key, const std::string& value) {
        const HookOptionInfo* info = find(key);
        if (!info) return false;
        const size_t i = static_cast<size_t>(info - table().data());
        std::string v = value;
        if (info->type == HookOptionInfo::Bool) {
            v = (value == "1" || value == "true" || value == "on") ? "1" : "0";
        } else if (info->type == HookOptionInfo::Float) {
            char* end = nullptr;
            float f = strtof(value.c_str(), &end);
            if (value.empty() || *end || f != f) f = static_cast<float>(atof(info->defaultValue));
            f = std::clamp(f, info->minimum, info->maximum);
            v = format(f);
        }
        values_[i] = v;
        set_[i] = true;
        ++revision_;
        return true;
    }

    // Keep the transient lease separate from saved hook options.
    void setMappedWanAddress(std::string address) { mappedWanAddress_ = std::move(address); }
    std::string serverPublicAddress(const std::string& legacyManualAddress) const {
        if (const auto manual = get("server.public_address"); !manual.empty()) return manual;
        if (!legacyManualAddress.empty()) return legacyManualAddress;
        return getBool("server.upnp") ? mappedWanAddress_ : std::string();
    }

    // Bumped on every change, so loaders (rule files) can notice an edit.
    unsigned revision() const { return revision_; }

private:
    HookOptions() : values_(table().size()), set_(table().size(), false) {}
    static std::string format(float f) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%g", f);
        return buf;
    }
    std::vector<std::string> values_;
    std::vector<bool> set_;
    unsigned revision_ = 0;
    std::string mappedWanAddress_;
};
