#pragma once

#include <windows.h>
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "audio.hpp"
#include "dsp.hpp"
#include "scope_view.hpp"
#include "window_palette.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace scope {

using Microsoft::WRL::ComPtr;

enum ControlId {
    OpenFile = 100, Microphone, TestSignal, AudioOutput, More, Export, Theme, AutoSetup,
    ViewTime, ViewFrequency, ViewXY, ViewSplit, Freeze, FullScreen,
    PanelTab1, PanelTab2, PanelTab3, PanelTab4, PanelTab5,
    PlayPause, SetLoopA, SetLoopB, EnableLoop, Monitor, FollowMonitor, VolumeLabel, Volume,
    TimeScale, Layout, Channel1, Invert1, Gain1, Offset1, Channel2, Invert2, Gain2, Offset2, Map1, Map2,
    TriggerModeControl, TriggerChannel, TriggerEdgeControl, TriggerLevel, TriggerPre, TriggerHysteresis, TriggerHoldoff, Arm,
    CursorMode, MeasureRange, AmplitudeUnit,
    FftSize, FftWindowControl, FftAxis, FftSource, FreqMin, FreqMax, DbMin, DbMax, FftAverage, FftHold,
    FftShow1, FftShow2, FftCursors,
    XySwap, XyDots, XyScale, XyTrail, XyInvertX, XyInvertY,
    TimeDivisions, AmplitudeDivisions, FftDuration, FftAmplitudeScale, AmpMin, AmpMax
};

enum class Panel { Channels, Trigger, Measure, FFT, FftChannels, FftMeasure, XY, XyInputs };
enum class Unit { FullScale, Percent, Decibels };

struct Settings {
    TriggerSettings trigger;
    std::array<ViewChannel, 2> channels;
    ScopeTheme theme;
    std::array<bool, 2> spectrumVisible{true, true};
    std::array<bool, 2> xyInverted{false, false};
    double secondsPerDiv = 0.002;
    int timeDivisions = 10;
    int amplitudeDivisions = 8;
    double frequencyMin = 20;
    double frequencyMax = 20000;
    double dbMin = -105;
    double dbMax = 0;
    double ampMin = 0;
    double ampMax = 1;
    double fftDurationMs = 0;
    double cursorA = 0.28;
    double cursorB = 0.72;
    double amplitudeCursorA = 0.28;
    double amplitudeCursorB = 0.72;
    double spectrumCursorA = 0.28;
    double spectrumCursorB = 0.72;
    double xyScale = 1;
    double xyTrail = 0.6;
    std::size_t fftSize = 4096;
    FftWindow fftWindow = FftWindow::Hann;
    Unit amplitudeUnit = Unit::FullScale;
    int cursorMode = 0;
    bool stacked = false;
    bool logarithmic = true;
    bool fftCapture = false;
    bool fftAverage = false;
    bool fftHold = false;
    bool fftCursors = false;
    bool spectrumLinear = false;
    bool xySwap = false;
    bool xyDots = false;
    bool measureSelection = false;
    int fileVolume = 55;
    int monitorVolume = 12;
    int refreshRate = 30;
};

struct Control {
    HWND window = nullptr;
    int id = 0;
};

struct PanelRow {
    int first = 0;
    int second = 0;
    const wchar_t* label = nullptr;
};

struct PanelTab {
    Panel panel;
    const wchar_t* label;
};

struct CaptureRateStats {
    std::chrono::steady_clock::time_point since{};
    std::uint64_t session = 0, frames = 0, updates = 0, deviceFrame = 0, qpc = 0;
    double deliveredPerSecond = 0, updatesPerSecond = 0, deviceFramesPerSecond = 0;
    bool available = false;
};

struct DemoFiles {
    ~DemoFiles();
    std::array<std::wstring, 4> paths;
};

inline constexpr wchar_t MainClass[] = L"VirtualScope.MainWindow";
inline constexpr wchar_t GraphClass[] = L"VirtualScope.Graph";
inline constexpr wchar_t TimelineClass[] = L"VirtualScope.Timeline";
inline constexpr UINT CommitEditMessage = WM_APP + 1;
inline constexpr UINT RefreshMessage = WM_APP + 2;
inline constexpr UINT UpdateInterval = 33;

