#include <cassert>
#include <string>

#include "postfx/preset_ini.h"

int main() {
    const std::string text =
        "PreprocessorDefinitions=RESHADE_DEPTH_LINEARIZATION_FAR_PLANE=1000,FLAG\n"
        "Techniques=Tint@Tint.fx,Bloom@Bloom.fx\n"
        "TechniqueSorting=Bloom@Bloom.fx,Tint@Tint.fx\n"
        "UnknownTopLevel=keepme\n"
        "\n"
        "[Tint.fx]\n"
        "Strength=0.5\n"
        "Color=1.0,0.5,0.25\n"
        "; comment\n"
        "[Bloom.fx]\n"
        "Enabled=1\n";
    PostFx::Preset preset = PostFx::Preset::parse(text);

    assert(preset.techniques().size() == 2 && preset.techniques()[0] == "Tint@Tint.fx");
    assert(preset.techniqueSorting()[0] == "Bloom@Bloom.fx");
    const auto defs = preset.definitions();
    assert(defs.size() == 2 && defs[0].first == "RESHADE_DEPTH_LINEARIZATION_FAR_PLANE" && defs[0].second == "1000");
    assert(defs[1].first == "FLAG" && defs[1].second.empty());
    assert(preset.get("Tint.fx", "Strength") == "0.5");
    const auto color = PostFx::Preset::parseFloats(preset.get("Tint.fx", "Color"));
    assert(color.size() == 3 && color[1] == 0.5f && color[2] == 0.25f);
    assert(preset.get("", "UnknownTopLevel") == "keepme");

    // Round trip keeps content and order (comments and blank lines may drop).
    const PostFx::Preset again = PostFx::Preset::parse(preset.serialize());
    assert(again.serialize() == preset.serialize());
    assert(again.get("Bloom.fx", "Enabled") == "1");

    preset.set("Tint.fx", "Strength", "0.9");
    preset.set("New.fx", "Value", "3");
    assert(preset.get("Tint.fx", "Strength") == "0.9");
    assert(preset.get("New.fx", "Value", "x") == "3");
    assert(preset.get("Missing.fx", "Value", "dflt") == "dflt");
    return 0;
}
