#include "render/shader.h"
#include "core/console.h"
#include "render/dif_probe_shader.h"

Shader* ShaderManager::defaultShader = nullptr;
Shader* ShaderManager::terrainShader = nullptr;
Shader* ShaderManager::skyShader = nullptr;
Shader* ShaderManager::textShader = nullptr;
Shader* ShaderManager::lineShader = nullptr;
Shader* ShaderManager::shadowShader = nullptr;
Shader* ShaderManager::spriteShader = nullptr;
Shader* ShaderManager::cloudShader = nullptr;
Shader* ShaderManager::waterShader = nullptr;

static const char* defaultVert = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aUV;
layout(location = 3) in vec4 aColor;
layout(location = 4) in vec2 aUV2;
layout(location = 5) in vec3 aDIFRockChart0;
layout(location = 6) in vec3 aDIFRockChart1;
layout(location = 7) in vec3 aDIFRockChart2;
layout(location = 8) in vec4 aLeafDetail;
layout(location = 9) in vec2 aBladeWind;

uniform mat4 uProjection;
uniform mat4 uView;
uniform mat4 uModel;
uniform vec3 uDIFProbeOrigin;
uniform float uDIFProbeStep = 1.0;
uniform vec3 uCamPos = vec3(0);
uniform vec4 uModernCanopy; // base Y and inverse height in Z and W
uniform vec3 uModernCanopyWind; // downwind XZ direction and strength
uniform float uModernCanopyTime = 0.0;
uniform float uWeatherWet, uWeatherRainTime;
uniform sampler2D uRainExposure;
uniform bool uRainExposureEnabled, uAlphaTest;
uniform vec3 uRainExposureCenter;

float canopyLeafHash(vec2 key) {
    vec3 p = fract(key.xyx * vec3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yzx + 33.33);
    return fract((p.x + p.y) * p.z);
}
float canopyRainImpulse(vec2 key) {
    float seed = canopyLeafHash(key);
    float cycle = uWeatherRainTime * 1.6 + seed;
    vec2 event = vec2(seed * 127.1, floor(cycle));
    float arrival = canopyLeafHash(event.yx + 2.7);
    float age = (fract(cycle) - 0.44 * arrival) / 1.6;
    if (age <= 0.0 || age >= 0.32 || canopyLeafHash(event) >= uWeatherWet * 0.22) return 0.0;
    return exp(-14.0*age) * sin(38.0*age) * (1.0-smoothstep(0.24,0.32,age))
        * (0.74 + 0.38 * seed + 0.55 * arrival);
}
float canopyRainExposure(vec3 p) {
    if (!uRainExposureEnabled) return 1.0;
    vec2 uv = (p.xz - uRainExposureCenter.xz) / 352.0 + 0.5;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) return 1.0;
    vec2 grid = uv * 512.0 - 0.5;
    ivec2 base = ivec2(floor(grid));
    vec2 f = fract(grid);
    float a = smoothstep(-0.35,-0.07,p.y-texelFetch(uRainExposure,clamp(base,ivec2(0),ivec2(511)),0).r);
    float b = smoothstep(-0.35,-0.07,p.y-texelFetch(uRainExposure,clamp(base+ivec2(1,0),ivec2(0),ivec2(511)),0).r);
    float c = smoothstep(-0.35,-0.07,p.y-texelFetch(uRainExposure,clamp(base+ivec2(0,1),ivec2(0),ivec2(511)),0).r);
    float d = smoothstep(-0.35,-0.07,p.y-texelFetch(uRainExposure,clamp(base+ivec2(1,1),ivec2(0),ivec2(511)),0).r);
    float edge = smoothstep(0.0,0.025,min(min(uv.x,uv.y),min(1.0-uv.x,1.0-uv.y)));
    return mix(1.0,mix(mix(a,b,f.x),mix(c,d,f.x),f.y),edge);
}

// Tribes 2 shape lighting (SceneObject::installLights), gamma space and
// per vertex like the engine's fixed-function GL lights.
uniform int uShapeLightMode = 0;          // 0 sun, 1 under a roof, 2 terrain
uniform vec3 uShapeLightColor = vec3(1.0); // probed, slewed colour
uniform float uShapeBoundRadius = 1.0;
uniform vec3 uLightDir = vec3(0.5, 0.8, 0.6);
uniform vec3 uSunColor = vec3(1.0);
uniform vec3 uAmbient = vec3(0.3);
uniform vec3 uShapeInteriorDir = vec3(0.0, 1.0, 0.0); // toward the indoor light
uniform int uPointLightCount = 0;
uniform vec3 uPointLightPos[8];
uniform vec3 uPointLightColor[8];
uniform vec3 uPointLightParams[8]; // radius, screen fade, unused

out vec3 vNormal;
out vec2 vUV;
out vec2 vUV2;
out vec4 vColor;
out vec3 vWorldPos;
out vec3 vShapeLight;
out vec3 vDIFRockChart0;
out vec3 vDIFRockChart1;
out vec3 vDIFRockChart2;
out vec2 vOriginalDIFUV;
out vec3 vDifProbe;
flat out vec3 vDifReceiverNormal;

vec3 shapeLighting(vec3 n, vec3 position) {
    vec3 lighting;
    if (uShapeLightMode == 1) {
        lighting = uShapeLightColor * 0.7
            + uShapeLightColor * 0.3 * max(dot(n, uShapeInteriorDir), 0.0);
    } else {
        float brightness = uShapeLightMode == 2
            ? clamp((uShapeLightColor.r + uShapeLightColor.g + uShapeLightColor.b) / 3.0, 0.0, 1.0)
            : 1.0;
        float ambientAverage = (uAmbient.r + uAmbient.g + uAmbient.b) / 3.0;
        vec3 diffuse = uSunColor * clamp(brightness - ambientAverage, 0.0, 1.0);
        lighting = uAmbient + diffuse * max(dot(n, normalize(uLightDir)), 0.0);
    }
    // Point lights contribute colour x radius / distance.
    for (int i = 0; i < uPointLightCount; ++i) {
        float radius = uPointLightParams[i].x;
        if (radius <= 0.0) continue;
        vec3 toLight = uPointLightPos[i] - position;
        float dist = length(toLight);
        if (dist > radius + uShapeBoundRadius) continue;
        float d = max(dist, 1e-3);
        lighting += uPointLightColor[i] * (radius / d) * max(dot(n, toLight / d), 0.0);
    }
    return clamp(lighting, 0.0, 1.0);
}

void main() {
    vec3 probeNormal = length(aNormal) > 1.e-6 ? normalize(aNormal.yzx) : vec3(0, 1, 0);
    vDifReceiverNormal = probeNormal;
    vDifProbe = (aPos.yzx + probeNormal * 0.001 - uDIFProbeOrigin) / max(uDIFProbeStep, 0.001);
    vec4 worldPos = uModel * vec4(aPos, 1.0);
    if (uModernCanopy.w > 0.0) {
        float height = (worldPos.y - uModernCanopy.z) * uModernCanopy.w;
        float strength = uModernCanopyWind.z;
        if (strength > 0.0) {
            float crown = smoothstep(0.32, 1.0, height);
            float along = dot(worldPos.xz, uModernCanopyWind.xy);
            float slow = sin(along * 0.22 - uModernCanopyTime * 0.82);
            float fast = sin(along * 0.37 - uModernCanopyTime * 2.1 + 0.55 * slow);
            float gust = 0.58 + mix(0.34*slow + 0.08*fast, 0.10*slow + 0.32*fast, strength);
            float treeHeight = 1.0 / uModernCanopy.w;
            float sway = min(0.012 * treeHeight, 0.20) * crown * crown * gust;
            worldPos.xz += uModernCanopyWind.xy * strength * sway;
            if (aLeafDetail.w >= 0.0 && length(aNormal) > 0.00001) {
                vec2 blade = vec2(aLeafDetail.w - 2.0, aLeafDetail.z);
                if (aBladeWind.y > 0.0) blade = aBladeWind;
                float phase = dot(worldPos.xz, uModernCanopyWind.xy) * 0.16 - uModernCanopyTime * 1.37;
                float flutter = sin(2.13 * uModernCanopyTime + phase * 0.32 + blade.x);
                vec3 leafNormal = normalize(mat3(uModel) * aNormal);
                worldPos.xyz += leafNormal * (blade.y * strength * (0.15 + 0.11*gust) * flutter);
            }
        }
        if (uAlphaTest && uWeatherWet > 0.0) {
            vec2 windUv = aUV + (aLeafDetail.w >= 0.0 ? aLeafDetail.xy : vec2(0.0));
            float tip = clamp(1.0-windUv.y,0.0,1.0);
            if (tip > 0.0) {
                vec2 key = floor(worldPos.xz * 0.7) + floor(worldPos.y * 0.6) * vec2(7.1,-2.3);
                float impulse = canopyRainImpulse(key);
                if (impulse != 0.0)
                    worldPos.y -= 0.033 * tip * tip * impulse * canopyRainExposure(worldPos.xyz);
            }
        }
    }
    gl_Position = uProjection * uView * worldPos;
    vNormal = mat3(uModel) * aNormal;
    vUV = aUV;
    vUV2 = aUV2;
    vDIFRockChart0 = aDIFRockChart0;
    vDIFRockChart1 = aDIFRockChart1;
    vDIFRockChart2 = aDIFRockChart2;
    vOriginalDIFUV = aLeafDetail.xy;
    vColor = aColor;
    vWorldPos = worldPos.xyz;
    vec3 n = length(vNormal) > 1e-6 ? normalize(vNormal) : vec3(0.0, 1.0, 0.0);
    vShapeLight = shapeLighting(n, worldPos.xyz);
}
)";

// Shared by terrain, water and the default world shader to keep the
// lighting policy the same without mixing up their stock fog equations.
static const char* weatherGLSL = R"(
uniform sampler2DShadow uShadowMap;
uniform mat4 uShadowMatrix;
uniform bool uShadowedFog;
uniform bool uVolumetricFog;
uniform float uFogShadowStrength = 1.0;
uniform float uFogVariation = 0.5;
uniform vec3 uFogSunShare;
uniform vec3 uFogSunDirection;
uniform vec3 uFogWindOffset;
uniform sampler2D uFogCloudMap;
uniform vec4 uFogCloudProjection;
uniform vec3 uFogCloudOffset;
uniform float uFogCloudStrength;
uniform sampler3D uFogNoise;
uniform float uSunHazeStrength = 0.0;
uniform float uWeatherWet;
uniform float uWeatherRainTime;
uniform sampler2D uRainExposure;
uniform bool uRainExposureEnabled;
uniform vec3 uRainExposureCenter;
uniform float uWeatherSnow;
uniform vec3 uWeatherFlash;
uniform vec3 uWeatherFlashOrigin;
uniform float uWeatherFlashRadius;

float fogSunAt(vec3 point) {
    vec4 h = uShadowMatrix * vec4(point, 1.0);
    vec3 q = h.xyz / max(h.w, 0.001);
    if (any(lessThan(q, vec3(0.0))) || any(greaterThan(q, vec3(1.0)))) return 1.0;
    return texture(uShadowMap, vec3(q.xy, q.z - 0.0009));
}

vec3 weatherFlashAt(vec3 point) {
    if (max(uWeatherFlash.r, max(uWeatherFlash.g, uWeatherFlash.b)) <= 0.0) return vec3(0.0);
    vec3 d = (point - uWeatherFlashOrigin) / max(uWeatherFlashRadius, 1.0);
    float reach = max(1.0 - dot(d, d), 0.0);
    return uWeatherFlash * (reach * reach);
}

float fogNoise(vec3 p) {
    return texture(uFogNoise, p / 32.0).r;
}

// Cumulative mission extinction at a point along the sight line.
float fogMass(vec3 camera, vec3 p, float nearDist, float farDist, vec4 v0, vec4 v1, vec4 v2) {
    float dist = length(p - camera);
    float haze = 0.0;
    if (nearDist >= 0.0 && farDist > nearDist) {
        float r = clamp((dist - nearDist) / (farDist - nearDist), 0.0, 1.0);
        haze = r * (2.0 - r);
    }
    vec4 bands[3] = vec4[3](v0, v1, v2);
    float volume = 0.0, dy = abs(p.y - camera.y);
    for (int i = 0; i < 3; ++i) {
        vec4 v = bands[i];
        if (v.x <= 0.0 || v.z <= v.y) continue;
        if (dy > 0.01) {
            float overlap = max(0.0, min(max(camera.y, p.y), v.z) -
                                     max(min(camera.y, p.y), v.y));
            volume += dist * overlap / dy * v.x * v.w;
        } else if (camera.y >= v.y && camera.y <= v.z) volume += dist * v.x * v.w;
    }
    volume = clamp(volume, 0.0, 1.0);
    return volume + min(haze, 1.0 - volume);
}

vec3 weatherFogColor(vec3 source, vec3 camera, vec3 point, inout float opacity, float volume,
                     float nearDist, float farDist, vec4 v0, vec4 v1, vec4 v2) {
    if (opacity <= 0.0) return source;
    vec3 outColor = source;
    if (uVolumetricFog) {
        vec3 ray = point - camera;
        float mass = 0.0, blocked = 0.0, variation = 0.0, weightSum = 0.0;
        // Short intervals near the eye preserve thin height bands. Weight
        // samples by extinction so clear air contributes no shadow or noise.
        float phase = fract(dot(mod(floor(gl_FragCoord.xy), 4.0), vec2(0.25, 0.0625)));
        for (int i = 0; i < 8; ++i) {
            float end = float(i + 1) / 8.0;
            float next = fogMass(camera, camera + ray * (end * end), nearDist, farDist, v0, v1, v2);
            float weight = max(0.0, next - mass);
            if (weight > 0.0) {
                float a = float(i) / 8.0;
                vec3 p = camera + ray * mix(a * a, end * end, 0.25 + 0.5 * phase);
                if (uFogShadowStrength > 0.0) {
                    float sun = uShadowedFog ? fogSunAt(p) : 1.0;
                    if (uFogCloudStrength > 0.0) {
                        vec2 cloud = p.xz + uFogCloudProjection.xy * max(uFogCloudProjection.z - p.y, 0.0);
                        vec2 uv = -cloud.yx * uFogCloudProjection.w + uFogCloudOffset.xy;
                        sun *= 1.0 - smoothstep(0.15, 0.85, texture(uFogCloudMap, uv).a) * uFogCloudStrength;
                    }
                    blocked += weight * (1.0 - sun);
                }
                if (uFogVariation > 0.0) {
                    vec3 q = (p - uFogWindOffset) * vec3(0.030, 0.070, 0.030);
                    float n = 0.72 * fogNoise(q) + 0.28 * fogNoise(q * 2.13);
                    variation += weight * (2.0 * smoothstep(0.27, 0.73, n) - 1.0);
                }
                weightSum += weight;
            }
            mass = next;
            if (mass >= 1.0) break;
        }
        if (weightSum > 0.0) {
            float occluded = clamp(blocked / weightSum, 0.0, 1.0);
            outColor *= 1.0 - uFogSunShare * occluded * clamp(uFogShadowStrength, 0.0, 1.0);
            float noise = clamp(variation / weightSum, -1.0, 1.0);
            opacity = clamp(opacity + opacity * (1.0 - opacity) * noise * uFogVariation, 0.0, 1.0);
        }
    }
    float mu = clamp(dot(normalize(point - camera + vec3(0, 0.0001, 0)),
                         normalize(uFogSunDirection + vec3(0, 0.0001, 0))), -1.0, 1.0);
    float phase = inversesqrt(max(0.2025, 1.3025 - 1.1 * mu));
    float aerosol = 0.091125 * phase * phase * phase;
    outColor += (1.0 - clamp(outColor, 0.0, 1.0)) * uSunColor *
                (uSunHazeStrength * 0.70 * aerosol);
    return outColor + 0.75 * weatherFlashAt(mix(camera, point, 0.55));
}

float rainExposureAt(vec3 point) {
    if (!uRainExposureEnabled) return 1.0;
    vec2 uv = (point.xz - uRainExposureCenter.xz) / 352.0 + 0.5;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) return 1.0;
    vec2 grid = uv * 512.0 - 0.5;
    ivec2 base = ivec2(floor(grid));
    vec2 f = fract(grid);
    float a = smoothstep(-0.35, -0.07, point.y - texelFetch(uRainExposure, clamp(base, ivec2(0), ivec2(511)), 0).r);
    float b = smoothstep(-0.35, -0.07, point.y - texelFetch(uRainExposure, clamp(base + ivec2(1, 0), ivec2(0), ivec2(511)), 0).r);
    float c = smoothstep(-0.35, -0.07, point.y - texelFetch(uRainExposure, clamp(base + ivec2(0, 1), ivec2(0), ivec2(511)), 0).r);
    float d = smoothstep(-0.35, -0.07, point.y - texelFetch(uRainExposure, clamp(base + ivec2(1, 1), ivec2(0), ivec2(511)), 0).r);
    float edge = smoothstep(0.0, 0.025, min(min(uv.x, uv.y), min(1.0 - uv.x, 1.0 - uv.y)));
    return mix(1.0, mix(mix(a, b, f.x), mix(c, d, f.x), f.y), edge);
}

