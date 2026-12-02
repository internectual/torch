#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <charconv>
#include <optional>
#include <string_view>

namespace HudClock {

inline constexpr double MaxMinutes = 48 * 60;

// Stock HudClock accepts a signed number of minutes. Zero or a negative
// seed counts up; a positive seed counts down.
inline double anchor(double now, double minutes) {
    if (!std::isfinite(minutes)) minutes = 0;
    return now + std::clamp(minutes, -MaxMinutes, MaxMinutes) * 60.0;
}

// Once a countdown passes its target, stock displays elapsed time from
// that target. The script getter also returns the unsigned distance.
// Recorded client messages use seconds on the replay timeline and a
// signed number of milliseconds to the next (or previous) clock origin.
inline std::optional<double> recordedAnchor(double playhead, std::string_view value,
                                           double unitsPerSecond) {
    double amount = 0.0;
    if (value.empty() || !std::isfinite(playhead) || unitsPerSecond <= 0) return std::nullopt;
    const auto [end, code] = std::from_chars(value.data(), value.data() + value.size(), amount);
    if (code != std::errc{} || end != value.data() + value.size() || !std::isfinite(amount))
        return std::nullopt;
    const double offset = amount / unitsPerSecond;
    if (std::abs(offset) > MaxMinutes * 60.0) return std::nullopt;
    return playhead + offset;
}

inline double seconds(double now, double anchorTime) {
    return std::abs(now - anchorTime);
}

inline double minutes(double now, double anchorTime) {
    return seconds(now, anchorTime) / 60.0;
}

inline int displaySeconds(double now, double anchorTime) {
    return static_cast<int>(std::min(std::floor(seconds(now, anchorTime)),
        static_cast<double>(std::numeric_limits<int>::max())));
}

} // namespace HudClock
