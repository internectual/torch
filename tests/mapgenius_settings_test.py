"""Check the Dev Panel slider values against the pinned MapGenius settings.

Set MAPGENIUS_SOURCE_DIR to additionally verify defaults against a checkout
of the reference. The snapshot keeps ordinary builds independent of that checkout.
"""
import os
from pathlib import Path
import re

root = Path(__file__).resolve().parents[1]
panel = (root / "src/core/dev_panel.cpp").read_text()
# Reference 5078235411d1e85b015407b9ac4ae8027e629e36,
# graphicsSettings.ts and InspectorControls.tsx.
# Torch key, reference key, default, minimum, maximum, step.
settings = [
    ("TerrainNormalStrength", "terrainNormalStrength", 1, 0, 2, .05),
    ("TerrainParallaxStrength", "terrainParallaxStrength", .5, 0, 2, .05),
    ("TerrainDetailStrength", "terrainDetailStrength", .5, 0, 1, .05),
    ("TerrainCrackStrength", "terrainCrackStrength", .5, 0, 2, .05),
    ("TerrainMacroNormalStrength", "terrainMacroNormalStrength", 1, 0, 2, .05),
    ("TerrainMacroNormalTiling", "terrainMacroNormalTiling", 4, .25, 16, .25),
    ("TerrainStockReach", "stockReach", 1, .25, 4, .05),
    ("TerrainStockStart", "stockStart", 0, 0, .9, .05),
    ("TerrainReliefReach", "reliefReach", 40, 8, 160, 2),
    ("TerrainReliefStart", "reliefStart", .25, 0, .9, .05),
    ("ExteriorLightmapFill", "exteriorLightmapFill", 1, 0, 2, .05),
    ("ExteriorFixtureGlow", "exteriorFixtureGlow", .5, 0, 2, .05),
    ("SunStrength", "sunStrength", 1.5, 0, 2, .05),
    ("SkyStrength", "skyStrength", 1.5, 0, 2, .05),
    ("HorizonAtmosphere", "horizonAtmosphere", .5, 0, 1, .05),
    ("CloudShadowStrength", "cloudShadowStrength", .5, 0, 1, .05),
    ("SunHazeStrength", "sunHazeStrength", .5, 0, 1, .05),
    ("FogShadowStrength", "fogShadowStrength", .5, 0, 1, .05),
    ("FogVariation", "fogVariation", .5, 0, 1, .05),
    ("RockEdgeAngle", "rockEdgeAngle", 150, 1, 179, 1),
    ("RockEdgeWidthCm", "rockEdgeWidthCm", 50, 1, 50, 1),
    ("DIFLightmapExposure", "difLightmapExposure", 0, -2, 2, .1),
    ("DIFSunExposure", "difSunExposure", 0, -2, 2, .1),
    ("DIFSkyExposure", "difSkyExposure", 0, -2, 2, .1),
    ("SkyGain", "skyGain", 1, 0, 1, .05),
]


def number(value):
    return float(value.strip().removesuffix("f"))


def slider_values(key):
    match = re.search(r'\{"[^"]+", "\$pref::Torch::' + key + r'",\s*([^}]+)\}', panel)
    if not match:
        raise AssertionError("Missing slider " + key)
    values = [v.strip() for v in match[1].split(",")]
    if len(values) == 5:  # Terrain or exposure slider
        return tuple(map(number, values[:4]))
    if len(values) == 4:  # Rock slider
        initial, maximum, step = map(number, values[:3])
        return initial, 1, maximum, step
    if len(values) == 2:  # Lighting slider
        initial, maximum = map(number, values)
        return initial, 0, maximum, .05
    raise AssertionError((key, values))


consumers = "\n".join(
    path.read_text(errors="replace")
    for path in (root / "src").rglob("*.cpp")
    if path.name != "dev_panel.cpp"
)
for key, reference, *expected in settings:
    actual = slider_values(key)
    assert actual == tuple(expected), (key, actual, expected)
    assert '"$pref::Torch::' + key + '"' in consumers, (key, "no rendering consumer")

source = os.environ.get("MAPGENIUS_SOURCE_DIR")
if source:
    graphics = (Path(source) / "src/graphicsSettings.ts").read_text()
    defaults = graphics.split("export const DEFAULT_GRAPHICS_PREFERENCES:", 1)[1]
    defaults = defaults.split("export function defaultHdTexturesEnabled", 1)[0]
    falloff = graphics.split("export const DEFAULT_TERRAIN_DETAIL_FALLOFF:", 1)[1]
    falloff = falloff.split("function restoreTerrainDetailFalloff", 1)[0]
    for key, reference, initial, *_ in settings:
        match = re.search(r"\b" + reference + r":\s*([\w.]+)", defaults + falloff)
        assert match, (key, "missing reference default")
        value = match[1]
        if not re.fullmatch(r"[\d.]+", value):
            constant = re.search(r"\b" + value + r"\s*=\s*([\d.]+)", graphics)
            assert constant, (key, value)
            value = constant[1]
        assert float(value) == initial, (key, value, initial)

    fields = graphics.split("export const TERRAIN_DETAIL_FALLOFF_FIELDS =", 1)[1]
    fields = fields.split("] as const", 1)[0]
    for key, reference, initial, minimum, maximum, step in settings:
        if reference not in ("stockReach", "stockStart", "reliefReach", "reliefStart"):
            continue
        field = re.search(r'key: "' + reference + r'"(.*?)\}', fields, re.S)
        assert field, (reference, "missing reference range")
        values = [
            re.search(r'\b' + name + r':\s*([\d.]+)', field[1])
            for name in ("min", "max", "step")
        ]
        assert all(values), reference
        assert tuple(float(value[1]) for value in values) == (minimum, maximum, step)
