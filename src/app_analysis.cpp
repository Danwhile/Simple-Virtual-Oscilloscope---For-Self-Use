#include "app.hpp"
#include "time_viewport.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <utility>

namespace scope {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::wstring valueText(double value, int digits = 3) {
    if (!std::isfinite(value)) return L"—";
    std::wostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(digits) << value;
    return out.str();
}

std::wstring durationText(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0) return L"—";
    auto ms = static_cast<std::uint64_t>(std::llround(seconds * 1000.0));
    const auto hours = ms / 3600000;
    const auto minutes = (ms / 60000) % 60;
    std::wostringstream out;
    out << std::setfill(L'0');
    if (hours) out << hours << L':';
    out << std::setw(2) << minutes << L':' << std::setw(2) << (ms / 1000) % 60
        << L'.' << std::setw(3) << ms % 1000;
    return out.str();
}

const wchar_t* triggerText(TriggerState state) {
    switch (state) {
        case TriggerState::Rolling: return L"滚动";
        case TriggerState::Waiting: return L"等待触发";
        case TriggerState::Triggered: return L"已触发";
        case TriggerState::Frozen: return L"单次捕获";
    }
    return L"";
}

SignalWindow slice(const SignalWindow& source, std::size_t first, std::size_t count) {
    SignalWindow result;
    result.firstFrame = source.firstFrame + first;
    result.epoch = source.epoch;
    result.channels = source.channels;
    result.sampleRate = source.sampleRate;
    result.discontinuity = source.discontinuity;
    result.frames.assign(source.frames.begin() + first, source.frames.begin() + first + count);
    return result;
}

std::uint64_t endOf(const SignalWindow& window) {
    return window.firstFrame + window.frames.size();
}

bool changed(const SignalWindow& a, const SignalWindow& b) {
    return a.epoch != b.epoch || a.firstFrame != b.firstFrame || a.frames.size() != b.frames.size() ||
        a.channels != b.channels || a.sampleRate != b.sampleRate || a.discontinuity != b.discontinuity;
}

bool sameOverview(const OverviewBucket& a, const OverviewBucket& b) {
    return a.valid == b.valid && (!a.valid ||
        (a.min1 == b.min1 && a.max1 == b.max1 && a.min2 == b.min2 && a.max2 == b.max2));
}

} // namespace

void ScopeApp::tick(bool force) {
    if (!layoutReady_) return;
    const auto previous = std::exchange(audio_, engine_.status());
    if (audio_.source != previous.source || audio_.path != previous.path) {
        overview_.clear();
        lastOverview_ = {};
        layout();
        for (const int id : {OpenFile, Microphone, TestSignal}) {
            if (const auto button = control(id)) InvalidateRect(button, nullptr, FALSE);
        }
        syncTransport();
    } else if (force || previous.busy != audio_.busy) {
        syncTransport();
    }
    syncMapping();
    if (audio_.epoch != previousEpoch_) {
        previousEpoch_ = audio_.epoch;
        if (!frozenDisplay_) {
            pausedViewStart_.reset();
            triggerViewOffset_.reset();
            panFrames_ = 0;
            averaged_ = {};
            peakHeld_ = {};
            fft_ = {};
            measurements_ = {};
            ++analysisRevision_;
            force = true;
        }
    }
    if (!canAnchorTimeViewport()) {
        pausedViewStart_.reset();
        triggerViewOffset_.reset();
        panFrames_ = 0;
    }
    const auto now = Clock::now();
    if (audio_.source == AudioSource::File) {
        bool changedTrack = previous.totalFrames != audio_.totalFrames || previous.sampleRate != audio_.sampleRate;
        if (now - lastOverview_ >= 400ms) {
            auto overview = engine_.overview(static_cast<std::size_t>(std::clamp(width_ - 72, 120, 1300)));
            if (!std::equal(overview.begin(), overview.end(), overview_.begin(), overview_.end(), sameOverview)) {
                overview_ = std::move(overview);
                changedTrack = true;
            }
            lastOverview_ = now;
        }
        if (changedTrack) {
            InvalidateRect(timeline_, nullptr, FALSE);
        } else if (!timelineDragging_ && audio_.sampleRate && audio_.totalFrames &&
                   audio_.positionFrame != previous.positionFrame) {
            RECT bounds{};
            GetClientRect(timeline_, &bounds);
            const auto pixelAt = [&](std::uint64_t frame) {
                const double time = static_cast<double>(frame) / audio_.sampleRate;
                const double duration = static_cast<double>(audio_.totalFrames) / audio_.sampleRate;
                return 1 + static_cast<int>(std::clamp(time / duration, 0.0, 1.0) * (bounds.right - 3));
            };
            const int oldPixel = pixelAt(previous.positionFrame);
            const int newPixel = pixelAt(audio_.positionFrame);
            if (bounds.right > 3 && oldPixel != newPixel) {
                const int markerMargin = pixels(6);
                for (const int pixel : {oldPixel, newPixel}) {
                    const RECT dirty{pixel - markerMargin, 0, pixel + markerMargin + 1, bounds.bottom};
                    InvalidateRect(timeline_, &dirty, FALSE);
                }
            }
        }
    }

    const auto rate = audio_.sampleRate ? audio_.sampleRate : 48000u;
    viewFrames_ = timeViewportFrames(settings_.secondsPerDiv, settings_.timeDivisions, rate);
    const auto panHistory = !frozenDisplay_ && audio_.source == AudioSource::File && !audio_.playing
        ? static_cast<std::size_t>(std::clamp(panFrames_, 0.0, 4000000.0)) : 0u;
    const auto history = std::max({viewFrames_ + rate / 4 + panHistory,
                                   fftAcquisitionFrames(rate), static_cast<std::size_t>(rate / 2)});
    const bool microphone = audio_.source == AudioSource::Microphone;
    if (!microphone || force || latest_.frames.empty() || audio_.positionFrame != previous.positionFrame) {
        SignalWindow incoming = engine_.window(history);
        if (force || changed(incoming, latest_)) {
            latest_ = std::move(incoming);
            dirty_ = true;
            if (microphone) InvalidateRect(timeline_, nullptr, FALSE);
        }
    }
    if (dirty_ || force) updateAnalysis(force);
    else {
        updateMeasurements(false);
        if (mode_ == ViewMode::Spectrum || mode_ == ViewMode::Split)
            updateSpectrum(settings_.fftCapture ? &display_ : &liveWindow(), false);
    }
    updateCaptureRates();
    updateStatusText();
    updateRefreshStatus();
}