float rainHash(vec2 p) {
    vec3 q = fract(vec3(p.xyx) * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return fract((q.x + q.y) * q.z);
}

vec2 rainRingCell(vec2 local, vec2 cell, float edge, float chance, float scale) {
    float seed = rainHash(cell);
    float cycle = uWeatherRainTime * mix(0.94, 2.1, seed) + seed * 37.0;
    float age = fract(cycle);
    if (rainHash(cell + floor(cycle) * vec2(0.713, -0.371)) >
        clamp(uWeatherWet * chance, 0.0, 0.96) || age > 0.54) return vec2(0.0);
    vec2 center = 0.30 + 0.40 * vec2(seed, rainHash(cell + vec2(7.2, 3.8)));
    vec2 delta = (local - center) / scale;
    float dist = length(delta);
    float radius = mix(0.10, 0.24, rainHash(cell + vec2(-8.2, 1.6))) * age / 0.54;
    float band = 1.0 - smoothstep(edge * 0.45, edge, abs(dist - radius));
    float damping = smoothstep(0.015, 0.07, age) * (1.0 - smoothstep(0.18, 0.54, age));
    return delta / max(0.001, dist) * clamp((dist - radius) / edge, -1.0, 1.0) * band * damping;
}

vec2 rainRingSlope(vec2 world, float spacing, vec2 offset, float footprint, float chance, float scale) {
    vec2 grid = world / spacing + offset, cell = floor(grid), local = fract(grid);
    float edge = 0.016 + min(0.045, footprint / (spacing * scale));
    vec2 slope = rainRingCell(local, cell, edge, chance, scale);
    vec2 nearCenter = min(local, 1.0 - local) + 0.30;
    vec2 side = sign(local - 0.5);
    float reach = scale * (0.24 + edge);
    if (scale > 1.0 && nearCenter.x < reach)
        slope += rainRingCell(local - vec2(side.x, 0.0), cell + vec2(side.x, 0.0), edge, chance, scale);
    if (scale > 1.0 && nearCenter.y < reach)
        slope += rainRingCell(local - vec2(0.0, side.y), cell + vec2(0.0, side.y), edge, chance, scale);
    if (scale > 1.0 && dot(nearCenter, nearCenter) < reach * reach)
        slope += rainRingCell(local - side, cell + side, edge, chance, scale);
    return slope;
}

vec2 rainRipples(vec3 point, bool water) {
    float footprint = max(length(dFdx(point.xz)), length(dFdy(point.xz)));
    float detail = 1.0 - smoothstep(0.072, 0.27, footprint);
    if (uWeatherWet <= 0.0 || detail <= 0.0) return vec2(0.0);
    detail *= rainExposureAt(point);
    if (!water)
        return rainRingSlope(point.xz, 1.32, vec2(3.21, -1.74), footprint, 0.16, 1.0) * detail * uWeatherWet;
    vec2 a = rainRingSlope(point.xz, 1.32, vec2(0.37, 0.63), footprint, 0.78, 2.0);
    vec2 b = rainRingSlope(point.xz, 1.90, vec2(7.81, -11.25), footprint, 0.78, 2.0);
    return (a + b * 0.83) * (0.46 * detail * uWeatherWet);
}

vec3 rainSurface(vec3 lit, vec3 n, vec3 point, vec3 camera, vec3 sun, float sunVisibility) {
    float grazingWet = uWeatherWet * smoothstep(0.15, 0.87, n.y);
    if (grazingWet <= 0.0) return lit;
    grazingWet *= rainExposureAt(point);
    vec2 ripple = rainRipples(point, false) * smoothstep(0.78, 0.98, n.y);
    n = normalize(n + vec3(ripple.x, 0.0, ripple.y) * 0.52);
    lit *= 1.0 + 0.35 * dot(ripple, vec2(0.6, 0.8));
    vec3 viewDir = normalize(camera - point + vec3(0.0, 0.001, 0.0));
    vec3 H = sun + viewDir;
    H /= max(length(H), 0.001);
    float glint = pow(max(dot(n, H), 0.0), 19.0) *
                  max(dot(n, sun), 0.0) * sunVisibility;
    float fresnel = pow(1.0 - clamp(dot(n, viewDir), 0.0, 1.0), 4.0);
    return lit * (1.0 - 0.26 * grazingWet) +
           vec3(0.82, 0.90, 1.0) * grazingWet * (0.18 * glint + 0.023 * fresnel);
}

vec3 snowSurface(vec3 lit, vec3 n, vec3 point) {
    if (uWeatherSnow <= 0.0) return lit;
    float facing = smoothstep(0.35, 0.9, n.y);
    vec2 p = point.xz * 0.16, cell = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = fract(sin(dot(cell, vec2(12.9898, 78.233))) * 43758.5453);
    float b = fract(sin(dot(cell + vec2(1, 0), vec2(12.9898, 78.233))) * 43758.5453);
    float c = fract(sin(dot(cell + vec2(0, 1), vec2(12.9898, 78.233))) * 43758.5453);
    float d = fract(sin(dot(cell + vec2(1, 1), vec2(12.9898, 78.233))) * 43758.5453);
    float drift = mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
    float cover = uWeatherSnow * facing * mix(0.72, 1.0, drift);
    float luminance = dot(lit, vec3(0.2126, 0.7152, 0.0722));
    return mix(lit, vec3(0.88, 0.94, 1.0) * sqrt(max(luminance, 0.0)),
               clamp(cover * 0.72, 0.0, 1.0));
}
)";

static std::string withWeather(const char* source) {
    std::string text(source);
    constexpr const char* tag = "// TORCH_WEATHER_SHARED";
    text.replace(text.find(tag), std::char_traits<char>::length(tag), weatherGLSL);
    return text;
}

static std::string withDIFProbes(const char* source) {
    std::string text = withWeather(source);
    constexpr const char* tag = "// TORCH_DIF_PROBES";
    text.replace(text.find(tag), std::char_traits<char>::length(tag), difProbeGLSL);
    return text;
}

static const char* defaultFrag = R"(
#version 330 core
in vec3 vNormal;
in vec2 vUV;
in vec2 vUV2;
in vec4 vColor;
in vec3 vWorldPos;
in vec3 vShapeLight;
in vec3 vDIFRockChart0;
in vec3 vDIFRockChart1;
in vec3 vDIFRockChart2;
in vec2 vOriginalDIFUV;
// TORCH_DIF_PROBES
uniform bool uDIFProbes = false;
uniform mat4 uModel;

uniform sampler2D uTexture;
uniform sampler2D uLightmap;
uniform sampler2D uOriginalDIFMap;
uniform int uDIFMapView = 0;
uniform bool uHasOriginalDIFMap = false;
uniform sampler2D uEnvMap;
uniform samplerCube uRoomReflection;
uniform bool uUseRoomReflection = false;
uniform vec3 uRoomOrigin,uRoomMin,uRoomMax;
uniform bool uUseTexture;
uniform bool uUseLightmap = false;
uniform bool uInterior = false;
uniform bool uInteriorOutsideVisible = false;
uniform bool uModernInterior = false;
uniform bool uInteriorFixture = false;
uniform float uExteriorLightmapFill = 1.0;
uniform float uExteriorFixtureGlow = 0.5;
uniform float uDIFLightmapExposure = 0.0;
uniform float uDIFSunExposure = 0.0;
uniform float uDIFSkyExposure = 0.0;
uniform bool uInteriorRockBlend = false;
uniform float uRockEdgeWidth = 1.0;
uniform int uInteriorRockFamily = 0;
uniform vec4 uInteriorGroundBounce = vec4(0.0); // RGB, sampled ground height
uniform bool uUseEnvMap = false;
uniform bool uSelfIlluminated = false;
uniform vec3 uLightDir = vec3(0.5, 0.8, 0.6);
uniform vec3 uSunColor = vec3(1.0);
uniform vec3 uAmbient = vec3(0.3);
uniform vec3 uCamPos = vec3(0);
uniform vec4 uTint = vec4(1.0);
uniform vec3 uUVShift = vec3(0.0); // cloak texture scroll
uniform int uPointLightCount = 0;
uniform vec3 uPointLightPos[8];
uniform vec3 uPointLightColor[8];
uniform vec3 uPointLightParams[8]; // radius, screen fade, unused
uniform sampler2D uLightFalloff;
// The engine's terrain/interior light pass (TerrainRender::buildLightArray,
// InteriorInstance::renderObject): each light within R of a triangle's plane
// adds a disc of radius sqrt(R^2 - d^2) textured with lightFalloffMono,
// coloured by the light, alpha (R - d) / R, blended ONE onto the fogged
// frame in gamma space, with no N.L term.
vec3 projectedLightDiscs(vec3 position) {
    vec3 planeNormal = normalize(cross(dFdx(position), dFdy(position)));
    vec3 sum = vec3(0.0);
    for (int i = 0; i < uPointLightCount; ++i) {
        float radius = uPointLightParams[i].x;
        float screenFade = uPointLightParams[i].y;
        if (radius <= 0.0 || screenFade <= 0.0) continue;
        vec3 toFragment = position - uPointLightPos[i];
        float alongNormal = dot(planeNormal, toFragment);
        float planeDistance = abs(alongNormal);
        if (planeDistance >= radius) continue;
        float discRadius = sqrt(radius * radius - planeDistance * planeDistance);
        float t = length(toFragment - planeNormal * alongNormal) / discRadius;
        if (t >= 1.0) continue;
        float falloff = texture(uLightFalloff, vec2(0.5 + 0.5 * t, 0.5)).r;
        sum += falloff * uPointLightColor[i] * screenFade * ((radius - planeDistance) / radius);
    }
    return sum;
}

uniform bool uFogEnabled = false;
uniform vec3 uFogColor = vec3(0.75, 0.8, 0.85);
uniform float uFogDensity = 0.01;
uniform float uFogStart = -1.0;
uniform float uFogEnd = -1.0;
uniform vec4 uFogVolume0 = vec4(0.0);
uniform vec4 uFogVolume1 = vec4(0.0);
uniform vec4 uFogVolume2 = vec4(0.0);
uniform float uScreenDoor = 0.0;

// TORCH_WEATHER_SHARED
uniform float uShadowStrength = 0.5;

uniform float uMetallic = 0.0;
uniform float uRoughness = 0.5;
uniform bool uUseShapeNormalMap = false;
uniform sampler2D uShapeNormalMap;
uniform bool uUseShapeBaseColorMap = false;
uniform sampler2D uShapeBaseColorMap;
uniform bool uUseShapeRoughnessMap = false;
uniform sampler2D uShapeRoughnessMap;
uniform bool uShapeRoughnessGreenChannel = false;
uniform bool uUseShapeWeatheringMap = false;
uniform sampler2D uShapeWeatheringMap;
uniform bool uUseShapeORMMap = false;
uniform sampler2D uShapeORMMap;
uniform bool uUseRockMacroNormal = false;
uniform sampler2D uRockMacroNormal;
uniform bool uUseModernSurfaceMaps = false;
uniform bool uAlphaTest = false;
uniform float uAlphaTestThreshold = 0.0001;
uniform vec4 uModernCanopy;
uniform int uShapeLightMode = 0;
uniform float uReflectionAmount = 0.0;
uniform bool uDebugInterior = false;
uniform bool uDebugLightmap = false;
uniform bool uDebugTex = false;
uniform bool uDebugTexColor = false;
uniform bool uDebugTexOnly = false;
uniform bool uDebugLightmapContent = false;

out vec4 FragColor;

float interiorRockHash(vec2 p) {
    vec3 h = fract(vec3(p.xyx) * vec3(0.1031, 0.11369, 0.13787));
    h += dot(h, h.yzx + 19.19);
    return fract((h.x + h.y) * h.z);
}

float interiorRockNoise(vec2 p) {
    vec2 cell=floor(p), f=fract(p); f=f*f*(3.0-2.0*f);
    return mix(mix(interiorRockHash(cell),interiorRockHash(cell+vec2(1,0)),f.x),
               mix(interiorRockHash(cell+vec2(0,1)),interiorRockHash(cell+vec2(1)),f.x),f.y);
}

vec3 interiorRockWeights() {
    if (!uInterior || !uInteriorRockBlend) return vec3(0.0);
    float width = max(uRockEdgeWidth, 0.001);
    return 1.0 - smoothstep(vec3(0.0), vec3(width),
        vec3(vDIFRockChart0.z, vDIFRockChart1.z, vDIFRockChart2.z));
}

vec3 shapeSurfaceNormal(vec3 geometricNormal) {
    vec3 N = normalize(geometricNormal);
    if (uUseShapeNormalMap) {
        vec3 dp1 = dFdx(vWorldPos), dp2 = dFdy(vWorldPos);
        vec3 weights=interiorRockWeights(), result=vec3(0.0);
        float total=1.0+dot(weights,vec3(1.0));
        vec2 uvs[4]=vec2[4](vUV,vDIFRockChart0.xy,vDIFRockChart1.xy,vDIFRockChart2.xy);
        for(int i=0;i<4;++i){
            float weight=i==0?1.0:weights[i-1]; if(weight<=0.0)continue;
            vec2 duv1=dFdx(uvs[i]),duv2=dFdy(uvs[i]);
            vec3 tangent=dp1*duv2.y-dp2*duv1.y, bitangent=-dp1*duv2.x+dp2*duv1.x;
            if(dot(tangent,tangent)<1e-10||dot(bitangent,bitangent)<1e-10)continue;
            vec3 tangentNormal=texture(uShapeNormalMap,uvs[i]).xyz*2.0-1.0;
            result+=weight*normalize(mat3(normalize(tangent),normalize(bitangent),N)*tangentNormal);
        }
        N=normalize(result/total);
    }
    if(uUseRockMacroNormal && uInterior) {
        vec3 base=normalize(geometricNormal);
        vec3 axes=smoothstep(vec3(0.18),vec3(0.85),abs(base));
        axes/=max(dot(axes,vec3(1.0)),1e-6);
        vec3 p=vWorldPos/14.0, dx=dFdx(p), dy=dFdy(p), slope=vec3(0.0);
        if(axes.x>0.0) {
            vec3 n=textureGrad(uRockMacroNormal,p.zy,dx.zy,dy.zy).rgb*2.0-1.0;
            slope.zy+=axes.x*n.xy/max(n.z,0.1);
        }
        if(axes.y>0.0) {
            vec3 n=textureGrad(uRockMacroNormal,p.zx,dx.zx,dy.zx).rgb*2.0-1.0;
            slope.zx+=axes.y*n.xy/max(n.z,0.1);
        }
        if(axes.z>0.0) {
            vec3 n=textureGrad(uRockMacroNormal,p.xy,dx.xy,dy.xy).rgb*2.0-1.0;
            slope.xy+=axes.z*n.xy/max(n.z,0.1);
        }
        vec3 tilt=slope-base*dot(slope,base);
        float coverage=uInteriorRockBlend?0.75:1.0;
        N=normalize(N+tilt*(0.34*coverage)*max(dot(N,base),0.0));
    }
    return N;
}

float shapeSurfaceRoughness() {
    vec3 w=interiorRockWeights(); float total=1.0+dot(w,vec3(1.0));
    float base=uUseShapeORMMap?texture(uShapeORMMap,vUV).g:uUseShapeRoughnessMap?(uShapeRoughnessGreenChannel?texture(uShapeRoughnessMap,vUV).g:texture(uShapeRoughnessMap,vUV).r):uRoughness;
    float r0=uUseShapeORMMap?texture(uShapeORMMap,vDIFRockChart0.xy).g:uUseShapeRoughnessMap?(uShapeRoughnessGreenChannel?texture(uShapeRoughnessMap,vDIFRockChart0.xy).g:texture(uShapeRoughnessMap,vDIFRockChart0.xy).r):uRoughness;
    float r1=uUseShapeORMMap?texture(uShapeORMMap,vDIFRockChart1.xy).g:uUseShapeRoughnessMap?(uShapeRoughnessGreenChannel?texture(uShapeRoughnessMap,vDIFRockChart1.xy).g:texture(uShapeRoughnessMap,vDIFRockChart1.xy).r):uRoughness;
    float r2=uUseShapeORMMap?texture(uShapeORMMap,vDIFRockChart2.xy).g:uUseShapeRoughnessMap?(uShapeRoughnessGreenChannel?texture(uShapeRoughnessMap,vDIFRockChart2.xy).g:texture(uShapeRoughnessMap,vDIFRockChart2.xy).r):uRoughness;
    float roughness=(base+w.x*r0+w.y*r1+w.z*r2)/total;
    if(uUseShapeWeatheringMap) {
        vec4 detail=texture(uShapeWeatheringMap,vUV*vec2(2.0,3.0));
        roughness+=0.08*(detail.g-0.5)+0.04*(detail.b-0.5);
    }
    return clamp(roughness, 0.04, 1.0);
}

float shapeSurfaceMetallic() {
    if(!uUseShapeORMMap)return clamp(uMetallic,0.0,1.0);
    vec3 w=interiorRockWeights();float t=1.0+dot(w,vec3(1.0));
    return clamp((texture(uShapeORMMap,vUV).b+w.x*texture(uShapeORMMap,vDIFRockChart0.xy).b+
        w.y*texture(uShapeORMMap,vDIFRockChart1.xy).b+w.z*texture(uShapeORMMap,vDIFRockChart2.xy).b)/t,0.0,1.0);
}

