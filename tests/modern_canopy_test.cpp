#include "render/modern_canopy.h"
#include "render/modern_ground_cover.h"

#include <cassert>
#include <limits>

int main() {
    using namespace ModernCanopy;
    assert(GroundCover::drawRadius == 88.0f);
    assert((GroundCover::lodRange(0).fadeStart == 38.0f && GroundCover::lodRange(0).reach == 68.0f));
    assert((GroundCover::lodRange(1).fadeStart == 23.0f && GroundCover::lodRange(1).reach == 39.0f));
    assert((GroundCover::lodRange(2).fadeStart == 22.0f && GroundCover::lodRange(2).reach == 36.0f));
    assert((GroundCover::lodRange(3).fadeStart == 16.0f && GroundCover::lodRange(3).reach == 30.0f));
    assert((GroundCover::lodRange(4).fadeStart == 13.0f && GroundCover::lodRange(4).reach == 26.0f));
    assert((GroundCover::lodRange(7).fadeStart == 16.0f && GroundCover::lodRange(7).reach == 30.0f));
    assert(GroundCover::withinLodRange(0, 67.9f, 0.0f, 0.0f));
    assert(!GroundCover::withinLodRange(0, 68.0f, 0.0f, 0.0f));
    assert(GroundCover::withinLodRange(4, 0.0f, 0.0f, 25.9f));
    assert(!GroundCover::withinLodRange(4, 0.0f, 0.0f, 26.0f));
    assert(!GroundCover::withinLodRange(1, 39.0f, 0.0f, 0.0f));
    assert(GroundCover::coverCutoff(0.0f) == 88.0f);
    assert(GroundCover::coverCutoff(0.5f) == 65.0f);
    assert(GroundCover::coverCutoff(1.0f) == 42.0f);
    assert(GroundCover::withinLodRange(8, 64.0f, 0.0f, 0.0f, 65.0f));
    assert(!GroundCover::withinLodRange(8, 65.0f, 0.0f, 0.0f, 65.0f));
    assert(nativeLushTree("shapes/borg15.dts"));
    assert(nativeLushTree("Shapes\\BORG19.DTS"));
    assert(!nativeLushTree("shapes/borg12.dts"));
    assert(!nativeLushTree("shapes/dorg17.dts"));
    assert(!nativeLushTree("some/mod/shapes/borg16.dts"));
    assert(nativeFoliageSlot("Skins\\Branch4.png"));
    assert(nativeFoliageSlot("skins/oldwoodbranch2c"));
    assert(nativeFoliageSlot("skins/OldwoodBranch2"));
    assert(!nativeFoliageSlot("skins/oldwood.png"));
    assert(!nativeFoliageSlot("skins/BurntWoodBranchC"));

    assert(allowed(true, true, false, false));
    assert(!allowed(true, true, true, false));
    assert(!allowed(true, true, false, true));
    assert(!allowed(false, true, false, false));
    assert(!allowed(true, false, false, false));

    const Point3F lo{-2, 0, -3}, hi{2, 10, 3}, wind{7, 0, 2};
    MatrixF model;
    model.setScale({1, 1.5f, 2});
    model.setTranslation({100, 23, -46});
    const ColorF a = drawParams(model, lo, hi);
    assert(a.a == 1.0f / 15.0f && a.b == 23);
    const Point3F direction = windParams(wind);
    assert(direction.x < 0 && direction.y < 0);
    assert(std::abs(std::hypot(direction.x, direction.y) - 1.0f) < 1e-5f);
    assert(std::abs(direction.z - std::hypot(7.0f, 2.0f) / (2.5f + std::hypot(7.0f, 2.0f))) < 1e-5f);
    assert(windParams({}).z == 0);

    MatrixF rotated;
    rotated.setRotationZ(Math::PI * 0.5f);
    const ColorF turned = drawParams(rotated * model, lo, hi);
    assert(std::abs(turned.b - 98.0f) < 1e-4f && std::abs(turned.a - 0.25f) < 1e-5f);

    assert(windParams({1000, 0, -800}).z < 1.0f);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    assert(drawParams(model, lo, lo).a == 0);
    assert(drawParams(model, lo, {2, nan, 3}).a == 0);
    const Point3F safe = windParams({nan, 0, nan});
    assert(safe.x == 0 && safe.y == 0 && safe.z == 0);
}