void ScopeApp::updateAnalysis(bool force) {
    const auto previousCapture = triggerFrame_;
    const auto previousState = triggerState_;
    bool renderChanged = force;
    const double previousStart = visibleStart_;
    const bool previousInsufficient = timeSpanInsufficient_;
    const SignalWindow* samples = frozenDisplay_ ? &frozen_ : &latest_;
    const SignalWindow* viewBounds = nullptr;
    const auto rollingStart = [&](const SignalWindow& window) {
        const auto newestStart = static_cast<double>(endOf(window)) - static_cast<double>(viewFrames_);
        if (!canPanTimeViewport()) return newestStart;
        if (!frozenDisplay_ && pausedViewStart_) return *pausedViewStart_;
        if (!frozenDisplay_ && panFrames_ == 0 && window.frames.size() < viewFrames_)
            return static_cast<double>(window.firstFrame);
        return newestStart - panFrames_;
    };
    double desired = 0.0;
    if (settings_.trigger.mode != TriggerMode::Roll && !frozenDisplay_) {
        const auto& capture = detector_.update(latest_, settings_.trigger, viewFrames_);
        triggerState_ = capture.state;
        triggerFrame_ = capture.triggerFrame;
        samples = &capture.window;
        desired = static_cast<double>(samples->firstFrame);
        if (!triggerFrame_ || display_.epoch != samples->epoch ||
            display_.sampleRate != samples->sampleRate || display_.channels != samples->channels) {
            triggerViewOffset_.reset();
        }
        if (triggerFrame_ && triggerViewOffset_) {
            desired = static_cast<double>(*triggerFrame_) + *triggerViewOffset_;
            // A one-shot capture stays on its original samples. For live captures use
            // history only when it supplies the whole requested view or contains the
            // entire capture and can extend a short capture.
            const bool sameInput = latest_.epoch == samples->epoch && latest_.sampleRate == samples->sampleRate &&
                                   latest_.channels == samples->channels;
            const bool hasTrigger = *triggerFrame_ >= latest_.firstFrame && *triggerFrame_ < endOf(latest_);
            const bool coversView = desired >= static_cast<double>(latest_.firstFrame) &&
                                    desired + static_cast<double>(viewFrames_) <= static_cast<double>(endOf(latest_));
            const bool extendsCapture = samples->frames.size() < viewFrames_ &&
                                        latest_.firstFrame <= samples->firstFrame && endOf(latest_) >= endOf(*samples);
            if (settings_.trigger.mode != TriggerMode::Single && sameInput && hasTrigger && (coversView || extendsCapture)) {
                // Draw any extra samples without shifting the anchor to fill the expanded view.
                if (!coversView) viewBounds = samples;
                samples = &latest_;
            }
        } else if (!triggerFrame_ && settings_.trigger.mode == TriggerMode::Auto) {
            samples = &latest_;
            desired = rollingStart(*samples);
        }
    } else {
        if (!frozenDisplay_) {
            triggerState_ = TriggerState::Rolling;
            triggerFrame_.reset();
        }
        desired = rollingStart(*samples);
    }
    viewportSamples_ = samples;
    if (!viewBounds) viewBounds = samples;
    visibleStart_ = fitTimeStart(desired, viewFrames_, viewBounds->firstFrame, viewBounds->frames.size());
    timeSpanInsufficient_ = !samples->frames.empty() &&
        (visibleStart_ < static_cast<double>(samples->firstFrame) ||
         visibleStart_ + static_cast<double>(viewFrames_) > static_cast<double>(endOf(*samples)));
    const auto local = visibleStart_ - static_cast<double>(samples->firstFrame);
    const auto available = static_cast<double>(samples->frames.size());
    const auto first = static_cast<std::size_t>(std::clamp(std::floor(local), 0.0, available));
    const auto end = static_cast<std::size_t>(std::clamp(std::ceil(local + static_cast<double>(viewFrames_)) + 1, 0.0, available));
    const auto length = end - first;
    if (display_.epoch != samples->epoch || display_.firstFrame != samples->firstFrame + first ||
        display_.sampleRate != samples->sampleRate || display_.frames.size() != length ||
        display_.channels != samples->channels || renderChanged) {
        display_ = slice(*samples, first, length);
        renderChanged = true;
    }
    renderChanged = renderChanged || previousStart != visibleStart_ || previousInsufficient != timeSpanInsufficient_;
    if (mode_ == ViewMode::Spectrum || mode_ == ViewMode::Split || panel_ == Panel::FFT) {
        updateSpectrum(settings_.fftCapture ? &display_ : &liveWindow(), force);
    }
    updateMeasurements(force);
    if (renderChanged || previousState != triggerState_ || previousCapture != triggerFrame_ ||
        (mode_ == ViewMode::XY && !frozenDisplay_)) repaint();
    dirty_ = false;
}

