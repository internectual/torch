#pragma once

#include "core/math.h"
#include "game/vehicle_physics.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace VehicleWheelSweep {

inline constexpr float CollisionTimeEpsilon=0.0001f; // ExtrudedPolyList::EqualEpsilon

struct Triangle {
    Point3F a,b,c;
};

struct SweepHit {
    float t=1.0f;
    Point3F normal{0,0,1};
};

inline std::array<Point3F,8> tireBoxCorners(const Point3F& origin,const Point3F& axle,
                                             const Point3F& side,const Point3F& up,
                                             float tireRadius) {
    const float radius=std::max(0.0f,tireRadius),halfWidth=radius*0.5f;
    std::array<Point3F,8> corners{};
    for (int i=0;i<8;++i) {
        const float x=(i&1)?halfWidth:-halfWidth;
        const float y=(i&2)?radius:-radius;
        const float z=(i&4)?2.0f*radius:0.0f;
        corners[(size_t)i]={origin.x+axle.x*x+side.x*y+up.x*z,
                            origin.y+axle.y*x+side.y*y+up.y*z,
                            origin.z+axle.z*x+side.z*y+up.z*z};
    }
    return corners;
}

inline Point3F sub(const Point3F& a,const Point3F& b) {
    return {a.x-b.x,a.y-b.y,a.z-b.z};
}

inline float dot(const Point3F& a,const Point3F& b) {
    return a.x*b.x+a.y*b.y+a.z*b.z;
}

inline Point3F cross(const Point3F& a,const Point3F& b) {
    return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
}

inline float length(const Point3F& a) {
    return std::sqrt(dot(a,a));
}

inline Point3F normalized(const Point3F& a) {
    const float n=length(a);
    return n>1e-8f?Point3F{a.x/n,a.y/n,a.z/n}:Point3F{};
}

// Continuous SAT for a translating oriented box against one triangle. The
// box corners are ordered by x/y/z bits (0,1,2,4 edges from corner zero).
inline bool sweepBoxTriangle(const std::array<Point3F,8>& box,const Point3F& motion,
                             const Triangle& triangle,float tolerance,SweepHit& hit) {
    if (std::fabs(motion.x)+std::fabs(motion.y)+std::fabs(motion.z)<1e-12f) return false;
    const Point3F edges[3]={sub(box[1],box[0]),sub(box[2],box[0]),sub(box[4],box[0])};
    const Point3F triEdges[3]={sub(triangle.b,triangle.a),sub(triangle.c,triangle.b),
                               sub(triangle.a,triangle.c)};
    const Point3F triNormal=normalized(cross(triEdges[0],sub(triangle.c,triangle.a)));
    if (length(triNormal)<1e-8f) return false;

    float entry=-std::numeric_limits<float>::infinity();
    float exit=std::numeric_limits<float>::infinity();
    Point3F entryNormal=dot(triNormal,motion)>0.0f?Point3F{-triNormal.x,-triNormal.y,-triNormal.z}:triNormal;
    bool separated=false;
    auto testAxis=[&](const Point3F& rawAxis) {
        if (separated) return;
        const Point3F axis=normalized(rawAxis);
        if (length(axis)<1e-8f) return;
        float boxMin=dot(box[0],axis),boxMax=boxMin;
        for (size_t i=1;i<box.size();++i) {
            const float p=dot(box[i],axis);
            boxMin=std::min(boxMin,p);boxMax=std::max(boxMax,p);
        }
        const float ta=dot(triangle.a,axis),tb=dot(triangle.b,axis),tc=dot(triangle.c,axis);
        const float triMin=std::min({ta,tb,tc}),triMax=std::max({ta,tb,tc});
        const float velocity=dot(motion,axis);
        if (std::fabs(velocity)<1e-8f) {
            if (boxMax<triMin-tolerance||boxMin>triMax+tolerance) separated=true;
            return;
        }
        float t0=(triMin-boxMax-tolerance)/velocity;
        float t1=(triMax-boxMin+tolerance)/velocity;
        Point3F normal=velocity>0.0f?Point3F{-axis.x,-axis.y,-axis.z}:axis;
        if (t0>t1) std::swap(t0,t1);
        if (t0>entry) {entry=t0;entryNormal=normal;}
        exit=std::min(exit,t1);
        if (entry>exit+CollisionTimeEpsilon) separated=true;
    };

    for (const Point3F& edge:edges) testAxis(edge);
    testAxis(triNormal);
    for (const Point3F& edge:edges)
        for (const Point3F& triEdge:triEdges) testAxis(cross(edge,triEdge));
    if (separated||exit<0.0f||entry>1.0f) return false;
    hit.t=std::clamp(entry,0.0f,1.0f);
    hit.normal=entry<0.0f?entryNormal:normalized(entryNormal);
    return true;
}

inline bool sweepBoxTriangles(const std::array<Point3F,8>& box,const Point3F& motion,
                              const std::vector<Triangle>& triangles,float tolerance,SweepHit& hit) {
    bool found=false;
    float best=1.0f;
    float flatestNormalDot=std::numeric_limits<float>::infinity();
    for (const Triangle& triangle:triangles) {
        SweepHit candidate;
        if (!sweepBoxTriangle(box,motion,triangle,tolerance,candidate)) continue;
        const float normalDot=dot(candidate.normal,motion);
        if (!found||candidate.t<best) best=candidate.t;
        // WheeledVehicle::updateWheels uses CollisionList::t for extension,
        // then independently picks the flattest normal from all listed hits.
        if (!found||normalDot<flatestNormalDot) {
            hit.normal=candidate.normal;
            flatestNormalDot=normalDot;
        }
        found=true;
    }
    if (found) hit.t=best;
    return found;
}

inline float frictionScale(float longitudinalForce,float lateralForce,
                           float verticalLoad,float friction,float normalZ=1.0f) {
    return VehiclePhysics::wheeledTireForceScale(longitudinalForce,lateralForce,
                                                  verticalLoad,friction,normalZ);
}

} // namespace VehicleWheelSweep
