#include "game/camera_tour.h"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace CameraTour;

static Subject at(Kind k, float x, float y, const char* name = "") {
    Subject s; s.kind = k; s.pos = {x, y, 10}; s.name = name; return s;
}

int main() {
    // Classification from class and shape names.
    assert(classify("Turret", "") == Kind::Turret);
    assert(classify("StaticShape", "Flag.dts") == Kind::Flag);
    assert(classify("StaticShape", "shapes/ext_flagstand.dts") == Kind::Other);
    assert(classify("StaticShape", "generator_large") == Kind::Generator);
    assert(classify("StaticShape", "station_inv_human") == Kind::Station);
    assert(classify("StaticShape", "tree") == Kind::Other);
    assert(classify("InteriorInstance", "interiors/flagbridge.dif") == Kind::Other);
    assert(classify("", "interiors/turret_tower.dif") == Kind::Other);

    // Kind lists.
    assert(parseKinds("flags, stations") == (kindBit(Kind::Flag) | kindBit(Kind::Station)));
    assert(parseKinds("") == AllKinds && parseKinds("bogus") == AllKinds);
    assert(parseKinds("GEN turrets") == (kindBit(Kind::Generator) | kindBit(Kind::Turret)));

    // Tours are grouped by kind, nearest neighbour inside a group, others dropped.
    std::vector<Subject> in = {
        at(Kind::Turret, 0, 0, "t0"), at(Kind::Flag, 500, 0, "f1"), at(Kind::Flag, -500, 0, "f0"),
        at(Kind::Generator, -480, 10, "g0"), at(Kind::Other, 1, 1, "x"),
        at(Kind::Station, 490, 10, "s0"), at(Kind::Generator, 510, 10, "g1"),
    };
    auto tour = buildTour(in);
    assert(tour.size() == 6);
    assert(tour[0].kind == Kind::Flag && tour[1].kind == Kind::Flag);
    assert(tour[0].name == "f0" && tour[1].name == "f1");              // x-sorted start, then nearest
    assert(tour[2].kind == Kind::Generator && tour[2].name == "g1");   // nearest to f1
    assert(tour[3].name == "g0");
    assert(tour[4].kind == Kind::Station && tour[5].kind == Kind::Turret);
    assert(buildTour(in, kindBit(Kind::Flag)).size() == 2);
    assert(buildTour({}, AllKinds).empty());

    // Orbit pose: stays at its radius, looks at the subject, stays clear of walls.
    Subject flag = at(Kind::Flag, 100, 200, "f");
    flag.radius = 2.0f;
    Pose p = orbitPose(flag, 0.0f);
    const float dx = p.position.x - 100, dy = p.position.y - 200;
    assert(std::fabs(std::sqrt(dx * dx + dy * dy) - 8.0f) < 1e-3f);   // radius clamped to 8
    assert(p.target.x == 100 && p.target.y == 200 && p.target.z > 10.0f);
    Pose moved = orbitPose(flag, 5.0f);
    assert(std::fabs(moved.position.x - p.position.x) > 0.1f);
    // A wall plane at x = 103 blocks anything beyond it.
    const SightProbe wall = [](const Point3F& a, const Point3F& b) {
        return b.x > 103.0f && b.x > a.x ? (103.0f - a.x) / (b.x - a.x) : 1.0f;
    };
    Pose walled = orbitPose(flag, 0.0f, wall);
    assert(p.position.x > 103.0f && walled.position.x < 103.0f && walled.position.x > 101.0f);
    assert(walled.target.z == p.target.z);
    // A ceiling 0.8 m up keeps both the target and the camera below it.
    const SightProbe ceiling = [](const Point3F& a, const Point3F& b) {
        return b.z > 10.8f && b.z > a.z ? (10.8f - a.z) / (b.z - a.z) : 1.0f;
    };
    Pose low = orbitPose(flag, 0.0f, ceiling);
    assert(low.target.z < 10.8f && low.position.z <= 10.8f);
    // Blocked at once or an unusable answer never produces a broken pose.
    Pose shut = orbitPose(flag, 0.0f, [](const Point3F&, const Point3F&) { return 0.0f; });
    assert(std::isfinite(shut.position.x) && shut.position.z == 10.5f);
    Pose nan = orbitPose(flag, 0.0f, [](const Point3F&, const Point3F&) { return NAN; });
    assert(nan.position.x == p.position.x && nan.position.z == p.position.z);

    // Open ground keeps the default arc. With a wall just behind the subject,
    // the chosen arc keeps the camera far enough away for the whole dwell.
    const SightProbe open = [](const Point3F&, const Point3F&) { return 1.0f; };
    assert(chooseArc(flag, 8.0f, open).start == Arc{}.start);
    assert(chooseArc(flag, 8.0f, open).rate == Arc{}.rate);
    const SightProbe behind = [](const Point3F& a, const Point3F& b) {
        return b.x > 101.0f && b.x > a.x ? (101.0f - a.x) / (b.x - a.x) : 1.0f;
    };
    auto closest = [&](Arc arc) {
        float room = 1e9f;
        for (int k = 0; k <= 80; ++k) {
            const Pose q = orbitPose(flag, k * 0.1f, behind, arc);
            room = std::min(room, std::sqrt(distSq(q.position, q.target)));
        }
        return room;
    };
    assert(closest(Arc{}) < 3.0f);
    assert(closest(chooseArc(flag, 8.0f, behind)) > 4.9f);
    // Boxed in on every side: still returns a usable arc.
    const Arc boxed = chooseArc(flag, 8.0f, [](const Point3F&, const Point3F&) { return 0.1f; });
    assert(std::isfinite(boxed.start) && std::isfinite(boxed.rate));

    // Tour sequencing loops and restarts when time goes backwards.
    Tour t;
    assert(!t.active() && !t.pose(0));
    t.start({}, 0);
    assert(!t.active());
    t.start(tour, 100.0f, 8.0f);
    assert(t.active() && t.stopIndex(100.0f) == 0 && t.stopIndex(108.5f) == 1);
    assert(t.stopIndex(100.0f + 8.0f * tour.size()) == 0);              // wraps
    assert(t.current(116.5f)->name == tour[2].name);
    t.mutableCurrent(116.5f)->pos.x = 1234.0f;                         // a moving subject
    assert(t.pose(116.5f)->target.x == 1234.0f);
    assert(t.pose(110.0f).has_value());
    assert(t.pose(50.0f).has_value() && t.stopIndex(50.0f) == 0);       // seek back restarts
    t.stop();
    assert(!t.pose(51.0f));

    // Quick cams: bounds, round trip, junk rejected.
    QuickCams q;
    Pose a{{1, 2, 3}, {4, 5, 6}};
    assert(!q.get(0) && !q.get(-1) && !q.get(10));
    assert(q.save(0, a) && q.save(9, a) && !q.save(10, a) && !q.save(-1, a));
    Pose bad{{NAN, 0, 0}, {0, 0, 0}};
    assert(!q.save(1, bad));
    assert(q.get(9)->target.z == 6);
    q.clear();
    assert(!q.get(0));
    auto parsed = QuickCams::parse(QuickCams::format(a));
    assert(parsed && parsed->position.y == 2 && parsed->target.x == 4);
    assert(QuickCams::parse("1,2,3,4,5,6")->target.z == 6);
    assert(!QuickCams::parse("1 2 3") && !QuickCams::parse("1 2 3 4 5 6 7") && !QuickCams::parse("a b c d e f"));
    assert(!QuickCams::parse("1 2 3 4 5 nan") && !QuickCams::parse("1 2 3 4 5 inf"));
    puts("camera_tour_test: ok");
    return 0;
}