void ScopeApp::resizeTimeViewport(double anchor) {
    const auto rate = audio_.sampleRate ? audio_.sampleRate : 48000u;
    const auto frames = timeViewportFrames(settings_.secondsPerDiv, settings_.timeDivisions, rate);
    if (canAnchorTimeViewport() && frames != viewFrames_ && !display_.frames.empty()) {
        setTimeViewportStart(timeStartAtAnchor(visibleStart_, viewFrames_, frames, anchor), frames);
    }
    changeSettings();
}

bool ScopeApp::canPanTimeViewport() const {
    return frozenDisplay_ || (audio_.source == AudioSource::File && !audio_.playing) ||
           (settings_.trigger.mode == TriggerMode::Single && triggerState_ == TriggerState::Frozen);
}

bool ScopeApp::canAnchorTimeViewport() const {
    return canPanTimeViewport() || (settings_.trigger.mode != TriggerMode::Roll && triggerFrame_.has_value());
}

void ScopeApp::setTimeViewportStart(double start, std::size_t frames) {
    if (!canAnchorTimeViewport()) return;
    if (!frozenDisplay_ && settings_.trigger.mode != TriggerMode::Roll && triggerFrame_) {
        triggerViewOffset_ = start - static_cast<double>(*triggerFrame_);
        return;
    }
    const auto& samples = frozenDisplay_ ? frozen_ : latest_;
    panFrames_ = static_cast<double>(endOf(samples)) - start - static_cast<double>(frames);
    if (!frozenDisplay_ && !audio_.playing && audio_.source == AudioSource::File) pausedViewStart_ = start;
}

const SignalWindow& ScopeApp::liveWindow() const {
    if (!frozenDisplay_) return latest_;
    return frozenLive_.frames.empty() ? frozen_ : frozenLive_;
}

std::size_t ScopeApp::fftAcquisitionFrames(unsigned sampleRate) const {
    if (settings_.fftDurationMs == 0) return settings_.fftSize;
    return static_cast<std::size_t>(std::clamp(std::round(settings_.fftDurationMs * sampleRate / 1000.0), 3.0, 131072.0));
}

void ScopeApp::updateSpectrum(const SignalWindow* samples, bool force) {
    if (pendingFFT_.valid() && pendingFFT_.wait_for(0ms) == std::future_status::ready) {
        try {
            auto result = pendingFFT_.get();
            if (pendingFftRevision_ == analysisRevision_) {
                for (int ch = 0; ch < result.channels; ++ch) {
                    auto& db = result.levelsDb[ch];
                    auto& average = averaged_[ch];
                    auto& held = peakHeld_[ch];
                    if (settings_.fftAverage) {
                        if (average.size() != db.size()) average = db;
                        else for (std::size_t i = 0; i < db.size(); ++i) {
                            const auto envelope = 0.8 * std::pow(10.0, average[i]/20.0) + 0.2 * std::pow(10.0, db[i]/20.0);
                            average[i] = 20 * std::log10(std::max(envelope, 1e-15));
                        }
                        db = average;
                    }
                    if (settings_.fftHold) {
                        if (held.size() != db.size()) held = db;
                        else for (std::size_t i = 0; i < db.size(); ++i) held[i] = std::max(held[i], db[i]);
                        db = held;
                    }
                    if ((settings_.fftAverage || settings_.fftHold) && db.size() > 1) {
                        auto peak = std::max_element(db.begin()+1, db.end());
                        result.peakDb[ch] = *peak;
                        result.peakHz[ch] = static_cast<double>(peak-db.begin()) * result.binHz;
                    }
                }
                fft_ = std::move(result);
                if (panel_ == Panel::FftMeasure) {
                    const int top = rowTop_ + rowSpacing_ + 16;
                    const auto readings = rectangle(sideX_ + 14, top, 256, bottomY_ - top - 14);
                    InvalidateRect(hwnd_, &readings, FALSE);
                }
                repaint();
            }
        } catch (...) {
            fft_ = {};
        }
    }
    const auto acquired = fftAcquisitionFrames(samples && samples->sampleRate ? samples->sampleRate : 48000);
    const auto range = samples == &display_ ? visibleTimeRange() :
        std::pair<std::size_t, std::size_t>{0, samples ? samples->frames.size() : 0};
    if (!samples || range.second < acquired) {
        if (fft_.fftSize != 0) {
            fft_ = {};
            if (panel_ == Panel::FftMeasure) {
                const int top = rowTop_ + rowSpacing_ + 16;
                const auto readings = rectangle(sideX_ + 14, top, 256, bottomY_ - top - 14);
                InvalidateRect(hwnd_, &readings, FALSE);
            }
            repaint();
        }
        return;
    }
    const auto now = Clock::now();
    const auto localEnd = range.first + range.second;
    const auto sampleEnd = samples->firstFrame + localEnd;
    if (pendingFFT_.valid() || (!force && now - lastFFT_ < 115ms)) return;
    if (!force && fftEpoch_ == samples->epoch && fftEnd_ == sampleEnd && lastFFT_ != Clock::time_point{}) return;
    lastFFT_ = now;
    fftEnd_ = sampleEnd;
    fftEpoch_ = samples->epoch;
    pendingFftRevision_ = analysisRevision_;
    auto n = settings_.fftSize;
    while (n < acquired) n *= 2;
    const auto taper = settings_.fftWindow;
    auto window = slice(*samples, localEnd - acquired, acquired);
    pendingFFT_ = std::async(std::launch::async, [window = std::move(window), n, taper, acquired] {
        return spectrum(window, n, taper, acquired);
    });
}

