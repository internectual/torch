#include "core/hook_options.h"
#include <cassert>
#include <cstdio>

int main() {
    auto& o = HookOptions::instance();
    // Torch defaults include the editable render modifier examples.
    assert(o.getBool("ui.hud_get_value") && o.getBool("ui.vertical_fill") && o.getBool("ui.bar_flip"));
    assert(o.getFloat("render.sky_rotation_speed") == 0.0f);
    assert(o.getBool("render.sky_rotation") && !o.isSet("render.sky_rotation_speed"));
    assert(o.get("render.datablock_rules") == "config/render-modifiers.datablocks.cfg");
    assert(o.get("render.object_rules") == "config/render-modifiers.objects.cfg");
    // Each rules file has its own on/off switch, on by default.
    assert(o.getBool("render.datablock_rules_enabled") && o.getBool("render.object_rules_enabled"));
    assert(o.set("render.object_rules_enabled", "0") && !o.getBool("render.object_rules_enabled") &&
           o.getBool("render.datablock_rules_enabled") &&
           o.get("render.object_rules") == "config/render-modifiers.objects.cfg");
    assert(o.set("render.object_rules_enabled", "1") && o.getBool("render.object_rules_enabled"));
    assert(!o.known("nope") && o.get("nope").empty() && !o.set("nope", "1"));

    // Bools normalize, floats clamp to t2launch's [-20, 20], junk falls back to the default.
    assert(o.set("ui.bar_flip", "off") && !o.getBool("ui.bar_flip") && o.get("ui.bar_flip") == "0");
    assert(o.set("render.sky_rotation_speed", "99") && o.getFloat("render.sky_rotation_speed") == 20.0f);
    assert(o.set("render.sky_rotation_speed", "-99") && o.getFloat("render.sky_rotation_speed") == -20.0f);
    assert(o.set("render.sky_rotation_speed", "abc") && o.getFloat("render.sky_rotation_speed") == 0.0f);
    assert(o.set("render.sky_rotation_speed", "0.25") && o.get("render.sky_rotation_speed") == "0.25");

    assert(o.set("render.sky_rotation_speed", "0") && o.isSet("render.sky_rotation_speed") &&
           o.getFloat("render.sky_rotation_speed") == 0.0f);

    const unsigned before = o.revision();
    o.set("render.object_rules", "/tmp/x.cfg");
    assert(o.get("render.object_rules") == "/tmp/x.cfg" && o.revision() == before + 1);
    puts("hook_options_test: ok");
    return 0;
}
