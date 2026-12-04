#include "vision/vision_canvas.h"

#include "core/engine.h"
#include "core/hook_options.h"
#include "core/platform.h"
#include "game/game.h"
#include "render/renderer.h"
#include "vision/vision_service.h"

#include <GL/glew.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace Vision {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct Rgb { float r, g, b; };
constexpr Rgb kTeam[3] = {{0.60f, 0.95f, 0.85f}, {1.00f, 0.69f, 0.18f}, {1.00f, 0.24f, 0.42f}};
constexpr Rgb kAccent = {0.10f, 0.96f, 0.78f};
const char* const kTeamName[3] = {"Players", "Starwolf", "Blood Eagle"};

ColorF col(Rgb c, float a = 1.0f) { return {c.r, c.g, c.b, a}; }
Rgb teamRgb(int team) { return kTeam[team == 1 || team == 2 ? team : 0]; }

// Torque (x east, y north, z up) to the renderer's Y-up space.
Point3F yUp(double x, double y, double z) { return {(float)x, (float)z, (float)-y}; }

struct Button {
    float x, y, w, h;
    bool hit(float mx, float my) const { return mx >= x && mx < x + w && my >= y && my < y + h; }
};

// Immediate-mode helpers over the renderer's 2D state (pixel units).
struct Painter {
    Renderer& r;
    Font* font;
    void rect(float x, float y, float w, float h, const ColorF& c) { r.drawRectFill({x, y, 0}, {x + w, y + h, 0}, c); }
    void frame(float x, float y, float w, float h, const ColorF& c) {
        rect(x, y, w, 1, c); rect(x, y + h - 1, w, 1, c); rect(x, y, 1, h, c); rect(x + w - 1, y, 1, h, c);
    }
    void line(float x0, float y0, float x1, float y1, const ColorF& c) { r.drawLine({x0, y0, 0}, {x1, y1, 0}, c); }
    void text(const std::string& s, float x, float y, const ColorF& c, float scale = 1.0f) {
        if (font && !s.empty()) font->render(s.c_str(), std::floor(x), std::floor(y), c, scale, true);
    }
    float width(const std::string& s, float scale = 1.0f) { return font && !s.empty() ? font->measure(s.c_str(), scale).x : 0; }
    std::string fit(const std::string& s, float maxW, float scale = 1.0f) {
        if (width(s, scale) <= maxW) return s;
        std::string t = s;
        while (t.size() > 1 && width(t + "..", scale) > maxW) t.pop_back();
        return t + "..";
    }
    float lineH() const { return font ? (float)font->charHeight + 2 : 14; }
    void circle(float cx, float cy, float rad, const ColorF& c, int seg = 40) {
        std::vector<Point3F> pts;
        for (int i = 0; i <= seg; ++i) {
            const float a = (float)(2 * kPi * i / seg);
            pts.push_back({cx + std::cos(a) * rad, cy + std::sin(a) * rad, 0});
        }
        r.drawLineStrip(pts, c);
    }
    void disc(float cx, float cy, float rad, const ColorF& c) {
        for (float dy = -rad; dy <= rad; dy += 1.0f) {
            const float half = std::sqrt(std::max(0.0f, rad * rad - dy * dy));
            rect(cx - half, cy + dy, half * 2, 1.0f, c);
        }
    }
};

bool button(Painter& p, const Button& b, const char* label, bool on, bool clicked, float mx, float my) {
    const bool over = b.hit(mx, my);
    p.rect(b.x, b.y, b.w, b.h, on ? ColorF{0.10f, 0.40f, 0.36f, 0.95f} : ColorF{0.05f, 0.09f, 0.10f, 0.9f});
    p.frame(b.x, b.y, b.w, b.h, over ? col(kAccent, 0.95f) : col(kAccent, 0.45f));
    const float tw = p.width(label);
    p.text(label, b.x + (b.w - tw) * 0.5f, b.y + (b.h - (float)p.font->charHeight) * 0.5f, {0.85f, 0.95f, 0.95f, 1});
    return over && clicked;
}

std::string clockText(double seconds) {
    const int s = (int)std::max(0.0, seconds);
    char b[24];
    snprintf(b, sizeof b, "%d:%02d", s / 60, s % 60);
    return b;
}

} // namespace