std::pair<std::size_t, std::size_t> ScopeApp::visibleTimeRange() const {
    const auto start = visibleStart_ - static_cast<double>(display_.firstFrame);
    return timeSampleRange(start, start + static_cast<double>(viewFrames_), display_.frames.size());
}

std::pair<std::size_t, std::size_t> ScopeApp::selectionRange() const {
    if (!settings_.measureSelection || !(settings_.cursorMode & 1)) return visibleTimeRange();
    const auto count = display_.frames.size();
    const double start = visibleStart_ - static_cast<double>(display_.firstFrame);
    const auto low = start + std::min(settings_.cursorA, settings_.cursorB) * static_cast<double>(viewFrames_);
    const auto high = start + std::max(settings_.cursorA, settings_.cursorB) * static_cast<double>(viewFrames_);
    const auto first = static_cast<std::size_t>(std::clamp(std::ceil(low), 0.0, static_cast<double>(count)));
    const auto end = static_cast<std::size_t>(std::clamp(std::floor(high) + 1, 0.0, static_cast<double>(count)));
    return {first, end >= first ? end - first : 0};
}


void ScopeApp::updateMeasurements(bool force) {
    if (pendingMeasure_.valid() && pendingMeasure_.wait_for(0ms) == std::future_status::ready) {
        try {
            auto data = pendingMeasure_.get();
            if (analysisRevision_ == pendingMeasureRevision_) {
                measurements_ = data;
                if (panel_ == Panel::Measure) {
                    auto plot = rectangle(sideX_+13, measureTop_-2, 256, bottomY_ - measureTop_ - 12);
                    InvalidateRect(hwnd_, &plot, FALSE);
                }
            }
        } catch (...) {
            measurements_ = {};
        }
    }
    if (panel_ != Panel::Measure || pendingMeasure_.valid()) return;
    const auto now = Clock::now();
    const auto range = selectionRange();
    if (range.second == 0) { measurements_ = {}; return; }
    if (!force && now-lastMeasure_ < 170ms) return;
    if (!force && measureEpoch_ == display_.epoch && measureEnd_ == endOf(display_) && lastMeasure_ != Clock::time_point{}) return;
    measureEpoch_ = display_.epoch;
    measureEnd_ = endOf(display_);
    lastMeasure_ = now;
    pendingMeasureRevision_ = analysisRevision_;
    auto signal = slice(display_, range.first, range.second);
    pendingMeasure_ = std::async(std::launch::async, [signal = std::move(signal)] { return measure(signal); });
}