float shapeSurfaceOcclusion() {
    if(!uUseShapeORMMap)return 1.0;
    vec3 w=interiorRockWeights();float t=1.0+dot(w,vec3(1.0));
    return clamp((texture(uShapeORMMap,vUV).r+w.x*texture(uShapeORMMap,vDIFRockChart0.xy).r+
        w.y*texture(uShapeORMMap,vDIFRockChart1.xy).r+w.z*texture(uShapeORMMap,vDIFRockChart2.xy).r)/t,0.0,1.0);
}

uniform float uFogRowBase = 0.0;
uniform float uFogRowStep = 0.0;
// Volume fog at one height: the distance travelled through each volume's
// height band (similar triangles), times percentage / visibleDistance.
float fogVolumesAt(float height, float dist) {
    float result = 0.0;
    vec4 volumes[3] = vec4[3](uFogVolume0, uFogVolume1, uFogVolume2);
    float deltaY = abs(height - uCamPos.y);
    for (int i = 0; i < 3; ++i) {
        vec4 volume = volumes[i];
        if (volume.x <= 0.0 || volume.z <= volume.y) continue;
        if (deltaY > 0.01) {
            float low = max(min(uCamPos.y, height), volume.y);
            float high = min(max(uCamPos.y, height), volume.z);
            if (high > low) result += dist * (high - low) / deltaY * volume.x * volume.w;
        } else if (uCamPos.y >= volume.y && uCamPos.y <= volume.z) {
            result += dist * volume.x * volume.w;
        }
    }
    return min(result, 1.0);
}
// SceneGraph::buildFogTexture samples volume fog into 64 rows spanning the
// terrain's height range and filters bilinearly: blend the two nearest rows.
float torqueVolumeFog(float height, float dist) {
    if (uFogRowStep <= 0.0) return fogVolumesAt(height, dist);
    float rowF = (height - uFogRowBase) / uFogRowStep;
    float row0 = floor(rowF);
    float h0 = uFogRowBase + row0 * uFogRowStep;
    return mix(fogVolumesAt(h0, dist), fogVolumesAt(h0 + uFogRowStep, dist), rowF - row0);
}

float authoredVolumeFog(vec3 point) {
    return torqueVolumeFog(point.y, length(point - uCamPos));
}

// Torque SceneState::getHaze: none within fogDistance, then a quadratic
// ramp to visibleDistance (geometry beyond it is not drawn).
float torqueHaze(float distance) {
    if (uFogStart < 0.0 || uFogEnd <= uFogStart || distance <= uFogStart) return 0.0;
    float f = (distance - uFogStart) / (uFogEnd - uFogStart) - 1.0;
    return clamp(1.0 - f * f, 0.0, 1.0);
}

uniform bool uFogAdditive = false;

vec3 applyAuthoredFog(vec3 color, float distance) {
    if (uFogStart >= 0.0 && uFogEnd > uFogStart && distance >= uFogEnd) discard;
    float haze = torqueHaze(distance);
    float volume = authoredVolumeFog(vWorldPos);
    float factor = volume + min(haze, 1.0 - volume);
    // Additive and subtractive materials fade by 1 - fog instead of mixing
    // toward the fog colour (tsMesh.cc disables their fog stage).
    if (uFogAdditive) return color * (1.0 - factor);
    vec3 fogTint = weatherFogColor(uFogColor, uCamPos, vWorldPos, factor, volume,
                                   uFogStart, uFogEnd, uFogVolume0, uFogVolume1, uFogVolume2);
    return mix(color, fogTint, factor);
}

float shadowPCF(vec4 shadowCoord) {
    vec3 sc = shadowCoord.xyz / shadowCoord.w;
    if (sc.x < 0.0 || sc.x > 1.0 || sc.y < 0.0 || sc.y > 1.0 || sc.z < 0.0 || sc.z > 1.0) return 1.0;
    float s = 0.0;
    vec2 texelSize = 1.0 / vec2(textureSize(uShadowMap, 0));
    for (int x = -1; x <= 1; x++) {
        for (int y = -1; y <= 1; y++) {
            s += texture(uShadowMap, vec3(sc.xy + vec2(x, y) * texelSize, sc.z - 0.002));
        }
    }
    return s / 9.0;
}

void main() {
    vec4 texColor = uUseTexture ? texture(uTexture, vUV + uUVShift.xy) : vec4(1.0);
    if (uUseTexture && uUseShapeBaseColorMap)
        texColor = texture(uShapeBaseColorMap, vUV + uUVShift.xy);
    vec4 col = vColor * texColor * uTint;
    if (uInterior && uInteriorRockBlend && uUseTexture) {
        vec3 charts = vec3(vDIFRockChart0.z, vDIFRockChart1.z, vDIFRockChart2.z);
        vec3 weights = 1.0 - smoothstep(vec3(0.0), vec3(max(uRockEdgeWidth, 0.001)), charts);
        float total = 1.0 + dot(weights, vec3(1.0));
        vec3 borrowed = vec3(0.0);
        if (weights.x > 0.0) borrowed += weights.x * (uUseShapeBaseColorMap
            ? texture(uShapeBaseColorMap, vDIFRockChart0.xy + uUVShift.xy).rgb
            : texture(uTexture, vDIFRockChart0.xy + uUVShift.xy).rgb);
        if (weights.y > 0.0) borrowed += weights.y * (uUseShapeBaseColorMap
            ? texture(uShapeBaseColorMap, vDIFRockChart1.xy + uUVShift.xy).rgb
            : texture(uTexture, vDIFRockChart1.xy + uUVShift.xy).rgb);
        if (weights.z > 0.0) borrowed += weights.z * (uUseShapeBaseColorMap
            ? texture(uShapeBaseColorMap, vDIFRockChart2.xy + uUVShift.xy).rgb
            : texture(uTexture, vDIFRockChart2.xy + uUVShift.xy).rgb);
        col.rgb = vColor.rgb * uTint.rgb * (texColor.rgb + borrowed) / total;
    }
    if (uModernInterior && uInteriorOutsideVisible && uInteriorRockFamily > 0 && uUseTexture) {
        float mossFamily=uInteriorRockFamily==2?1.0:0.0;
        float ledge=smoothstep(mix(0.60,0.30,mossFamily),mix(0.91,0.76,mossFamily),normalize(vNormal).y);
        vec2 p=vWorldPos.xz+vWorldPos.y*vec2(0.12,-0.09);
        float broad=interiorRockNoise(p*0.56);
        float cushion=interiorRockNoise(p*3.2+1.7*broad);
        float tufts=interiorRockNoise(p*7.0);
        float edge=0.60*broad+0.32*cushion+0.08*tufts;
        float deposit=ledge*smoothstep(0.50,0.70,edge);
        vec3 soil=uInteriorRockFamily==3?vec3(0.25,0.20,0.17):
                  uInteriorRockFamily==2?vec3(0.39,0.34,0.23):vec3(0.53,0.40,0.28);
        vec3 green=mix(vec3(0.045,0.054,0.021),vec3(0.13,0.15,0.050),0.65*cushion+0.35*tufts);
        vec3 finish=mix(soil,green,mossFamily);
        col.rgb=mix(col.rgb,finish,deposit*(mossFamily>0.5?0.62:0.48));
    }
    if (uDebugInterior) {
        FragColor = vec4(1.0, 0.0, 0.0, 1.0);
        return;
    }
    if (uDebugLightmap) {
        // Show lightmap UVs as color: red=U, green=V, blue=0
        // Output raw UV2 (not fract) to see actual values
        FragColor = vec4(clamp(vUV2.x, 0.0, 1.0), clamp(vUV2.y, 0.0, 1.0), 0.0, 1.0);
        return;
    }
    if (uDebugTex) {
        // Show raw UV1 values: red=U, green=V (wrapped to [0,1] for visualization)
        float u = fract(vUV.x);
        float vv = fract(vUV.y);
        FragColor = vec4(u, vv, 0.0, 1.0);
        return;
    }
    if (uDebugTexColor) {
        vec4 texColor = uUseTexture ? texture(uTexture, vUV) : vec4(1.0);
        if (uUseTexture) {
            vec2 ts = vec2(textureSize(uTexture, 0));
            // Encode: R = fract(UV.x)*255/256, G = fract(UV.y)*255/256, B = texColor.r
            FragColor = vec4(fract(vUV.x), fract(vUV.y), texColor.r, 1.0);
        } else
            FragColor = vec4(0.5, 0.5, 0.5, 1.0);
        return;
    }
    if (uDebugTexOnly) {
        // Render texture only, no lightmap
        vec4 texColor = uUseTexture ? texture(uTexture, vUV) : vec4(1.0);
        FragColor = vec4(texColor.rgb * 0.3, texColor.a);
        return;
    }
    if (uDebugLightmapContent) {
        vec3 lm = texture(uLightmap, vUV2).rgb;
        if (uUseLightmap)
            FragColor = vec4(lm, 1.0);
        else
            FragColor = vec4(0.5, 0.5, 0.5, 1.0);
        return;
    }
    if (uInterior && uDIFMapView == 1) {
        FragColor = vec4(uHasOriginalDIFMap ? texture(uOriginalDIFMap, vOriginalDIFUV).rgb : vec3(0.0), 1.0);
        return;
    }
    if (uSelfIlluminated && !(uInterior && uDIFMapView != 0)) {
        FragColor = vec4(col.rgb, col.a);
    } else if (uInterior) {
        // Torque interior (.dif) formula — output = clamp(lighting * texture).
        // lighting = clamp(sceneLighting) + lightmap  (sceneLighting in gamma
        // space: sunColor*NdotL + ambient). Matches t2-mapper interiorMaterial.ts.
        vec3 N = shapeSurfaceNormal(vNormal);
        vec3 L = normalize(uLightDir);
        float NdotL = max(dot(N, L), 0.0);

        // The sun shadow map (terrain and interiors cast) darkens only the
        // direct sun term.
        float shadowFactor = 1.0;
        if (uShadowStrength > 0.0) {
            vec4 shadowCoord = uShadowMatrix * vec4(vWorldPos, 1.0);
            shadowFactor = mix(shadowPCF(shadowCoord), 1.0, 1.0 - uShadowStrength);
        }
        // Scene lighting, clamped to [0,1] BEFORE adding the lightmap
        vec4 roomColor = vec4(0.0), roomResponse = vec4(0.0);
        float openSky = 1.0, ambientExposure = 1.0;
        if (uModernInterior && uDIFProbes)
            roomResponse = sampleLocalRoomResponse(roomColor, openSky, ambientExposure);
        if (uDIFMapView >= 2) {
            vec3 inspection = vec3(0.0);
            if (uDIFMapView == 2 && uUseLightmap)
                inspection = texture(uLightmap, vUV2).rgb * (uModernInterior ? exp2(uDIFLightmapExposure) : 1.0);
            if (uDIFMapView == 3) inspection = vec3(ambientExposure);
            if (uDIFMapView == 4) inspection = vec3(openSky);
            if (uDIFMapView == 5) inspection = vec3(openSky, ambientExposure, ambientExposure);
            FragColor = vec4(inspection, 1.0);
            return;
        }
        vec3 sceneLighting = uModernInterior
            ? clamp(uSunColor * exp2(uDIFSunExposure) * NdotL * shadowFactor * openSky +
                    uAmbient * exp2(uDIFSkyExposure) * ambientExposure, 0.0, 1.0)
            : clamp(uSunColor * NdotL * shadowFactor + uAmbient, 0.0, 1.0);

        vec3 lighting = uInteriorOutsideVisible ? sceneLighting : vec3(0.0);
        vec3 baked = vec3(0.0);
        if (uUseLightmap) {
            baked = texture(uLightmap, vUV2).rgb;
            if (uModernInterior && uDIFProbes) {
                vec3 flatNormal = normalize(vNormal);
                vec3 tangent = mat3(uModel) * roomResponse.xyz.zxy;
                tangent *= length(roomResponse.xyz) / max(length(tangent), 1.e-6);
                vec3 incident = tangent + flatNormal * roomResponse.w;
                baked *= clamp(1.0 + dot(N - flatNormal, incident), 0.0, 3.0);
            }
            if (uModernInterior) baked *= exp2(uDIFLightmapExposure);
            if (uModernInterior && uInteriorOutsideVisible)
                baked *= clamp(uExteriorLightmapFill, 0.0, 2.0);
            lighting = clamp(lighting + baked, 0.0, 1.0);
        }
        if (uModernInterior && uInteriorOutsideVisible) {
            // Nearby ground is a much weaker source than direct sun. Leave
            // sealed rooms unchanged and fade the bounce on upper walls.
            float aboveGround = vWorldPos.y - uInteriorGroundBounce.w;
            float reach = smoothstep(-5.0, 0.0, aboveGround) *
                          (1.0 - smoothstep(5.0, 36.0, aboveGround));
            float towardGround = clamp(0.5 - 0.5 * N.y, 0.0, 1.0);
            lighting += uInteriorGroundBounce.rgb * reach * towardGround;
        }
        vec3 lit = clamp(lighting * col.rgb, 0.0, 1.0);
        if (uModernInterior && uDIFProbes && uUseLightmap)
            lit += roomColor.rgb * roomColor.a * (1.0 - roomResponse.w) * baked * col.rgb * 0.35;
        if (uUseModernSurfaceMaps) {
            float metallic = shapeSurfaceMetallic();
            lit *= mix(1.0, shapeSurfaceOcclusion(), 0.72);
            vec3 V = normalize(uCamPos - vWorldPos);
            vec3 Lh = normalize(uLightDir);
            vec3 H = normalize(V + Lh);
            float roughness = shapeSurfaceRoughness();
            float exponent = mix(128.0, 3.0, roughness * roughness);
            float specular = pow(max(dot(N, H), 0.0), exponent) * (1.0 - roughness) *
                             mix(0.04, 0.65, metallic);
            lit = min(lit + uSunColor * specular * max(dot(N, Lh), 0.0), vec3(1.0));
        }
        if (uInteriorOutsideVisible) {
            lit = snowSurface(lit, N, vWorldPos);
            lit = rainSurface(lit, N, vWorldPos, uCamPos, L, shadowFactor);
            lit += weatherFlashAt(vWorldPos) * col.rgb;
        }
        if (uModernInterior && uInteriorFixture && uUseTexture && uUseLightmap) {
            // Identify the lens pixels, not their housing. Only the actual
            // bound map can light them, so alarm/animated color carries over
            // and an unlit patch cannot become a permanent emissive surface.
            float peak = max(col.r, max(col.g, col.b));
            float runnerUp = min(peak, max(min(col.r, col.g), max(min(col.r, col.b), min(col.g, col.b))));
            float lens = max(smoothstep(0.63, 0.93, runnerUp),
                             0.8 * smoothstep(0.42, 0.85, peak - 0.60 * min(col.r, min(col.g, col.b))));
            float drive = max(baked.r, max(baked.g, baked.b));
            vec3 hue = mix(vec3(1.0), baked / max(drive, 0.001), 0.74);
            lit = clamp(lit + col.rgb * hue * (0.74 * uExteriorFixtureGlow * lens * smoothstep(0.04, 0.62, drive)), 0.0, 1.0);
        }

        if (uFogEnabled) {
            float dist = length(vWorldPos - uCamPos);
            lit = applyAuthoredFog(lit, dist);
        }
        lit = min(lit + projectedLightDiscs(vWorldPos), 1.0);
        FragColor = vec4(lit, col.a);
    } else {
        // Tribes 2 shapes: interpolated gamma-space vertex lighting times
        // the texture, clamped. Shapes are never shadow-mapped.
        vec3 N = shapeSurfaceNormal(vNormal);
        vec3 lit = clamp(vShapeLight * col.rgb, 0.0, 1.0);
        if (uUseShapeNormalMap) {
            float oldNdotL = max(dot(normalize(vNormal), normalize(uLightDir)), 0.16);
            float newNdotL = max(dot(N, normalize(uLightDir)), 0.0);
            lit *= clamp(newNdotL / oldNdotL, 0.0, 1.65);
        }
        if (uUseModernSurfaceMaps) {
            float metallic = shapeSurfaceMetallic();
            lit *= mix(1.0, shapeSurfaceOcclusion(), 0.72);
            vec3 V = normalize(uCamPos - vWorldPos);
            vec3 L = normalize(uLightDir);
            vec3 H = normalize(V + L);
            float roughness = shapeSurfaceRoughness();
            float exponent = mix(128.0, 3.0, roughness * roughness);
            float specular = pow(max(dot(N, H), 0.0), exponent) * (1.0 - roughness) *
                             mix(0.04, 0.65, metallic);
            lit = min(lit + uSunColor * specular * max(dot(N, L), 0.0), vec3(1.0));
        }
        if (uModernCanopy.w > 0.0 && uAlphaTest && uUseTexture && uShapeLightMode != 1) {
            // MapGenius treats the stock painting as a thin diffuse sheet.
            // Green pigment controls transmission through the leaf, while
            // the opposite sky hemisphere supplies diffuse fill.
            vec3 eye = normalize(uCamPos - vWorldPos);
            vec3 face = dot(N, eye) < 0.0 ? -N : N;
            float pigment = smoothstep(0.90, 1.30, col.g / max(col.r, 0.001));
            float thinness = 0.67 * pigment;
            vec3 transmission = thinness * sqrt(max(col.rgb, vec3(0.0))) * vec3(0.41, 0.59, 0.29);
            vec3 sun = normalize(uLightDir);
            float facing = dot(face, sun);
            float back = clamp((0.22 - facing) / 1.22, 0.0, 1.0);
            float viewScatter = clamp(-dot(sun, eye), 0.0, 1.0);
            float forwardScatter = 0.78 + 0.22 * viewScatter * viewScatter;
            float skyFacing = smoothstep(-0.82, 0.88, face.y);
            lit *= mix(1.0, mix(0.59, 1.08, skyFacing), pigment);
            lit += uSunColor * transmission * (0.58 / 3.14159265) * back * forwardScatter;
            lit += uAmbient * transmission * mix(0.24, 0.59, 0.5 - 0.5 * face.y) / 3.14159265;
            lit = min(lit, vec3(1.0));
        }
        if (uUseEnvMap || uUseRoomReflection) {
            vec3 V = normalize(uCamPos - vWorldPos);
            vec3 R = reflect(-V, N);
            bool inRoom=uUseRoomReflection && all(greaterThanEqual(vWorldPos,uRoomMin)) &&
                        all(lessThanEqual(vWorldPos,uRoomMax));
            vec3 environment=vec3(0.0);
            if(inRoom) {
                vec3 signDir=mix(vec3(-1.0),vec3(1.0),step(vec3(0.0),R));
                vec3 exitPlane=mix(uRoomMin,uRoomMax,step(vec3(0.0),R));
                vec3 exitDistance=(exitPlane-vWorldPos)/(signDir*max(abs(R),vec3(0.00001)));
                float distanceToExit=min(exitDistance.x,min(exitDistance.y,exitDistance.z));
                vec3 projected=vWorldPos+R*distanceToExit-uRoomOrigin;
                environment=textureLod(uRoomReflection,projected,shapeSurfaceRoughness()*6.0).rgb;
            } else if(uUseEnvMap) {
                float m = max(0.00001,2.0 * sqrt(R.x*R.x + R.y*R.y + (R.z + 1.0)*(R.z + 1.0)));
                vec2 envUV = vec2(R.x / m + 0.5, R.y / m + 0.5);
                environment=texture(uEnvMap,envUV).rgb;
            }
            float baseAlpha = uUseTexture ? texture(uTexture, vUV).a : 1.0;
            float roughness = shapeSurfaceRoughness();
            float factor = clamp(baseAlpha * uReflectionAmount * (1.0 - roughness * roughness * 0.9), 0.0, 1.0);
            if(inRoom || uUseEnvMap) lit = mix(lit, environment, factor);
        }
        if (uFogEnabled) {
            float dist = length(vWorldPos - uCamPos);
            lit = applyAuthoredFog(lit, dist);
        }
        FragColor = vec4(lit, col.a);
    }
    // MapGenius treats compatible foliage as a masked surface. Preserve the
    // stock threshold for other materials and when modern canopies are off.
    float alphaThreshold = (uModernCanopy.w > 0.0 && uAlphaTest && uUseTexture)
        ? 0.44 : uAlphaTestThreshold;
    if (uAlphaTest && FragColor.a < alphaThreshold) discard;
    // Screen-door transparency (dithered transparency for cloak effect)
    if (uScreenDoor > 0.01) {
        vec2 screenPos = gl_FragCoord.xy;
        float dither = mod(floor(screenPos.x) + floor(screenPos.y), 2.0);
        if (dither < uScreenDoor) discard;
    }
}
)";