Canvas& Canvas::instance() {
    static Canvas c;
    return c;
}

bool Canvas::wantsPointer(const Game& game) const {
    auto& svc = Service::instance();
    const std::string v = svc.view();
    return svc.enabled() && svc.running() && (v == "canvas" || v == "web") && game.state() == Game::Playing;
}

bool Canvas::project(const double w[3], float& x, float& y) const {
    if (!haveProjection) return false;
    const Point3F p = yUp(w[0], w[1], w[2]);
    const float* m = viewProj;
    const float cx = m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3];
    const float cy = m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7];
    const float cw = m[12] * p.x + m[13] * p.y + m[14] * p.z + m[15];
    if (cw <= 1e-4f) return false;
    x = (cx / cw * 0.5f + 0.5f) * screenW;
    y = (1.0f - (cy / cw * 0.5f + 0.5f)) * screenH;
    return true;
}

void Canvas::draw(Renderer& r, Platform& plat, Game& game) {
    auto& svc = Service::instance();
    const std::string mode = svc.view();
    if (!wantsPointer(game)) { haveProjection = false; return; }

    const int dw = plat.drawableWidth(), dh = plat.drawableHeight();
    const float winW = (float)std::max(1, plat.width()), winH = (float)std::max(1, plat.height());
    const float sx = dw / winW, sy = dh / winH;   // window units -> pixels
    screenW = (float)dw;
    screenH = (float)dh;

    // ---- input (pixel units) ----
    InputState& in = plat.input();
    const float mx = in.mouseX * sx, my = in.mouseY * sy;
    const bool inside = in.mouseX >= 0 && in.mouseX < winW && in.mouseY >= 0 && in.mouseY < winH;
    const bool left = in.physicalMouseButtons[1] && inside;
    const bool pressed = left && !prevLeft;
    const bool released = !left && prevLeft;
    prevLeft = left;
    const int wheel = inside ? in.mouseWheel : 0;

    // ---- 2D state ----
    MatrixF ortho;
    ortho.identity();
    ortho.m[0][0] = 2.0f / dw;
    ortho.m[1][1] = -2.0f / dh;
    ortho.m[0][3] = -1.0f;
    ortho.m[1][3] = 1.0f;
    const MatrixF savedProj = r.projectionMatrix(), savedView = r.view;
    r.flushSpriteBatch();
    r.setViewport(0, 0, dw, dh);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    r.setProjection(ortho);
    r.setView(MatrixF{});

    Font* font = r.getFont("Verdana", dh < 900 ? 12 : dh < 1300 ? 13 : 15);
    if (!font) font = r.getFont();
    Painter p{r, font};
    if (!font) { r.setProjection(savedProj); r.setView(savedView); return; }
    const float lh = p.lineH();
    const float pad = std::max(6.0f, lh * 0.45f);

    // ---- the web card ----
    if (mode == "web") {
        p.rect(0, 0, (float)dw, (float)dh, {0, 0, 0, 0.55f});
        const float cw = std::min((float)dw - 40, lh * 30), ch = lh * 10.5f;
        const float cx = ((float)dw - cw) * 0.5f, cy = ((float)dh - ch) * 0.5f;
        p.rect(cx, cy, cw, ch, {0.03f, 0.06f, 0.07f, 0.96f});
        p.frame(cx, cy, cw, ch, col(kAccent, 0.8f));
        float y = cy + pad;
        p.text("SHAZBOT VISION", cx + pad, y, col(kAccent), 1.1f);
        y += lh * 1.6f;
        p.text("Torch is serving the Vision page. Open it in a browser:", cx + pad, y, {0.8f, 0.9f, 0.9f, 1});
        y += lh * 1.5f;
        p.text(svc.url(), cx + pad, y, {1, 1, 1, 1});
        y += lh * 1.7f;
        char info[160];
        snprintf(info, sizeof info, "%zu browser%s connected%s%s", svc.clients(), svc.clients() == 1 ? "" : "s",
                 HookOptions::instance().getBool("vision.bind_all") ? "   (open to the network)" : "   (this machine only)",
                 svc.hasFrame() ? "" : "   waiting for a mission");
        p.text(info, cx + pad, y, {0.6f, 0.75f, 0.75f, 1});
        if (!svc.hasWebRoot())
            p.text("The page files were not found: set hook.vision.web_root", cx + pad, y + lh, {1, 0.6f, 0.3f, 1});
        y = cy + ch - lh * 2.6f;
        const float bw = (cw - pad * 4) / 3;
        if (button(p, {cx + pad, y, bw, lh * 1.8f}, "Open in browser", false, released, mx, my) && svc.running()) {
            const std::string cmd = "xdg-open '" + svc.url() + "' >/dev/null 2>&1 &";
            if (system(cmd.c_str()) != 0) {}
        }
        if (button(p, {cx + pad * 2 + bw, y, bw, lh * 1.8f}, "Native canvas", false, released, mx, my))
            svc.setView("canvas");
        if (button(p, {cx + pad * 3 + bw * 2, y, bw, lh * 1.8f}, "Hide this card", false, released, mx, my))
            svc.setView("off");
        r.flushSpriteBatch();
        r.setProjection(savedProj);
        r.setView(savedView);
        return;
    }

    // ---- the canvas ----
    const Frame& f = svc.frame();
    const bool live = svc.hasFrame();
    TerrainBlock* tb = game.world().terrain();
    const bool haveTerrain = tb && tb->loaded && !tb->heights.empty();

    // Fit the view to the mission area when the map changes.
    if (live && (fittedFor != f.map || (!fittedWithArea && f.area.valid))) {
        fittedFor = f.map;
        fittedWithArea = f.area.valid;
        if (f.area.valid) {
            centerX = f.area.x + f.area.w * 0.5;
            centerY = f.area.y + f.area.h * 0.5;
            metersPerPixel = std::max(f.area.w / std::max(1.0f, dw * 0.78f), f.area.h / std::max(1.0f, dh * 0.84f));
            orbitDist = std::max(f.area.w, f.area.h) * 0.9;
        } else if (haveTerrain) {
            centerX = tb->worldOffset.x + tb->size * tb->squareSize * 0.5;
            centerY = -tb->worldOffset.z + tb->size * tb->squareSize * 0.5;
            metersPerPixel = tb->size * tb->squareSize / std::max(1.0f, dh * 0.84f);
            orbitDist = tb->size * tb->squareSize * 0.5;
        }
    }
    const Player* sel = nullptr;
    for (const Player& pl : f.players)
        if (pl.name == selection) sel = &pl;
    if (follow && sel && sel->hasPos) { centerX = sel->pos[0]; centerY = sel->pos[1]; }

    // Drag pans (top-down) or turns (orbit), the wheel zooms, a click selects.
    if (pressed) { dragging = true; dragMoved = false; pressX = lastX = mx; pressY = lastY = my; }
    if (dragging && left) {
        const float dx = mx - lastX, dy = my - lastY;
        lastX = mx; lastY = my;
        if (std::fabs(mx - pressX) + std::fabs(my - pressY) > 5) dragMoved = true;
        if (dragMoved) {
            if (orbit) {
                orbitYaw -= dx * 0.006;
                orbitPitch = std::clamp(orbitPitch + dy * 0.006, 0.12, 1.5);
            } else {
                centerX -= dx * metersPerPixel;
                centerY += dy * metersPerPixel;
                follow = false;
            }
        }
    }
    if (wheel) {
        const double k = std::pow(0.88, wheel);
        if (orbit) orbitDist = std::clamp(orbitDist * k, 40.0, 6000.0);
        else metersPerPixel = std::clamp(metersPerPixel * k, 0.25, 40.0);
    }

    // The view and projection.
    MatrixF P, V;
    const float aspect = (float)dw / std::max(1, dh);
    float terrainTop = 400;
    if (haveTerrain) { float lo, hi; tb->heightRange(lo, hi); terrainTop = hi; }
    Point3F eye;
    if (!orbit) {
        const float halfW = (float)(dw * 0.5 * metersPerPixel), halfH = (float)(dh * 0.5 * metersPerPixel);
        const float height = terrainTop + 800.0f;
        eye = yUp(centerX, centerY, height);
        P.orthographic(-halfW, halfW, -halfH, halfH, 1.0f, height + 1500.0f);
        V.lookAt(eye, {eye.x, eye.y - 1.0f, eye.z}, {0, 0, -1});
    } else {
        double gz = 0;
        if (haveTerrain) gz = tb->sampleHeight((float)centerX, (float)-centerY);
        const double cp = std::cos(orbitPitch), sp = std::sin(orbitPitch);
        const double ex = centerX + orbitDist * cp * std::sin(orbitYaw);
        const double ey = centerY - orbitDist * cp * std::cos(orbitYaw);
        const double ez = gz + orbitDist * sp;
        eye = yUp(ex, ey, ez);
        P.perspective((float)(60.0 * kPi / 180.0), aspect, 3.0f, 9000.0f);
        V.lookAt(eye, yUp(centerX, centerY, gz), {0, 1, 0});
    }
    const MatrixF VP = P * V;
    std::copy(&VP.m[0][0], &VP.m[0][0] + 16, viewProj);
    haveProjection = true;

    // Background, then torch's own terrain and interior renderer for relief.
    p.rect(0, 0, (float)dw, (float)dh, {0.015f, 0.03f, 0.04f, 1});
    r.flushSpriteBatch();
    if (haveTerrain && showTerrain && live) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_TRUE);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDisable(GL_CULL_FACE);
        r.setProjection(P);
        r.setView(V);
        game.world().renderCommanderScene(eye);
        r.flushSpriteBatch();
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        r.setViewport(0, 0, dw, dh);
        r.setProjection(ortho);
        r.setView(MatrixF{});
        p.rect(0, 0, (float)dw, (float)dh, {0, 0.02f, 0.03f, 0.28f});  // calm the relief under the markers
    }

    auto at = [&](double x, double y, double z, float& px, float& py) {
        const double w[3] = {x, y, z};
        return project(w, px, py);
    };
    auto groundAt = [&](double x, double y) { return haveTerrain ? (double)tb->sampleHeight((float)x, (float)-y) : 0.0; };

    // Grid (top-down): 100 m lines, stronger every 500 m.
    if (!orbit && showGrid && live) {
        const double x0 = centerX - dw * 0.5 * metersPerPixel, x1 = centerX + dw * 0.5 * metersPerPixel;
        const double y0 = centerY - dh * 0.5 * metersPerPixel, y1 = centerY + dh * 0.5 * metersPerPixel;
        const double step = metersPerPixel > 12 ? 500.0 : 100.0;
        for (double gx = std::ceil(x0 / step) * step; gx <= x1; gx += step) {
            float px, py;
            at(gx, centerY, 0, px, py);
            const bool major = std::fmod(std::fabs(gx), 500.0) < 0.5;
            p.line(px, 0, px, (float)dh, major ? ColorF{0.1f, 0.96f, 0.78f, 0.22f} : ColorF{0.1f, 0.96f, 0.78f, 0.09f});
            if (major) { char b[24]; snprintf(b, sizeof b, "%d", (int)gx); p.text(b, px + 3, (float)dh - lh * 1.3f, {0.5f, 0.8f, 0.75f, 0.7f}, 0.85f); }
        }
        for (double gy = std::ceil(y0 / step) * step; gy <= y1; gy += step) {
            float px, py;
            at(centerX, gy, 0, px, py);
            const bool major = std::fmod(std::fabs(gy), 500.0) < 0.5;
            p.line(0, py, (float)dw, py, major ? ColorF{0.1f, 0.96f, 0.78f, 0.22f} : ColorF{0.1f, 0.96f, 0.78f, 0.09f});
            if (major) { char b[24]; snprintf(b, sizeof b, "%d", (int)gy); p.text(b, 3, py - lh, {0.5f, 0.8f, 0.75f, 0.7f}, 0.85f); }
        }
    }

    // The playable area frame with N/E/S/W on its edges.
    if (live && f.area.valid) {
        const double ax0 = f.area.x, ax1 = f.area.x + f.area.w, ay0 = f.area.y, ay1 = f.area.y + f.area.h;
        const double cs[4][2] = {{ax0, ay0}, {ax1, ay0}, {ax1, ay1}, {ax0, ay1}};
        float q[4][2];
        bool ok = true;
        for (int i = 0; i < 4; ++i) ok = at(cs[i][0], cs[i][1], groundAt(cs[i][0], cs[i][1]), q[i][0], q[i][1]) && ok;
        if (ok)
            for (int i = 0; i < 4; ++i)
                p.line(q[i][0], q[i][1], q[(i + 1) % 4][0], q[(i + 1) % 4][1], col(kAccent, 0.75f));
        const struct { const char* name; double x, y; } edges[4] = {
            {"N", (ax0 + ax1) * 0.5, ay1}, {"E", ax1, (ay0 + ay1) * 0.5}, {"S", (ax0 + ax1) * 0.5, ay0}, {"W", ax0, (ay0 + ay1) * 0.5}};
        for (const auto& e : edges) {
            float px, py;
            if (!at(e.x, e.y, groundAt(e.x, e.y), px, py)) continue;
            px = std::clamp(px, 12.0f, (float)dw - 12.0f);
            py = std::clamp(py, lh, (float)dh - lh * 2);
            p.text(e.name, px - 4, py - lh * 0.5f, {1.0f, 0.76f, 0.29f, 1}, 1.2f);
        }
    }

    // Authored landmarks and the live objects the server ghosts.
    auto marker = [&](const std::string& kind, int team, double x, double y, double z, bool destroyed, bool authored) {
        float px, py;
        if (!at(x, y, z, px, py)) return;
        if (px < -20 || py < -20 || px > dw + 20 || py > dh + 20) return;
        const ColorF cc = col(teamRgb(team), destroyed ? 0.25f : authored ? 0.55f : 0.9f);
        const float s = 5;
        if (kind == "flag" || kind == "flagstand") {
            p.line(px, py + s, px, py - s - 3, cc);
            p.rect(px, py - s - 3, s + 2, 4, cc);
        } else if (kind == "turret") {
            p.frame(px - s, py - s, s * 2, s * 2, cc);
            p.rect(px - 1, py - 1, 3, 3, cc);
        } else if (kind == "station" || kind == "vehiclestation" || kind == "vehiclepad") {
            p.line(px - s, py, px, py - s, cc); p.line(px, py - s, px + s, py, cc);
            p.line(px + s, py, px, py + s, cc); p.line(px, py + s, px - s, py, cc);
        } else if (kind == "generator" || kind == "solar") {
            p.circle(px, py, s, cc, 12);
            p.line(px - 2, py + 2, px + 1, py - 4, cc);
        } else if (kind == "sensor") {
            p.circle(px, py, s - 1, cc, 10);
        } else if (kind == "spawn" || kind == "waypoint" || kind == "banner") {
            return;  // authored markers that only clutter the view
        } else if (kind == "forcefield") {
            p.line(px - s, py, px + s, py, cc);
        } else {
            p.rect(px - 2, py - 2, 4, 4, cc);
        }
    };
    if (live) {
        for (const MapObject& o : svc.mapObjects()) {
            if (o.kind == "flag") continue;
            // An authored landmark hides behind the live ghost of the same thing.
            bool tracked = false;
            for (const WorldObject& w : f.objects) {
                const double dx = w.pos[0] - o.pos[0], dy = w.pos[1] - o.pos[1];
                if (w.kind == o.kind && dx * dx + dy * dy < 36) { tracked = true; break; }
            }
            if (!tracked) marker(o.kind, o.team, o.pos[0], o.pos[1], o.pos[2], false, true);
        }
        for (const WorldObject& w : f.objects) marker(w.kind, w.team, w.pos[0], w.pos[1], w.pos[2], w.destroyed, false);
        for (const Flag& fl : f.flags)
            if (fl.hasPos) marker("flag", fl.team, fl.pos[0], fl.pos[1], fl.pos[2], false, false);
    }

    // Range rings around the selection, in world metres.
    if (sel && sel->hasPos) {
        for (double rad : {100.0, 250.0, 500.0}) {
            std::vector<Point3F> ring;
            bool ok = true;
            for (int i = 0; i <= 72; ++i) {
                const double a = 2 * kPi * i / 72;
                float px, py;
                const double wx = sel->pos[0] + std::cos(a) * rad, wy = sel->pos[1] + std::sin(a) * rad;
                if (!at(wx, wy, groundAt(wx, wy), px, py)) { ok = false; break; }
                ring.push_back({px, py, 0});
            }
            if (ok) {
                r.drawLineStrip(ring, {0.85f, 0.95f, 1.0f, 0.38f});
                float lx, ly;
                if (at(sel->pos[0] + rad, sel->pos[1], groundAt(sel->pos[0] + rad, sel->pos[1]), lx, ly)) {
                    char b[16]; snprintf(b, sizeof b, "%dm", (int)rad);
                    p.text(b, lx + 3, ly - lh * 0.5f, {0.85f, 0.95f, 1.0f, 0.65f}, 0.85f);
                }
            }
        }
    }

    // Units.
    struct Hit { std::string name; float x, y; };
    std::vector<Hit> hits;
    for (const Player& pl : f.players) {
        if (!pl.hasPos || pl.observer) continue;
        float px, py;
        if (!at(pl.pos[0], pl.pos[1], pl.pos[2], px, py)) continue;
        const Rgb c = teamRgb(pl.team);
        const bool isSel = pl.name == selection;
        const bool carrying = std::any_of(f.flags.begin(), f.flags.end(), [&](const Flag& fl) { return fl.carrier == pl.name; });
        const ColorF body = pl.dead ? ColorF{0.5f, 0.5f, 0.5f, 0.55f} : col(c, 0.95f);
        const float rad = 6.5f;
        if (pl.dead) { p.circle(px, py, rad, body, 14); p.line(px - 4, py - 4, px + 4, py + 4, body); p.line(px - 4, py + 4, px + 4, py - 4, body); }
        else p.disc(px, py, rad, body);
        if (pl.hasYaw && !pl.dead) {
            // The page's yaw: 0 faces north (+Y), positive toward east (+X); screen y runs down.
            const float hx = (float)std::sin(pl.yaw), hy = (float)-std::cos(pl.yaw);
            p.line(px, py, px + hx * (rad + 11), py + hy * (rad + 11), col(c, 1));
        }
        if (isSel) p.circle(px, py, rad + 4, {1, 1, 1, 0.95f}, 24);
        if (carrying) {
            p.line(px + rad, py - rad, px + rad, py - rad - 11, {1, 1, 1, 1});
            p.rect(px + rad, py - rad - 11, 8, 5, col(teamRgb(pl.team == 1 ? 2 : 1), 1));
        }
        const std::string label = p.fit(pl.name, 140);
        p.text(label, px - p.width(label) * 0.5f, py + rad + 2, {0.92f, 0.97f, 0.97f, pl.dead ? 0.5f : 0.95f}, 0.9f);
        if (!pl.dead) {
            const float bw = 26, by = py + rad + 2 + lh * 0.95f;
            p.rect(px - bw * 0.5f, by, bw, 3, {0, 0, 0, 0.6f});
            p.rect(px - bw * 0.5f, by, bw * (float)(pl.health / 100.0), 3, {0.3f, 0.9f, 0.4f, 0.95f});
            p.rect(px - bw * 0.5f, by + 3, bw * (float)(pl.energy / 100.0), 2, {0.45f, 0.75f, 1.0f, 0.9f});
        }
        hits.push_back({pl.name, px, py});
    }

    // ---- overlays ----
    const float sideW = std::min((float)dw * 0.3f, lh * 21);
    const float sideX = (float)dw - sideW - pad;
    const float top = pad;
    const bool clickEdge = released && !dragMoved;

    // Mode and view buttons (top-left).
    {
        float x = pad;
        const float bh = lh * 1.7f;
        if (button(p, {x, top, lh * 6.2f, bh}, "Top-down", !orbit, clickEdge, mx, my)) orbit = false;
        x += lh * 6.5f;
        if (button(p, {x, top, lh * 4.8f, bh}, "Orbit", orbit, clickEdge, mx, my)) orbit = true;
        x += lh * 5.1f;
        if (button(p, {x, top, lh * 5.2f, bh}, "Follow", follow, clickEdge, mx, my)) follow = !follow && sel != nullptr;
        x += lh * 5.5f;
        if (button(p, {x, top, lh * 5.2f, bh}, "Relief", showTerrain, clickEdge, mx, my)) showTerrain = !showTerrain;
        x += lh * 5.5f;
        if (button(p, {x, top, lh * 4.6f, bh}, "Grid", showGrid, clickEdge, mx, my)) showGrid = !showGrid;
        x += lh * 4.9f;
        if (button(p, {x, top, lh * 5.6f, bh}, "Board", showSidebar, clickEdge, mx, my)) showSidebar = !showSidebar;
        x += lh * 5.9f;
        if (button(p, {x, top, lh * 5.6f, bh}, "Close", false, clickEdge, mx, my)) svc.setView("off");
        const std::string head = live ? (f.map + (f.gametype.empty() ? "" : "  -  " + f.gametype) +
                                         (f.replay ? "  -  " + clockText(f.replayTime) + " / " + clockText(f.replayTotal) : ""))
                                      : std::string("Vision  -  waiting for a mission");
        p.text(head, pad, top + bh + 3, {0.7f, 0.9f, 0.88f, 0.95f});
        p.text(orbit ? "Orbit: drag to turn, wheel to zoom" : "Command Circuit: drag to pan, wheel to zoom, click a unit",
               pad, top + bh + 3 + lh, {0.5f, 0.7f, 0.68f, 0.8f}, 0.85f);
    }

    // Scoreboard.
    if (showSidebar && live) {
        std::vector<const Player*> rows;
        for (const Player& pl : f.players) if (!pl.observer) rows.push_back(&pl);
        std::sort(rows.begin(), rows.end(), [](const Player* a, const Player* b) {
            const int ta = a->team == 1 || a->team == 2 ? a->team : 3, tb2 = b->team == 1 || b->team == 2 ? b->team : 3;
            if (ta != tb2) return ta < tb2;
            if (a->outOfScope != b->outOfScope) return !a->outOfScope;
            if (a->score != b->score) return a->score > b->score;
            if (a->kills != b->kills) return a->kills > b->kills;
            return a->name < b->name;
        });
        const float rowH = lh * 1.05f;
        float h = pad * 2 + lh * 3.8f + rowH * (float)std::min<size_t>(rows.size() + 3, 40);
        h = std::min(h, (float)dh - top * 2 - lh * 9);
        const float y0 = top + lh * 3.6f;
        p.rect(sideX, y0, sideW, h, {0.02f, 0.05f, 0.06f, 0.82f});
        p.frame(sideX, y0, sideW, h, col(kAccent, 0.4f));
        float y = y0 + pad;
        char b[96];
        if (f.hasTeamScores) {
            snprintf(b, sizeof b, "%s  %d", f.teamNames[0].empty() ? "Starwolf" : f.teamNames[0].c_str(), f.teamScores[0]);
            p.text(b, sideX + pad, y, col(teamRgb(1)), 1.05f);
            snprintf(b, sizeof b, "%d  %s", f.teamScores[1], f.teamNames[1].empty() ? "Blood Eagle" : f.teamNames[1].c_str());
            p.text(b, sideX + sideW - pad - p.width(b, 1.05f), y, col(teamRgb(2)), 1.05f);
        } else {
            int k[3] = {0, 0, 0};
            for (const Player* pl : rows) k[pl->team == 1 || pl->team == 2 ? pl->team : 0] += pl->kills;
            snprintf(b, sizeof b, "kills %d", k[1]);
            p.text(b, sideX + pad, y, col(teamRgb(1)), 1.05f);
            snprintf(b, sizeof b, "kills %d", k[2]);
            p.text(b, sideX + sideW - pad - p.width(b, 1.05f), y, col(teamRgb(2)), 1.05f);
        }
        y += lh * 1.3f;
        p.text(f.matchOver ? "MATCH OVER" : (f.limit > 0 ? "limit " + std::to_string(f.limit) : f.hasTeamScores ? "" : "no team score from the server"),
               sideX + pad, y, {0.7f, 0.85f, 0.85f, 0.85f}, 0.85f);
        y += lh * 1.1f;
        int lastTeam = -1;
        for (const Player* pl : rows) {
            if (y + rowH > y0 + h) break;
            if (pl->team != lastTeam) {
                lastTeam = pl->team;
                p.text(kTeamName[pl->team == 1 || pl->team == 2 ? pl->team : 0], sideX + pad, y, col(teamRgb(pl->team), 0.8f), 0.85f);
                p.text("K  D  S", sideX + sideW - pad - p.width("K  D  S", 0.85f), y, {0.6f, 0.75f, 0.75f, 0.8f}, 0.85f);
                y += rowH;
                if (y + rowH > y0 + h) break;
            }
            const bool isSel = pl->name == selection;
            if (isSel) p.rect(sideX + 2, y - 1, sideW - 4, rowH, {0.12f, 0.35f, 0.5f, 0.6f});
            const bool carrying = std::any_of(f.flags.begin(), f.flags.end(), [&](const Flag& fl) { return fl.carrier == pl->name; });
            p.text(p.fit((carrying ? "[F] " : "") + pl->name, sideW - pad * 2 - lh * 6), sideX + pad, y,
                   pl->dead ? ColorF{0.6f, 0.6f, 0.6f, 0.8f} : col(teamRgb(pl->team), pl->outOfScope ? 0.55f : 0.95f), 0.9f);
            const std::string kk = pl->hasStats ? std::to_string(pl->kills) : "-";
            const std::string dd = pl->hasStats ? std::to_string(pl->deaths) : "-";
            const std::string ss = pl->hasScore ? std::to_string(pl->score) : "-";
            snprintf(b, sizeof b, "%s  %s  %s", kk.c_str(), dd.c_str(), ss.c_str());
            p.text(b, sideX + sideW - pad - p.width(b, 0.9f), y, {0.85f, 0.92f, 0.92f, 0.9f}, 0.9f);
            if (pressed && mx >= sideX && mx < sideX + sideW && my >= y - 1 && my < y + rowH - 1) {
                selection = pl->name;
                dragging = false;
            }
            y += rowH;
        }
    }

    // Events and chat (bottom-left).
    if (live) {
        const auto& events = svc.recentEvents();
        const auto& chat = svc.recentChat();
        const int nEv = (int)std::min<size_t>(events.size(), 6), nCh = (int)std::min<size_t>(chat.size(), 4);
        const float bw = std::min((float)dw * 0.46f, lh * 40), bh = pad * 2 + lh * (float)(nEv + nCh + 1);
        if (nEv + nCh > 0) {
            const float bx = pad, by = (float)dh - bh - pad - lh * 1.2f;
            p.rect(bx, by, bw, bh, {0.02f, 0.05f, 0.06f, 0.7f});
            p.frame(bx, by, bw, bh, col(kAccent, 0.3f));
            float y = by + pad;
            for (int i = (int)events.size() - nEv; i < (int)events.size(); ++i) {
                const Event& e = events[i];
                const ColorF c = e.event == "kill" ? ColorF{1.0f, 0.7f, 0.7f, 0.95f}
                               : e.event == "capture" ? ColorF{1.0f, 0.9f, 0.4f, 1}
                               : ColorF{0.75f, 0.92f, 0.95f, 0.95f};
                p.text(p.fit(e.text.empty() ? e.event : e.text, bw - pad * 2), bx + pad, y, c, 0.9f);
                y += lh;
            }
            if (nEv && nCh) { p.line(bx + pad, y + 1, bx + bw - pad, y + 1, col(kAccent, 0.25f)); y += lh * 0.5f; }
            for (int i = (int)chat.size() - nCh; i < (int)chat.size(); ++i) {
                p.text(p.fit(chat[i].text, bw - pad * 2), bx + pad, y, {0.8f, 1.0f, 0.8f, 0.95f}, 0.9f);
                y += lh;
            }
        }
    }

    // A click that did not drag selects the nearest unit.
    if (released && dragging) {
        dragging = false;
        if (!dragMoved) {
            const Hit* best = nullptr;
            float bestD = 18 * 18;
            for (const Hit& h : hits) {
                const float d = (h.x - mx) * (h.x - mx) + (h.y - my) * (h.y - my);
                if (d < bestD) { bestD = d; best = &h; }
            }
            if (best) selection = best->name;
        }
    }
    if (!left) dragging = false;

    r.flushSpriteBatch();
    r.setProjection(savedProj);
    r.setView(savedView);
}

} // namespace Vision