class ScopeApp {
public:
    explicit ScopeApp(HINSTANCE instance);
    ~ScopeApp();
    bool start(int showCommand, const std::wstring& initialFile);
    int run();

private:
    static LRESULT CALLBACK mainProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK graphProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK timelineProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK comboProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    void refreshLoop(HWND window);

    LRESULT onMain(UINT, WPARAM, LPARAM);
    LRESULT onGraph(UINT, WPARAM, LPARAM);
    LRESULT onTimeline(UINT, WPARAM, LPARAM);

    bool createControls();
    void applyTheme();
    void updateDpi();
    void configureRefresh();
    void stopRefresh();
    void recordPaint(std::chrono::steady_clock::duration endDrawTime);
    void updateRefreshStatus();
    void layout();
    void paintMain(HDC);
    void paintGraph();
    void paintTimeline(HDC);
    void paintButton(const DRAWITEMSTRUCT&);
    void paintMenu(const DRAWITEMSTRUCT&);
    void measureMenu(MEASUREITEMSTRUCT&);
    void paintSlider(const NMCUSTOMDRAW&);
    HWND makeButton(int id, const wchar_t* label);
    HWND makeEdit(int id);
    HWND makeCombo(int id, std::initializer_list<const wchar_t*> options);
    HWND control(int id) const;
    void place(int id, int x, int y, int w, int h, bool visible = true, bool wideDropdown = false);
    void placeWindow(HWND item, int x, int y, int w, int h, bool visible = true);
    void setText(int id, const std::wstring& value);
    void setNumber(int id, double value, int digits = 4);
    void setSelection(int id, int index);
    int selection(int id) const;
    double number(int id, double fallback, double minimum, double maximum) const;
    void syncControls();
    void syncTransport();
    void syncMapping();
    void repaint(bool controls = false);
    bool buttonOn(int id) const;
    const std::vector<PanelTab>& panelTabs() const;
    const std::vector<PanelRow>& panelRows() const;
    void drawMeasurement(HDC dc, RECT content);
    void drawSpectrumReadings(HDC dc, RECT content);
    int pixels(double dips) const;
    double dips(int pixels) const;
    RECT rectangle(int x, int y, int w, int h) const;
    POINT fromLParam(LPARAM lp) const;

    void tick(bool force = false);
    void updateAnalysis(bool force);
    void resizeTimeViewport(double anchor);
    void setTimeViewportStart(double start, std::size_t frames);
    bool canPanTimeViewport() const;
    bool canAnchorTimeViewport() const;
    const SignalWindow& liveWindow() const;
    ViewFrame makeView() const;
    void changeSettings(bool resetTrigger = false);
    void updateSpectrum(const SignalWindow* analysis, bool force);
    std::size_t fftAcquisitionFrames(unsigned sampleRate) const;
    void updateMeasurements(bool force);
    std::pair<std::size_t, std::size_t> visibleTimeRange() const;
    std::pair<std::size_t, std::size_t> selectionRange() const;
    void toggleFreeze();
    void autoSetup();
    void openPath(const std::wstring& path, bool play);
    void openFile();
    void playPause();
    void chooseDevice(bool input);
    void chooseTestSignal();
    bool isTestSource() const;
    void chooseTheme();
    void setView(ViewMode mode);
    void showActions();
    void exportData(bool image);
    void command(int id, int notification);
    void commitEdit(int id);
    void toggleFullscreen();
    void timelineSeek(LPARAM);
    void graphPress(LPARAM);
    void graphDrag(LPARAM);
    void graphWheel(WPARAM, LPARAM);
    void showNotice(const std::wstring& message);
    void updateCaptureRates();
    std::wstring captureDiagnostics() const;
    void updateStatusText();
    int popup(int anchor, const std::vector<std::wstring>& options, int checked = -1, int alsoChecked = -1);
    bool settingsFile(const wchar_t* section, bool write);
    std::wstring saveDialog(const wchar_t* filter, const wchar_t* extension, const wchar_t* name);
    std::wstring generateTestFile(int choice);
    void setLoop();

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr, graph_ = nullptr, timeline_ = nullptr;
    HFONT font_ = nullptr, smallFont_ = nullptr, titleFont_ = nullptr, sectionFont_ = nullptr;
    HBRUSH editBrush_ = nullptr;
    HICON icon_ = nullptr, headerIcon_ = nullptr;
    UINT dpi_ = 96;
    int width_ = 1200, height_ = 800, sideX_ = 875, contentY_ = 122, bottomY_ = 650;
    int inputX_ = 660;
    int rowTop_ = 214, rowSpacing_ = 36, measureTop_ = 328;
    bool fullscreen_ = false, layoutReady_ = false;
    WINDOWPLACEMENT previousPlacement_{sizeof(WINDOWPLACEMENT)};
    std::vector<Control> controls_;
    Panel panel_ = Panel::Channels;
    ViewMode mode_ = ViewMode::Time;
    std::array<Panel, 4> panelByView_{Panel::Channels, Panel::FFT, Panel::XY, Panel::Channels};

