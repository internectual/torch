#pragma once
#include "core/math.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>

namespace ObserverCamera {
constexpr float Tick = 0.032f, Pi = 3.14159265359f, PitchLimit = 1.3962f;
struct Pose {
    Point3F position{};
    float yaw{}, pitch{};
};
struct Move {
    uint32_t id{};
    float x{}, y{}, z{}, yaw{}, pitch{};
    bool boost{};
};

// Camera::processTick reads the previous transform's basis for flight, then
// installs the new position and angles. Orbit moves rotate without flying.
inline void step(Pose& p, const Move& m, bool fly, float speed) {
    if (fly && std::isfinite(m.x) && std::isfinite(m.y) && std::isfinite(m.z)) {
        const float c=std::cos(p.yaw), s=std::sin(p.yaw);
        const float cp=std::cos(p.pitch), sp=std::sin(p.pitch);
        const float k=speed*(m.boost ? 2.0f : 1.0f)*Tick;
        p.position.x+=k*(c*m.x+s*(cp*m.y+sp*m.z));
        p.position.y+=k*(-s*m.x+c*(cp*m.y+sp*m.z));
        p.position.z+=k*(-sp*m.y+cp*m.z);
    }
    if (std::isfinite(m.yaw)) p.yaw=std::remainder(p.yaw+m.yaw,2.0f*Pi);
    if (std::isfinite(m.pitch)) p.pitch=std::clamp(p.pitch+m.pitch,-PitchLimit,PitchLimit);
}

// Camera::interpolateTick, including the short arc over +/-pi. Apply a
// measured frame interval so packet arrival is not the presentation cadence.
class FrameBlend {
    bool valid_{};
    float elapsed_{}, span_{Tick};
    Pose from_{}, to_{};
public:
    void reset() { valid_=false; }
    Pose sample(Pose target, float dt, float sampleSpan=Tick) {
        const auto length=[](const Point3F& a,const Point3F& b) {
            return std::hypot(a.x-b.x,a.y-b.y,a.z-b.z);
        };
        if (!valid_ || length(target.position,to_.position)>40.0f) {
            valid_=true; elapsed_=0.f; from_=to_=target;
            return target;
        }
        elapsed_+=std::max(dt,0.f);
        const float t=std::clamp(elapsed_/span_,0.f,1.f);
        Pose rendered{{std::lerp(from_.position.x,to_.position.x,t),
                       std::lerp(from_.position.y,to_.position.y,t),
                       std::lerp(from_.position.z,to_.position.z,t)},
                       from_.yaw+std::remainder(to_.yaw-from_.yaw,2.f*Pi)*t,
                       std::lerp(from_.pitch,to_.pitch,t)};
        if (length(target.position,to_.position)>0.0001f ||
            std::abs(std::remainder(target.yaw-to_.yaw,2.f*Pi))>0.00001f ||
            std::abs(target.pitch-to_.pitch)>0.00001f) {
            from_=rendered; to_=target; elapsed_=0.f;
            span_=std::clamp(sampleSpan,0.016f,0.16f);
        }
        return rendered;
    }
};

class LivePose {
    // Keep inputs until a packet carrying a camera transform acknowledges
    // them. ACK-only packets must not erase inputs still needed for this pose.
    std::deque<Move> moves_;
    Pose anchor_{};
    Point3F fullPosition_{}, unitTravel_{};
    bool completeTravel_{true};
    uint32_t ack_{};
    int camera_{-1}, mode_{-1}, pivot_{-1};
    bool active_{}, fly_{};
    float speed_{40.f};
    FrameBlend blend_;
    static bool before(uint32_t left, uint32_t right) {
        return static_cast<int32_t>(left-right)<0;
    }
public:
    bool ready() const { return active_; }
    void reset() { *this=LivePose{}; }
    void record(Move move) {
        if (!moves_.empty() && before(move.id,moves_.back().id)) reset();
        moves_.push_back(move);
        if (moves_.size()>64) moves_.pop_front();
    }
    // The compression reference is not a camera sample. Retail uses the
    // camera position here, but a demo relay must keep the recorded actor's
    // reference to decode the rest of its packet. Both still ACK our Moves.
    void acknowledge(uint32_t ack) {
        if (!active_ || before(ack,ack_) || ack==ack_) return;
        Pose unit{{},anchor_.yaw,anchor_.pitch};
        uint32_t matched=0;
        for (const auto& move : moves_) {
            if (before(move.id,ack_) || !before(move.id,ack)) continue;
            step(unit,move,fly_,1.f);
            ++matched;
        }
        completeTravel_ &= matched==ack-ack_;
        unitTravel_.x+=unit.position.x;
        unitTravel_.y+=unit.position.y;
        unitTravel_.z+=unit.position.z;
        anchor_.position.x+=unit.position.x*speed_;
        anchor_.position.y+=unit.position.y*speed_;
        anchor_.position.z+=unit.position.z*speed_;
        anchor_.yaw=unit.yaw; anchor_.pitch=unit.pitch;
        ack_=ack;
        while (!moves_.empty() && before(moves_.front().id,ack_)) moves_.pop_front();
    }
    void reanchor(Pose next, uint32_t ack, int camera, int mode, int pivot, bool fly, float defaultSpeed=40.f) {
        const bool switched=!active_ || camera!=camera_ || mode!=mode_ || pivot!=pivot_;
        if (switched) {
            blend_.reset();
            speed_=std::isfinite(defaultSpeed) && defaultSpeed>0.f ? defaultSpeed : 40.f;
        } else {
            if (before(ack,ack_)) return;
            acknowledge(ack);
            // Learn the server's fly speed only from full transforms, with
            // all Moves between those transforms present, even across ACKs.
            const auto [dx,dy,dz]=unitTravel_;
            const auto ax=next.position.x-fullPosition_.x, ay=next.position.y-fullPosition_.y,
                       az=next.position.z-fullPosition_.z;
            const float squared=dx*dx+dy*dy+dz*dz;
            if (fly && completeTravel_ && squared>0.0004f) {
                const float actual=(ax*dx+ay*dy+az*dz)/squared;
                const float residual=std::hypot(ax-dx*actual,ay-dy*actual,az-dz*actual);
                if (actual>=10.f && actual<=220.f && residual<0.25f+0.12f*std::hypot(ax,ay,az))
                    speed_=actual;
            }
        }
        anchor_=next; ack_=ack; camera_=camera; mode_=mode; pivot_=pivot; fly_=fly; active_=true;
        fullPosition_=next.position; unitTravel_={}; completeTravel_=true;
        while (!moves_.empty() && before(moves_.front().id,ack_)) moves_.pop_front();
    }
    Pose target() const {
        Pose p=anchor_;
        for (const auto& move : moves_)
            if (!before(move.id,ack_)) step(p,move,fly_,speed_);
        return p;
    }
    Pose sample(float dt) { return blend_.sample(target(),dt); }
};
} // namespace ObserverCamera
