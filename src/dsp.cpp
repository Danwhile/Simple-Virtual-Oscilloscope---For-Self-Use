#include "dsp.hpp"

#include <algorithm>
#include <cmath>
#include <complex>

namespace scope {
namespace {

constexpr double twoPi = 6.283185307179586476925286766559;
constexpr double spectrumFloor = -240.0;
constexpr double doubledMagnitudeDb = 6.020599913279624;

float sampleOf(const SampleFrame& frame, int channel) {
    const float value = channel == 0 ? frame.ch1 : frame.ch2;
    return std::isfinite(value) ? value : 0.0f;
}

bool sameSettings(const TriggerSettings& a, const TriggerSettings& b) {
    return a.mode == b.mode && a.edge == b.edge && a.channel == b.channel &&
           a.level == b.level && a.hysteresis == b.hysteresis &&
           a.preTrigger == b.preTrigger && a.holdoffSeconds == b.holdoffSeconds &&
           a.autoTimeoutSeconds == b.autoTimeoutSeconds;
}

TriggerSettings validSettings(TriggerSettings requested) {
    if (!std::isfinite(requested.level)) requested.level = 0.0f;
    if (!std::isfinite(requested.hysteresis)) requested.hysteresis = 0.02f;
    if (!std::isfinite(requested.preTrigger)) requested.preTrigger = 0.35;
    if (!std::isfinite(requested.holdoffSeconds)) requested.holdoffSeconds = 0.0;
    if (!std::isfinite(requested.autoTimeoutSeconds)) requested.autoTimeoutSeconds = 0.12;
    requested.hysteresis = (std::max)(0.0f, requested.hysteresis);
    requested.preTrigger = std::clamp(requested.preTrigger, 0.0, 0.9);
    requested.holdoffSeconds = std::clamp(requested.holdoffSeconds, 0.0, 60.0);
    requested.autoTimeoutSeconds = std::clamp(requested.autoTimeoutSeconds, 0.0, 60.0);
    return requested;
}

double reliablePeriod(const SignalWindow& window, std::size_t offset,
                      std::size_t count, int channel, double minimum, double maximum) {
    const double amplitude = maximum - minimum;
    if (count < 6 || amplitude < 0.00001) return 0.0;

    const double threshold = (minimum + maximum) * 0.5;
    const double lower = threshold - amplitude * 0.10;
    double previous = sampleOf(window.frames[offset], channel);
    bool armed = previous <= lower;
    double lastCrossing = -1.0;
    std::vector<double> periods;
    periods.reserve((std::min)(count / 4, std::size_t{256}));
    for (std::size_t i = 1; i < count; ++i) {
        const double sample = sampleOf(window.frames[offset + i], channel);
        if (sample <= lower) armed = true;
        if (armed && previous < threshold && sample >= threshold) {
            const double crossing = static_cast<double>(i - 1) + (threshold - previous) / (sample - previous);
            if (lastCrossing >= 0.0) periods.push_back(crossing - lastCrossing);
            lastCrossing = crossing;
            armed = false;
        }
        previous = sample;
    }
    if (periods.size() < 2) return 0.0;

    auto middle = periods.begin() + static_cast<std::ptrdiff_t>(periods.size() / 2);
    std::nth_element(periods.begin(), middle, periods.end());
    const double median = *middle;
    if (median < 2.0) return 0.0;
    double sum = 0.0;
    std::size_t consistent = 0;
    for (const double period : periods) {
        if (std::abs(period - median) <= median * 0.075) {
            sum += period;
            ++consistent;
        }
    }
    if (consistent < 2 || consistent * 5 < periods.size() * 4) return 0.0;
    return sum / static_cast<double>(consistent);
}

double taperWeight(FftWindow taper, std::size_t index, std::size_t size) {
    if (taper == FftWindow::Rectangular) return 1.0;
    const double phase = twoPi * static_cast<double>(index) / static_cast<double>(size);
    if (taper == FftWindow::Hann) return 0.5 - 0.5 * std::cos(phase);
    return 0.21557895 - 0.41663158 * std::cos(phase) + 0.277263158 * std::cos(2.0 * phase)
         - 0.083578947 * std::cos(3.0 * phase) + 0.006947368 * std::cos(4.0 * phase);
}

void transform(std::vector<std::complex<double>>& data) {
    const std::size_t size = data.size();
    for (std::size_t i = 1, reversed = 0; i < size; ++i) {
        std::size_t bit = size / 2;
        while ((reversed & bit) != 0) {
            reversed ^= bit;
            bit >>= 1;
        }
        reversed ^= bit;
        if (i < reversed) std::swap(data[i], data[reversed]);
    }
    for (std::size_t length = 2; length <= size; length *= 2) {
        const double phase = -twoPi / static_cast<double>(length);
        const std::complex<double> step(std::cos(phase), std::sin(phase));
        const std::size_t half = length / 2;
        for (std::size_t start = 0; start < size; start += length) {
            std::complex<double> weight(1.0, 0.0);
            for (std::size_t i = start; i < start + half; ++i) {
                const auto upper = data[i];
                const auto lower = data[i + half] * weight;
                data[i] = upper + lower;
                data[i + half] = upper - lower;
                weight *= step;
            }
        }
    }
}

} // namespace

void TriggerDetector::reset() {
    capture_ = {};
    history_.clear();
    lastTrigger_.reset();
    lastCaptureEnd_.reset();
    initialized_ = false;
    armPending_ = false;
    discontinuity_ = false;
    havePrevious_ = false;
    edgeArmed_ = false;
}

void TriggerDetector::arm() {
    armPending_ = true;
}

void TriggerDetector::storeWindow(std::uint64_t first, std::uint64_t end,
                                  std::optional<std::uint64_t> triggeredAt, TriggerState state) {
    const auto begin = history_.begin() + static_cast<std::ptrdiff_t>(first - historyFirst_);
    const auto finish = history_.begin() + static_cast<std::ptrdiff_t>(end - historyFirst_);
    capture_.window.frames.assign(begin, finish);
    capture_.window.firstFrame = first;
    capture_.window.epoch = lastEpoch_;
    capture_.window.sampleRate = lastRate_;
    capture_.window.channels = lastChannels_;
    capture_.window.discontinuity = discontinuity_;
    capture_.triggerFrame = triggeredAt;
    capture_.state = state;
}

const TriggerCapture& TriggerDetector::update(const SignalWindow& input,
                                               const TriggerSettings& requested,
                                               std::size_t windowFrames) {
    const TriggerSettings settings = validSettings(requested);
    windowFrames = std::clamp(windowFrames, std::size_t{1}, std::size_t{4'000'000});
    const std::uint64_t inputEnd = input.firstFrame + input.frames.size();
    const std::uint64_t oldEnd = historyFirst_ + history_.size();
    const bool sameSource = initialized_ && input.epoch == lastEpoch_ &&
                            input.sampleRate == lastRate_ && input.channels == lastChannels_;
    const bool nonempty = !input.frames.empty();
    const auto previousObservedEnd = observedEnd_;
    if (nonempty || !sameSource) observedEnd_ = inputEnd;
    const bool continuous = sameSource && (!nonempty || history_.empty() ||
                            (input.firstFrame <= oldEnd && inputEnd >= oldEnd &&
                             (!input.discontinuity || (discontinuity_ && input.firstFrame < oldEnd))));
    const bool enteringSingle = initialized_ && settings_.mode != TriggerMode::Single &&
                                settings.mode == TriggerMode::Single;
    if (sameSource && capture_.state == TriggerState::Frozen &&
        settings.mode == TriggerMode::Single && !armPending_) {
        return capture_;
    }

    // A new view width applies to the next acquisition. Keep the last complete
    // capture and scan position while waiting for a trigger with enough samples.
    const bool restart = !continuous || !sameSettings(settings, settings_);
    if (restart || armPending_) {
        if (restart) {
            history_.clear();
            historyFirst_ = input.firstFrame;
        }
        const bool seekForward = sameSource && (armPending_ || enteringSingle);
        nextScan_ = seekForward ? previousObservedEnd : historyFirst_;
        waitStart_ = nextScan_;
        lastTrigger_.reset();
        lastCaptureEnd_.reset();
        havePrevious_ = false;
        edgeArmed_ = false;
        capture_ = {};
        capture_.window.firstFrame = input.firstFrame;
        capture_.window.epoch = input.epoch;
        capture_.window.sampleRate = input.sampleRate;
        capture_.window.channels = input.channels;
        capture_.window.discontinuity = input.discontinuity;
    }
    initialized_ = true;
    armPending_ = false;
    settings_ = settings;
    lastEpoch_ = input.epoch;
    lastRate_ = input.sampleRate;
    lastChannels_ = input.channels;
    discontinuity_ = input.discontinuity;

    const std::uint64_t historyLimit = (std::max)(windowFrames * 2, static_cast<std::size_t>(lastRate_) / 2);
    if (nonempty) {
        const std::uint64_t appendAt = (std::max)(historyFirst_ + history_.size(), input.firstFrame);
        const std::uint64_t oldestNeeded = inputEnd - (std::min)(inputEnd, historyLimit);
        const std::uint64_t keepAt = (std::max)(appendAt, oldestNeeded);
        while (!history_.empty() && historyFirst_ < oldestNeeded) {
            history_.pop_front();
            ++historyFirst_;
        }
        if (history_.empty()) historyFirst_ = keepAt;
        if (keepAt < inputEnd) {
            const auto first = input.frames.begin() + static_cast<std::ptrdiff_t>(keepAt - input.firstFrame);
            history_.insert(history_.end(), first, input.frames.end());
        }
    }

    const std::uint64_t end = historyFirst_ + history_.size();
    const std::uint64_t rollingFirst = end - (std::min)(static_cast<std::uint64_t>(history_.size()),
                                                        static_cast<std::uint64_t>(windowFrames));
    if (settings.mode == TriggerMode::Roll) {
        storeWindow(rollingFirst, end, std::nullopt, TriggerState::Rolling);
        return capture_;
    }

    const auto before = static_cast<std::uint64_t>(std::llround(settings.preTrigger * static_cast<double>(windowFrames - 1)));
    const auto after = static_cast<std::uint64_t>(windowFrames) - before;
    const auto holdoff = static_cast<std::uint64_t>(std::llround(settings.holdoffSeconds * lastRate_));
    const auto timeout = static_cast<std::uint64_t>(std::llround(settings.autoTimeoutSeconds * lastRate_));
    const bool rising = settings.edge == TriggerEdge::Rising;
    const float rearmLevel = settings.level + (rising ? -settings.hysteresis : settings.hysteresis);
    const bool hasChannel = settings.channel >= 0 && settings.channel < (std::min)(lastChannels_, 2);
    if (nextScan_ < historyFirst_) {
        nextScan_ = historyFirst_;
        havePrevious_ = false;
        edgeArmed_ = false;
    }
    if (!havePrevious_ && hasChannel && nextScan_ > historyFirst_ && nextScan_ <= end) {
        previous_ = sampleOf(history_[static_cast<std::size_t>(nextScan_ - historyFirst_ - 1)], settings.channel);
        havePrevious_ = true;
        edgeArmed_ = rising ? previous_ < settings.level && previous_ <= rearmLevel
                            : previous_ > settings.level && previous_ >= rearmLevel;
    }

    std::optional<std::uint64_t> capturedAt;
    if (hasChannel && history_.size() >= after) {
        // Delay the scan horizon by the post-trigger length. Every accepted edge then
        // already has a complete capture, even if its samples arrived in different blocks.
        const std::uint64_t lastWithTail = end - after;
        while (nextScan_ <= lastWithTail) {
            const std::uint64_t frame = nextScan_++;
            const float sample = sampleOf(history_[static_cast<std::size_t>(frame - historyFirst_)], settings.channel);
            const bool rearm = rising ? sample < settings.level && sample <= rearmLevel
                                      : sample > settings.level && sample >= rearmLevel;
            if (rearm) edgeArmed_ = true;
            const bool crossing = rising ? previous_ < settings.level && sample >= settings.level
                                         : previous_ > settings.level && sample <= settings.level;
            if (havePrevious_ && crossing && edgeArmed_) {
                edgeArmed_ = false;
                const bool ready = frame - historyFirst_ >= before &&
                                   (!lastTrigger_ || frame - *lastTrigger_ >= holdoff);
                if (ready) {
                    lastTrigger_ = frame;
                    capturedAt = frame;
                    if (settings.mode == TriggerMode::Single) break;
                }
            }
            previous_ = sample;
            havePrevious_ = true;
        }
    }

    if (capturedAt) {
        const auto state = settings.mode == TriggerMode::Single ? TriggerState::Frozen : TriggerState::Triggered;
        lastCaptureEnd_ = *capturedAt + after;
        storeWindow(*capturedAt - before, *lastCaptureEnd_, capturedAt, state);
        return capture_;
    }
    const auto reference = lastCaptureEnd_.value_or(waitStart_);
    const bool timedOut = end >= reference && end - reference >= timeout;
    if (settings.mode == TriggerMode::Auto && timedOut) {
        storeWindow(rollingFirst, end, std::nullopt, TriggerState::Rolling);
    } else if (!lastTrigger_ || timedOut) {
        capture_.state = TriggerState::Waiting;
    }
    return capture_;
}

std::array<Measurements, 2> measure(const SignalWindow& window) {
    return measure(window, 0, window.frames.size());
}

std::array<Measurements, 2> measure(const SignalWindow& window,
                                    std::size_t offset, std::size_t count) {
    std::array<Measurements, 2> results{};
    if (offset >= window.frames.size() || count == 0) return results;
    count = (std::min)(count, window.frames.size() - offset);
    const double size = static_cast<double>(count);
    for (int channel = 0; channel < (std::min)(window.channels, 2); ++channel) {
        auto& stats = results[static_cast<std::size_t>(channel)];
        stats.valid = true;
        stats.minimum = stats.maximum = sampleOf(window.frames[offset], channel);
        double sum = 0.0;
        double squares = 0.0;
        for (std::size_t i = offset; i < offset + count; ++i) {
            const double sample = sampleOf(window.frames[i], channel);
            stats.minimum = (std::min)(stats.minimum, sample);
            stats.maximum = (std::max)(stats.maximum, sample);
            sum += sample;
            squares += sample * sample;
        }
        stats.peakToPeak = stats.maximum - stats.minimum;
        stats.mean = sum / size;
        stats.rms = std::sqrt(squares / size);
        const double period = reliablePeriod(window, offset, count, channel, stats.minimum, stats.maximum);
        if (period > 0.0 && window.sampleRate > 0) {
            stats.periodSeconds = period / window.sampleRate;
            stats.frequencyHz = window.sampleRate / period;
        }
    }
    return results;
}

Spectrum spectrum(const SignalWindow& window, std::size_t fftSize, FftWindow taper,
                  std::size_t acquisitionFrames) {
    Spectrum result;
    result.sampleRate = window.sampleRate;
    result.firstFrame = window.firstFrame;
    result.channels = std::clamp(window.channels, 0, 2);
    const auto acquired = acquisitionFrames ? acquisitionFrames : fftSize;
    if (result.channels == 0 || window.sampleRate == 0 || fftSize < 3 || fftSize > 131072 ||
        (fftSize & (fftSize - 1)) != 0 || acquired < 3 || acquired > fftSize || window.frames.size() < acquired) {
        return result;
    }
    const std::size_t first = window.frames.size() - acquired;
    result.firstFrame += first;
    result.fftSize = fftSize;
    result.acquisitionFrames = acquired;
    result.binHz = static_cast<double>(window.sampleRate) / static_cast<double>(fftSize);

    std::vector<double> weights(acquired);
    double gain = 0.0;
    for (std::size_t i = 0; i < acquired; ++i) {
        weights[i] = taperWeight(taper, i, acquired);
        gain += weights[i];
    }

    std::vector<std::complex<double>> data(fftSize);
    const std::size_t nyquist = fftSize / 2;
    for (int channel = 0; channel < result.channels; ++channel) {
        std::fill(data.begin(), data.end(), 0.0);
        for (std::size_t i = 0; i < acquired; ++i) {
            data[i] = static_cast<double>(sampleOf(window.frames[first + i], channel)) * weights[i];
        }
        transform(data);
        const auto outputChannel = static_cast<std::size_t>(channel);
        auto& levels = result.levelsDb[outputChannel];
        levels.resize(nyquist + 1);
        std::size_t peak = 0;
        double peakMagnitude = 0.0;
        for (std::size_t k = 0; k <= nyquist; ++k) {
            const double oneSided = (k == 0 || k == nyquist) ? 1.0 : 2.0;
            const double twoSided = std::abs(data[k]) / gain;
            const double magnitude = twoSided * oneSided;
            levels[k] = magnitude > 0.0 ? (std::max)(20.0 * std::log10(magnitude), spectrumFloor)
                                        : spectrumFloor;
            if (twoSided > peakMagnitude) {
                peakMagnitude = twoSided;
                peak = k;
            }
        }
        if (levels[peak] <= spectrumFloor) continue;

        double center = static_cast<double>(peak);
        if (peak > 0 && peak < nyquist) {
            const double left = levels[peak - 1] - (peak == 1 ? 0.0 : doubledMagnitudeDb);
            const double middle = levels[peak] - doubledMagnitudeDb;
            const double right = levels[peak + 1] - (peak + 1 == nyquist ? 0.0 : doubledMagnitudeDb);
            const double curvature = left - 2.0 * middle + right;
            if (curvature < -1e-12) {
                center += std::clamp(0.5 * (left - right) / curvature, -0.5, 0.5);
            }
        }
        result.peakHz[outputChannel] = center * result.binHz;
        result.peakDb[outputChannel] = levels[peak];
    }
    return result;
}

} // namespace scope
