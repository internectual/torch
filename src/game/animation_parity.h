#pragma once

#include <algorithm>
#include <cmath>

// Animation clocks are presentation state. Invalid or reverse frame deltas
// must not poison the clock or make a model play backwards.
inline float animationDelta(float dt) {
    if (!std::isfinite(dt) || dt <= 0.0f) return 0.0f;
    return dt;
}

// Invalid authored durations must not turn a presentation clock into NaN.
// Non-looping sequences hold their final frame instead of wrapping back to
// their first frame when the presentation clock outlives the sequence.
inline float animationSampleTime(float time, float duration, bool looping = true) {
    if (!std::isfinite(time) || !std::isfinite(duration) || duration <= 0.0f)
        return 0.0f;
    if (!looping) return std::clamp(time, 0.0f, duration);
    float wrapped = std::fmod(time, duration);
    if (!std::isfinite(wrapped)) return 0.0f;
    // fmod keeps the sign of time. Reverse demo playback must continue from
    // the end of the loop rather than pinning the model to its first frame.
    if (wrapped < 0.0f) wrapped += duration;
    return wrapped;
}

inline float advanceWheelRotation(float angle, float angularVelocity, float dt, bool frozen) {
    if (!std::isfinite(angle)) angle = 0.0f;
    if (!frozen && std::isfinite(angularVelocity))
        angle += angularVelocity * animationDelta(dt);
    constexpr float twoPi = 6.28318530717958647692f;
    return animationSampleTime(angle, twoPi, true);
}

inline float wheelRotationSequencePosition(float angle) {
    constexpr float twoPi = 6.28318530717958647692f;
    return animationSampleTime(angle, twoPi, true) / twoPi;
}

// WheeledVehicle::updateWheelThreads sets springN to 1 - extension, with
// extension bounded by the spring center (1 for retail wheeled vehicles).
inline float wheelSpringSequencePosition(float extension) {
    if (!std::isfinite(extension)) return 0.0f;
    return 1.0f - std::clamp(extension, 0.0f, 1.0f);
}

inline int wheelShapeSequenceIndex(int compactIndex, int authoredIndex) {
    return authoredIndex >= 0 ? authoredIndex : compactIndex;
}

// Wheel contact is sampled at the retail vehicle tick interval (TickSec).
inline bool wheelSupportSampleDue(float elapsed, bool initialized, bool stateChanged,
                                 float samplePeriod = 0.032f) {
    return !initialized || stateChanged || !std::isfinite(elapsed) ||
           !std::isfinite(samplePeriod) || samplePeriod <= 0.0f || elapsed >= samplePeriod;
}

// Refresh the cached wheel sweep immediately after a noticeable pose jump;
// normal per-tick motion remains rate-limited by wheelSupportSampleDue.
inline bool wheelSupportPoseChanged(float positionDeltaSquared,float absoluteRotationDot) {
    return !std::isfinite(positionDeltaSquared)||positionDeltaSquared>0.25f||
           !std::isfinite(absoluteRotationDot)||absoluteRotationDot<0.995f;
}

inline float wheelSteeringSequencePosition(float steering, float maxSteeringAngle) {
    if (!std::isfinite(steering) || !std::isfinite(maxSteeringAngle) || maxSteeringAngle <= 1e-6f)
        return 0.5f;
    steering = std::clamp(steering, -maxSteeringAngle, maxSteeringAngle);
    const float t = steering * std::fabs(steering) / maxSteeringAngle;
    return 0.5f - t * 0.5f;
}
