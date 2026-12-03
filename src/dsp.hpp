#pragma once

#include "scope_types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <vector>

namespace scope {

enum class TriggerMode { Roll, Auto, Normal, Single };
enum class TriggerEdge { Rising, Falling };
enum class TriggerState { Rolling, Waiting, Triggered, Frozen };

struct TriggerSettings {
    TriggerMode mode = TriggerMode::Roll;
    TriggerEdge edge = TriggerEdge::Rising;
    int channel = 0;
    float level = 0.0f;
    float hysteresis = 0.02f;
    double preTrigger = 0.35;
    double holdoffSeconds = 0.0;
    double autoTimeoutSeconds = 0.12;
};

struct TriggerCapture {
    SignalWindow window;
    TriggerState state = TriggerState::Rolling;
    std::optional<std::uint64_t> triggerFrame;
};

class TriggerDetector {
public:
    void reset();
    void arm();

    // Accepts contiguous blocks or overlapping snapshots from the same source.
    // The returned capture stays valid until the next call on this detector.
    const TriggerCapture& update(const SignalWindow& input,
                                 const TriggerSettings& settings,
                                 std::size_t windowFrames);

private:
    void storeWindow(std::uint64_t first, std::uint64_t end,
                     std::optional<std::uint64_t> triggeredAt, TriggerState state);

    TriggerCapture capture_;
    TriggerSettings settings_;
    std::deque<SampleFrame> history_;
    std::uint64_t historyFirst_ = 0;
    std::uint64_t observedEnd_ = 0;
    std::uint64_t nextScan_ = 0;
    std::uint64_t waitStart_ = 0;
    std::optional<std::uint64_t> lastTrigger_;
    std::optional<std::uint64_t> lastCaptureEnd_;
    std::uint64_t lastEpoch_ = 0;
    std::uint32_t lastRate_ = 0;
    int lastChannels_ = 0;
    float previous_ = 0.0f;
    bool havePrevious_ = false;
    bool edgeArmed_ = false;
    bool initialized_ = false;
    bool armPending_ = false;
    bool discontinuity_ = false;
};

struct Measurements {
    bool valid = false;
    double minimum = 0.0;
    double maximum = 0.0;
    double peakToPeak = 0.0;
    double mean = 0.0;
    double rms = 0.0;
    double frequencyHz = std::numeric_limits<double>::quiet_NaN();
    double periodSeconds = std::numeric_limits<double>::quiet_NaN();
};

std::array<Measurements, 2> measure(const SignalWindow& window);
std::array<Measurements, 2> measure(const SignalWindow& window,
                                    std::size_t offset, std::size_t count);

enum class FftWindow { Rectangular, Hann, FlatTop };

struct Spectrum {
    std::array<std::vector<double>, 2> levelsDb;
    std::uint32_t sampleRate = 0;
    std::size_t fftSize = 0;
    std::size_t acquisitionFrames = 0;
    std::uint64_t firstFrame = 0;
    int channels = 0;
    double binHz = 0.0;
    std::array<double, 2> peakHz = { std::numeric_limits<double>::quiet_NaN(),
                                     std::numeric_limits<double>::quiet_NaN() };
    std::array<double, 2> peakDb = { std::numeric_limits<double>::quiet_NaN(),
                                     std::numeric_limits<double>::quiet_NaN() };
};

Spectrum spectrum(const SignalWindow& window, std::size_t fftSize, FftWindow taper,
                  std::size_t acquisitionFrames = 0);

} // namespace scope
