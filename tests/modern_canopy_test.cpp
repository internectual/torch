#include "render/modern_canopy.h"

#include <cassert>
#include <limits>

int main() {
    using namespace ModernCanopy;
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
    const ColorF a = drawParams(model, lo, hi, wind, 5.5f);
    const ColorF b = drawParams(model, lo, hi, wind, 6.3f);
    const ColorF aAgain = drawParams(model, lo, hi, wind, 5.5f);
    assert(a.a == 1.0f / 15.0f && a.b == 23);
    assert(a.a == b.a && a.b == b.b);
    assert(std::hypot(a.r - b.r, a.g - b.g) > 0.005f);
    assert(a.r == aAgain.r && a.g == aAgain.g);

    MatrixF rotated;
    rotated.setRotationZ(Math::PI * 0.5f);
    const ColorF turned = drawParams(rotated * model, lo, hi, wind, 7.0f);
    assert(std::abs(turned.b - 98.0f) < 1e-4f && std::abs(turned.a - 0.25f) < 1e-5f);

    for (float t = 0; t < 40; t += 0.2f) {
        ColorF motion = drawParams(model, lo, {hi.x, 80, hi.z}, {1000, 0, -800}, t);
        assert(std::hypot(motion.r, motion.g) < 0.46f);
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    assert(drawParams(model, lo, lo, wind, 0).a == 0);
    assert(drawParams(model, lo, {2, nan, 3}, wind, 0).a == 0);
    const ColorF safe = drawParams(model, lo, hi, {nan, 0, nan}, nan);
    assert(std::isfinite(safe.r) && std::isfinite(safe.g) && safe.a > 0.0f);
}
