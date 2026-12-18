"""Compile and link the MapGenius rendering shaders when glslang is available."""
import pathlib
import re
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
validator = sys.argv[1]
shader = (root / "src/render/shader.cpp").read_text()
# GLSL linking cannot detect runtime texture-unit aliases. A single point
# light used to invalidate all subsequent default-shader draws on Katabatic.
renderer = (root / "src/render/renderer.cpp").read_text()
terrain = (root / "src/render/terrain.cpp").read_text()
falloff = int(re.search(r'constexpr int32_t falloffUnit = (\d+);', renderer)[1])
assert 'glActiveTexture(GL_TEXTURE0 + falloffUnit)' in renderer
assert 'setUniform("uLightFalloff", falloffUnit)' in renderer
for source, name in ((shader, "difProbeDirections"), (terrain, "uOverlayDetailORM"),
                     (shader, "uRoomReflection"), (shader, "uShadowMap"), (shader, "uFogNoise")):
    unit = int(re.search(r'setUniform\("' + name + r'", \(int32_t\)(\d+)\)', source)[1])
    if unit == falloff:
        raise AssertionError(f"Dynamic light falloff collides with {name} on unit {unit}")
probe = (root / "src/render/dif_probe_shader.h").read_text().split('R"PROBE(', 1)[1].split(')PROBE";', 1)[0]
for river_path in (
    "float channel = 1.0 - exp(-0.32 * max(mapGeniusRiverDepth, 0.0) / underwaterCosine);",
    "float bodyOpacity = mix(0.055, 1.0, channel);",
    "keep = 1.0 - (1.0 - keep) * bodyOpacity;",
    "vec3 ray = refract(-eye, mapGeniusWaterNormal, 0.75);",
    "float filtered = keep * transmitWeight * 0.66 * clamp(uOpacity, 0.0, 1.0);",
    "color += bed * filtered;",
    "return max(0.0, surface - bed + 0.35 * (bed - 0.25 * total));",
    "mapGeniusRiverDepth = roundedRiverDepth(vWorldPos.xz, vWorldPos.y);",
):
    if river_path not in shader:
        raise AssertionError("Modern river shader is missing MapGenius optical-depth behavior: " + river_path)


def raw(name):
    match = re.search(r'static const char\* ' + name + r'\s*=\s*R"\((.*?)\)";', shader, re.S)
    if not match:
        raise ValueError("Missing shader " + name)
    return match.group(1)


def validate(directory, name, vertex, fragment):
    vert = directory / (name + ".vert")
    frag = directory / (name + ".frag")
    vert.write_text(vertex.lstrip())
    frag.write_text(fragment.lstrip())
    subprocess.run([validator, "-l", str(vert), str(frag)], check=True)


with tempfile.TemporaryDirectory() as tmp:
    directory = pathlib.Path(tmp)
    cover = (root / "src/render/modern_ground_cover.cpp").read_text()
    expected_cover_ranges = (
        "if (aShape.z < 0.5) { fadeStart = 38.0; reach = 68.0; }",
        "else if (aShape.z < 1.5) { fadeStart = 23.0; reach = 39.0; }",
        "else if (aShape.z < 2.5) { fadeStart = 22.0; reach = 36.0; }",
        "else if (aShape.z < 3.5) { fadeStart = 16.0; reach = 30.0; }",
        "else if (aShape.z < 4.5) { fadeStart = 13.0; reach = 26.0; }",
    )
    for distance_range in expected_cover_ranges:
        if distance_range not in cover:
            raise AssertionError("Ground-cover shader is missing MapGenius distance range: " + distance_range)
    def cover_shader(name):
        match = re.search(r'constexpr const char\* ' + name + r'\s*=\s*R"\((.*?)\)";', cover, re.S)
        if not match:
            raise ValueError("Missing ground cover shader " + name)
        return match.group(1)
    validate(directory, "ground_cover", cover_shader("coverVert"), cover_shader("coverFrag"))
    for name in ("default", "terrain", "water"):
        fragment = raw(name + "Frag").replace("// TORCH_WEATHER_SHARED", raw("weatherGLSL"))
        fragment = fragment.replace("// TORCH_DIF_PROBES", probe)
        validate(directory, name, raw(name + "Vert"), fragment)
    for file, pairs in (
        ("modern_snow.cpp", (("vertex", "fragment"), ("contactVertex", "contactFragment"))),
        ("modern_rain.cpp", (("vertex", "fragment"),)),
        ("modern_storm.cpp", (("vertex", "fragment"), ("contactVertex", "contactFragment"))),
        ("local_reflection.cpp", (("vertex", "fragment"),)),
        ("weather_exposure.cpp", (("vertex", "fragment"),)),
        ("snow_drifts.cpp", (("vertex", "fragment"),)),
    ):
        source = (root / "src/render" / file).read_text()
        if file == "modern_rain.cpp":
            rain_parity = (
                "float radius=uSize.x*mix(0.17,0.29,seed);",
                "vec3 sky=mix(vec3(0.39,0.48,0.59),uTint.rgb,0.62);",
                "vec3 light=sky*1.0344+uSunColor*(0.297*backlit+0.08*glint);",
            )
            for behavior in rain_parity:
                if behavior not in source:
                    raise AssertionError("Modern rain no longer matches MapGenius behavior: " + behavior)

        def embedded(name):
            match = re.search(r'constexpr const char\* ' + name + r'\s*=\s*R"GLSL\((.*?)\)GLSL";', source, re.S)
            if not match:
                raise ValueError("Missing shader " + name)
            return match.group(1)

        for vertex, fragment in pairs:
            validate(directory, file + "_" + vertex, embedded(vertex), embedded(fragment))
