#include "render/view_screen.h"

#include <cassert>
#include <cmath>
#include <cstdio>

static float dist(const Point3F& a, const Point3F& b) {
    return std::sqrt((a.x-b.x)*(a.x-b.x) + (a.y-b.y)*(a.y-b.y) + (a.z-b.z)*(a.z-b.z));
}
static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

int main() {
    // Looking down -Z, 90 degree horizontal FOV, 16:9, screen 4 m out.
    auto s = ViewScreen::build({1, 2, 3}, {0, 0, -2}, 90.0f, 16.0f / 9.0f, 4.0f);
    assert(s.valid);
    assert(near(s.center.x, 1) && near(s.center.y, 2) && near(s.center.z, -1));  // reticle on the aim ray
    assert(near(dist(s.eye, s.center), 4.0f));
    // tl is left and up, br is right and down.
    assert(s.corner[0].x < s.center.x && s.corner[0].y > s.center.y);
    assert(s.corner[2].x > s.center.x && s.corner[2].y < s.center.y);
    // Width is 2*d*tan(45) = 8, height is 8 / aspect.
    assert(near(dist(s.corner[0], s.corner[1]), 8.0f));
    assert(near(dist(s.corner[1], s.corner[2]), 8.0f * 9.0f / 16.0f));
    // The screen is square to the aim and the corners sit at the centre of their diagonals.
    for (int i = 0; i < 4; ++i)
        assert(near(dist(s.corner[i], s.center), dist(s.corner[(i + 2) % 4], s.center)));

    // A tilted aim still puts the reticle on the ray, with an upright (horizon level) top edge.
    auto t = ViewScreen::build({0, 0, 0}, {1, 0.5f, 1}, 75.0f, 1.0f, 3.0f);
    assert(t.valid && near(dist(t.eye, t.center), 3.0f));
    assert(near(t.corner[0].y, t.corner[1].y));

    // Straight up and down are still valid.
    assert(ViewScreen::build({0, 0, 0}, {0, 1, 0}, 90.0f, 1.0f, 2.0f).valid);
    assert(ViewScreen::build({0, 0, 0}, {0, -1, 0}, 90.0f, 1.0f, 2.0f).valid);

    // Bad input is refused rather than drawn.
    assert(!ViewScreen::build({0, 0, 0}, {0, 0, 0}, 90.0f, 1.0f, 2.0f).valid);
    assert(!ViewScreen::build({NAN, 0, 0}, {0, 0, 1}, 90.0f, 1.0f, 2.0f).valid);
    assert(!ViewScreen::build({0, 0, 0}, {0, 0, 1}, 0.0f, 1.0f, 2.0f).valid);
    assert(!ViewScreen::build({0, 0, 0}, {0, 0, 1}, 90.0f, 0.0f, 2.0f).valid);
    assert(!ViewScreen::build({0, 0, 0}, {0, 0, 1}, 90.0f, 1.0f, 0.0f).valid);

    assert(ViewScreen::cameraInsideView({0, 0.5f, 0}, {0, 0, 0}));
    assert(!ViewScreen::cameraInsideView({0, 5, 0}, {0, 0, 0}));
    // Compass tape: facing east (90) with a 90 degree span shows 45..135.
    auto ticks = ViewScreen::headingTicks(90.0f);
    assert(ticks.size() == 7);
    assert(near(ticks[3].x, 0.0f) && ticks[3].level == 1);   // east dead centre
    assert(near(ticks[0].x, -1.0f) && ticks[0].level == 0);
    // North wraps: heading 350 shows 0/360 on the right as the major tick.
    int north = 0;
    for (auto& k : ViewScreen::headingTicks(350.0f)) if (k.level == 2) { ++north; assert(k.x > 0.0f); }
    assert(north == 1);
    assert(ViewScreen::headingTicks(NAN).empty());
    puts("view_screen_test: ok");
}