ViewFrame ScopeApp::makeView() const {
    ViewFrame frame;
    frame.mode = mode_;
    frame.theme = settings_.theme;
    frame.signal = &display_;
    frame.channels = settings_.channels;
    frame.spectrumVisible = settings_.spectrumVisible;
    frame.xyInverted = settings_.xyInverted;
    frame.stacked = settings_.stacked;
    frame.firstVisibleFrame = visibleStart_;
    frame.timeDivisions = settings_.timeDivisions;
    frame.amplitudeDivisions = settings_.amplitudeDivisions;
    frame.visibleFrameCount = static_cast<double>(viewFrames_);
    frame.timeZeroFrame = triggerFrame_ ? static_cast<double>(*triggerFrame_) : frame.firstVisibleFrame;
    if (mode_ == ViewMode::XY) {
        const auto& signal = liveWindow();
        const auto frames = std::min<std::size_t>(signal.frames.size(), 4096);
        frame.signal = &signal;
        frame.firstVisibleFrame = static_cast<double>(endOf(signal) - frames);
        frame.visibleFrameCount = static_cast<double>(frames);
        frame.timeZeroFrame = frame.firstVisibleFrame;
    }
    const auto rate = display_.sampleRate ? display_.sampleRate : audio_.sampleRate ? audio_.sampleRate : 48000u;
    const double nyquist = rate * 0.5;
    frame.frequencyMin = std::clamp(settings_.frequencyMin, settings_.logarithmic ? 1.0 : 0.0, nyquist-1.0);
    frame.frequencyMax = std::clamp(settings_.frequencyMax, frame.frequencyMin+1.0, nyquist);
    frame.decibelMin = settings_.dbMin;
    frame.decibelMax = settings_.dbMax;
    frame.spectrumLinear = settings_.spectrumLinear;
    frame.amplitudeMin = settings_.ampMin;
    frame.amplitudeMax = settings_.ampMax;
    frame.logarithmicFrequency = settings_.logarithmic;
    frame.xySwap = settings_.xySwap;
    frame.xyDots = settings_.xyDots;
    frame.xyScale = static_cast<float>(settings_.xyScale);
    frame.xyTrail = static_cast<float>(settings_.xyTrail);
    frame.xyMaxPoints = 4096;
    frame.showTrigger = settings_.trigger.mode != TriggerMode::Roll;
    frame.triggerChannel = settings_.trigger.channel;
    frame.triggerLevel = settings_.trigger.level;
    frame.showCursors = (settings_.cursorMode & 1) != 0;
    frame.showAmplitudeCursors = (settings_.cursorMode & 2) != 0;
    frame.showSpectrumCursors = settings_.fftCursors;
    frame.amplitudeCursorA = static_cast<float>(settings_.amplitudeCursorA);
    frame.amplitudeCursorB = static_cast<float>(settings_.amplitudeCursorB);
    frame.cursorA = static_cast<float>(settings_.cursorA);
    frame.cursorB = static_cast<float>(settings_.cursorB);
    frame.spectrumCursorA = static_cast<float>(settings_.spectrumCursorA);
    frame.spectrumCursorB = static_cast<float>(settings_.spectrumCursorB);
    frame.timeNote = frozenDisplay_ ? L"手动冻结" : triggerText(triggerState_);
    if (triggerFrame_) frame.timeNote += L"  ·  触发 " + durationText(static_cast<double>(*triggerFrame_) / rate);
    if (timeSpanInsufficient_) frame.timeNote += L"  ·  样本不足以填满视窗";
    if (display_.discontinuity) frame.timeNote += L"  ·  数据有中断";
    if (fft_.fftSize) {
        for (int ch = 0; ch < 2; ++ch) frame.spectrum[ch] = {&fft_.levelsDb[ch], fft_.binHz, fft_.peakHz[ch], fft_.peakDb[ch]};
        frame.spectrumNote = valueText(static_cast<double>(fft_.acquisitionFrames) * 1000.0 / fft_.sampleRate, 2) +
                             L" ms  ·  " + std::to_wstring(fft_.fftSize) + L" 点  ·  Δf " + valueText(fft_.binHz, 2) + L" Hz";
        if (settings_.fftCapture) frame.spectrumNote += L"  ·  捕获";
    } else {
        frame.spectrumNote = L"等待足够样本，可缩短 FFT 窗";
    }
    return frame;
}

void ScopeApp::updateCaptureRates() {
    auto& interval = captureRates_;
    if (audio_.source != AudioSource::Microphone || audio_.captureSession == 0) {
        interval = {};
        return;
    }
    const auto now = Clock::now();
    if (interval.session != audio_.captureSession) {
        interval = {};
        interval.session = audio_.captureSession;
    } else if (interval.since != Clock::time_point{}) {
        const auto elapsed = std::chrono::duration<double>(now - interval.since).count();
        if (elapsed < 1.0) return;
        interval.deliveredPerSecond = static_cast<double>(audio_.captureFramesReceived - interval.frames) / elapsed;
        interval.updatesPerSecond = static_cast<double>(audio_.captureUpdates - interval.updates) / elapsed;
        interval.deviceFramesPerSecond = audio_.captureQpc100ns > interval.qpc && interval.qpc != 0 &&
            audio_.captureDeviceFrame > interval.deviceFrame
            ? static_cast<double>(audio_.captureDeviceFrame - interval.deviceFrame) * 10000000.0 /
                static_cast<double>(audio_.captureQpc100ns - interval.qpc)
            : 0.0;
        interval.available = true;
    }
    interval.since = now;
    interval.frames = audio_.captureFramesReceived;
    interval.updates = audio_.captureUpdates;
    interval.deviceFrame = audio_.captureDeviceFrame;
    interval.qpc = audio_.captureQpc100ns;
}

std::wstring ScopeApp::captureDiagnostics() const {
    if (audio_.source != AudioSource::Microphone) return L"选择麦克风后可查看采集统计。";
    const auto& stats = captureRates_;
    const auto rate = [&](double value, int decimals) {
        return stats.available ? valueText(value, decimals) : std::wstring(L"统计中");
    };
    std::wstring text = L"麦克风格式  " + valueText(static_cast<double>(audio_.sampleRate) / 1000, 3) +
        L" kHz · " + std::to_wstring(audio_.availableChannels) + L" 路输入";
    text += L"\n实际采集模式  ";
    text += audio_.captureExclusive ? L"独占低延迟 · " : L"共享模式 · ";
    text +=
        (audio_.captureEventDriven ? L"事件驱动" : L"轮询");
    if (audio_.capturePeriodMs > 0) {
        text += L" · " + valueText(audio_.capturePeriodMs, 3) + L" ms/周期";
    }
    if (!audio_.captureNotice.empty()) text += L"\n" + audio_.captureNotice;
    text += L"\n最近一秒收到  " + rate(stats.deliveredPerSecond, 0) + L" 帧/s · " +
            rate(stats.updatesPerSecond, 1) + L" 批次/s";
    text += L"\n设备时钟估算  " + (stats.deviceFramesPerSecond > 0
        ? valueText(stats.deviceFramesPerSecond, 1) + L" 帧/s" : std::wstring(L"等待有效时间戳"));
    text += L"\n累计收到  " + std::to_wstring(audio_.captureFramesReceived) + L" 帧 · " +
            std::to_wstring(audio_.capturePackets) + L" 包";
    text += L"\n明确缺失  " + std::to_wstring(audio_.captureMissingFrames) + L" 帧 · 断流 " +
            std::to_wstring(audio_.captureDiscontinuities) + L" 次 · 无效时间戳 " +
            std::to_wstring(audio_.captureTimestampErrors) + L" 个";
    return text;
}

