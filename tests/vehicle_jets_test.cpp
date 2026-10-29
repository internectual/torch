#include "game/vehicle_jets.h"
#include "game/animation_parity.h"
#include "game/vehicle_physics.h"
#include "game/vehicle_wheel_sweep.h"
#include "sim/vehicle_collision_math.h"
#include <cassert>
#include <cmath>

using namespace VehicleJets;

static bool near(float a, float b) { return std::fabs(a - b) < 1e-5f; }

int main() {
    constexpr float twoPi=6.28318530717958647692f;
    assert(near(wheelSteeringSequencePosition(0.0f,0.785f),0.5f));
    assert(near(wheelSteeringSequencePosition(0.785f,0.785f),0.1075f));
    assert(near(wheelSteeringSequencePosition(-0.785f,0.785f),0.8925f));
    assert(near(advanceWheelRotation(0.0f,2.0f,0.5f,false),1.0f));
    assert(near(advanceWheelRotation(twoPi-0.1f,1.0f,0.2f,false),0.1f));
    assert(near(advanceWheelRotation(1.0f,2.0f,0.5f,true),1.0f));
    assert(near(wheelRotationSequencePosition(twoPi+twoPi*0.5f),0.5f));
    assert(near(wheelSpringSequencePosition(1.0f),0.0f));
    assert(near(wheelSpringSequencePosition(0.25f),0.75f));
    assert(near(wheelSpringSequencePosition(-1.0f),1.0f));
    assert(wheelShapeSequenceIndex(0,0)==0);
    assert(wheelShapeSequenceIndex(2,4)==4);
    assert(wheelShapeSequenceIndex(2,-1)==2);
    assert(wheelSupportSampleDue(0.0f,false,false));
    assert(!wheelSupportSampleDue(0.01f,true,false));
    assert(wheelSupportSampleDue(0.032f,true,false));
    assert(wheelSupportSampleDue(0.0f,true,true));
    assert(!wheelSupportPoseChanged(0.1f,1.0f));
    assert(wheelSupportPoseChanged(0.26f,1.0f));
    assert(wheelSupportPoseChanged(0.0f,0.9f));
    assert(near(VehiclePhysics::vehicleContactNormalMagnitude(0.07f,0.0f,0.5f,0.2f),199.6f));
    assert(near(VehiclePhysics::vehicleContactNormalMagnitude(0.07f,0.035f,0.5f,0.2f),49.6f));
    assert(!VehiclePhysics::collisionNotificationDue(true,1250,1250));
    assert(VehiclePhysics::collisionNotificationDue(true,1250,1251));
    assert(VehiclePhysics::collisionNotificationDue(false,0,0));
    assert(VehiclePhysics::vehicleDustSurfaceEligible(4.0f,1.0f,3.0f));
    assert(!VehiclePhysics::vehicleDustSurfaceEligible(4.1f,1.0f,3.0f));
    assert(!VehiclePhysics::vehicleDustSurfaceEligible(0.9f,1.0f,3.0f));
    assert(VehiclePhysics::vehicleWaterContact(10.0f,4.0f,10.0f));
    assert(VehiclePhysics::vehicleWaterContact(10.0f,4.0f,14.0f));
    assert(!VehiclePhysics::vehicleWaterContact(10.0f,4.0f,14.1f));
    assert(near(VehiclePhysics::vehicleFrothEmissionScale(5.0f,0.5f,300.0f),1.5f));
    assert(VehiclePhysics::vehicleFrothEmissionScale(0.4f,0.5f,300.0f)==0.0f);
    const Point3F mpbGhostVelocity=VehiclePhysics::vehicleGhostLinearVelocity({40,0,0});
    assert(near(mpbGhostVelocity.x,40.0f));
    assert(VehiclePhysics::vehicleDamageSmokeEmitter(0.2f,{0.3f,0.7f})==-1);
    assert(VehiclePhysics::vehicleDamageSmokeEmitter(0.4f,{0.3f,0.7f})==0);
    assert(VehiclePhysics::vehicleDamageSmokeEmitter(0.8f,{0.3f,0.7f})==1);

    // Activate ramps over its duration, then Maintain takes over.
    Direction d;
    step(d, true, 0.25f, 0.5f, true, 1.0f);
    assert(near(d.activatePosition, 0.5f) && !d.maintaining);
    step(d, true, 0.25f, 0.5f, true, 1.25f);
    assert(d.maintaining && near(d.activatePosition, 0.0f) && near(d.maintainStart, 1.25f));
    // Staying on keeps Maintain running.
    step(d, true, 0.25f, 0.5f, true, 1.5f);
    assert(d.maintaining && near(d.maintainStart, 1.25f));
    // Turning off plays Activate back out from its end.
    step(d, false, 0.25f, 0.5f, true, 1.75f);
    assert(!d.maintaining && near(d.activatePosition, 0.5f));
    step(d, false, 1.0f, 0.5f, true, 2.75f);
    assert(near(d.activatePosition, 0.0f));

    // Without a Maintain sequence Activate holds at its end.
    Direction held;
    step(held, true, 1.0f, 0.5f, false, 0.0f);
    assert(near(held.activatePosition, 1.0f) && !held.maintaining);

    assert(backActive(ThrustForward) && !backActive(ThrustDown));
    assert(bottomActive(ThrustDown, true) && !bottomActive(ThrustDown, false));
    assert(!bottomActive(ThrustForward, true));

    // Contrails ramp to the datablock maxForwardSpeed, then fill the frame.
    assert(contrailScale(10.0f, 20.0f, 5.0f) == 0.0f);
    assert(contrailScale(20.0f, 20.0f, 5.0f) == 0.0f);
    assert(near(contrailScale(22.5f, 20.0f, 100.0f), 0.025f));
    assert(near(contrailScale(99.0f, 20.0f, 100.0f), 0.79f));
    assert(near(contrailScale(100.0f, 20.0f, 100.0f), 1.0f));
    assert(near(contrailScale(120.0f, 20.0f, 100.0f), 1.0f));
    assert(near(contrailScale(21.0f, 20.0f, 0.0f), 1.0f));
    assert(near(VehiclePhysics::hoverStabilizerVelocityRatio(0.0f,0.0f),1.0f));
    assert(near(VehiclePhysics::hoverStabilizerVelocityRatio(20.0f,10.0f),0.5f));
    assert(near(VehiclePhysics::hoverStabilizerVelocityRatio(20.0f,25.0f),0.0f));
    const auto stabilizers=VehiclePhysics::hoverStabilizerPoints({-2,-4,-1},{6,8,3});
    assert(near(stabilizers[0].x,-2)&&near(stabilizers[0].y,8)&&near(stabilizers[0].z,1));
    assert(near(stabilizers[1].x,-2)&&near(stabilizers[1].y,-4)&&near(stabilizers[1].z,1));
    assert(near(VehiclePhysics::wheeledStaticLoad(2000,-20,2,4),20000));
    assert(near(VehiclePhysics::wheeledStaticLoad(2000,-20,2,0),0));
    assert(near(VehiclePhysics::wheeledSuspensionForceScale(),1.25f));
    assert(near(VehiclePhysics::wheeledTireForceScale(3,4,5,1,1),1.0f));
    assert(near(VehiclePhysics::wheeledTireForceScale(6,8,5,1,1),0.5f));
    // The retail source multiplies both sides of the friction comparison by
    // muS², so the datablock friction coefficient cancels.
    assert(near(VehiclePhysics::wheeledTireForceScale(6,8,5,10,1),0.5f));
    assert(near(VehiclePhysics::wheeledTireForceScale(1,0,5,1,0),0.0f));

    const auto sweptBox=VehicleWheelSweep::tireBoxCorners(
        {0,0,1},{1,0,0},{0,1,0},{0,0,1},1.0f);
    assert(near(sweptBox[0].x,-0.5f)&&near(sweptBox[0].y,-1.0f)&&near(sweptBox[0].z,1.0f));
    assert(near(sweptBox[7].x,0.5f)&&near(sweptBox[7].y,1.0f)&&near(sweptBox[7].z,3.0f));
    const VehicleWheelSweep::Triangle floorTriangle{{-1,-1,0},{2,-1,0},{-1,2,0}};
    VehicleWheelSweep::SweepHit boxSweepHit;
    assert(VehicleWheelSweep::sweepBoxTriangle(sweptBox,{0,0,-2},floorTriangle,0.0f,boxSweepHit));
    assert(near(boxSweepHit.t,0.5f)&&boxSweepHit.normal.z>0.99f);
    // A small triangle lies entirely inside the wheel-box face: no box-corner
    // ray hits it, but the convex sweep still detects the face overlap.
    const VehicleWheelSweep::Triangle containedTriangle{{0.2f,0.2f,0},{0.3f,0.2f,0},{0.2f,0.3f,0}};
    assert(VehicleWheelSweep::sweepBoxTriangle(sweptBox,{0,0,-2},containedTriangle,0.0f,boxSweepHit));
    assert(near(boxSweepHit.t,0.5f)&&boxSweepHit.normal.z>0.99f);
    const auto rotatedWheelBox=VehicleWheelSweep::tireBoxCorners(
        {0,0,1},{0,1,0},{-1,0,0},{0,0,1},1.0f);
    assert(VehicleWheelSweep::sweepBoxTriangle(rotatedWheelBox,{0,0,-2},floorTriangle,0.0f,boxSweepHit));
    assert(near(boxSweepHit.t,0.5f)&&boxSweepHit.normal.z>0.99f);
    const VehicleWheelSweep::Triangle overheadTriangle{{-1,-1,4},{2,-1,4},{-1,2,4}};
    assert(!VehicleWheelSweep::sweepBoxTriangle(sweptBox,{0,0,-2},overheadTriangle,0.0f,boxSweepHit));
    const VehicleWheelSweep::Triangle wheelSide{{0,-1,0},{0,1,0},{0,0,3}};
    const VehicleWheelSweep::Triangle wheelFloor{{-1,-1,-0.5f},{2,-1,-0.5f},{-1,2,-0.5f}};
    VehicleWheelSweep::SweepHit wheelListHit;
    assert(VehicleWheelSweep::sweepBoxTriangles(sweptBox,{0,0,-2},
        {wheelSide,wheelFloor},0.0f,wheelListHit));
    assert(near(wheelListHit.t,0.0f)&&wheelListHit.normal.z>0.99f);
    assert(near(VehicleWheelSweep::frictionScale(3,4,5,1),1.0f));
    assert(near(VehicleWheelSweep::frictionScale(6,8,5,1),0.5f));
    assert(near(VehicleWheelSweep::frictionScale(6,8,5,10),0.5f));

    Point3F first{},second{};
    const float crossing=VehicleCollisionMath::closestPointsOnSegments(
        {0,0,0},{1,0,0},{0.5f,-1,0},{0.5f,1,0},first,second);
    assert(near(crossing,0.0f)&&near(first.x,0.5f)&&near(second.y,0.0f));
    assert(VehicleCollisionMath::convexFeatureEdgesNonParallel(
        {0,0,0},{1,0,0},{0.5f,-1,0},{0.5f,1,0}));
    const float separated=VehicleCollisionMath::closestPointsOnSegments(
        {0,0,0},{1,0,0},{0,0.5f,0},{1,0.5f,0},first,second);
    assert(near(separated,0.25f));
    assert(!VehicleCollisionMath::convexFeatureEdgesNonParallel(
        {0,0,0},{1,0,0},{0,0.5f,0},{1,0.5f,0}));
    const Point3F tinyEdgeNormal=VehicleCollisionMath::convexFeatureSeparationNormal({0,1e-7f,0},{0,0,1});
    assert(near(tinyEdgeNormal.x,0.0f)&&near(tinyEdgeNormal.y,1.0f)&&near(tinyEdgeNormal.z,0.0f));
    const Point3F zeroEdgeNormal=VehicleCollisionMath::convexFeatureSeparationNormal({0,0,0},{0,0,1});
    assert(near(zeroEdgeNormal.z,1.0f));
    assert(VehicleCollisionMath::pointInTriangleBarycentric({0.5f,0.5f,0},{0,0,0},{1,0,0},{0,1,0}));
    assert(!VehicleCollisionMath::pointInTriangleBarycentric({0.5001f,0.5001f,0},
        {0,0,0},{1,0,0},{0,1,0}));
    assert(VehicleCollisionMath::pointInTriangleBarycentric({0.5001f,0.5001f,0},
        {0,0,0},{1,0,0},{0,1,0},1e-3f));
    VehicleCollisionMath::SegmentAabbHit boxHit;
    assert(VehicleCollisionMath::segmentAabb({-2,0.5f,0.5f},{2,0.5f,0.5f},
        {0,0,0},{1,1,1},boxHit));
    assert(near(boxHit.fraction,0.5f)&&near(boxHit.point.x,0.0f)&&near(boxHit.normal.x,-1.0f));
    assert(!VehicleCollisionMath::segmentAabb({-2,2,0.5f},{2,2,0.5f},
        {0,0,0},{1,1,1},boxHit));
    assert(VehicleCollisionMath::sweepPointAabb({-2,0.5f,0.5f},{2,0.5f,0.5f},
        {0,0,0},{1,1,1},0.07f,boxHit));
    assert(near(boxHit.fraction,0.4825f)&&near(boxHit.normal.x,-1.0f));
    assert(!VehicleCollisionMath::sweepPointAabb({-2,-0.06f,-0.06f},{2,-0.06f,-0.06f},
        {0,0,0},{1,1,1},0.07f,boxHit));
    assert(VehicleCollisionMath::sweepPointAabb({-2,-0.04f,-0.04f},{2,-0.04f,-0.04f},
        {0,0,0},{1,1,1},0.07f,boxHit));
    assert(boxHit.normal.x<0.0f&&boxHit.normal.y<0.0f&&boxHit.normal.z<0.0f);
    assert(VehicleCollisionMath::segmentTriangle({-1,0,0},{1,0,0},
        {-0.2f,-0.2f,0},{0.2f,-0.2f,0},{0,0.2f,0},boxHit));
    assert(near(boxHit.point.x,-0.1f)&&near(boxHit.normal.z,1.0f));
    assert(!VehicleCollisionMath::segmentTriangle({-1,0.5f,0},{1,0.5f,0},
        {-0.2f,-0.2f,0},{0.2f,-0.2f,0},{0,0.2f,0},boxHit));
    assert(near(VehicleCollisionMath::signedEdgeDistance(0.03f,true),-0.03f));
    assert(near(VehicleCollisionMath::signedEdgeDistance(0.03f,false),0.03f));
    const TorqueMath::Matrix rotated{0,-1,0,10, 1,0,0,20, 0,0,1,30, 0,0,0,1};
    const float objectScale[3]={2,3,4};
    const auto scaled=VehicleCollisionMath::scaleTransformColumns(rotated,objectScale);
    const float local[3]={1,0,0};
    float world[3];
    TorqueMath::mulP(scaled,local,world);
    assert(near(world[0],10)&&near(world[1],22)&&near(world[2],30));
    return 0;
}
