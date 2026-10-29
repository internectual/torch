#pragma once
#include "core/math.h"
#include "sim/torque_math.h"
#include <algorithm>
#include <cmath>

namespace VehicleCollisionMath {

inline TorqueMath::Matrix scaleTransformColumns(TorqueMath::Matrix transform,const float scale[3]) {
    for (int row=0;row<3;++row)
        for (int column=0;column<3;++column)
            transform[row*4+column]*=scale[column];
    return transform;
}

struct SegmentAabbHit {
    float fraction = 0.0f;
    Point3F point{};
    Point3F normal{};
};

inline float signedEdgeDistance(float distance, bool interior) {
    return interior ? -distance : distance;
}

inline bool segmentAabb(const Point3F& start, const Point3F& end,
                        const Point3F& minimum, const Point3F& maximum,
                        SegmentAabbHit& hit) {
    const float origin[3]={start.x,start.y,start.z};
    const float delta[3]={end.x-start.x,end.y-start.y,end.z-start.z};
    const float low[3]={minimum.x,minimum.y,minimum.z};
    const float high[3]={maximum.x,maximum.y,maximum.z};
    float enter=0.0f,exit=1.0f;
    Point3F normal{};
    for (int axis=0;axis<3;++axis) {
        if (std::fabs(delta[axis])<1e-12f) {
            if (origin[axis]<low[axis]||origin[axis]>high[axis]) return false;
            continue;
        }
        float near=(low[axis]-origin[axis])/delta[axis];
        float far=(high[axis]-origin[axis])/delta[axis];
        float sign=-1.0f;
        if (near>far) { std::swap(near,far); sign=1.0f; }
        if (near>enter) {
            enter=near;
            normal={0,0,0};
            if (axis==0) normal.x=sign;
            else if (axis==1) normal.y=sign;
            else normal.z=sign;
        }
        exit=std::min(exit,far);
        if (enter>exit) return false;
    }
    if (enter<=0.0f||enter>1.0f||(normal.x==0.0f&&normal.y==0.0f&&normal.z==0.0f)) return false;
    hit.fraction=enter;
    hit.point={start.x+delta[0]*enter,start.y+delta[1]*enter,start.z+delta[2]*enter};
    hit.normal=normal;
    return true;
}

// Continuous point-vs-box contact with a Euclidean tolerance radius. The
// piecewise quadratic distance test avoids the enlarged-AABB corner false
// positives from treating the tolerance as an L-infinity expansion.
inline bool sweepPointAabb(const Point3F& start,const Point3F& end,
                           const Point3F& minimum,const Point3F& maximum,
                           float tolerance,SegmentAabbHit& hit) {
    const float origin[3]={start.x,start.y,start.z};
    const float delta[3]={end.x-start.x,end.y-start.y,end.z-start.z};
    const float low[3]={minimum.x,minimum.y,minimum.z};
    const float high[3]={maximum.x,maximum.y,maximum.z};
    std::array<float,8> breaks{};
    size_t count=0;
    breaks[count++]=0.0f;
    breaks[count++]=1.0f;
    for (int axis=0;axis<3;++axis) {
        if (std::fabs(delta[axis])<1e-12f) continue;
        for (float bound:{low[axis],high[axis]}) {
            const float t=(bound-origin[axis])/delta[axis];
            if (t>0.0f&&t<1.0f&&count<breaks.size()) breaks[count++]=t;
        }
    }
    for (size_t i=1;i<count;++i) {
        const float value=breaks[i];
        size_t j=i;
        while (j>0&&breaks[j-1]>value) {
            breaks[j]=breaks[j-1];
            --j;
        }
        breaks[j]=value;
    }
    auto squaredGap=[&](float t) {
        float sum=0.0f;
        for (int axis=0;axis<3;++axis) {
            const float p=origin[axis]+delta[axis]*t;
            const float gap=p<low[axis]?p-low[axis]:(p>high[axis]?p-high[axis]:0.0f);
            sum+=gap*gap;
        }
        return sum-tolerance*tolerance;
    };
    if (squaredGap(0.0f)<=0.0f) return false;
    float fraction=-1.0f;
    for (size_t interval=0;interval+1<count&&fraction<0.0f;++interval) {
        const float begin=breaks[interval],finish=breaks[interval+1];
        const float middle=(begin+finish)*0.5f;
        float a=0.0f,b=0.0f,c=-tolerance*tolerance;
        for (int axis=0;axis<3;++axis) {
            const float p=origin[axis]+delta[axis]*middle;
            const float bound=p<low[axis]?low[axis]:(p>high[axis]?high[axis]:p);
            if (bound==p) continue;
            const float offset=origin[axis]-bound;
            a+=delta[axis]*delta[axis];
            b+=2.0f*delta[axis]*offset;
            c+=offset*offset;
        }
        if (a<1e-16f) continue;
        if (a*begin*begin+b*begin+c<=0.0f) {
            fraction=begin;
            break;
        }
        const float discriminant=b*b-4.0f*a*c;
        if (discriminant<0.0f) continue;
        const float enter=(-b-std::sqrt(discriminant))/(2.0f*a);
        if (enter>=begin-1e-6f&&enter<=finish+1e-6f) fraction=std::max(begin,enter);
    }
    if (fraction<=0.0f||fraction>1.0f) return false;
    const Point3F point{origin[0]+delta[0]*fraction,
                        origin[1]+delta[1]*fraction,
                        origin[2]+delta[2]*fraction};
    const Point3F closest{std::clamp(point.x,minimum.x,maximum.x),
                           std::clamp(point.y,minimum.y,maximum.y),
                           std::clamp(point.z,minimum.z,maximum.z)};
    const Point3F separation{point.x-closest.x,point.y-closest.y,point.z-closest.z};
    const float length=std::sqrt(separation.x*separation.x+separation.y*separation.y+separation.z*separation.z);
    if (length<1e-8f) return false;
    hit.fraction=fraction;
    hit.point=point;
    hit.normal={separation.x/length,separation.y/length,separation.z/length};
    return true;
}

inline bool segmentTriangle(const Point3F& start,const Point3F& end,
                            const Point3F& a,const Point3F& b,const Point3F& c,
                            SegmentAabbHit& hit) {
    const Point3F e0{b.x-a.x,b.y-a.y,b.z-a.z};
    const Point3F e1{c.x-a.x,c.y-a.y,c.z-a.z};
    Point3F normal{e0.y*e1.z-e0.z*e1.y,e0.z*e1.x-e0.x*e1.z,e0.x*e1.y-e0.y*e1.x};
    const float normalLength=std::sqrt(normal.x*normal.x+normal.y*normal.y+normal.z*normal.z);
    if (normalLength<1e-8f) return false;
    normal={normal.x/normalLength,normal.y/normalLength,normal.z/normalLength};
    const auto dot=[](const Point3F& x,const Point3F& y) { return x.x*y.x+x.y*y.y+x.z*y.z; };
    const float d0=dot(normal,{start.x-a.x,start.y-a.y,start.z-a.z});
    const float d1=dot(normal,{end.x-a.x,end.y-a.y,end.z-a.z});
    if (std::fabs(d0)<=1e-6f&&std::fabs(d1)<=1e-6f) {
        const int drop=std::fabs(normal.x)>std::fabs(normal.y)
            ? (std::fabs(normal.x)>std::fabs(normal.z)?0:2)
            : (std::fabs(normal.y)>std::fabs(normal.z)?1:2);
        auto project=[&](const Point3F& p) -> std::array<float,2> {
            if (drop==0) return {p.y,p.z};
            if (drop==1) return {p.x,p.z};
            return {p.x,p.y};
        };
        const auto cross2=[](const std::array<float,2>& x,const std::array<float,2>& y) {
            return x[0]*y[1]-x[1]*y[0];
        };
        const auto pa=project(a),pb=project(b),pc=project(c),ps=project(start),pe=project(end);
        const auto pointInside=[&](const std::array<float,2>& p) {
            const std::array<float,2> u{pb[0]-pa[0],pb[1]-pa[1]};
            const std::array<float,2> v{pc[0]-pa[0],pc[1]-pa[1]};
            const std::array<float,2> w{p[0]-pa[0],p[1]-pa[1]};
            const float denominator=cross2(u,v);
            if (std::fabs(denominator)<1e-12f) return false;
            const float s=cross2(w,v)/denominator,t=cross2(u,w)/denominator;
            return s>=-1e-4f&&t>=-1e-4f&&s+t<=1.0001f;
        };
        float fraction=pointInside(ps)?0.0f:(pointInside(pe)?1.0f:2.0f);
        const std::array<std::array<float,2>,3> tri{pa,pb,pc};
        const std::array<float,2> direction{pe[0]-ps[0],pe[1]-ps[1]};
        const float directionLength=direction[0]*direction[0]+direction[1]*direction[1];
        if (directionLength>1e-16f) for (size_t i=0;i<3;++i) {
            const auto& q=tri[i];
            const auto& r=tri[(i+1)%3];
            const std::array<float,2> edge{r[0]-q[0],r[1]-q[1]};
            const std::array<float,2> offset{q[0]-ps[0],q[1]-ps[1]};
            const float denominator=cross2(direction,edge);
            if (std::fabs(denominator)>1e-12f) {
                const float t=cross2(offset,edge)/denominator;
                const float u=cross2(offset,direction)/denominator;
                if (t>=0.0f&&t<=1.0f&&u>=0.0f&&u<=1.0f) fraction=std::min(fraction,t);
            } else if (std::fabs(cross2(offset,direction))<1e-6f) {
                const float t0=(offset[0]*direction[0]+offset[1]*direction[1])/directionLength;
                const std::array<float,2> endOffset{r[0]-ps[0],r[1]-ps[1]};
                const float t1=(endOffset[0]*direction[0]+endOffset[1]*direction[1])/directionLength;
                const float enter=std::max(0.0f,std::min(t0,t1));
                const float exit=std::min(1.0f,std::max(t0,t1));
                if (enter<=exit) fraction=std::min(fraction,enter);
            }
        }
        if (fraction>1.0f) return false;
        hit.fraction=fraction;
        hit.point={start.x+(end.x-start.x)*fraction,
                   start.y+(end.y-start.y)*fraction,
                   start.z+(end.z-start.z)*fraction};
        hit.normal=normal;
        return true;
    }
    if ((d0>1e-6f&&d1>1e-6f)||(d0< -1e-6f&&d1< -1e-6f)||std::fabs(d0-d1)<1e-12f) return false;
    const float fraction=d0/(d0-d1);
    if (fraction<0.0f||fraction>1.0f) return false;
    const Point3F point{start.x+(end.x-start.x)*fraction,
                        start.y+(end.y-start.y)*fraction,
                        start.z+(end.z-start.z)*fraction};
    const Point3F offset{point.x-a.x,point.y-a.y,point.z-a.z};
    const float d00=dot(e0,e0),d01=dot(e0,e1),d11=dot(e1,e1);
    const float d20=dot(offset,e0),d21=dot(offset,e1);
    const float denominator=d00*d11-d01*d01;
    if (std::fabs(denominator)<1e-12f) return false;
    const float v=(d11*d20-d01*d21)/denominator;
    const float w=(d00*d21-d01*d20)/denominator;
    if (v< -1e-4f||w< -1e-4f||v+w>1.0001f) return false;
    hit.fraction=fraction;
    hit.point=point;
    hit.normal=normal;
    return true;
}

// ConvexFeature::testEdge ignores parallel edge pairs before computing distance.
inline bool convexFeatureEdgesNonParallel(const Point3F& a0, const Point3F& a1,
                                         const Point3F& b0, const Point3F& b1) {
    const Point3F a{a1.x-a0.x,a1.y-a0.y,a1.z-a0.z};
    const Point3F b{b1.x-b0.x,b1.y-b0.y,b1.z-b0.z};
    const Point3F n{a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
    return n.x*n.x+n.y*n.y+n.z*n.z >= 1e-9f;
}

inline Point3F convexFeatureSeparationNormal(const Point3F& separation, const Point3F& fallback) {
    const float squared=separation.x*separation.x+separation.y*separation.y+separation.z*separation.z;
    if (squared==0.0f) return fallback;
    const float inverseLength=1.0f/std::sqrt(squared);
    return {separation.x*inverseLength,separation.y*inverseLength,separation.z*inverseLength};
}

inline bool pointInTriangleBarycentric(const Point3F& point, const Point3F& a,
                                      const Point3F& b, const Point3F& c,
                                      float epsilon=0.0f) {
    const Point3F e0{b.x-a.x,b.y-a.y,b.z-a.z};
    const Point3F e1{c.x-a.x,c.y-a.y,c.z-a.z};
    const Point3F e2{point.x-a.x,point.y-a.y,point.z-a.z};
    const auto dot=[](const Point3F& x,const Point3F& y) {
        return x.x*y.x+x.y*y.y+x.z*y.z;
    };
    const float d00=dot(e0,e0),d01=dot(e0,e1),d11=dot(e1,e1);
    const float denominator=d00*d11-d01*d01;
    if (std::fabs(denominator)<1e-12f) return false;
    const float d20=dot(e2,e0),d21=dot(e2,e1);
    const float v=(d11*d20-d01*d21)/denominator;
    const float w=(d00*d21-d01*d20)/denominator;
    return v>=-epsilon&&w>=-epsilon&&v+w<=1.0f+epsilon;
}

// Closest points on two finite segments.
inline float closestPointsOnSegments(const Point3F& p1, const Point3F& q1,
                                     const Point3F& p2, const Point3F& q2,
                                     Point3F& c1, Point3F& c2) {
    const Point3F d1{q1.x-p1.x,q1.y-p1.y,q1.z-p1.z};
    const Point3F d2{q2.x-p2.x,q2.y-p2.y,q2.z-p2.z};
    const Point3F r{p1.x-p2.x,p1.y-p2.y,p1.z-p2.z};
    const auto dot=[](const Point3F& a,const Point3F& b) {
        return a.x*b.x+a.y*b.y+a.z*b.z;
    };
    const float a=dot(d1,d1),e=dot(d2,d2),f=dot(d2,r);
    float s=0.0f,t=0.0f;
    if(a<=1e-12f&&e<=1e-12f) {
        c1=p1;c2=p2;
    } else if(a<=1e-12f) {
        t=std::clamp(f/e,0.0f,1.0f);
        c1=p1;c2={p2.x+d2.x*t,p2.y+d2.y*t,p2.z+d2.z*t};
    } else {
        const float c=dot(d1,r);
        if(e<=1e-12f) {
            s=std::clamp(-c/a,0.0f,1.0f);
            c1={p1.x+d1.x*s,p1.y+d1.y*s,p1.z+d1.z*s};c2=p2;
        } else {
            const float b=dot(d1,d2),denom=a*e-b*b;
            if(std::fabs(denom)>1e-12f) s=std::clamp((b*f-c*e)/denom,0.0f,1.0f);
            t=(b*s+f)/e;
            if(t<0.0f) { t=0.0f;s=std::clamp(-c/a,0.0f,1.0f); }
            else if(t>1.0f) { t=1.0f;s=std::clamp((b-c)/a,0.0f,1.0f); }
            c1={p1.x+d1.x*s,p1.y+d1.y*s,p1.z+d1.z*s};
            c2={p2.x+d2.x*t,p2.y+d2.y*t,p2.z+d2.z*t};
        }
    }
    const Point3F delta{c1.x-c2.x,c1.y-c2.y,c1.z-c2.z};
    return dot(delta,delta);
}

} // namespace VehicleCollisionMath