void ScopeApp::updateStatusText() {
    const bool testing = isTestSource();
    const bool microphone = audio_.source == AudioSource::Microphone;
    std::wstring source = microphone ? (audio_.captureExclusive ? L"麦克风（独占）" : L"麦克风（共享）") :
        testing ? L"内置双通道信号" : audio_.source == AudioSource::File ? L"本地文件" : L"等待输入";
    if (audio_.sampleRate && audio_.channels) source += L"  ·  " + valueText(audio_.sampleRate / 1000.0, 1) + L" kHz  ·  " + (audio_.channels == 1 ? L"单通道" : L"双通道");
    std::wstring file;
    std::wstring timing;
    if (audio_.source == AudioSource::File && audio_.sampleRate) {
        if (testing) {
            const auto index = static_cast<int>(std::find(demoFiles_.paths.begin(), demoFiles_.paths.end(), audio_.path)-demoFiles_.paths.begin());
            const wchar_t* names[] = {L"测试信号 · 750 Hz 同相", L"测试信号 · 750 Hz / 90°", L"测试信号 · 750 Hz 反相", L"测试信号 · 750 Hz / 1500 Hz"};
            file = names[index];
        } else {
            const auto slash = audio_.path.find_last_of(L"/\\");
            file = slash == std::wstring::npos ? audio_.path : audio_.path.substr(slash+1);
        }
        const auto position = timelineDragging_ ? timelineTarget_ : static_cast<double>(audio_.positionFrame) / audio_.sampleRate;
        timing = durationText(position) + L"  /  " + durationText(static_cast<double>(audio_.totalFrames) / audio_.sampleRate);
    } else if (microphone) {
        file = L"麦克风输入电平";
        timing = captureRates_.available ? valueText(captureRates_.deliveredPerSecond, 0) + L" 帧/s  ·  缺帧 " +
                 std::to_wstring(audio_.captureMissingFrames) : L"正在采集";
    } else {
        file = audio_.busy ? L"正在载入音频" : L"尚未选择信号源";
    }
    std::wstring status = frozenDisplay_ ? L"手动冻结" : triggerText(triggerState_);
    if (audio_.busy) status = L"正在处理  ·  " + status;
    if (!audio_.message.empty()) status = audio_.message;
    if (Clock::now() < noticeUntil_) status = notice_;
    const auto updateLabel = [&](std::wstring& current, std::wstring& next, const RECT& area) {
        if (current == next) return;
        current = std::move(next);
        InvalidateRect(hwnd_, &area, FALSE);
    };
    updateLabel(sourceLabel_, source, rectangle(73, 47, std::max(0, inputX_ - 84), 14));
    updateLabel(fileLabel_, file, rectangle(35, bottomY_ + 8, std::max(160, width_ - 320), 22));
    updateLabel(timelineLabel_, timing, rectangle(width_ - 265, bottomY_ + 9, 231, 21));
    updateLabel(statusLabel_, status, rectangle(367, bottomY_ + 70, std::max(125, width_ - 603), 29));
    syncTransport();
}

