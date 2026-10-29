#pragma once

#include "core/math.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace VehiclePhysics {

// Vehicle::resolveContacts (TGE vehicle.cc): spring penetration response
// with sF=400 and velocity damping sD=2.
inline float vehicleContactNormalMagnitude(float collisionTolerance,float distance,
                                           float zeroImpulse,float normalVelocity) {
    const float depth=(collisionTolerance-distance)/collisionTolerance;
    return depth*depth*zeroImpulse*400.0f-normalVelocity*2.0f;
}

// ShapeBase::queueCollision suppresses repeat notifications until its 250 ms
// timeout has strictly expired.
inline bool collisionNotificationDue(bool hasTimeout,std::uint64_t expiryMs,
                                     std::uint64_t nowMs) {
    return !hasTimeout||expiryMs<nowMs;
}

inline bool vehicleDustSurfaceEligible(float vehicleHeight,float terrainHeight,float triggerHeight) {
    if (!std::isfinite(vehicleHeight)||!std::isfinite(terrainHeight)||
        !std::isfinite(triggerHeight)||triggerHeight<0.0f) return false;
    const float gap=vehicleHeight-terrainHeight;
    return gap>=0.0f&&gap<=triggerHeight;
}

inline bool vehicleWaterContact(float vehicleBottom,float vehicleHeight,float waterLevel) {
    return std::isfinite(vehicleBottom)&&std::isfinite(vehicleHeight)&&std::isfinite(waterLevel)&&
           vehicleHeight>=0.0f&&waterLevel>=vehicleBottom&&waterLevel<=vehicleBottom+vehicleHeight;
}

inline float vehicleFrothEmissionScale(float speed,float velocityEpsilon,float frequencyMod) {
    if (!std::isfinite(speed)||!std::isfinite(velocityEpsilon)||!std::isfinite(frequencyMod)||
        speed<velocityEpsilon||frequencyMod<=0.0f) return 0.0f;
    return speed*frequencyMod/1000.0f;
}

// Vehicle Rigid mass is 1 in T2, so its transmitted linearMomentum is velocity
// already; ShapeBaseData::mass is only used to scale vehicle forces.
inline Point3F vehicleGhostLinearVelocity(const Point3F& linearMomentum) {
    return linearMomentum;
}

inline int vehicleDamageSmokeEmitter(float damagePercent,const std::array<float,2>& tolerances) {
    if (!std::isfinite(damagePercent)) return -1;
    for (int level=1;level>=0;--level)
        if (damagePercent>=tolerances[(size_t)level]) return level;
    return -1;
}

// HoverVehicle's stabilizer extension is speed-scaled up to maxThrustSpeed.
// With no thrust configured, use the minimum extension instead of dividing
// by zero and generating a NaN ray length.
inline float hoverStabilizerVelocityRatio(float maxThrustSpeed,float speed) {
    if (!(maxThrustSpeed>1e-6f)) return 1.0f;
    return (maxThrustSpeed-std::min(speed,maxThrustSpeed))/maxThrustSpeed;
}

inline std::array<Point3F,2> hoverStabilizerPoints(const Point3F& boxMin,const Point3F& boxMax) {
    const float centerZ=(boxMin.z+boxMax.z)*0.5f;
    // T2's HoverVehicle::updateForces uses min.x for both stabilizers.
    return {{{boxMin.x,boxMax.y,centerZ},{boxMin.x,boxMin.y,centerZ}}};
}

// T2's staticLoadScale provides a floor for each contacted tire's friction
// load, derived from the vehicle's static weight.
inline float wheeledStaticLoad(float mass,float gravity,float scale,size_t contacts) {
    return contacts?mass*std::fabs(gravity)*scale/(float)contacts:0.0f;
}

// The retail T2 wheel spring is integrated against 80% of vehicle mass.
inline float wheeledSuspensionForceScale() {
    return 1.0f/0.8f;
}

// WheeledVehicle::updateForces computes muS = Fz * friction * normalZ,
// then multiplies both its normal and tire-force magnitudes by muS^2. This
// reproduces that source formula, including its friction cancellation.
inline float wheeledTireForceScale(float longitudinalForce,float lateralForce,
                                   float verticalLoad,float friction,float normalZ) {
    if (normalZ<=0.0f) return 0.0f;
    const float mu=verticalLoad*friction*normalZ;
    const float muSquared=mu*mu;
    const float normal=verticalLoad*verticalLoad*muSquared;
    const float tire=(longitudinalForce*longitudinalForce+lateralForce*lateralForce)*muSquared;
    return tire>normal&&tire>0.0f?std::sqrt(normal/tire):1.0f;
}

} // namespace VehiclePhysics