static const char* terrainVert = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aUV;
layout(location = 3) in vec4 aColor;
layout(location = 4) in vec2 aUV2;

uniform mat4 uProjection;
uniform mat4 uView;
uniform mat4 uModel;
// TerrainBlock detail texture fade (drawn over the terrain near the eye).
uniform bool uUseOverlayDetail = false;
uniform float uSquareSize = 8.0;
uniform float uViewportHeight = 1080.0;
uniform float uTerrainStockReach = 1.0;
uniform float uTerrainStockStart = 0.0;
uniform bool uModernLighting = false;
uniform vec3 uCamPos;
uniform bool uFogEnabled = false;
uniform float uFogStart = -1.0;
uniform float uFogEnd = -1.0;
uniform vec4 uFogVolume0 = vec4(0.0);
uniform vec4 uFogVolume1 = vec4(0.0);
uniform vec4 uFogVolume2 = vec4(0.0);

out vec3 vNormal;
out vec2 vUV;
out vec4 vColor;
out vec3 vWorldPos;
out float vDetailFade;

void main() {
    vec4 worldPos = uModel * vec4(aPos, 1.0);
    gl_Position = uProjection * uView * worldPos;
    vNormal = mat3(uModel) * aNormal;
    vUV = aUV;
    vColor = aColor;
    vWorldPos = worldPos.xyz;
    vDetailFade = 0.0;
    if (uUseOverlayDetail) {
        // dglProjectRadius(1, 1) with the viewport and projection scale.
        float stockReach = uModernLighting ? uTerrainStockReach : 1.0;
        float stockStart = uModernLighting ? uTerrainStockStart : 0.0;
        float detailDistance = (uSquareSize * uViewportHeight * uProjection[1][1] / 128.0
            - floor(uSquareSize / 2.0)) * stockReach;
        float dist = length(worldPos.xyz - uCamPos);
        float fade = detailDistance > 0.0
            ? clamp((1.0 - dist / detailDistance) / max(0.1, 1.0 - stockStart), 0.0, 1.0)
            : 0.0;
        if (uFogEnabled) {
            float haze = (uFogEnd > uFogStart && dist >= uFogEnd) ? 1.0 : 0.0;
            if (uFogStart >= 0.0 && uFogEnd > uFogStart && dist > uFogStart && dist < uFogEnd) {
                float f = (dist - uFogStart) / (uFogEnd - uFogStart) - 1.0;
                haze = 1.0 - f * f;
            }
            vec4 volumes[3] = vec4[3](uFogVolume0, uFogVolume1, uFogVolume2);
            float height = worldPos.y;
            float deltaHeight = abs(height - uCamPos.y);
            for (int i = 0; i < 3; ++i) {
                vec4 v = volumes[i];
                if (v.x <= 0.0) continue;
                if (deltaHeight > 0.01) {
                    float overlap = max(0.0, min(max(height, uCamPos.y), v.z) - max(min(height, uCamPos.y), v.y));
                    haze += dist * overlap / deltaHeight * v.x * v.w;
                } else if (uCamPos.y >= v.y && uCamPos.y <= v.z) {
                    haze += dist * v.x * v.w;
                }
            }
            fade *= 1.0 - min(haze, 1.0);
        }
        // The original detail pass interpolates a byte-valued vertex colour.
        vDetailFade = floor(fade * 255.0 + 0.5) / 255.0;
    }
}
)";

static const char* terrainFrag = R"(
#version 330 core
in vec3 vNormal;
in vec2 vUV;
in vec4 vColor;
in vec3 vWorldPos;

in float vDetailFade;
uniform bool uUseOverlayDetail = false;
uniform sampler2D uOverlayDetail;
uniform vec3 uOverlayDetailTiling = vec3(1.0);
uniform bool uUseOverlayDetailNormal = false;
uniform sampler2D uOverlayDetailNormal;
uniform bool uUseOverlayDetailORM = false;
uniform sampler2D uOverlayDetailORM;
uniform sampler2D uSplatMap;
uniform sampler2D uSplatMap2;
uniform bool uUseSplatMap2 = false;
uniform sampler2D uDetail0;
uniform sampler2D uDetail1;
uniform sampler2D uDetail2;
uniform sampler2D uDetail3;
uniform sampler2D uDetail4;
uniform sampler2D uDetail5;
uniform sampler2D uLightmap;
uniform bool uUseLightmap = false;
uniform bool uUseVertexColor = false;
uniform vec3 uLightDir = vec3(0.5, 0.8, 0.6);
uniform vec3 uSunColor = vec3(1.0);
uniform vec3 uAmbient = vec3(0.3);
// TORCH_WEATHER_SHARED
uniform bool uModernLighting = false;
uniform vec3 uSkyFillTint;
uniform float uHorizonAtmosphere = 0.5;
uniform sampler2D uCloudShadowMap;
uniform vec4 uCloudShadowProjection; // X/Z sun slope, plane height, inverse period
uniform vec3 uCloudShadowOffset;
uniform float uCloudShadowStrength;
uniform sampler2D uSurfaceAtlas;
uniform int uSurfaceMask;
uniform int uTerrainSnowKinds;
uniform sampler2D uTerrainMacroNormal;
uniform bool uUseTerrainMacroNormal = false;
uniform float uTerrainMacroNormalStrength = 1.0;
uniform float uTerrainMacroNormalTiling = 4.0;
uniform float uDetailTiling = 32.0;
uniform float uDetailTiling0 = 32.0;
uniform float uDetailTiling1 = 32.0;
uniform float uDetailTiling2 = 32.0;
uniform float uDetailTiling3 = 32.0;
uniform float uDetailTiling4 = 32.0;
uniform float uDetailTiling5 = 32.0;
uniform float uTerrainNormalStrength = 1.0;
uniform float uTerrainParallaxStrength = 0.5;
uniform float uTerrainDetailStrength = 0.5;
uniform float uTerrainCrackStrength = 0.5;
uniform float uTerrainReliefReach = 40.0;
uniform float uTerrainReliefStart = 0.25;
uniform int uTerrainMapView = 0;
uniform mat4 uView;
uniform float uTerrainWorldSpan = 2048.0;

uniform bool uFogEnabled = false;
uniform vec3 uFogColor = vec3(0.75, 0.8, 0.85);
uniform float uFogDensity = 0.01;
uniform float uFogStart = -1.0;
uniform float uFogEnd = -1.0;
uniform vec4 uFogVolume0 = vec4(0.0);
uniform vec4 uFogVolume1 = vec4(0.0);
uniform vec4 uFogVolume2 = vec4(0.0);
uniform vec3 uCamPos = vec3(0);
uniform int uPointLightCount = 0;
uniform vec3 uPointLightPos[8];
uniform vec3 uPointLightColor[8];
uniform vec3 uPointLightParams[8];
uniform sampler2D uLightFalloff;
// The engine's terrain/interior light pass (TerrainRender::buildLightArray,
// InteriorInstance::renderObject): each light within R of a triangle's plane
// adds a disc of radius sqrt(R^2 - d^2) textured with lightFalloffMono,
// coloured by the light, alpha (R - d) / R, blended ONE onto the fogged
// frame in gamma space, with no N.L term.
vec3 projectedLightDiscs(vec3 position) {
    vec3 planeNormal = normalize(cross(dFdx(position), dFdy(position)));
    vec3 sum = vec3(0.0);
    for (int i = 0; i < uPointLightCount; ++i) {
        float radius = uPointLightParams[i].x;
        float screenFade = uPointLightParams[i].y;
        if (radius <= 0.0 || screenFade <= 0.0) continue;
        vec3 toFragment = position - uPointLightPos[i];
        float alongNormal = dot(planeNormal, toFragment);
        float planeDistance = abs(alongNormal);
        if (planeDistance >= radius) continue;
        float discRadius = sqrt(radius * radius - planeDistance * planeDistance);
        float t = length(toFragment - planeNormal * alongNormal) / discRadius;
        if (t >= 1.0) continue;
        float falloff = texture(uLightFalloff, vec2(0.5 + 0.5 * t, 0.5)).r;
        sum += falloff * uPointLightColor[i] * screenFade * ((radius - planeDistance) / radius);
    }
    return sum;
}

uniform bool uUseNormalMap = false;
uniform sampler2D uNormal0;

out vec4 FragColor;

uniform float uFogRowBase = 0.0;
uniform float uFogRowStep = 0.0;
// Volume fog at one height: the distance travelled through each volume's
// height band (similar triangles), times percentage / visibleDistance.
float fogVolumesAt(float height, float dist) {
    float result = 0.0;
    vec4 volumes[3] = vec4[3](uFogVolume0, uFogVolume1, uFogVolume2);
    float deltaY = abs(height - uCamPos.y);
    for (int i = 0; i < 3; ++i) {
        vec4 volume = volumes[i];
        if (volume.x <= 0.0 || volume.z <= volume.y) continue;
        if (deltaY > 0.01) {
            float low = max(min(uCamPos.y, height), volume.y);
            float high = min(max(uCamPos.y, height), volume.z);
            if (high > low) result += dist * (high - low) / deltaY * volume.x * volume.w;
        } else if (uCamPos.y >= volume.y && uCamPos.y <= volume.z) {
            result += dist * volume.x * volume.w;
        }
    }
    return min(result, 1.0);
}
// SceneGraph::buildFogTexture samples volume fog into 64 rows spanning the
// terrain's height range and filters bilinearly: blend the two nearest rows.
float torqueVolumeFog(float height, float dist) {
    if (uFogRowStep <= 0.0) return fogVolumesAt(height, dist);
    float rowF = (height - uFogRowBase) / uFogRowStep;
    float row0 = floor(rowF);
    float h0 = uFogRowBase + row0 * uFogRowStep;
    return mix(fogVolumesAt(h0, dist), fogVolumesAt(h0 + uFogRowStep, dist), rowF - row0);
}

// Zero-weight terrain layers contribute exactly nothing. Use explicit
// gradients so skipping a fetch for only some pixels in a quad does not
// change the mip level of pixels which still sample it.
vec4 terrainLayer(sampler2D layer, float weight, float tiling, int slot,
                  vec2 uvDx, vec2 uvDy, float reliefFade, vec2 viewShift, inout vec4 relief,
                  inout float snowCover, inout vec3 frostDelta, inout vec3 frostScatter,
                  inout vec3 frostSun, inout float frostWet) {
    if (weight <= 0.0) return vec4(0.0);
    vec2 uv = vUV * tiling;
    vec2 dx = uvDx * tiling, dy = uvDy * tiling;
    int snow = (uTerrainSnowKinds >> (2 * slot)) & 3;
    if (snow == 3 && (uSurfaceMask & (1 << (8 + slot))) != 0) {
        const vec2 atlasScale = vec2(1.0 / 6.0, 1.0 / 4.0);
        vec2 cell = vec2(float(slot % 3), float(slot / 3)) * 2.0 + 0.5;
        vec2 at = (cell + fract(uv)) * atlasScale;
        vec2 adx = dx * atlasScale, ady = dy * atlasScale;
        vec4 field = textureGrad(uSurfaceAtlas, at, adx, ady);
        vec4 pigment = textureGrad(layer, uv, dx, dy);
        float top = 8.0 * field.r;
        float thickness = max(0.0, top - 8.0 * field.g);
        vec3 plane = normalize(vNormal);
        vec3 eye = normalize(uCamPos - vWorldPos + vec3(0, 0.001, 0));
        vec3 ray = refract(-eye, plane, 1.0 / 1.31);
        float path = thickness / max(0.40, -dot(plane, ray));
        float transmit = 0.982 * (1.0 - pow(1.0 - clamp(dot(eye, plane), 0.0, 1.0), 5.0));
        vec2 offset = vec2(ray.x, -ray.z) * (path / 128.0) *
                      (4.0 * uTerrainParallaxStrength) * reliefFade;
        vec3 bed = textureGrad(layer, uv + offset, dx, dy).rgb;
        float frost = smoothstep(0.19, 0.38, dot(pigment.rgb, vec3(0.2126, 0.7152, 0.0722)));
        vec3 scattering = mix(vec3(0.62, 1.18, 1.32), vec3(4.2, 4.3, 4.5), frost);
        vec3 extinction = scattering + mix(vec3(2.8, 0.64, 0.33), vec3(0.30, 0.18, 0.12), frost);
        float metresPerTexel = uTerrainWorldSpan / max(1.0, tiling * 128.0);
        vec3 transmission = exp(-extinction * path * metresPerTexel);
        float cover = weight * field.b * smoothstep(0.0, 0.16, thickness);
        frostDelta += cover * transmit * (bed * transmission - pigment.rgb) * reliefFade;
        vec3 scatter = cover * transmit * (1.0 - transmission) * scattering / extinction * reliefFade;
        frostScatter += scatter;
        float incidence = max(dot(plane, normalize(uLightDir)), 0.0);
        float forward = 0.65 + 1.45 * pow(clamp(0.5 - 0.5 * dot(eye, normalize(uLightDir)), 0.0, 1.0), 3.0);
        frostSun += scatter * forward * (0.24 + 1.70 * incidence) * smoothstep(0.0, 0.34, incidence);
        snowCover += weight * 0.18 * smoothstep(0.36, 0.62, min(pigment.r, pigment.g));
        frostWet += weight * smoothstep(0.61, 0.85, min(pigment.r, pigment.g));
        if (reliefFade > 0.0) {
            vec2 texel = atlasScale / 128.0;
            float x0=textureGrad(uSurfaceAtlas,at-vec2(texel.x,0),adx,ady).r;
            float x1=textureGrad(uSurfaceAtlas,at+vec2(texel.x,0),adx,ady).r;
            float y0=textureGrad(uSurfaceAtlas,at-vec2(0,texel.y),adx,ady).r;
            float y1=textureGrad(uSurfaceAtlas,at+vec2(0,texel.y),adx,ady).r;
            relief.xy -= vec2(x1-x0,y1-y0) * (4.0 * weight * reliefFade);
            relief.w += (field.r-0.5) * weight * reliefFade;
        }
        return pigment * weight;
    }
    if (reliefFade > 0.0 && (uSurfaceMask & (1 << slot)) != 0) {
        // Six padded slots, independent mips. Gradients come from the
        // unwrapped UVs so neither repeat seams nor splat boundaries shimmer.
        const vec2 atlasScale = vec2(1.0 / 6.0, 1.0 / 4.0);
        vec2 cell = vec2(float(slot % 3), float(slot / 3)) * 2.0 + 0.5;
        vec4 maps = textureGrad(uSurfaceAtlas, (cell + fract(uv)) * atlasScale,
                               dx * atlasScale, dy * atlasScale);
        uv += viewShift * ((maps.a - 0.5) * 0.023 * reliefFade);
        vec2 slopes = clamp((maps.rg * 255.0 - 128.0) / 127.0, -1.0, 1.0);
        relief += vec4(slopes, maps.b - 0.5, maps.a - 0.5) * (weight * reliefFade);
    }
    vec4 color = textureGrad(layer, uv, dx, dy);
    if (snow == 1) snowCover += weight;
    else if (snow == 2) snowCover += weight * smoothstep(0.50, 0.78, min(color.r, color.g));
    else if (snow == 3) snowCover += weight * 0.18 * smoothstep(0.36, 0.62, min(color.r, color.g));
    return color * weight;
}