void ScopeApp::drawMeasurement(HDC dc, RECT content) {
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, content.left, content.top, content.right, content.bottom);
    const bool time = (settings_.cursorMode & 1) != 0;
    const bool level = (settings_.cursorMode & 2) != 0;
    const int totalRows = 8 + (time ? 4 : 0) + (level ? 1 : 0);
    const int rowSpacing = std::clamp(static_cast<int>(dips(content.bottom - content.top)) / totalRows, 14, 22);
    const auto print = [&](int x, int y, int w, const std::wstring& text, COLORREF color, UINT align = DT_LEFT) {
        RECT rect{content.left + pixels(x), content.top + pixels(y), content.left + pixels(x+w), content.top + pixels(y+19)};
        HGDIOBJ font = SelectObject(dc, smallFont_);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, color);
        DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &rect, align | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(dc, font);
    };
    const auto amplitude = [&](double value) {
        switch (settings_.amplitudeUnit) {
            case Unit::Percent: return valueText(value*100.0, 2) + L"%";
            case Unit::Decibels: return value == 0.0 ? std::wstring(L"−∞") : valueText(20 * std::log10(std::abs(value)), 2);
            case Unit::FullScale: return valueText(value);
        }
        return std::wstring();
    };
    const auto mute = palette_.muted;
    const COLORREF channelColors[2]{readableOn(rgbColor(settings_.theme.channel1), palette_.card),
                                   readableOn(rgbColor(settings_.theme.channel2), palette_.card)};
    const wchar_t* names[] = {L"峰峰值", L"最小值", L"最大值", L"均值", L"RMS", L"频率  Hz", L"周期  ms"};
    print(0, 0, 79, L"测量项", mute);
    for (int ch = 0; ch < 2; ++ch) print(80+ch*83, 0, 81, ch == 0 ? L"CH1" : L"CH2", channelColors[ch], DT_RIGHT);
    for (int row = 0; row < 7; ++row) {
        const int y = (row+1)*rowSpacing;
        print(0, y, 79, names[row], mute);
        for (int ch = 0; ch < 2; ++ch) {
            const auto& m = measurements_[ch];
            const double values[]{m.peakToPeak, m.minimum, m.maximum, m.mean, m.rms, m.frequencyHz, m.periodSeconds*1000.0};
            print(80+ch*83, y, 81, m.valid ? (row < 5 ? amplitude(values[row]) : valueText(values[row])) : L"—",
                  palette_.text, DT_RIGHT);
        }
    }
    int nextRow = 8;
    const auto values = [&](const wchar_t* label, const std::array<double,2>& cells, int digits) {
        const int y = nextRow++ * rowSpacing;
        print(0, y, 79, label, mute);
        for (int ch = 0; ch < 2; ++ch) print(80+ch*83, y, 81, valueText(cells[ch], digits), palette_.text, DT_RIGHT);
    };
    if (time) {
        const auto sample = [&](double cursor, int channel) -> double {
            if (channel >= display_.channels || display_.frames.empty()) return NAN;
            const double location = visibleStart_ - static_cast<double>(display_.firstFrame) +
                                    cursor * static_cast<double>(viewFrames_);
            if (location < 0 || location > static_cast<double>(display_.frames.size() - 1)) return NAN;
            const auto first = static_cast<std::size_t>(std::floor(location));
            const auto following = std::min(first + 1, display_.frames.size() - 1);
            const auto get = [&](std::size_t index) {
                const auto& frame = display_.frames[index];
                return channel == 0 ? frame.ch1 : frame.ch2;
            };
            return get(first) + (get(following) - get(first)) * (location - static_cast<double>(first));
        };
        const double dt = (settings_.cursorB - settings_.cursorA) * static_cast<double>(viewFrames_) /
                          (display_.sampleRate ? display_.sampleRate : 48000u);
        const std::array<double,2> a{sample(settings_.cursorA, 0), sample(settings_.cursorA, 1)};
        const std::array<double,2> b{sample(settings_.cursorB, 0), sample(settings_.cursorB, 1)};
        values(L"A 值  FS", a, 4);
        values(L"B 值  FS", b, 4);
        values(L"斜率  FS/s", {dt != 0 ? (b[0] - a[0]) / dt : NAN, dt != 0 ? (b[1] - a[1]) / dt : NAN}, 2);
        print(0, nextRow++ * rowSpacing, 255, L"Δt " + valueText(std::abs(dt) * 1000.0) +
              L" ms  ·  1/Δt " + valueText(dt != 0 ? 1/std::abs(dt) : NAN, 2) + L" Hz", mute);
    }
    if (level) {
        const bool stacked = settings_.stacked && display_.channels > 1 &&
                             settings_.channels[0].visible && settings_.channels[1].visible;
        const auto delta = [&](int ch) -> double {
            if (display_.channels <= ch || !settings_.channels[ch].visible) return NAN;
            if (stacked) {
                const double first = ch == 0 ? 0.0 : 0.5;
                if (settings_.amplitudeCursorA < first || settings_.amplitudeCursorA > first + 0.5 ||
                    settings_.amplitudeCursorB < first || settings_.amplitudeCursorB > first + 0.5) return NAN;
            }
            return std::abs(settings_.amplitudeCursorB-settings_.amplitudeCursorA) *
                   (stacked ? 2.0 : 1.0) * settings_.amplitudeDivisions * settings_.channels[ch].fullScalePerDiv;
        };
        values(L"Δ幅值  FS", {delta(0), delta(1)}, 4);
    }
    RestoreDC(dc, saved);
}

