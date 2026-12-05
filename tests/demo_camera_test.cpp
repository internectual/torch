#include "game/demo.h"
#include "game/observer_camera_pose.h"
#include <cassert>
#include <cmath>

static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

int main() {
    assert(!T2Demo::canToggleOrbitCamera(false));
    assert(T2Demo::canToggleOrbitCamera(true));
    assert(!T2Demo::shouldUseOrbitCamera(false, true));
    assert(T2Demo::shouldUseOrbitCamera(true, true));

    // Camera::processTick clamps pitch to 1.3962; players to 0.494 pi.
    float yaw = 0.0f, pitch = 0.0f;
    T2Demo::accumulateViewMove(yaw, pitch, 0.0f, 3.0f, T2Demo::CameraMaxViewPitch);
    assert(near(pitch, 1.3962f));
    pitch = 0.0f;
    T2Demo::accumulateViewMove(yaw, pitch, 0.0f, 3.0f);
    assert(near(pitch, 3.14159265f * 0.494f));

    // validateEyePoint: max - min when the ray is clear or grazes a surface,
    // else pulled in to the hit less CameraRadius / dot, within [0, max - min].
    assert(near(T2Demo::orbitEyeDistance(0.5f, 4.5f, false, 0.0f, 0.0f), 4.0f));
    assert(near(T2Demo::orbitEyeDistance(0.5f, 4.5f, true, 2.0f, 0.005f), 4.0f));
    assert(near(T2Demo::orbitEyeDistance(0.5f, 4.5f, true, 2.0f, 0.5f), 1.9f));
    assert(near(T2Demo::orbitEyeDistance(0.5f, 4.5f, true, 9.0f, 1.0f), 4.0f));
    assert(near(T2Demo::orbitEyeDistance(0.5f, 4.5f, true, 0.01f, 1.0f), 0.0f));
    assert(near(T2Demo::orbitEyeDistance(1.0f, 10.0f, false, 0.0f, 0.0f), 9.0f));
    assert(near(T2Demo::orbitEyeDistance(1.0f, 10.0f, true, 6.0f, 1.0f), 5.95f));
    using namespace ObserverCamera;
    LivePose look;
    look.reanchor({},100,7,3,19,false);
    look.record({100,0,1,0,.15f,.10f,false});
    look.record({101,0,1,0,.15f,.10f,false});
    assert(near(look.target().yaw,.30f) && near(look.target().pitch,.20f));
    assert(near(look.target().position.y,0.f)); // orbit turns, it does not fly
    look.reanchor({{},.15f,.10f},101,7,3,19,false);
    assert(near(look.target().yaw,.30f) && near(look.target().pitch,.20f));
    look.reanchor({{},.30f,.20f},102,7,3,19,false);
    assert(near(look.target().yaw,.30f) && near(look.target().pitch,.20f));
    LivePose fly;
    fly.reanchor({},9,4,2,-1,true);
    fly.record({9,0,1,0,0,0,false});
    fly.record({10,0,1,0,0,0,false});
    assert(near(fly.target().position.y,2.56f));
    fly.reanchor({{0,2.56f,0},0,0},10,4,2,-1,true);  // server flies at 80
    assert(near(fly.target().position.y,5.12f));
    fly.record({11,0,0,0,.20f,.08f,false});
    fly.acknowledge(12);
    assert(near(fly.target().yaw,.20f) && near(fly.target().pitch,.08f));
    assert(near(fly.target().position.y,5.12f));
    // Repeated sparse packets must advance the camera, never pull it
    // back to a relative-coordinate reference carried by the replay.
    LivePose sparse;
    sparse.reanchor({},0,4,2,-1,true);
    for (uint32_t i=0;i<20;++i) {
        sparse.record({i,0,1,0,0,0,false});
        sparse.acknowledge(i+1);
    }
    assert(near(sparse.target().position.y,25.6f));
    sparse.reanchor({{0,51.2f,0},0,0},20,4,2,-1,true);
    sparse.record({20,0,1,0,0,0,false});
    assert(near(sparse.target().position.y,53.76f));
    FrameBlend frame;
    frame.sample({{},Pi-.10f,0.f},0.f);
    frame.sample({{0,4,0},-Pi+.10f,.2f},0.f);
    const auto mid=frame.sample({{0,4,0},-Pi+.10f,.2f},Tick*.5f);
    assert(near(mid.position.y,2.0f) && near(std::abs(mid.yaw),Pi) && near(mid.pitch,.1f));
    return 0;
}