void main() {
    vec4 base;
    vec2 overlayUV = vUV * uOverlayDetailTiling.xy;
    vec4 overlayDetail = uUseOverlayDetail ? texture(uOverlayDetail, overlayUV) : vec4(1.0);
    vec4 relief = vec4(0.0);
    float snowCover = 0.0;
    vec3 frostDelta=vec3(0.0), frostScatter=vec3(0.0), frostSun=vec3(0.0);
    float frostWet=0.0;
    float reliefFade = 0.0;
    if (uUseVertexColor) {
        base = vColor;
    } else {
        vec2 splatUv = vUV + vec2(0.5 / 256.0);
        vec4 weights = texture(uSplatMap, splatUv);
        vec2 uvDx = dFdx(vUV);
        vec2 uvDy = dFdy(vUV);
        vec2 viewShift = vec2(0.0);
        if (uSurfaceMask != 0) {
            vec3 toEye = uCamPos - vWorldPos;
            float distanceToEye = length(toEye);
            float reliefReach = max(8.0, uTerrainReliefReach);
            reliefFade = 1.0 - smoothstep(reliefReach * uTerrainReliefStart,
                                           reliefReach, distanceToEye);
            // Inspection views show the underlying maps at any distance.
            if (uTerrainMapView >= 3 && uTerrainMapView <= 7) reliefFade = 1.0;
            if (reliefFade > 0.0)
                viewShift = vec2(toEye.x, -toEye.z) / max(abs(toEye.y), distanceToEye * 0.4 + 0.001)
                          * (0.023 * uTerrainParallaxStrength / 0.5);
        }
        base = terrainLayer(uDetail0, weights.r, uDetailTiling0, 0, uvDx, uvDy, reliefFade, viewShift, relief, snowCover, frostDelta, frostScatter, frostSun, frostWet);
        base += terrainLayer(uDetail1, weights.g, uDetailTiling1, 1, uvDx, uvDy, reliefFade, viewShift, relief, snowCover, frostDelta, frostScatter, frostSun, frostWet);
        base += terrainLayer(uDetail2, weights.b, uDetailTiling2, 2, uvDx, uvDy, reliefFade, viewShift, relief, snowCover, frostDelta, frostScatter, frostSun, frostWet);
        base += terrainLayer(uDetail3, weights.a, uDetailTiling3, 3, uvDx, uvDy, reliefFade, viewShift, relief, snowCover, frostDelta, frostScatter, frostSun, frostWet);
        if (uUseSplatMap2) {
            vec4 weights2 = texture(uSplatMap2, splatUv);
            base += terrainLayer(uDetail4, weights2.r, uDetailTiling4, 4, uvDx, uvDy, reliefFade, viewShift, relief, snowCover, frostDelta, frostScatter, frostSun, frostWet);
            base += terrainLayer(uDetail5, weights2.g, uDetailTiling5, 5, uvDx, uvDy, reliefFade, viewShift, relief, snowCover, frostDelta, frostScatter, frostSun, frostWet);
        }
        // Clamp the blended result back into range
        base.rgb += frostDelta;
        base = clamp(base, 0.0, 1.0);
    }

    vec3 N = normalize(vNormal);
    vec3 geometricN = N;
    if (uModernLighting && uUseTerrainMacroNormal && uTerrainMacroNormalStrength > 0.0) {
        // The MapGenius scan spans 90 metres at 1x. Its RG channels encode
        // the broad slope for terrain's world Z/X projection.
        vec2 frequency = vec2(uTerrainMacroNormalTiling / 90.0);
        vec2 macroUV = vWorldPos.xz * frequency;
        vec3 macro = textureGrad(uTerrainMacroNormal, macroUV,
                                 dFdx(macroUV), dFdy(macroUV)).rgb * 2.0 - 1.0;
        vec2 slope = macro.xy / max(macro.z, 0.1);
        vec3 tilt = vec3(slope.y, 0.0, slope.x);
        N = normalize(N + tilt * uTerrainMacroNormalStrength * uTerrainNormalStrength);
    }
    vec3 macroN = N;
    float detailWeight = clamp(vDetailFade * overlayDetail.a, 0.0, 1.0);
    if (uUseOverlayDetailNormal && detailWeight > 0.0) {
        vec3 dp1 = dFdx(vWorldPos), dp2 = dFdy(vWorldPos);
        vec2 duv1 = dFdx(overlayUV), duv2 = dFdy(overlayUV);
        vec3 tangent = dp1 * duv2.y - dp2 * duv1.y;
        vec3 bitangent = -dp1 * duv2.x + dp2 * duv1.x;
        if (dot(tangent, tangent) > 1e-10 && dot(bitangent, bitangent) > 1e-10) {
            vec3 T = normalize(tangent), B = normalize(bitangent);
            vec3 mapN = texture(uOverlayDetailNormal, overlayUV).xyz * 2.0 - 1.0;
            N = normalize(mix(N, normalize(mat3(T, B, N) * mapN), detailWeight * 0.65));
        }
    }
    if (uUseNormalMap) {
        vec3 nMap = texture(uNormal0, vUV).rgb * 2.0 - 1.0;
        N = normalize(N + nMap * 0.5);
    }
    if (uTerrainMapView != 0) {
        vec3 inspection = vec3(0.5);
        if (uTerrainMapView == 1) inspection = base.rgb;
        if (uTerrainMapView == 2 && uUseOverlayDetail) inspection = overlayDetail.rgb;
        if (uTerrainMapView == 3 || uTerrainMapView == 8) {
            vec3 surfaceN = uTerrainMapView == 8 ? macroN :
                normalize(N + 0.45 * uTerrainNormalStrength * vec3(relief.x, 0.0, -relief.y));
            vec3 n = normalize(mat3(uView) * surfaceN);
            vec3 b = normalize(mat3(uView) * geometricN);
            vec3 axis = abs(b.x) < 0.999 ? vec3(1,0,0) : vec3(0,1,0);
            vec3 u = normalize(cross(axis, b));
            inspection = 0.5 + 0.5 * vec3(dot(n, u), dot(n, cross(b, u)), dot(n, b));
        }
        if (uTerrainMapView == 4) inspection = vec3(clamp(0.5 + relief.w, 0.0, 1.0));
        if (uTerrainMapView == 5) {
            float roughness = uUseOverlayDetailORM ? texture(uOverlayDetailORM, overlayUV).g : 0.95;
            inspection = vec3(roughness);
        }
        if (uTerrainMapView == 6) inspection = vec3(clamp(1.0 - 2.0 * relief.z, 0.0, 1.0));
        if (uTerrainMapView == 7) inspection = vec3(clamp(0.5 - relief.w, 0.0, 1.0));
        FragColor = vec4(inspection, 1.0);
        return;
    }
    vec3 sunDir = normalize(uLightDir);
    float ndotl = max(dot(N, sunDir), 0.0);
    // The terrain is never shadow-mapped: the baked lightmap (2 px/square)
    // holds NdotL with terrain self-shadowing and building shadows.
    vec3 lighting;
    if (uUseLightmap) {
        vec4 lm = texture(uLightmap, vUV + vec2(0.5 / 512.0));
        // The baked value already contains NdotL and self-shadowing. V12 adds
        // its sun contribution to ambient rather than darkening ambient too.
        lighting = uAmbient + lm.r * uSunColor;
    } else {
        lighting = uAmbient + uSunColor * ndotl;
    }
    if (uModernLighting) {
        // Redistribute the authored ambient toward upward-facing ground, then
        // add a restrained fill tinted by the mission's horizon colour.
        float skyFacing = clamp(0.5 + 0.5 * N.y, 0.0, 1.0);
        vec3 ambient = uAmbient * mix(0.70, 1.0, skyFacing)
                     + clamp(uSkyFillTint, 0.0, 1.0) * (0.40 * uHorizonAtmosphere * skyFacing);
        float sunThroughCloud = 1.0;
        if (uCloudShadowStrength > 0.0) {
            vec2 atCloud = vWorldPos.xz + uCloudShadowProjection.xy *
                           max(uCloudShadowProjection.z - vWorldPos.y, 0.0);
            vec2 uv = -atCloud.yx * uCloudShadowProjection.w + uCloudShadowOffset.xy;
            float coverage = smoothstep(0.15, 0.85, texture(uCloudShadowMap, uv).a);
            sunThroughCloud -= coverage * uCloudShadowStrength;
        }
        float details = 1.0;
        // Outside the detail fade, every layer contributed exactly zero
        // relief. The terrain still receives normal cloud and sky lighting.
        if (reliefFade > 0.0) {
            vec3 right = vec3(1.0, 0.0, 0.0);
            vec3 forward = vec3(0.0, 0.0, -1.0);
            vec3 bend = right * relief.x + forward * relief.y;
            vec3 detailedN = normalize(N + 0.45 * uTerrainNormalStrength * (bend - dot(bend, N) * N));
            float localSun = max(dot(detailedN, sunDir), 0.0);
            // The stock lightmap already contains baked shadows and N.L.
            // Modulate only its existing light, never lift a baked shadow.
            details = clamp(1.0 + (localSun - ndotl) / max(ndotl, 0.32)
                                 + 0.28 * relief.w * (uTerrainDetailStrength / 0.5)
                                 - 0.07 * relief.z * (uTerrainCrackStrength / 0.5), 0.55, 1.45);
            vec3 halfVector = normalize(sunDir + normalize(uCamPos - vWorldPos + vec3(0.0, 0.001, 0.0)));
            details += max(-relief.z, 0.0) * (uTerrainCrackStrength / 0.5)
                     * pow(max(dot(detailedN, halfVector), 0.0), 18.0) * 0.35;
        }
        lighting = ambient + (lighting - uAmbient) * (sunThroughCloud * details);
        if (snowCover > 0.0) {
            // MapGenius snow wraps some direct light around grain faces.
            float wrapped = max(dot(N, sunDir) + 0.24, 0.0) / (1.24 * 1.24);
            lighting += uSunColor * (0.45 * snowCover * (wrapped - ndotl) * sunThroughCloud);
            lighting += vec3(0.025, 0.035, 0.05) * snowCover * skyFacing;
        }
    }
    if (uUseOverlayDetailORM && detailWeight > 0.0) {
        vec3 orm = texture(uOverlayDetailORM, overlayUV).rgb;
        lighting *= mix(1.0, orm.r, detailWeight * 0.65);
    }
    vec3 lit = base.rgb * lighting;
    lit += frostScatter * uAmbient + frostSun * uSunColor;
    if (frostWet > 0.0) {
        vec3 eye=normalize(uCamPos-vWorldPos+vec3(0,0.001,0));
        vec3 halfDir=normalize(eye+sunDir+vec3(0,0.00001,0));
        float nl=max(dot(N,sunDir),0.0), nv=max(dot(N,eye),0.0);
        float nh=max(dot(N,halfDir),0.0), vh=max(dot(eye,halfDir),0.0);
        if(nl>0.0 && nv>0.0) {
            float a2=0.09*0.09;
            float d=a2/(3.14159265*pow(nh*nh*(a2-1.0)+1.0,2.0));
            float visibility=0.5/max(nl*sqrt(nv*nv*(1.0-a2)+a2)+nv*sqrt(nl*nl*(1.0-a2)+a2),0.0001);
            float fresnel=0.020+0.980*pow(1.0-vh,5.0);
            lit+=uSunColor*(frostWet*fresnel*d*visibility*nl);
        }
    }
    if (uModernLighting && uUseOverlayDetailORM && detailWeight > 0.0) {
        vec3 orm = texture(uOverlayDetailORM, overlayUV).rgb;
        float roughness = clamp(orm.g, 0.05, 1.0);
        float metallic = clamp(orm.b, 0.0, 1.0);
        vec3 H = normalize(sunDir + normalize(uCamPos - vWorldPos + vec3(0.0, 0.001, 0.0)));
        float specular = pow(max(dot(N, H), 0.0), mix(128.0, 4.0, roughness * roughness)) *
                         (1.0 - roughness) * mix(0.025, 0.25, metallic);
        lit += uSunColor * specular * max(dot(N, sunDir), 0.0) * detailWeight;
    }
    lit = snowSurface(lit, N, vWorldPos);
    lit = rainSurface(lit, N, vWorldPos, uCamPos, sunDir, 1.0);
    lit += weatherFlashAt(vWorldPos) * base.rgb;
    if (uFogEnabled) {
        float dist = length(vWorldPos - uCamPos);
        float volumeFog = torqueVolumeFog(vWorldPos.y, dist);
        if (uFogStart >= 0.0 && uFogEnd > uFogStart && dist >= uFogEnd) discard;
        float hazeRamp = uFogStart >= 0.0 && uFogEnd > uFogStart && dist > uFogStart
            ? (dist - uFogStart) / (uFogEnd - uFogStart) - 1.0 : -1.0;
        float haze = uFogStart >= 0.0 && uFogEnd > uFogStart && dist > uFogStart
            ? clamp(1.0 - hazeRamp * hazeRamp, 0.0, 1.0) : 0.0;
        float volume = min(volumeFog, 1.0);
        float opacity = volume + min(haze, 1.0 - volume);
        vec3 fogTint = weatherFogColor(uFogColor, uCamPos, vWorldPos, opacity, volume,
                                       uFogStart, uFogEnd, uFogVolume0, uFogVolume1, uFogVolume2);
        lit = mix(lit, fogTint, opacity);
    }
    // The detail pass draws after fog with DST_COLOR, ONE_MINUS_SRC_ALPHA.
    if (uUseOverlayDetail) {
        lit *= overlayDetail.rgb * vDetailFade + vec3(1.0 - overlayDetail.a * vDetailFade);
    }
    // The light pass draws last, onto the fogged, detailed ground.
    lit = min(lit + projectedLightDiscs(vWorldPos), 1.0);
    FragColor = vec4(lit, 1.0);
}
)";

static const char* skyVert = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 uInvViewProj;
uniform vec3 uCameraPos;
out vec3 vWorldDir;

void main() {
    // Fullscreen triangle: aPos spans [-1,3] in NDC, so gl_Position covers the
    // entire screen at the far plane regardless of FOV/aspect. Unproject each
    // vertex through the inverse view-projection to recover a world-space ray,
    // which is interpolated across the screen and sampled as a cube direction.
    vec4 p = uInvViewProj * vec4(aPos.xy, 1.0, 1.0);
    // The inverse matrix returns a world-space point on the far plane.  A
    // cubemap needs the view ray, not that point relative to world origin.
    vWorldDir = p.xyz / p.w - uCameraPos;
    gl_Position = vec4(aPos.xy, 1.0, 1.0);
}
)";

