#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "scope_types.hpp"

namespace scope {

enum class ViewMode { Time, Spectrum, XY, Split };
enum class GraphRegion { None, Time, Spectrum, XY };
enum class GraphHandle { None, Trigger, CursorA, CursorB, AmplitudeCursorA, AmplitudeCursorB };
enum class ThemePreset { Night, Phosphor, Paper, Contrast };

struct ScopeTheme {
    // All values are 0xRRGGBB, independent of Win32 COLORREF byte order.
    std::uint32_t background = 0x101d26;
    std::uint32_t plot = 0x0b161e;
    std::uint32_t grid = 0x1c2d38;
    std::uint32_t channel1 = 0x48dbc4;
    std::uint32_t channel2 = 0xf7b95f;
    std::uint32_t trigger = 0xf4897f;
    std::uint32_t cursor = 0x9bb4ff;
    std::uint32_t xy = 0x48dbc4;
};

ScopeTheme themePreset(ThemePreset preset) noexcept;

struct GraphHit {
    GraphRegion region = GraphRegion::None;
    GraphHandle handle = GraphHandle::None;
};

struct ViewChannel {
    bool visible = true;
    bool inverted = false;
    float fullScalePerDiv = 0.25f;
    float offset = 0.0f;
};

struct ViewSpectrum {
    const std::vector<double>* decibels = nullptr;
    double binHz = 0.0;
    double peakHz = 0.0;
    double peakDb = -120.0;
};

struct ViewFrame {
    ViewMode mode = ViewMode::Time;
    ScopeTheme theme;
    const SignalWindow* signal = nullptr;
    std::array<ViewChannel, 2> channels{};
    bool stacked = false;
    int timeDivisions = 10;
    int amplitudeDivisions = 8;
    double firstVisibleFrame = std::numeric_limits<double>::quiet_NaN();
    double visibleFrameCount = 0.0;
    double timeZeroFrame = std::numeric_limits<double>::quiet_NaN();
    std::array<ViewSpectrum, 2> spectrum{};
    std::array<bool, 2> spectrumVisible{true, true};
    double frequencyMin = 0.0;
    double frequencyMax = 24000.0;
    double decibelMin = -100.0;
    double decibelMax = 0.0;
    double amplitudeMin = 0.0;
    double amplitudeMax = 1.0;
    bool spectrumLinear = false;
    bool logarithmicFrequency = true;
    bool xySwap = false;
    bool xyDots = false;
    std::array<bool, 2> xyInverted{false, false};
    std::size_t xyMaxPoints = 4096;
    float xyScale = 1.0f;
    float xyTrail = 1.0f;
    bool showTrigger = false;
    int triggerChannel = 0;
    float triggerLevel = 0.0f;
    bool showCursors = false;
    bool showAmplitudeCursors = false;
    bool showSpectrumCursors = false;
    float cursorA = 0.25f;
    float cursorB = 0.75f;
    float amplitudeCursorA = 0.25f;
    float amplitudeCursorB = 0.75f;
    float spectrumCursorA = 0.25f;
    float spectrumCursorB = 0.75f;
    std::wstring timeNote;
    std::wstring spectrumNote;
};

class ScopeView {
public:
    // The caller brackets Draw with BeginDraw and EndDraw on its render target.
    HRESULT Draw(ID2D1RenderTarget* target, IDWriteFactory* textFactory, D2D1_RECT_F bounds, const ViewFrame& frame);
    HRESULT SavePng(ID2D1Factory* drawingFactory, IDWriteFactory* textFactory, const wchar_t* filename,
                    UINT width, UINT height, const ViewFrame& frame, float dpi = 96.0f) const;

    GraphHit HitTest(float x, float y) const;
    float XFraction(GraphRegion region, float x) const;
    float YFraction(GraphRegion region, float y) const;
    float TriggerLevelAtY(float y) const;
    double TimeAtX(float x) const;
    double FrequencyAtX(float x) const;

private:
    HRESULT PrepareFactories(ID2D1RenderTarget* target, IDWriteFactory* textFactory);
    D2D1_RECT_F RegionBounds(GraphRegion region) const;

    Microsoft::WRL::ComPtr<IDWriteFactory> textFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> titleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> labelFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> numberFormat_;
    Microsoft::WRL::ComPtr<ID2D1Factory> drawingFactory_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> dashed_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> roundedTrace_;
    D2D1_RECT_F timePlot_{};
    D2D1_RECT_F spectrumPlot_{};
    D2D1_RECT_F xyPlot_{};
    D2D1_RECT_F triggerBand_{};
    ViewChannel triggerScale_{};
    float triggerY_ = std::numeric_limits<float>::quiet_NaN();
    std::array<float, 2> timeCursors_{};
    std::array<float, 2> amplitudeCursorPositions_{};
    std::array<float, 2> spectrumCursors_{};
    bool timeCursorsVisible_ = false;
    bool amplitudeCursorsVisible_ = false;
    bool spectrumCursorsVisible_ = false;
    int amplitudeDivisions_ = 8;
    double firstFrame_ = 0.0;
    double frameSpan_ = 0.0;
    double timeZeroFrame_ = 0.0;
    double sampleRate_ = 48000.0;
    double frequencyMin_ = 0.0;
    double frequencyMax_ = 24000.0;
    bool logarithmicFrequency_ = false;
};

}  // namespace scope