    DemoFiles demoFiles_;
    AudioEngine engine_;
    AudioStatus audio_;
    CaptureRateStats captureRates_;
    bool microphoneExclusive_ = false;
    Settings settings_;
    WindowPalette palette_ = windowPalette(ScopeTheme{});
    TriggerDetector detector_;
    SignalWindow latest_, frozen_, frozenLive_, display_;
    const SignalWindow* viewportSamples_ = nullptr;
    Spectrum fft_;
    std::array<Measurements,2> measurements_;
    std::future<Spectrum> pendingFFT_;
    std::future<std::array<Measurements,2>> pendingMeasure_;
    std::array<std::vector<double>,2> averaged_, peakHeld_;
    std::uint64_t analysisRevision_ = 0, pendingFftRevision_ = 0, pendingMeasureRevision_ = 0;
    std::optional<std::uint64_t> triggerFrame_;
    TriggerState triggerState_ = TriggerState::Rolling;
    bool frozenDisplay_ = false, dirty_ = true;
    double panFrames_ = 0, visibleStart_ = 0;
    std::optional<double> triggerViewOffset_;
    std::optional<double> pausedViewStart_;
    std::size_t viewFrames_ = 2;
    bool timeSpanInsufficient_ = false;
    std::uint64_t measureEnd_ = 0, measureEpoch_ = 0;
    std::uint64_t fftEnd_ = 0, fftEpoch_ = 0, previousEpoch_ = 0;
    std::chrono::steady_clock::time_point lastMeasure_{}, lastFFT_{}, lastOverview_{};
    std::chrono::steady_clock::time_point refreshPeriodStart_{};
    unsigned graphPaintCount_ = 0, refreshUiCount_ = 0, refreshInputCount_ = 0;
    std::chrono::steady_clock::duration graphEndDrawTime_{};
    std::optional<std::pair<std::uint64_t, std::uint64_t>> refreshInputPosition_;
    std::wstring refreshLabel_, refreshDiagnostics_;
    HANDLE refreshTimer_ = nullptr, refreshChanged_ = nullptr;
    std::thread refreshWorker_;
    std::atomic<std::int64_t> refreshPeriodNs_{0};
    std::atomic_bool refreshPosted_{false};
    std::atomic_uint refreshWakeCount_{0};
    bool refreshHighResolution_ = false, refreshUseWindowTimer_ = false;
    std::vector<OverviewBucket> overview_;
    double loopA_ = 0, loopB_ = 0;
    bool hasLoopA_ = false, hasLoopB_ = false, loopEnabled_ = false;
    int mappedChannels_ = -1, mapFirst_ = -1, mapSecond_ = -1;
    std::wstring notice_, fileLabel_, sourceLabel_, timelineLabel_, statusLabel_, settingsPath_;
    std::chrono::steady_clock::time_point noticeUntil_{};

    ScopeView view_;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    GraphHit drag_{};
    int dragStartX_ = 0;
    double dragStartFrame_ = 0;
    bool graphDragging_ = false, timelineDragging_ = false;
    double timelineTarget_ = 0;
};

} // namespace scope