static const char* skyFrag = R"(
#version 330 core
in vec3 vWorldDir;
uniform samplerCube uSkybox;
uniform bool uUseGradient = false;
uniform vec3 uGradTop = vec3(0.3, 0.5, 0.8);
uniform vec3 uGradBot = vec3(0.7, 0.8, 0.9);
uniform vec3 uFogColor = vec3(0.5);
uniform vec4 uFogBands = vec4(0.0, 60.0, 0.0, 0.0);
uniform float uSkyRadius = 1.0;
uniform bool uModernSky = false;
uniform bool uLitClouds = false;
uniform vec3 uSkySunDir = vec3(0.5, 0.8, 0.6);
uniform vec3 uSkySunColor = vec3(1.0);
uniform vec4 uSkyPaintCurve = vec4(0.18, 0.0, 0.0, 0.0);
uniform bool uSkyAllowSun = false;
uniform vec2 uSkySolarRadii = vec2(0.00465, 0.055);
uniform vec3 uSkySolarColor = vec3(1.0);
uniform vec3 uSkySolarAirTransmission = vec3(1.0);
uniform vec3 uSkyHorizonMean = vec3(0.0);
uniform vec3 uSkyHorizonEast = vec3(0.0);
uniform vec3 uSkyHorizonNorth = vec3(0.0);
uniform float uHorizonPaintStrength = 0.0;
uniform float uSkyFlash = 0.0;
uniform vec2 uSkyRotation = vec2(1.0, 0.0); // cos, sin of the box's turn about up
out vec4 FragColor;

// Sky::calcBans / renderBans: the view ray against the 16-sided strip
// (rings h0 at alpha 1, h1 at alpha0) and the fan to the apex (alpha1),
// alphas quantised to 8 bits as the vertex colours were. GL interpolated
// colour across the planar faces, not by sphere height.
float skyFogAlpha(vec3 direction) {
    float h0 = uFogBands.x;
    float h1 = uFogBands.y;
    float a0 = floor(uFogBands.z * 255.0) / 255.0;
    float a1 = floor(uFogBands.w * 255.0) / 255.0;
    if (direction.y <= 0.0) return 1.0;
    float horizontal = length(direction.xz);
    if (horizontal < 0.000001) return a1;
    float halfSector = 3.141592653589793 / 16.0;
    float angle = mod(atan(direction.z, direction.x), 2.0 * halfSector) - halfSector;
    float polygon = cos(halfSector) / cos(angle);
    float r0 = sqrt(max(uSkyRadius * uSkyRadius - h0 * h0, 0.0)) * polygon;
    float r1 = sqrt(max(uSkyRadius * uSkyRadius - h1 * h1, 0.0)) * polygon;
    float slope = direction.y / horizontal;
    if (slope * r0 <= h0) return 1.0;
    if (h1 > h0 && slope * r1 <= h1) {
        float t = (slope * r0 - h0) / ((h1 - h0) - slope * (r1 - r0));
        return mix(1.0, a0, clamp(t, 0.0, 1.0));
    }
    float t = (slope * r1 - h1) / (uSkyRadius - h1 + slope * r1);
    return mix(a0, a1, clamp(t, 0.0, 1.0));
}

vec3 skySrgbToLinear(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
}
vec3 skyLinearToSrgb(vec3 c) {
    c = max(c, vec3(0.0));
    return mix(12.92 * c, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055,
               step(vec3(0.0031308), c));
}
vec3 exposeSkyPaint(vec3 rgb, float cosSun, bool litMode) {
    if (uSkyPaintCurve.y == 0.0) return rgb;
    float y = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    float pivot = uSkyPaintCurve.x;
    float shadows = 1.0 - smoothstep(0.0, pivot, y);
    vec3 fillTint = mix(vec3(1.0), rgb / max(y, 0.015), 0.4);
    rgb = mix(rgb, pivot * fillTint, shadows * uSkyPaintCurve.y * uSkyPaintCurve.z * 0.48);
    float knee = 0.86;
    if (litMode) {
        float brightPaint = smoothstep(pivot, pivot + max(0.16, 1.15 * pivot), y);
        float sunward = smoothstep(0.20, 0.96, cosSun) *
                        min(1.0, dot(uSkySunColor, vec3(0.2126, 0.7152, 0.0722)));
        float stops = uSkyPaintCurve.a + sunward * mix(1.9, 0.32, uSkyPaintCurve.b);
        rgb *= exp2(stops * uSkyPaintCurve.y * brightPaint);
        knee = 0.72;
    } else {
        float highlights = smoothstep(pivot, pivot + max(0.09, 0.65 * pivot), y);
        float gain = exp2(uSkyPaintCurve.y * highlights * mix(0.32, -0.38, uSkyPaintCurve.z));
        float peak = max(rgb.r, max(rgb.g, rgb.b));
        rgb *= gain / (1.0 + min(peak, 1.0) * (gain - 1.0));
    }
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    float excess = max(peak - knee, 0.0);
    return rgb * ((knee + excess / (1.0 + excess / (1.0 - knee))) / max(peak, knee));
}

vec3 syntheticSolarRadiance(vec3 ray, vec3 paintedSky) {
    if (!uSkyAllowSun || uSkyPaintCurve.y <= 0.0 || uSkySunDir.y <= 0.0 ||
        max(max(uSkySolarColor.r, uSkySolarColor.g), uSkySolarColor.b) <= 0.0) return vec3(0.0);
    vec3 sun = normalize(uSkySunDir);
    float d2 = dot(ray - sun, ray - sun);
    float cover = clamp(1.0 - max(max(paintedSky.r, paintedSky.g), paintedSky.b), 0.0, 1.0);
    float overcast = smoothstep(0.13, 0.62, uSkyPaintCurve.b);
    float haloRadius = uSkySolarRadii.y * mix(1.0, 2.8, overcast);
    float halo = 0.34 * cover * exp2(-1.65 * d2 / max(haloRadius * haloRadius, 1e-8)) +
                 0.10 * cover * exp2(-0.5 * d2 / max(haloRadius * haloRadius, 1e-8));
    float disc = 0.0;
    if (uSkySolarRadii.x > 0.0) {
        float pixel = max(0.00001, length(fwidth(ray)) * 0.5);
        float mask = 1.0 - smoothstep(uSkySolarRadii.x - pixel,
                                      uSkySolarRadii.x + pixel, sqrt(d2));
        disc = 5.0 * mask * cover * cover * (1.0 - overcast);
    }
    return uSkySolarColor * uSkySolarAirTransmission * uSkyPaintCurve.y * (disc + halo);
}

void main() {
    vec3 dir = normalize(vWorldDir);
    if (uUseGradient) {
        float t = abs(dir.y) * 0.8 + 0.1;
        FragColor = vec4(mix(uGradBot, uGradTop, t), 1.0);
    } else {
        // The box turned by the angle, so a view ray sees the face it
        // reached turned back by that angle.
        vec3 boxDir = vec3(uSkyRotation.x * dir.x - uSkyRotation.y * dir.z, dir.y,
                           uSkyRotation.y * dir.x + uSkyRotation.x * dir.z);
        FragColor = texture(uSkybox, boxDir);
        if (uModernSky && uSkyPaintCurve.y > 0.0) {
            vec3 rgb = skySrgbToLinear(FragColor.rgb);
            rgb = exposeSkyPaint(rgb, dot(dir, normalize(uSkySunDir)), uLitClouds);
            rgb += syntheticSolarRadiance(dir, rgb);
            if (uLitClouds) {
            float peak = max(rgb.r, max(rgb.g, rgb.b));
            float floorColor = min(rgb.r, min(rgb.g, rgb.b));
            float luminance = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
            float cloudMask = (1.0 - smoothstep(0.08, 0.35, peak - floorColor)) *
                              smoothstep(0.48, 0.82, luminance);
            float sunFacing = pow(max(dot(dir, normalize(uSkySunDir)), 0.0), 1.6);
                rgb = min(rgb + uSkySunColor * cloudMask * uSkyPaintCurve.y * (0.025 + 0.13 * sunFacing), vec3(1.0));
            }
            FragColor.rgb = skyLinearToSrgb(rgb);
        }
    }
    vec3 fogPaint = uFogColor;
    if (uHorizonPaintStrength > 0.0) {
        vec3 paintedHorizon = clamp(uSkyHorizonMean + uSkyHorizonEast * dir.x +
                                    uSkyHorizonNorth * dir.z, 0.0, 1.0);
        float mu = clamp(dot(dir, normalize(uSkySunDir)), -1.0, 1.0);
        float forward = max(mu, 0.0);
        float lobe = forward * forward * forward;
        // Match MapGenius's painted horizon anchor and its forward aerosol
        // glow. The finite air mass keeps the glow bounded at grazing rays.
        vec3 air = uFogColor + clamp(paintedHorizon - uFogColor, -0.26, 0.32);
        float phase = inversesqrt(max(0.2025, 1.3025 - 1.1 * mu));
        float aerosol = 0.091125 * phase * phase * phase;
        vec3 sunThroughAir = uSkySunColor * sqrt(max(uSkySolarAirTransmission, vec3(0.0)));
        air += (1.0 - clamp(air, 0.0, 1.0)) * sunThroughAir *
               (0.70 * mix(aerosol, forward * lobe, 0.35));
        fogPaint = mix(uFogColor, air, clamp(uHorizonPaintStrength, 0.0, 1.0));
    }
    FragColor.rgb = mix(FragColor.rgb, fogPaint, skyFogAlpha(dir));
    if (uSkyFlash > 0.0) FragColor.rgb += uSkyFlash * vec3(0.83, 0.91, 1.0);
}
)";

static const char* textVert = R"(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;
uniform mat4 uProjection;
out vec2 vUV;

void main() {
    gl_Position = uProjection * vec4(aPos, 0.0, 1.0);
    vUV = aUV;
}
)";

static const char* textFrag = R"(
#version 330 core
in vec2 vUV;
uniform sampler2D uTexture;
uniform vec4 uColor;
out vec4 FragColor;

void main() {
    FragColor = uColor * texture(uTexture, vUV);
}
)";

static const char* lineVert = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 uProjection;
uniform mat4 uView;
uniform vec4 uColor;
out vec4 vColor;

void main() {
    gl_Position = uProjection * uView * vec4(aPos, 1.0);
    vColor = uColor;
}
)";

static const char* lineFrag = R"(
#version 330 core
in vec4 vColor;
out vec4 FragColor;

void main() {
    FragColor = vColor;
}
)";

static const char* cloudVert = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in float aAlpha;
uniform mat4 uMVP;
uniform vec3 uUVOffset;
out vec2 vUV;
out float vAlpha;
out vec3 vEyeRay;
void main() {
    vUV = aUV + uUVOffset.xy;
    vAlpha = aAlpha;
    // Camera-centred: the local position is the eye ray.
    vEyeRay = aPos;
    vec4 pos = uMVP * vec4(aPos, 1.0);
    gl_Position = pos.xyww;
}
)";

static const char* cloudFrag = R"(
#version 330 core
in vec2 vUV;
in float vAlpha;
in vec3 vEyeRay;
uniform sampler2D uTexture;
uniform vec3 uFogColor;
uniform vec4 uFogBands = vec4(0.0, 60.0, 0.0, 0.0);
uniform float uSkyRadius = 1.0;
uniform float uCloudOpacity = 1.0;
uniform bool uModernSky = false;
uniform bool uLitClouds = false;
uniform vec4 uCloudPaintCurve = vec4(0.18, 0.0, 0.0, 0.0);
uniform bool uHasCloudShapeMap = false;
uniform sampler2D uCloudShapeMap;
uniform int uUpperCloudCount = 0;
uniform sampler2D uUpperCloudOpacity0;
uniform sampler2D uUpperCloudOpacity1;
uniform vec4 uUpperCloudLayer0 = vec4(0.0);
uniform vec4 uUpperCloudLayer1 = vec4(0.0);
uniform float uCloudDomeRadius = 1.0;
uniform vec3 uCloudSunDir = vec3(0.5, 0.8, 0.6);
uniform vec3 uCloudSunColor = vec3(1.0);
out vec4 FragColor;
// Sky::calcBans / renderBans: the view ray against the 16-sided strip
// (rings h0 at alpha 1, h1 at alpha0) and the fan to the apex (alpha1),
// alphas quantised to 8 bits as the vertex colours were. GL interpolated
// colour across the planar faces, not by sphere height.
float skyFogAlpha(vec3 direction) {
    float h0 = uFogBands.x;
    float h1 = uFogBands.y;
    float a0 = floor(uFogBands.z * 255.0) / 255.0;
    float a1 = floor(uFogBands.w * 255.0) / 255.0;
    if (direction.y <= 0.0) return 1.0;
    float horizontal = length(direction.xz);
    if (horizontal < 0.000001) return a1;
    float halfSector = 3.141592653589793 / 16.0;
    float angle = mod(atan(direction.z, direction.x), 2.0 * halfSector) - halfSector;
    float polygon = cos(halfSector) / cos(angle);
    float r0 = sqrt(max(uSkyRadius * uSkyRadius - h0 * h0, 0.0)) * polygon;
    float r1 = sqrt(max(uSkyRadius * uSkyRadius - h1 * h1, 0.0)) * polygon;
    float slope = direction.y / horizontal;
    if (slope * r0 <= h0) return 1.0;
    if (h1 > h0 && slope * r1 <= h1) {
        float t = (slope * r0 - h0) / ((h1 - h0) - slope * (r1 - r0));
        return mix(1.0, a0, clamp(t, 0.0, 1.0));
    }
    float t = (slope * r1 - h1) / (uSkyRadius - h1 + slope * r1);
    return mix(a0, a1, clamp(t, 0.0, 1.0));
}

vec3 cloudSrgbToLinear(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
}
vec3 cloudLinearToSrgb(vec3 c) {
    c = max(c, vec3(0.0));
    return mix(12.92 * c, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055,
               step(vec3(0.0031308), c));
}
vec3 exposeCloudPaint(vec3 rgb, float cosSun, bool litMode) {
    if (uCloudPaintCurve.y == 0.0) return rgb;
    float y = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    float pivot = uCloudPaintCurve.x;
    float shadows = 1.0 - smoothstep(0.0, pivot, y);
    vec3 fillTint = mix(vec3(1.0), rgb / max(y, 0.015), 0.4);
    rgb = mix(rgb, pivot * fillTint, shadows * uCloudPaintCurve.y * uCloudPaintCurve.z * 0.48);
    float knee = 0.86;
    if (litMode) {
        float brightPaint = smoothstep(pivot, pivot + max(0.16, 1.15 * pivot), y);
        float sunward = smoothstep(0.20, 0.96, cosSun) *
                        min(1.0, dot(uCloudSunColor, vec3(0.2126, 0.7152, 0.0722)));
        float stops = uCloudPaintCurve.a + sunward * mix(1.9, 0.32, uCloudPaintCurve.z);
        rgb *= exp2(stops * uCloudPaintCurve.y * brightPaint);
        knee = 0.72;
    } else {
        float highlights = smoothstep(pivot, pivot + max(0.09, 0.65 * pivot), y);
        float gain = exp2(uCloudPaintCurve.y * highlights * mix(0.32, -0.38, uCloudPaintCurve.z));
        float peak = max(rgb.r, max(rgb.g, rgb.b));
        rgb *= gain / (1.0 + min(peak, 1.0) * (gain - 1.0));
    }
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    float excess = max(peak - knee, 0.0);
    return rgb * ((knee + excess / (1.0 + excess / (1.0 - knee))) / max(peak, knee));
}