void ScopeApp::drawSpectrumReadings(HDC dc, RECT content) {
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, content.left, content.top, content.right, content.bottom);
    SelectObject(dc, smallFont_);
    SetBkMode(dc, TRANSPARENT);
    const auto print = [&](int y, std::wstring text, COLORREF color) {
        RECT line{content.left, content.top + pixels(y), content.right, content.top + pixels(y + 22)};
        SetTextColor(dc, color);
        DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &line, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    };
    const COLORREF muted = palette_.muted;
    const auto spectrumLevel = [&](double db) {
        return settings_.spectrumLinear ? valueText(db <= -300 ? 0 : std::pow(10.0, db / 20.0), 4) + L" FS"
                                        : valueText(db, 1) + L" dBFS";
    };
    for (int ch = 0; ch < 2; ++ch) {
        const auto label = ch == 0 ? L"CH1 峰值  " : L"CH2 峰值  ";
        const auto color = readableOn(rgbColor(ch == 0 ? settings_.theme.channel1 : settings_.theme.channel2), palette_.card);
        const bool valid = fft_.fftSize && ch < fft_.channels && settings_.spectrumVisible[ch] && std::isfinite(fft_.peakHz[ch]);
        print(ch * 25, std::wstring(label) + (valid ? valueText(fft_.peakHz[ch], 2) + L" Hz  ·  " + spectrumLevel(fft_.peakDb[ch]) : L"—"), color);
    }
    if (settings_.fftCursors) {
        const auto frame = makeView();
        const auto frequency = [&](double frac) {
            return frame.logarithmicFrequency ? frame.frequencyMin * std::pow(frame.frequencyMax / frame.frequencyMin, frac)
                                              : frame.frequencyMin + (frame.frequencyMax - frame.frequencyMin) * frac;
        };
        const std::array<double,2> freqs{frequency(settings_.spectrumCursorA), frequency(settings_.spectrumCursorB)};
        for (std::size_t i = 0; i < freqs.size(); ++i) {
            std::wstring row = i == 0 ? L"A  " : L"B  ";
            if (fft_.binHz > 0 && fft_.fftSize) {
                const auto bin = std::min<std::size_t>(static_cast<std::size_t>(std::llround(freqs[i] / fft_.binHz)), fft_.fftSize / 2);
                row += valueText(static_cast<double>(bin) * fft_.binHz, 2) + L" Hz";
                for (int ch = 0; ch < fft_.channels; ++ch) {
                    if (settings_.spectrumVisible[ch] && bin < fft_.levelsDb[ch].size())
                        row += (ch == 0 ? L"  ·  CH1 " : L"  ·  CH2 ") + spectrumLevel(fft_.levelsDb[ch][bin]);
                }
            } else row += valueText(freqs[i], 2) + L" Hz";
            print(64 + static_cast<int>(i) * 25, std::move(row), muted);
        }
        print(119, L"Δf  " + valueText(std::abs(freqs[1] - freqs[0]), 2) + L" Hz", muted);
    }
    RestoreDC(dc, saved);
}

void ScopeApp::changeSettings(bool resetTrigger) {
    if (resetTrigger) {
        detector_.reset();
        triggerViewOffset_.reset();
        pausedViewStart_.reset();
        if (!frozenDisplay_) triggerFrame_.reset();
    }
    ++analysisRevision_;
    lastFFT_ = {};
    lastMeasure_ = {};
    dirty_ = true;
    tick(true);
    repaint(true);
}

void ScopeApp::repaint(bool controls) {
    if (!hwnd_) return;
    InvalidateRect(graph_, nullptr, FALSE);
    if (controls) {
        InvalidateRect(timeline_, nullptr, FALSE);
        InvalidateRect(hwnd_, nullptr, FALSE);
        for (const auto& c : controls_) {
            if (IsWindowVisible(c.window)) InvalidateRect(c.window, nullptr, FALSE);
        }
    }
}

void ScopeApp::toggleFreeze() {
    if (frozenDisplay_) {
        frozenDisplay_ = false;
        frozen_ = {};
        frozenLive_ = {};
        panFrames_ = 0;
        pausedViewStart_.reset();
        triggerViewOffset_.reset();
        changeSettings();
        return;
    }
    const bool realtime = mode_ == ViewMode::XY ||
        ((mode_ == ViewMode::Spectrum || mode_ == ViewMode::Split) && !settings_.fftCapture);
    if (display_.frames.empty() && (!realtime || latest_.frames.empty())) return;
    const auto* samples = viewportSamples_ ? viewportSamples_ : &display_;
    frozen_ = *samples;
    if (samples != &latest_) frozenLive_ = latest_;
    panFrames_ = static_cast<double>(endOf(frozen_)) - visibleStart_ - static_cast<double>(viewFrames_);
    frozenDisplay_ = true;
    changeSettings();
}

void ScopeApp::autoSetup() {
    if (latest_.frames.size() < 16) {
        showNotice(L"需要更多信号样本");
        return;
    }
    const auto data = measure(latest_);
    for (int ch = 0; ch < latest_.channels; ++ch) {
        const auto& m = data[ch];
        if (!m.valid) continue;
        const double amplitude = std::max(std::abs(m.minimum-m.mean), std::abs(m.maximum-m.mean));
        settings_.channels[ch].fullScalePerDiv = static_cast<float>(std::clamp(amplitude/3.2, 0.002, 10.0));
        settings_.channels[ch].offset = static_cast<float>(settings_.channels[ch].inverted ? m.mean : -m.mean);
    }
    const int source = settings_.trigger.channel < latest_.channels ? settings_.trigger.channel : 0;
    settings_.trigger.channel = source;
    const auto& m = data[source];
    if (std::isfinite(m.periodSeconds)) settings_.secondsPerDiv = std::clamp(m.periodSeconds * 5.0 / settings_.timeDivisions, 0.0001, 1.0);
    settings_.trigger.level = static_cast<float>(m.mean);
    settings_.trigger.hysteresis = static_cast<float>(std::clamp(m.peakToPeak * 0.04, 0.0001, 0.1));
    settings_.trigger.mode = TriggerMode::Auto;
    panFrames_ = 0;
    if (frozenDisplay_) toggleFreeze();
    syncControls();
    changeSettings(true);
    showNotice(L"已根据输入调整时基、刻度和触发电平");
}

} // namespace scope
