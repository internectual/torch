#include "render/object_cull.h"
#include <cassert>
#include <cmath>
#include <cstdio>

int main() {
    // The identity matrix is the clip cube [-1, 1]^3.
    float identity[4][4] = {{1,0,0,0},{0,1,0,0},{0,0,1,0},{0,0,0,1}};
    const TerrainClip::Frustum f(identity);

    assert(!ObjectCull::outsideSphere(f, {0, 0, 0}, 0.5f));
    assert(!ObjectCull::outsideSphere(f, {1.4f, 0, 0}, 0.5f));   // straddles a plane
    assert(ObjectCull::outsideSphere(f, {5, 0, 0}, 1.0f));
    assert(ObjectCull::outsideSphere(f, {0, -5, 0}, 1.0f));
    assert(ObjectCull::outsideSphere(f, {0, 0, 5}, 1.0f));
    assert(!ObjectCull::outsideSphere(f, {5, 0, 0}, 10.0f));     // big enough to reach in

    // Bad input is never culled.
    assert(!ObjectCull::outsideSphere(f, {NAN, 0, 0}, 1.0f));
    assert(!ObjectCull::outsideSphere(f, {50, 0, 0}, NAN));
    assert(!ObjectCull::outsideSphere(f, {50, 0, 0}, -1.0f));

    // Padding grows with scale and never shrinks below the raw radius.
    assert(ObjectCull::paddedRadius(10, 1) == 23.0f);
    assert(ObjectCull::paddedRadius(10, 2) == 38.0f);
    assert(ObjectCull::paddedRadius(10, 0.1f) == 23.0f);
    assert(ObjectCull::paddedRadius(10, NAN) == 23.0f);
    puts("object_cull_test: ok");
    return 0;
}