void main() {
    // GL_MODULATE with white vertex colour: texture x vertex alpha.
    vec4 tex = texture(uTexture, vUV);
    // The fog bands draw over the clouds (walls -> clouds -> strip/fan);
    // blending toward the fog colour by the band alpha reproduces that.
    vec3 paintedCloud = tex.rgb;
    vec3 rgb = cloudSrgbToLinear(paintedCloud);
    if (uLitClouds) {
        if (uHasCloudShapeMap) {
            vec4 shape = texture(uCloudShapeMap, vUV);
            vec2 shoulder = (shape.rg * 255.0 - 128.0) / 127.0;
            vec2 sunUv = normalize(uCloudSunDir).xz * vec2(1.0, -1.0);
            float reliefContrast = mix(1.0, 0.48, smoothstep(0.12, 0.34, uCloudPaintCurve.x));
            float facing = dot(shoulder, sunUv) * reliefContrast;
            float bank = shape.b;
            float density = shape.a;
            float body = smoothstep(0.08, 0.76, bank) * smoothstep(0.02, 0.62, density);
            float forward = max(0.0, dot(normalize(vEyeRay), normalize(uCloudSunDir)));
            float backlight = forward * forward;
            vec3 direct = uCloudPaintCurve.y * clamp(sqrt(max(uCloudSunColor, vec3(0.0))), 0.0, 1.0);
            float relief = facing * mix(0.75, 2.8, body) - 0.42 * body;
            vec3 lit = rgb * exp2(relief * direct);
            float thinEdge = max(0.0, facing) * mix(0.31, 0.11, body) +
                             0.46 * max(0.0, tex.a - bank);
            float sun = 1.0;
            vec3 point = vEyeRay / max(uCloudDomeRadius, 0.001);
            float separation = clamp(2.0 * (1.0 - max(abs(point.x), abs(point.z))), 0.0, 1.0);
            vec3 sunDir = normalize(uCloudSunDir);
            if (uUpperCloudCount > 0) {
                vec4 layer = uUpperCloudLayer0;
                vec3 hit = point + sunDir * (layer.x * separation / max(sunDir.y, 0.08));
                float cover = 1.0 - smoothstep(0.5, 0.98, length(hit.xz));
                float opacity = texture(uUpperCloudOpacity0, hit.xz * vec2(2.0, -2.0) + layer.yz).a;
                sun *= 1.0 - cover * opacity;
            }
            if (uUpperCloudCount > 1) {
                vec4 layer = uUpperCloudLayer1;
                vec3 hit = point + sunDir * (layer.x * separation / max(sunDir.y, 0.08));
                float cover = 1.0 - smoothstep(0.5, 0.98, length(hit.xz));
                float opacity = texture(uUpperCloudOpacity1, hit.xz * vec2(2.0, -2.0) + layer.yz).a;
                sun *= 1.0 - cover * opacity;
            }
            float texel = 1.0 / 64.0;
            vec4 nearFold = texture(uCloudShapeMap, vUV + sunUv * texel);
            vec4 farFold = texture(uCloudShapeMap, vUV + 3.0 * sunUv * texel);
            float ridge = max(nearFold.a - density, 0.65 * (farFold.b - bank));
            vec2 uphill = (128.0 - 255.0 * nearFold.rg) / 127.0;
            ridge += 0.45 * max(0.0, dot(uphill, sunUv));
            sun *= 1.0 - 0.70 * smoothstep(0.02, 0.40, ridge) * smoothstep(0.06, 0.52, density);
            vec3 fillTint = mix(vec3(0.80, 0.87, 1.0), cloudSrgbToLinear(uFogColor), 0.25);
            float forwardLobe = backlight * backlight;
            float scatter = (0.12 + 0.55 * forwardLobe) * (1.0 - density) +
                            (0.60 + 2.8 * forwardLobe) * thinEdge;
            vec3 shaded = rgb * 0.48 + fillTint * (0.10 * uCloudPaintCurve.x);
            rgb = mix(lit, shaded, (1.0 - sun * sun) * direct);
            rgb += fillTint * uCloudPaintCurve.x * uCloudPaintCurve.y * body *
                   (0.21 + 0.48 * reliefContrast * dot(shoulder, shoulder));
            rgb += fillTint * uCloudPaintCurve.x * uCloudPaintCurve.y * max(facing, 0.0) *
                   body * (0.55 + 0.85 * sun);
            scatter += body * max(facing, 0.0) * (1.45 + 0.35 * forwardLobe);
            rgb += (0.48 + 0.55 * rgb) * scatter * uCloudSunColor * uCloudPaintCurve.y * sun * sun;
        } else {
            float sunFacing = pow(max(dot(normalize(vEyeRay), normalize(uCloudSunDir)), 0.0), 1.6);
            float cloudBody = smoothstep(0.04, 0.8, tex.a) * vAlpha;
            rgb = min(rgb * (1.0 + 0.10 * cloudBody) +
                      uCloudSunColor * cloudBody * (0.025 + 0.12 * sunFacing), vec3(1.0));
        }
    }
    if (uModernSky && uCloudPaintCurve.y > 0.0)
        rgb = exposeCloudPaint(rgb, dot(normalize(vEyeRay), normalize(uCloudSunDir)), uLitClouds);
    paintedCloud = cloudLinearToSrgb(rgb);
    vec3 color = mix(paintedCloud, uFogColor, skyFogAlpha(normalize(vEyeRay)));
    FragColor = vec4(color, tex.a * vAlpha * uCloudOpacity);
}
)";

// Tribes 2 fluid (fluidQuadTree.cc SetupVert, fluidRender.cc). Vertices are
// in fluid space: Torque XY plus 1024 (terrain space); the surface height,
// waves, texture coordinates, cross-fade alphas and reflection coordinates
// are the engine's per-vertex values. The passes (two base layers, the
// additive environment map and fog) are composited in one draw.
static const char* waterVert = R"(
#version 330 core
layout(location = 0) in vec2 aFluidXY;
uniform mat4 uProjection;
uniform mat4 uView;
uniform vec2 uRepOffset;
uniform float uSeconds;
uniform float uSurfaceZ;
uniform float uWaveFactor;
uniform float uOpacity;
uniform vec3 uEye;          // fluid space
uniform float uSurfaceAtEye;
uniform float uStep1;
uniform float uStep2;
out vec2 vBaseUV;
out float vAlpha1a;
out float vAlpha1b;
out vec2 vEnvUV;
out vec3 vWorldPos;         // Y-up
void main() {
    vec2 xy = aFluidXY + uRepOffset;
    float X = xy.x, Y = xy.y;
    float distance = length(vec3(X, Y, uSurfaceZ) - uEye);
    float Z = uSurfaceZ + (sin(X * 0.05 + uSeconds) + sin(Y * 0.05 + uSeconds)) * uWaveFactor;
    // Warp the surface away from the camera glass near the eye.
    if (distance < uStep2) {
        float warpZ = uEye.z > uSurfaceAtEye ? uEye.z - 0.25 : uEye.z + 0.25;
        bool warp = uEye.z > uSurfaceAtEye ? Z > warpZ : Z < warpZ;
        if (warp) {
            if (distance < uStep1) Z = warpZ;
            else {
                float f = (uStep2 - distance) / uStep1;
                Z = warpZ * f + Z * (1.0 - f);
            }
        }
    }
    // Environment map: the eye-to-point vector with positive Z.
    vec3 v = vec3(X, Y, Z) - uEye;
    v.z = max(abs(v.z), 0.001);
    vec2 uv3 = vec2(0.0);
    if (distance >= 0.001) {
        float value = (distance - v.z) / (distance * distance);
        uv3 = v.xy * value;
    }
    uv3 = uv3 * 0.5 + 0.5;
    float A1 = cos(((X / 150.0) + (uSeconds / 2.0)) * 6.00);
    float A2 = sin(((Y / 150.0) + (uSeconds / 2.0)) * 6.28);
    vEnvUV = uv3 + vec2(A1, A2) * 0.01;
    float swing = (A1 + A2) * 0.15 + 0.5;
    vAlpha1a = ((1.0 - swing) * uOpacity) / (1.0 - swing * uOpacity);
    vAlpha1b = swing * uOpacity;
    vBaseUV = vec2(X, Y) / 48.0;
    // Fluid space to world: L2W is (-1024, -1024, 0); Torque to Y-up.
    vWorldPos = vec3(X - 1024.0, Z, -(Y - 1024.0));
    gl_Position = uProjection * uView * vec4(vWorldPos, 1.0);
}
)";

static const char* waterFrag = R"(
#version 330 core
in vec2 vBaseUV;
in float vAlpha1a;
in float vAlpha1b;
in vec2 vEnvUV;
in vec3 vWorldPos;
uniform float uSeconds;
uniform sampler2D uBaseTexture;
uniform sampler2D uEnvMap;
uniform vec3 uSunColor = vec3(1.0);
uniform bool uUseEnvMap;
uniform float uEnvIntensity;
// TORCH_WEATHER_SHARED
uniform bool uModernWater;
uniform mat4 uProjection;
uniform mat4 uView;
uniform int uWaterBank = 0;
uniform float uModernSeconds;
uniform bool uReflectSky;
uniform samplerCube uWaterSky;
uniform bool uPlanarReflection;
uniform sampler2D uPlanarMap;
uniform mat4 uPlanarMatrix;
uniform float uPlanarLevel;
uniform vec2 uReflectionRotation;
uniform vec3 uWaterSunDir = vec3(0.0, 1.0, 0.0);
uniform vec3 uWaterSolarColor = vec3(0.0);
uniform vec3 uWaterSolarAirTransmission = vec3(1.0);
uniform vec4 uWaterSkyPaintCurve = vec4(0.18, 0.0, 0.0, 0.0);
uniform vec2 uWaterSolarRadii = vec2(0.00465, 0.055);
uniform bool uWaterAllowSolar = false;
uniform bool uUseShoreHeights;
uniform sampler2D uShoreHeights;
uniform sampler2D uRiverScene;
uniform bool uRiverSceneReady = false;
uniform sampler2D uRippleNormal;
uniform sampler2D uShoreDebris;
uniform sampler2D uShoreFoam;
uniform sampler2D uSwampFilm;
uniform sampler2D uSwampNormal;
uniform sampler2D uFloatingLeaves;
uniform sampler2D uFloatingSlopes;
uniform bool uRippleNormalEnabled = false;
uniform bool uShoreDebrisEnabled = false;
uniform bool uShoreFoamEnabled = false;
uniform bool uSwampFilmEnabled = false;
uniform bool uSwampNormalEnabled = false;
uniform bool uFloatingLeavesEnabled = false;
uniform bool uFloatingSlopesEnabled = false;
uniform vec3 uTerrainGrid;
uniform vec2 uHeightDecode;
uniform vec4 uShoreBounds;
uniform float uShoreWidth;
uniform float uSurfaceZ;
uniform float uOpacity;
uniform vec3 uCamPos;
uniform vec3 uFogColor;
uniform float uFogStart;
uniform float uFogEnd;
uniform vec4 uFogVolume0 = vec4(0.0);
uniform vec4 uFogVolume1 = vec4(0.0);
uniform vec4 uFogVolume2 = vec4(0.0);
uniform bool uFogEnabled;
uniform float uFogRowBase = 0.0;
uniform float uFogRowStep = 0.0;
out vec4 FragColor;
float fogVolumesAt(float height, float dist) {
    float result = 0.0;
    vec4 volumes[3] = vec4[3](uFogVolume0, uFogVolume1, uFogVolume2);
    float deltaY = abs(height - uCamPos.y);
    for (int i = 0; i < 3; ++i) {
        vec4 volume = volumes[i];
        if (volume.x <= 0.0 || volume.z <= volume.y) continue;
        if (deltaY > 0.01) {
            float low = max(min(uCamPos.y, height), volume.y);
            float high = min(max(uCamPos.y, height), volume.z);
            if (high > low) result += dist * (high - low) / deltaY * volume.x * volume.w;
        } else if (uCamPos.y >= volume.y && uCamPos.y <= volume.z) {
            result += dist * volume.x * volume.w;
        }
    }
    return min(result, 1.0);
}
float torqueVolumeFog(float height, float dist) {
    if (uFogRowStep <= 0.0) return fogVolumesAt(height, dist);
    float rowF = (height - uFogRowBase) / uFogRowStep;
    float row0 = floor(rowF);
    float h0 = uFogRowBase + row0 * uFogRowStep;
    return mix(fogVolumesAt(h0, dist), fogVolumesAt(h0 + uFogRowStep, dist), rowF - row0);
}
vec2 rotate(vec2 p, float degrees) {
    float a = radians(degrees), c = cos(a), s = sin(a);
    return vec2(c * p.x - s * p.y, s * p.x + c * p.y);
}
vec3 waterSkyDirection(vec3 d) {
    return vec3(uReflectionRotation.x*d.x-uReflectionRotation.y*d.z,d.y,
                uReflectionRotation.y*d.x+uReflectionRotation.x*d.z);
}
float waterSolarOpening(vec3 sun) {
    if (!uWaterAllowSolar || sun.y <= 0.0) return 1.0;
    vec3 axis = abs(sun.y) < 0.95 ? vec3(0.0,1.0,0.0) : vec3(1.0,0.0,0.0);
    vec3 right = normalize(cross(axis,sun));
    vec3 up = normalize(cross(sun,right));
    vec3 a=(right+up)*(0.5*uWaterSolarRadii.x);
    vec3 b=(right-up)*(0.5*uWaterSolarRadii.x);
    float aa=texture(uWaterSky,waterSkyDirection(normalize(sun+a))).a;
    float ab=texture(uWaterSky,waterSkyDirection(normalize(sun-a))).a;
    float ba=texture(uWaterSky,waterSkyDirection(normalize(sun+b))).a;
    float bb=texture(uWaterSky,waterSkyDirection(normalize(sun-b))).a;
    // Opaque legacy sky faces carry no cloud mask; keep their sun opening clear.
    if (min(min(aa,ab),min(ba,bb)) > 0.995) return 1.0;
    vec4 clear=1.0-clamp(vec4(aa,ab,ba,bb),0.0,1.0);
    return 0.25*dot(clear,clear);
}
vec3 waterSolarGlow(vec3 ray, float cloudCover, float opening) {
    if (!uWaterAllowSolar || uWaterSolarRadii.y <= 0.0 || uWaterSunDir.y <= 0.0) return vec3(0.0);
    vec3 sun=normalize(uWaterSunDir);
    float d2=dot(ray-sun,ray-sun);
    float cover=clamp(cloudCover,0.0,1.0), clear=1.0-cover;
    float overcast=smoothstep(0.13,0.62,uWaterSkyPaintCurve.b);
    float radius=uWaterSolarRadii.y*mix(1.0,2.8,overcast);
    float r2=d2/max(radius*radius,1e-8);
    float veil=4.0*cover*clear;
    float halo=opening*(0.34*clear*exp2(-1.65*r2)+(0.10*clear+0.46*veil)*exp2(-0.5*r2));
    return uWaterSolarColor*uWaterSolarAirTransmission*uWaterSkyPaintCurve.y*halo;
}
float terrainHeight(ivec2 cell) {
    vec2 bytes = floor(texelFetch(uShoreHeights, cell, 0).rg * 255.0 + 0.5);
    return uHeightDecode.x + dot(bytes, vec2(256.0, 1.0)) * (uHeightDecode.y / 65535.0);
}

float shoreBed(vec2 worldXZ, out float cellMask) {
    ivec2 dim = textureSize(uShoreHeights, 0);
    vec2 grid = vec2(worldXZ.x - uTerrainGrid.x, uTerrainGrid.y - worldXZ.y) / uTerrainGrid.z;
    ivec2 cell = ivec2(mod(floor(grid), vec2(dim)));
    cellMask = texelFetch(uShoreHeights, cell, 0).b;
    ivec2 right = ivec2((cell.x + 1) % dim.x, cell.y);
    ivec2 next = ivec2(cell.x, (cell.y + 1) % dim.y);
    float a = terrainHeight(cell), b = terrainHeight(right), c = terrainHeight(next);
    float d = terrainHeight(ivec2(right.x, next.y));
    vec2 f = fract(grid);
    // Match the two alternating triangulations used by TerrainBlock.
    return ((cell.x ^ cell.y) & 1) == 0
        ? (f.x >= f.y ? a + (b-a)*f.x + (d-b)*f.y : a + (c-a)*f.y + (d-c)*f.x)
        : (f.x + f.y <= 1.0 ? a + (b-a)*f.x + (c-a)*f.y :
                             d + (c-d)*(1.0-f.x) + (b-d)*(1.0-f.y));
}

float shoreCoverage(vec2 worldXZ, out float shoreDepth) {
    float cellMask;
    float ground = shoreBed(worldXZ, cellMask);
    shoreDepth = uSurfaceZ - ground;
    float aa = max(fwidth(shoreDepth), 0.04);
    bool inside = all(greaterThanEqual(worldXZ, uShoreBounds.xy)) &&
                  all(lessThan(worldXZ, uShoreBounds.zw));
    return inside ? cellMask * smoothstep(-aa, aa, shoreDepth) *
                    (1.0 - smoothstep(0.2, uShoreWidth, shoreDepth)) : 0.0;
}

// Average the bed over a short cross to soften the native triangle creases.
// Empty squares contribute the center height, as in MapGenius's bank profile.
float roundedRiverDepth(vec2 p, float surface) {
    float mask;
    float bed = shoreBed(p, mask);
    const float radius = 2.4;
    vec2 x = vec2(radius, 0.0);
    float total = 0.0;
    float h = shoreBed(p+x, mask); total += mask > 0.0 ? h : bed;
    h = shoreBed(p-x, mask); total += mask > 0.0 ? h : bed;
    h = shoreBed(p+x.yx, mask); total += mask > 0.0 ? h : bed;
    h = shoreBed(p-x.yx, mask); total += mask > 0.0 ? h : bed;
    return max(0.0, surface - bed + 0.35 * (bed - 0.25 * total));
}

