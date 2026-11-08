// The t2launch RadarHUD, drawn with PlayGui while $T2Launch::HudDemo::Radar
// is 1 (tests/hudBarDemo.cs sets it): a heading-up disc in PlayGui's
// bottom-left corner over a shaded map of the terrain, with teammates, the
// opposing players the client's sensors currently see, and the assigned task
// (waypoint). It centres on the player being controlled or followed, or on
// the camera of a free observer, in play, observer mode and demo playback.
#include "game/radar_hud.h"
#include "game/eye_candy.h"
#include "game/game.h"
#include "core/engine.h"
#include "render/renderer.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "sim/client_targets.h"
#include <GL/glew.h>
#include <cmath>
#include <vector>

namespace {

struct Marker { float dx, dy; EyeCandy::RadarMarker kind; };

bool radarEnabled() {
    auto* ts = Engine::instance().script().ts();
    return ts && ts->getGlobal("$T2Launch::HudDemo::Radar").toString() == "1";
}

// The terrain as a shaded map: one texel per square, coloured by height and
// lit by the terrain's baked lightmap, repeating as the block does.
struct TerrainMap {
    const TerrainBlock* terrain = nullptr;
    size_t heightCount = 0;
    uint32_t texture = 0;
    float originX = 0, originY = 0, length = 0; // Torque space
};
TerrainMap terrainMap;

const TerrainMap* bakeTerrainMap() {
    const TerrainBlock* terrain = Engine::instance().game().world().terrain();
    if (!terrain || !terrain->loaded || terrain->size < 2 || terrain->heights.empty()) return nullptr;
    TerrainMap& map = terrainMap;
    if (map.texture && map.terrain == terrain && map.heightCount == terrain->heights.size())
        return &map;
    const int size = terrain->size;
    const float square = terrain->squareSize;
    float low = 0, high = 0;
    terrain->heightRange(low, high);
    const float span = std::max(1.0f, high - low);
    std::vector<uint8_t> pixels((size_t)size * size * 4);
    for (int row = 0; row < size; ++row) {
        for (int column = 0; column < size; ++column) {
            // Y-up: Torque x is x, Torque y is -z; texel rows run north.
            const float wx = terrain->worldOffset.x + (column + 0.5f) * square;
            const float wz = terrain->worldOffset.z - (row + 0.5f) * square;
            uint8_t* p = &pixels[((size_t)row * size + column) * 4];
            if (terrain->isEmptySquare(wx, wz)) {
                p[0] = p[1] = p[2] = 12; p[3] = 255;
                continue;
            }
            const float t = std::clamp((terrain->sampleHeight(wx, wz) - low) / span, 0.0f, 1.0f);
            float light = terrain->sampleLightmapNdotL(wx, wz);
            light = light < 0.0f ? 0.8f : 0.35f + 0.75f * light;
            const float r = (0.20f + 0.45f * t) * light;
            const float g = (0.27f + 0.38f * t) * light;
            const float b = (0.18f + 0.36f * t) * light;
            p[0] = (uint8_t)std::clamp(r * 255.0f, 0.0f, 255.0f);
            p[1] = (uint8_t)std::clamp(g * 255.0f, 0.0f, 255.0f);
            p[2] = (uint8_t)std::clamp(b * 255.0f, 0.0f, 255.0f);
            p[3] = 255;
        }
    }
    if (!map.texture) glGenTextures(1, &map.texture);
    glBindTexture(GL_TEXTURE_2D, map.texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    map.terrain = terrain;
    map.heightCount = terrain->heights.size();
    map.originX = terrain->worldOffset.x;
    map.originY = -terrain->worldOffset.z;
    map.length = size * square;
    return &map;
}

struct View {
    float x = 0, y = 0;   // centre, Torque space
    float heading = 0;    // radians clockwise from north
    int team = -1;        // the focus player's sensor group; -1 for a free observer
};

// The centre, heading and team, and the markers around it.
bool collect(Game& game, View& view, std::vector<Marker>& markers) {
    const bool demo = game.isDemoPlaying() && game.getDemoParser();
    if (!demo && !game.isConnected()) return false;
    auto ghostAt = [&](int index) -> const GhostEntry* {
        if (index < 0) return nullptr;
        return demo ? game.getDemoParser()->getGhostTracker().getGhost(index) : game.getLiveGhost(index);
    };
    // The player (or vehicle) being controlled, else the one an observer
    // camera follows, else the free camera itself.
    int focusIndex = game.getControlGhostIndex();
    const GhostEntry* focus = ghostAt(focusIndex);
    if ((!focus || focus->className == "Camera") && game.getObservedGhostIndex() >= 0) {
        focusIndex = game.getObservedGhostIndex();
        focus = ghostAt(focusIndex);
    }
    const Renderer& r = Engine::instance().renderer();
    if (focus && focus->className != "Camera" && focus->hasPosition) {
        view.x = focus->position.x;
        view.y = focus->position.y;
        view.team = focus->sensorGroup > 0 ? focus->sensorGroup : -1;
    } else {
        focusIndex = -1;
        view.x = r.cameraPos.x;
        view.y = -r.cameraPos.z;
    }
    const float forwardEast = r.cameraTarget.x - r.cameraPos.x;
    const float forwardNorth = -(r.cameraTarget.z - r.cameraPos.z);
    view.heading = (forwardEast != 0.0f || forwardNorth != 0.0f) ? std::atan2(forwardEast, forwardNorth) : 0.0f;

    const std::vector<int> indices = demo ? game.getDemoParser()->getGhostTracker().getAllIndices()
                                          : game.getLiveGhostIndices();
    for (int index : indices) {
        if (index == focusIndex) continue;
        const GhostEntry* ghost = ghostAt(index);
        if (!ghost || ghost->className != "Player" || !ghost->hasPosition) continue;
        EyeCandy::RadarMarker kind;
        if (view.team > 0) {
            // Teammates always; opponents only while the client's sensors see them.
            if (ghost->sensorGroup == view.team) kind = EyeCandy::RadarMarker::Teammate;
            else if (game.isClientTargetVisible(ghost->targetId)) kind = EyeCandy::RadarMarker::Enemy;
            else continue;
        } else {
            // A free observer: everyone it sees, by team.
            if (ghost->sensorGroup <= 0) continue;
            kind = ghost->sensorGroup == 1 ? EyeCandy::RadarMarker::Teammate : EyeCandy::RadarMarker::Enemy;
        }
        markers.push_back({ghost->position.x - view.x, ghost->position.y - view.y, kind});
    }
    // The first assigned ClientTarget is the waypoint.
    for (uint32_t i = 0; i < HUDTargetList::count(); ++i) {
        const HUDTargetList::Entry* entry = HUDTargetList::entry(i);
        if (!entry || !entry->target || entry->target->type != ClientTargetObject::AssignedTask) continue;
        markers.push_back({entry->target->lastTargetPos[0] - view.x, entry->target->lastTargetPos[1] - view.y,
                           EyeCandy::RadarMarker::Waypoint});
        break;
    }
    return true;
}

void dot(Renderer& r, float x, float y, float radius, const ColorF& color) {
    r.drawRectFill({x - radius, y - radius, 0}, {x + radius, y + radius, 0}, color);
}

} // namespace

void renderRadarHud(Game& game, float left, float top, float width, float height, float bottom) {
    (void)width;
    if (!radarEnabled()) return;
    const Game::State state = game.state();
    if (state != Game::Playing && state != Game::Dead) return;
    View view;
    std::vector<Marker> markers;
    if (!collect(game, view, markers)) return;

    Renderer& r = Engine::instance().renderer();
    r.flushSpriteBatch();
    const float radius = EyeCandy::RadarRadius;
    const float range = EyeCandy::RadarRange;
    const float cx = left + EyeCandy::RadarInset;
    const float cy = top + std::min(height - EyeCandy::RadarInset, bottom - radius - 8.0f);
    const float c = std::cos(view.heading), s = std::sin(view.heading);
    // A world offset (east, north) to the screen, forward up.
    auto toScreen = [&](float east, float north, float& x, float& y) {
        float rx, ry;
        EyeCandy::radarRotate(east, north, c, s, rx, ry);
        x = cx + rx / range * radius;
        y = cy - ry / range * radius;
    };

    // The map, clipped to the disc: a fan whose rim samples the terrain
    // under each rim point.
    constexpr int segments = 64;
    if (const TerrainMap* map = bakeTerrainMap()) {
        auto uvAt = [&](float sx, float sy, float out[2]) {
            // Screen back to world: undo the rotation.
            const float rx = (sx - cx) / radius * range, ry = -(sy - cy) / radius * range;
            float east, north;
            EyeCandy::radarRotate(rx, ry, c, -s, east, north);
            out[0] = (view.x + east - map->originX) / map->length;
            out[1] = (view.y + north - map->originY) / map->length;
        };
        const ColorF tint{1, 1, 1, 0.85f};
        const ColorF colors[3] = {tint, tint, tint};
        for (int i = 0; i < segments; ++i) {
            const float a0 = (float)i / segments * 6.28318530718f, a1 = (float)(i + 1) / segments * 6.28318530718f;
            const Point3F p[3] = {{cx, cy, 0},
                                  {cx + radius * std::cos(a0), cy + radius * std::sin(a0), 0},
                                  {cx + radius * std::cos(a1), cy + radius * std::sin(a1), 0}};
            float uv[3][2];
            for (int k = 0; k < 3; ++k) uvAt(p[k].x, p[k].y, uv[k]);
            r.drawTexturedTriangle(p, uv, colors, map->texture, false);
        }
        r.flushSpriteBatch();
    } else {
        const ColorF disc{0.015f, 0.05f, 0.035f, 0.78f};
        for (float row = -radius; row < radius; row += 1.0f) {
            const float mid = row + 0.5f;
            const float half = std::sqrt(std::max(0.0f, radius * radius - mid * mid));
            r.drawRectFill({cx - half, cy + row, 0}, {cx + half, cy + row + 1.0f, 0}, disc);
        }
    }

    const ColorF line{0.1f, 0.85f, 0.45f, 0.8f};
    for (float ringRadius : {radius * 0.5f, radius}) {
        std::vector<Point3F> points;
        for (int i = 0; i <= segments; ++i) {
            const float a = (float)i / segments * 6.28318530718f;
            points.push_back({cx + ringRadius * std::cos(a), cy + ringRadius * std::sin(a), 0});
        }
        r.drawLineStrip(points, line);
    }
    r.drawLine({cx - radius, cy, 0}, {cx + radius, cy, 0}, {line.r, line.g, line.b, 0.35f});
    r.drawLine({cx, cy - radius, 0}, {cx, cy + radius, 0}, {line.r, line.g, line.b, 0.35f});
    // North on the rim.
    {
        float nx, ny;
        toScreen(0.0f, range, nx, ny);
        dot(r, nx, ny, 3.0f, {1.0f, 0.9f, 0.1f, 1});
    }
    // The focus: a dot with a tick toward the view.
    dot(r, cx, cy, 2.5f, {1, 1, 1, 1});
    r.drawLine({cx, cy, 0}, {cx, cy - 9.0f, 0}, {1, 1, 1, 1});

    for (const Marker& m : markers) {
        if (m.dx * m.dx + m.dy * m.dy > range * range || !std::isfinite(m.dx) || !std::isfinite(m.dy)) continue;
        float x, y;
        toScreen(m.dx, m.dy, x, y);
        switch (m.kind) {
        case EyeCandy::RadarMarker::Teammate: dot(r, x, y, 2.5f, {0.25f, 0.65f, 1.0f, 1}); break;
        case EyeCandy::RadarMarker::Enemy: dot(r, x, y, 3.0f, {1.0f, 0.25f, 0.15f, 1}); break;
        case EyeCandy::RadarMarker::Waypoint: dot(r, x, y, 3.5f, {1.0f, 0.9f, 0.1f, 1}); break;
        }
    }
    r.flushSpriteBatch();
}
