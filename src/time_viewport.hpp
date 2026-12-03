#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace scope {

inline std::size_t timeViewportFrames(double secondsPerDivision, int divisions, unsigned sampleRate) {
    return static_cast<std::size_t>(std::max(2.0, std::round(secondsPerDivision * divisions * sampleRate)));
}

inline double timeStartAtAnchor(double start, std::size_t oldFrames, std::size_t newFrames, double anchor) {
    return start + (static_cast<double>(oldFrames) - static_cast<double>(newFrames)) * std::clamp(anchor, 0.0, 1.0);
}

inline double fitTimeStart(double proposed, std::size_t request, std::uint64_t firstFrame, std::size_t available) {
    const auto left = static_cast<double>(firstFrame);
    const auto right = left + static_cast<double>(available) - static_cast<double>(request);
    // Fill the view when possible. If the view is longer, keep all available samples in frame.
    return std::clamp(proposed, std::min(left, right), std::max(left, right));
}

// Return offsets for actual samples in a half-open viewport. The renderer can retain the
// neighboring samples separately so it can interpolate at the edges.
inline std::pair<std::size_t, std::size_t> timeSampleRange(double start, double end, std::size_t available) {
    const auto count = static_cast<double>(available);
    const auto first = static_cast<std::size_t>(std::clamp(std::ceil(start), 0.0, count));
    const auto last = static_cast<std::size_t>(std::clamp(std::ceil(end), 0.0, count));
    return {first, last >= first ? last - first : 0};
}

} // namespace scope