void main() {
    // Texture matrix: rotate 30; then another 30 and translate by the drift.
    const float TwoPi = 6.28318530718;
    float phase = mod(uSeconds * (TwoPi / 8.0), TwoPi);
    vec2 drift = vec2(uSeconds * 0.02, cos(phase) * 0.03);
    vec4 t1a = texture(uBaseTexture, rotate(vBaseUV, 30.0));
    vec4 t1b = texture(uBaseTexture, rotate(vBaseUV + drift, 60.0));
    // Pass 1a and 1b: SRC_ALPHA, ONE_MINUS_SRC_ALPHA; GL_MODULATE alphas.
    float a1 = clamp(t1a.a * vAlpha1a, 0.0, 1.0);
    float a2 = clamp(t1b.a * vAlpha1b, 0.0, 1.0);
    vec3 color = t1a.rgb * a1 * (1.0 - a2) + t1b.rgb * a2;
    float keep = (1.0 - a1) * (1.0 - a2);   // of the scene behind
    // Pass 3: SRC_ALPHA, ONE with alpha = envMapIntensity.
    if (uUseEnvMap) {
        vec4 env = texture(uEnvMap, vEnvUV);
        color += env.rgb * env.a * uEnvIntensity * ((uModernWater && uReflectSky) ? 0.32 : 1.0);
    }
    float mapGeniusRiverDepth = 0.0;
    float mapGeniusRiverCoverage = 0.0;
    bool mapGeniusRiverDepthReady = false;
    if (uModernWater && uUseShoreHeights && uWaterBank == 0) {
        mapGeniusRiverCoverage = shoreCoverage(vWorldPos.xz, mapGeniusRiverDepth);
        mapGeniusRiverDepthReady = true;
        if (mapGeniusRiverDepth < 4.0)
            mapGeniusRiverDepth = roundedRiverDepth(vWorldPos.xz, vWorldPos.y);
        vec3 eye = normalize(uCamPos - vWorldPos + vec3(0.0, 0.0001, 0.0));
        float viewUp = clamp(dot(eye, vec3(0.0, 1.0, 0.0)), 0.0, 1.0);
        float underwaterCosine = sqrt(max(0.435, 1.0 - 0.565 * (1.0 - viewUp * viewUp)));
        float channel = 1.0 - exp(-0.32 * max(mapGeniusRiverDepth, 0.0) / underwaterCosine);
        // Torch's stock river texture and premultiplied blend retain more
        // channel light than MapGenius's straight-alpha transmission path.
        vec3 channelTint = mix(vec3(1.22, 0.97, 0.71), vec3(0.35, 0.54, 0.56), channel);
        float bodyOpacity = mix(0.055, 1.0, channel);
        color *= channelTint * bodyOpacity;
        keep = 1.0 - (1.0 - keep) * bodyOpacity;
    }
    vec3 mapGeniusWaterNormal = vec3(0.0, 1.0, 0.0);
    if (uModernWater) {
        vec3 V = normalize(uCamPos - vWorldPos + vec3(0.0, 0.0001, 0.0));
        vec2 p = vWorldPos.xz;
        // Fade unresolved waves into the broad Fresnel reflection rather
        // than leaving bright, repeating bands at grazing distances.
        float waveA = dot(p, vec2(0.42, 0.24)) + uModernSeconds * 1.4;
        float waveB = dot(p, vec2(-0.19, 0.56)) - uModernSeconds * 1.1;
        float farFade = 1.0 - smoothstep(30.0, 125.0, length(uCamPos - vWorldPos));
        float bandA = farFade * (1.0 - smoothstep(0.25, 1.1, fwidth(waveA)));
        float bandB = farFade * (1.0 - smoothstep(0.25, 1.1, fwidth(waveB)));
        vec3 N = normalize(vec3(0.055 * cos(waveA) * bandA, 1.0, 0.038 * sin(waveB) * bandB));
        vec2 rain = rainRipples(vWorldPos, true);
        N = normalize(N + vec3(rain.x, 0.0, rain.y));
        vec2 detailUV=p*0.045+vec2(uModernSeconds*0.009,-uModernSeconds*0.006);
        if(uRippleNormalEnabled) {
            vec2 ripple=texture(uRippleNormal,detailUV).rg*2.0-1.0;
            N=normalize(N+vec3(ripple.x,0.0,ripple.y)*0.025*farFade);
        }
        mapGeniusWaterNormal = N;
        if(uWaterBank==1&&uSwampNormalEnabled) {
            vec2 marshNormal=texture(uSwampNormal,detailUV*0.58).rg*2.0-1.0;
            N=normalize(N+vec3(marshNormal.x,0.0,marshNormal.y)*0.045*farFade);
        }
        vec4 planar = vec4(0.0);
        if (uPlanarReflection && abs(vWorldPos.y - uPlanarLevel) < 0.12) {
            vec4 projected = uPlanarMatrix * vec4(vWorldPos, 1.0);
            if (projected.w > 0.0) {
                vec2 uv = projected.xy / projected.w * 0.5 + 0.5;
                uv += N.xz * 0.018 * farFade;
                float edge = smoothstep(0.0, 0.035, min(min(uv.x, uv.y), min(1.0-uv.x, 1.0-uv.y)));
                planar = vec4(textureLod(uPlanarMap, clamp(uv, 0.0, 1.0), 1.0-farFade).rgb, edge);
            }
        }
        if (uReflectSky) {
            vec3 R = reflect(-V, N);
            R.y = max(R.y, 0.025);
            vec3 skyRay = waterSkyDirection(R);
            vec4 skyPaint = texture(uWaterSky, skyRay);
            float solarOpening = waterSolarOpening(normalize(uWaterSunDir));
            float cloudCover = skyPaint.a > 0.995 ? 0.0 : skyPaint.a;
            vec3 sky = skyPaint.rgb + waterSolarGlow(R, cloudCover, solarOpening);
            sky += 0.30 * sky * (1.0 - sky);
            sky = mix(sky, planar.rgb, planar.a);
            float grazing = 1.0 - clamp(dot(N, V), 0.0, 1.0);
            float reflectance = (0.045 + 0.59 * pow(grazing, 5.0)) * sqrt(uOpacity);
            if (uWaterBank == 1) reflectance *= 0.78;
            color = mix(color, sky, reflectance);
            keep *= 1.0 - reflectance;
            float directSun = pow(max(dot(R, normalize(uWaterSunDir)), 0.0), 96.0);
            float sunVisible = 1.0 - cloudCover;
            color += uWaterSolarColor * uWaterSolarAirTransmission *
                     (directSun * solarOpening * sunVisible * 0.35 * sqrt(max(uOpacity, 0.0)));
        } else if (planar.a > 0.0) {
            float grazing = 1.0 - clamp(dot(N, V), 0.0, 1.0);
            float reflection = (0.045 + 0.59 * pow(grazing, 5.0)) * sqrt(max(uOpacity, 0.0)) * planar.a;
            color = mix(color, planar.rgb, reflection);
            keep *= 1.0 - reflection;
        }
        if (uUseShoreHeights) {
            float swash = 0.7 + 0.3 * sin(p.x * 0.47 + p.y * 0.63 + uModernSeconds * 1.25);
            float depth;
            float coverage = mapGeniusRiverDepthReady
                ? mapGeniusRiverCoverage : shoreCoverage(p, depth);
            if (mapGeniusRiverDepthReady) depth = mapGeniusRiverDepth;
            float shallow = coverage * 0.30 * swash * sqrt(uOpacity);
            vec3 bankTint = uWaterBank == 1 ? vec3(0.34, 0.43, 0.31)
                          : uWaterBank == 2 ? vec3(0.78, 0.68, 0.49)
                          : uWaterBank == 3 ? vec3(0.67, 0.58, 0.43)
                          : vec3(0.72, 0.80, 0.76);
            float band = 0.0;
            if (uWaterBank == 2 || uWaterBank == 3) {
                float sediment = fract(max(depth, 0.0) * (uWaterBank == 2 ? 2.1 : 1.35)
                                     + sin(p.x * 0.19 + p.y * 0.13) * 0.12);
                band = (1.0 - smoothstep(0.02, 0.12, min(sediment, 1.0 - sediment)))
                     * (1.0 - smoothstep(uShoreWidth * 0.72, uShoreWidth, max(depth, 0.0)));
            }
            if (uWaterBank == 1) {
                float marsh = 0.5 + 0.5 * sin(p.x * 0.31 + sin(p.y * 0.23) * 2.0);
                bankTint = mix(bankTint, vec3(0.20, 0.31, 0.20), marsh * 0.32);
                if(uSwampFilmEnabled) {
                    vec3 film=texture(uSwampFilm,detailUV*0.62).rgb;
                    bankTint=mix(bankTint,bankTint*(0.58+0.78*film),0.38);
                }
            }
            vec3 tint = mix(0.5 * (t1a.rgb + t1b.rgb), bankTint, 0.45);
            tint = mix(tint, bankTint * (uWaterBank == 2 ? 1.14 : 0.88), band * 0.35);
            float foam = coverage * (0.5 + 0.5 * sin(p.x * 1.6 - p.y * 1.1 + uModernSeconds * 2.0));
            if(uShoreFoamEnabled) {
                float foamTexture=texture(uShoreFoam,detailUV*1.7).r;
                foam*=0.35+0.85*foamTexture;
            }
            tint = mix(tint, vec3(0.78, 0.84, 0.79), foam * (uWaterBank == 1 ? 0.10 : 0.22));
            if(uShoreDebrisEnabled&&(uWaterBank==1||uWaterBank==3)) {
                vec4 debris=texture(uShoreDebris,detailUV*0.72);
                float debrisMask=coverage*(1.0-smoothstep(uShoreWidth*0.42,uShoreWidth,max(depth,0.0)));
                tint=mix(tint,debris.rgb,debrisMask*debris.a*0.16);
            }
            if(uWaterBank==1&&uFloatingLeavesEnabled) {
                vec4 leaves=texture(uFloatingLeaves,detailUV*0.34+vec2(0.13,0.37));
                float slope=uFloatingSlopesEnabled?texture(uFloatingSlopes,detailUV*0.34).r:1.0;
                float leafMask=coverage*leaves.a*0.12*slope;
                tint=mix(tint,leaves.rgb,leafMask);
            }
            color = mix(color, tint, shallow);
            keep *= 1.0 - shallow;
        }
    }
    if (uModernWater && uWaterBank == 0 && uRiverSceneReady && mapGeniusRiverDepthReady &&
        mapGeniusRiverDepth > 0.0 && mapGeniusRiverDepth < 5.0) {
        float distanceToEye = length(uCamPos - vWorldPos);
        float transmitWeight = mapGeniusRiverCoverage * smoothstep(0.0, 0.32, mapGeniusRiverDepth) *
            (1.0 - smoothstep(2.5, 5.0, mapGeniusRiverDepth)) *
            (1.0 - smoothstep(32.0, 160.0, distanceToEye));
        vec3 eye = normalize(uCamPos - vWorldPos + vec3(0.0, 0.0001, 0.0));
        vec3 ray = refract(-eye, mapGeniusWaterNormal, 0.75);
        vec3 straight = -eye / max(eye.y, 0.10);
        vec3 bent = ray / max(-ray.y, 0.5);
        vec3 shift = (bent - straight) * mapGeniusRiverDepth;
        vec3 probe = vWorldPos + straight * mapGeniusRiverDepth + shift / (1.0 + length(shift) / 0.30);
        vec4 clip = uProjection * uView * vec4(probe, 1.0);
        if (clip.w > 0.01) {
            vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
            vec2 border = min(uv, 1.0 - uv);
            transmitWeight *= smoothstep(0.012, 0.06, min(border.x, border.y));
            if (transmitWeight > 0.001) {
                vec2 pixel = 1.0 / vec2(textureSize(uRiverScene, 0));
                vec2 radius = pixel * clamp(0.07 * min(mapGeniusRiverDepth, 1.8) /
                                            (clip.w * pixel.y), 0.8, 7.0);
                vec2 a = radius * vec2(0.91, 0.41), b = radius * vec2(-0.41, 0.91);
                vec3 bed = 0.32 * texture(uRiverScene, uv).rgb + 0.17 * (
                    texture(uRiverScene, uv + a).rgb + texture(uRiverScene, uv - a).rgb +
                    texture(uRiverScene, uv + b).rgb + texture(uRiverScene, uv - b).rgb);
                float filtered = keep * transmitWeight * 0.66 * clamp(uOpacity, 0.0, 1.0);
                color += bed * filtered;
                keep -= filtered;
            }
        }
    }
    if (uModernWater) color += 0.85 * weatherFlashAt(vWorldPos) * (1.0 - keep);
    // Pass 4: fog colour at the fog alpha, SRC_ALPHA, ONE_MINUS_SRC_ALPHA.
    if (uFogEnabled) {
        float dist = length(vWorldPos - uCamPos);
        float volumeFog = torqueVolumeFog(vWorldPos.y, dist);
        float hazeRamp = uFogStart >= 0.0 && uFogEnd > uFogStart && dist > uFogStart
            ? (dist - uFogStart) / (uFogEnd - uFogStart) - 1.0 : -1.0;
        float haze = uFogStart >= 0.0 && uFogEnd > uFogStart && dist > uFogStart
            ? clamp(1.0 - hazeRamp * hazeRamp, 0.0, 1.0) : 0.0;
        if (uFogStart >= 0.0 && uFogEnd > uFogStart && dist >= uFogEnd) haze = 1.0;
        float volume = min(volumeFog, 1.0);
        float f = clamp(volume + min(haze, 1.0 - volume), 0.0, 1.0);
        vec3 fogTint = weatherFogColor(uFogColor, uCamPos, vWorldPos, f, volume,
                                       uFogStart, uFogEnd, uFogVolume0, uFogVolume1, uFogVolume2);
        color = color * (1.0 - f) + fogTint * f;
        keep *= 1.0 - f;
    }
    // Blend ONE, ONE_MINUS_SRC_ALPHA: out = color + scene * keep.
    FragColor = vec4(color, 1.0 - keep);
}
)";

static const char* spriteVert = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in vec4 aColor;
uniform mat4 uProjection;
uniform mat4 uView;
out vec2 vUV;
out vec4 vColor;
void main() {
    gl_Position = uProjection * uView * vec4(aPos, 1.0);
    vUV = aUV;
    vColor = aColor;
}
)";

static const char* spriteFrag = R"(
#version 330 core
in vec2 vUV;
in vec4 vColor;
uniform sampler2D uTexture;
uniform bool uUseTexture = false;
out vec4 FragColor;
void main() {
    vec4 tex = uUseTexture ? texture(uTexture, vUV) : vec4(1.0);
    FragColor = vColor * tex;
    if (FragColor.a < 0.01) discard;
}
)";

static const char* shadowDepthVert = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 uLightMVP;
void main() {
    gl_Position = uLightMVP * vec4(aPos, 1.0);
}
)";

static const char* shadowDepthFrag = R"(
#version 330 core
void main() {
    // Depth is written automatically
}
)";

void ShaderManager::init() {
    defaultShader = new Shader();
    if (!defaultShader->load(defaultVert, withDIFProbes(defaultFrag).c_str())) {
        Console::instance().printf(LogLevel::Error, "Failed to load default shader");
    }
    defaultShader->bind();
    defaultShader->setUniform("difProbeDirections", (int32_t)13);
    defaultShader->setUniform("difProbeVisibility", (int32_t)15);
    defaultShader->setUniform("uOriginalDIFMap", (int32_t)14);
    defaultShader->setUniform("uRoomReflection", (int32_t)7);
    // GUI previews draw before the world sets up weather and shadow uniforms.
    // Different sampler types cannot share a texture unit, even when their
    // feature is disabled, or OpenGL rejects the entire draw.
    defaultShader->setUniform("uShadowMap", (int32_t)5);
    defaultShader->setUniform("uFogNoise", (int32_t)18);
    defaultShader->setUniform("uFogCloudMap", (int32_t)17);
    defaultShader->setUniform("uRainExposure", (int32_t)16);

    terrainShader = new Shader();
    if (!terrainShader->load(terrainVert, withWeather(terrainFrag).c_str())) {
        Console::instance().printf(LogLevel::Error, "Failed to load terrain shader");
    }

    skyShader = new Shader();
    if (!skyShader->load(skyVert, skyFrag)) {
        Console::instance().printf(LogLevel::Error, "Failed to load sky shader");
    }

    textShader = new Shader();
    if (!textShader->load(textVert, textFrag)) {
        Console::instance().printf(LogLevel::Error, "Failed to load text shader");
    }

    lineShader = new Shader();
    if (!lineShader->load(lineVert, lineFrag)) {
        Console::instance().printf(LogLevel::Error, "Failed to load line shader");
    }

    shadowShader = new Shader();
    if (!shadowShader->load(shadowDepthVert, shadowDepthFrag)) {
        Console::instance().printf(LogLevel::Error, "Failed to load shadow shader");
    }

    spriteShader = new Shader();
    if (!spriteShader->load(spriteVert, spriteFrag)) {
        Console::instance().printf(LogLevel::Error, "Failed to load sprite shader");
    }

    cloudShader = new Shader();
    if (!cloudShader->load(cloudVert, cloudFrag)) {
        Console::instance().printf(LogLevel::Error, "Failed to load cloud shader");
    }

    waterShader = new Shader();
    if (!waterShader->load(waterVert, withWeather(waterFrag).c_str())) {
        Console::instance().printf(LogLevel::Error, "Failed to load water shader");
    }
}

void ShaderManager::destroy() {
    delete defaultShader; defaultShader = nullptr;
    delete terrainShader; terrainShader = nullptr;
    delete skyShader; skyShader = nullptr;
    delete textShader; textShader = nullptr;
    delete lineShader; lineShader = nullptr;
    delete shadowShader; shadowShader = nullptr;
    delete spriteShader; spriteShader = nullptr;
    delete cloudShader; cloudShader = nullptr;
    delete waterShader; waterShader = nullptr;
}

Shader* ShaderManager::getDefaultShader() { return defaultShader; }
Shader* ShaderManager::getTerrainShader() { return terrainShader; }
Shader* ShaderManager::getSkyShader() { return skyShader; }
Shader* ShaderManager::getTextShader() { return textShader; }
Shader* ShaderManager::getLineShader() { return lineShader; }
Shader* ShaderManager::getShadowShader() { return shadowShader; }
Shader* ShaderManager::getSpriteShader() { return spriteShader; }
Shader* ShaderManager::getCloudShader() { return cloudShader; }
Shader* ShaderManager::getWaterShader() { return waterShader; }
