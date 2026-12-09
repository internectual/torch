#include "core/hook_options.h"
#include <cassert>
#include <cstdio>

int main() {
    auto& o = HookOptions::instance();
    // Torch defaults include the editable render modifier examples.
    assert(o.getBool("ui.hud_get_value") && o.getBool("ui.vertical_fill") && o.getBool("ui.bar_flip"));
    assert(!o.known("render.sky_rotation") && !o.known("render.sky_rotation_speed"));
    assert(o.get("render.datablock_rules") == "config/render-modifiers.datablocks.cfg");
    assert(o.get("render.object_rules") == "config/render-modifiers.objects.cfg");
    // Each rules file has its own on/off switch, on by default.
    assert(o.getBool("render.datablock_rules_enabled") && o.getBool("render.object_rules_enabled"));
    assert(o.set("render.object_rules_enabled", "0") && !o.getBool("render.object_rules_enabled") &&
           o.getBool("render.datablock_rules_enabled") &&
           o.get("render.object_rules") == "config/render-modifiers.objects.cfg");
    assert(o.set("render.object_rules_enabled", "1") && o.getBool("render.object_rules_enabled"));
    assert(!o.known("nope") && o.get("nope").empty() && !o.set("nope", "1"));

    // Bools normalize; bounded hook floats clamp or fall back to their default.
    assert(o.set("ui.bar_flip", "off") && !o.getBool("ui.bar_flip") && o.get("ui.bar_flip") == "0");
    assert(o.set("render.view_screen_width", "99") && o.getFloat("render.view_screen_width") == 30.0f);
    assert(o.set("render.view_screen_width", "-99") && o.getFloat("render.view_screen_width") == 1.0f);
    assert(o.set("render.view_screen_width", "abc") && o.getFloat("render.view_screen_width") == 8.0f);
    assert(o.set("render.view_screen_width", "8.25") && o.get("render.view_screen_width") == "8.25");

    const unsigned before = o.revision();
    o.set("render.object_rules", "/tmp/x.cfg");
    assert(o.get("render.object_rules") == "/tmp/x.cfg" && o.revision() == before + 1);
    puts("hook_options_test: ok");
    return 0;
}
