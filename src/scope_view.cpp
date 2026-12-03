#include "scope_view.hpp"

#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <initializer_list>
#include <string_view>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace scope {
namespace {

using Microsoft::WRL::ComPtr;

UINT Mix(UINT from, UINT to, double amount) {
    UINT result = 0;
    for (const int shift : {0, 8, 16}) {
        const auto a = static_cast<double>((from >> shift) & 0xffu);
        const auto b = static_cast<double>((to >> shift) & 0xffu);
        result |= static_cast<UINT>(std::lround(a + (b - a) * amount)) << shift;
    }
    return result;
}

double Luminance(UINT rgb) {
    const auto linear = [rgb](int shift) {
        const double component = static_cast<double>((rgb >> shift) & 0xffu) / 255.0;
        return component <= 0.04045 ? component / 12.92 : std::pow((component + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(16) + 0.7152 * linear(8) + 0.0722 * linear(0);
}

double Contrast(double first, double second) {
    return (std::max(first, second) + 0.05) / (std::min(first, second) + 0.05);
}

UINT ReadableInk(UINT surface) {
    constexpr UINT light = 0xe9f2f6;
    constexpr UINT dark = 0x13242d;
    const double base = Luminance(surface);
    const double lightContrast = Contrast(base, Luminance(light));
    const double darkContrast = Contrast(base, Luminance(dark));
    if (lightContrast >= 4.5 || darkContrast >= 4.5) return lightContrast >= darkContrast ? light : dark;
    return Contrast(base, 1.0) >= Contrast(base, 0.0) ? 0xffffff : 0x000000;
}

UINT ReadableAccent(UINT color, UINT surface, UINT ink) {
    const double base = Luminance(surface);
    if (Contrast(Luminance(color), base) >= 4.5) return color;
    for (unsigned step = 1; step < 8; ++step) {
        const UINT candidate = Mix(color, ink, step / 8.0);
        if (Contrast(Luminance(candidate), base) >= 4.5) return candidate;
    }
    return ink;
}

struct PaintColors {
    explicit PaintColors(const ScopeTheme& theme)
        : background(theme.background), plot(theme.plot), grid(theme.grid), trigger(theme.trigger), cursor(theme.cursor),
          xy(theme.xy), channels{theme.channel1, theme.channel2}, backdrop(Mix(background, plot, 0.75)),
          title(ReadableInk(background)), plotInk(ReadableInk(plot)),
          label(ReadableAccent(Mix(background, title, 0.61), background, title)),
          plotLabel(ReadableAccent(Mix(plot, plotInk, 0.61), plot, plotInk)),
          border(Mix(background, title, 0.15)), plotBorder(Mix(plot, plotInk, 0.17)),
          centerGrid(Mix(grid, plotInk, 0.16)),
          axes{ReadableAccent(channels[0], background, title), ReadableAccent(channels[1], background, title)},
          triggerInk(ReadableInk(trigger)), cursorInk(ReadableInk(cursor)) {}

    UINT background, plot, grid, trigger, cursor, xy;
    std::array<UINT, 2> channels;
    UINT backdrop, title, plotInk, label, plotLabel, border, plotBorder, centerGrid;
    std::array<UINT, 2> axes;
    UINT triggerInk, cursorInk;
};

float Width(D2D1_RECT_F r) { return r.right - r.left; }
float Height(D2D1_RECT_F r) { return r.bottom - r.top; }
bool HasArea(D2D1_RECT_F r) { return Width(r) > 0 && Height(r) > 0; }
bool Contains(D2D1_RECT_F r, float x, float y) {
    return HasArea(r) && x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

float Unit(float value) { return std::clamp(value, 0.0f, 1.0f); }
float PerDivision(const ViewChannel& channel) { return std::max(0.001f, channel.fullScalePerDiv); }
float DisplayValue(float sample, const ViewChannel& channel) {
    return (channel.inverted ? -sample : sample) + channel.offset;
}

float AmplitudeY(float sample, D2D1_RECT_F plot, const ViewChannel& channel, int divisions) {
    return (plot.top + plot.bottom) * 0.5f - DisplayValue(sample, channel) * Height(plot) / (divisions * PerDivision(channel));
}

float AmplitudeAt(float y, D2D1_RECT_F plot, const ViewChannel& channel, int divisions) {
    const float displayed = ((plot.top + plot.bottom) * 0.5f - y) * divisions * PerDivision(channel) / Height(plot);
    return (displayed - channel.offset) * (channel.inverted ? -1.0f : 1.0f);
}

D2D1_RECT_F ChannelBand(D2D1_RECT_F plot, bool stacked, int channel) {
    if (stacked) {
        const float middle = (plot.top + plot.bottom) * 0.5f;
        if (channel == 0) plot.bottom = middle;
        else plot.top = middle;
    }
    return plot;
}

D2D1_RECT_F FrameRect(float left, float top, float right, float bottom) {
    return D2D1::RectF(left, top, right, bottom);
}

D2D1_RECT_F CartesianPlot(D2D1_RECT_F card) {
    const float side = Width(card) < 230.0f ? 40.0f : 54.0f;
    const float bottom = Height(card) < 155.0f ? 24.0f : 32.0f;
    return FrameRect(card.left + side, card.top + 47.0f, card.right - side, card.bottom - bottom);
}

std::wstring Number(double value, int places = 3) {
    if (!std::isfinite(value)) return L"—";
    if (std::abs(value) < 0.5 * std::pow(10.0, -places)) value = 0.0;
    wchar_t buffer[48]{};
    swprintf_s(buffer, L"%.*f", places, value);
    std::wstring text(buffer);
    if (places > 0) {
        while (!text.empty() && text.back() == L'0') text.pop_back();
        if (!text.empty() && text.back() == L'.') text.pop_back();
    }
    return text;
}

std::wstring Hertz(double value) {
    return value >= 1000.0 ? Number(value / 1000.0, 2) + L" k" : Number(value, 1);
}

struct Painter {
    ID2D1RenderTarget* target;
    ID2D1Factory* factory;
    ID2D1SolidColorBrush* brush;
    IDWriteTextFormat* title;
    IDWriteTextFormat* label;
    IDWriteTextFormat* number;
    ID2D1StrokeStyle* dashed;
    ID2D1StrokeStyle* roundedTrace;
    const PaintColors& colors;

    ID2D1SolidColorBrush* Color(UINT rgb, float opacity = 1.0f) const {
        brush->SetColor(D2D1::ColorF(rgb, opacity));
        return brush;
    }

    void Text(std::wstring_view text, D2D1_RECT_F box, UINT rgb, IDWriteTextFormat* format,
              DWRITE_TEXT_ALIGNMENT alignment = DWRITE_TEXT_ALIGNMENT_LEADING) const {
        if (text.empty() || !HasArea(box)) return;
        format->SetTextAlignment(alignment);
        target->DrawText(text.data(), static_cast<UINT32>(text.size()), format, box, Color(rgb),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    void Line(float x1, float y1, float x2, float y2, UINT rgb, float thickness = 1.0f,
              float opacity = 1.0f, ID2D1StrokeStyle* style = nullptr) const {
        target->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), Color(rgb, opacity), thickness, style);
    }

    void Fill(D2D1_RECT_F rect, UINT rgb, float opacity = 1.0f) const {
        target->FillRectangle(rect, Color(rgb, opacity));
    }

    void Card(D2D1_RECT_F card, D2D1_RECT_F plot, std::wstring_view heading) const {
        const auto rounded = D2D1::RoundedRect(card, 12.0f, 12.0f);
        target->FillRoundedRectangle(rounded, Color(colors.background));
        target->DrawRoundedRectangle(rounded, Color(colors.border));
        Fill(plot, colors.plot);
        Text(heading, FrameRect(card.left + 15, card.top + 5, card.right - 14, card.top + 36), colors.title, title);
    }

    void Trace(const std::vector<D2D1_POINT_2F>& points, UINT rgb, float width = 1.45f,
               float opacity = 1.0f, bool glow = true) const {
        if (points.empty()) return;
        if (points.size() == 1) {
            target->FillEllipse(D2D1::Ellipse(points.front(), width, width), Color(rgb, opacity));
            return;
        }
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
        sink->BeginFigure(points.front(), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLines(points.data() + 1, static_cast<UINT32>(points.size() - 1));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (FAILED(sink->Close())) return;
        if (glow) target->DrawGeometry(path.Get(), Color(rgb, opacity * 0.13f), width + 3.8f, roundedTrace);
        target->DrawGeometry(path.Get(), Color(rgb, opacity), width, roundedTrace);
    }

    void Marker(float x, float y, UINT rgb, UINT ink, std::wstring_view text) const {
        const auto rect = FrameRect(x - 9, y, x + 9, y + 17);
        target->FillRoundedRectangle(D2D1::RoundedRect(rect, 3, 3), Color(rgb));
        Text(text, rect, ink, number, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
};

float FrameX(double frame, D2D1_RECT_F plot, double first, double span) {
    return plot.left + static_cast<float>((frame - first) / span * Width(plot));
}

struct VisibleSamples {
    std::size_t begin = 0;
    std::size_t end = 0;
};

VisibleSamples SampleBounds(const SignalWindow& signal, double first, double span) {
    const double local = first - static_cast<double>(signal.firstFrame);
    const double size = static_cast<double>(signal.frames.size());
    return {
        static_cast<std::size_t>(std::clamp(std::floor(local), 0.0, size)),
        static_cast<std::size_t>(std::clamp(std::ceil(local + span) + 1.0, 0.0, size))
    };
}

float Sample(const SignalWindow& signal, std::size_t index, int channel) {
    const SampleFrame& sample = signal.frames[index];
    const float value = channel == 0 ? sample.ch1 : sample.ch2;
    return std::isfinite(value) ? value : 0.0f;
}

void DrawTimeTrace(const Painter& p, const SignalWindow& signal, const ViewChannel& scale, int channel,
                   D2D1_RECT_F plot, double first, double span, int divisions) {
    const VisibleSamples range = SampleBounds(signal, first, span);
    if (range.begin >= range.end) return;
    const double firstInSignal = first - static_cast<double>(signal.firstFrame);
    float dpiX = 96.0f, dpiY = 96.0f;
    p.target->GetDpi(&dpiX, &dpiY);
    const double plotPixels = Width(plot) * dpiX / 96.0;
    const auto color = p.colors.channels[channel];
    std::vector<D2D1_POINT_2F> points;
    const auto append = [&](std::size_t index) {
        const float x = FrameX(static_cast<double>(index), plot, firstInSignal, span);
        points.push_back(D2D1::Point2F(x, AmplitudeY(Sample(signal, index, channel), plot, scale, divisions)));
    };
    if (span <= plotPixels * 2.0) {
        points.reserve(range.end - range.begin);
        for (std::size_t index = range.begin; index < range.end; ++index) append(index);
        p.Trace(points, color, 1.45f, 1.0f, false);
        if (span * 4.0 < plotPixels && span < 500.0) {
            for (const auto point : points) {
                p.target->FillEllipse(D2D1::Ellipse(point, 1.55f, 1.55f), p.Color(color));
            }
        }
        return;
    }

    // Preserve each pixel column's endpoints and extrema in sample order.
    const double pixelsPerFrame = plotPixels / span;
    const auto columnAt = [&](std::size_t index) {
        return std::floor((static_cast<double>(index) - firstInSignal) * pixelsPerFrame);
    };
    points.reserve(std::min(range.end - range.begin, 4 * (static_cast<std::size_t>(std::ceil(plotPixels)) + 2)));
    for (std::size_t index = range.begin; index < range.end;) {
        const auto start = index;
        const auto column = columnAt(index);
        std::size_t lowIndex = index, highIndex = index;
        float low = Sample(signal, index, channel);
        float high = low;
        for (++index; index < range.end && columnAt(index) == column; ++index) {
            const float value = Sample(signal, index, channel);
            if (value < low) {
                low = value;
                lowIndex = index;
            }
            if (value > high) {
                high = value;
                highIndex = index;
            }
        }
        const auto firstExtremum = std::min(lowIndex, highIndex);
        const auto lastExtremum = std::max(lowIndex, highIndex);
        append(start);
        if (firstExtremum > start) append(firstExtremum);
        if (lastExtremum > firstExtremum) append(lastExtremum);
        if (index - 1 > lastExtremum) append(index - 1);
    }
    p.Trace(points, color, 1.45f, 1.0f, false);
}

void DrawTimeAxis(const Painter& p, D2D1_RECT_F plot, double startSeconds, double spanSeconds, int divisions) {
    double factor = 1000.0;
    const wchar_t* unit = L"ms";
    if (spanSeconds >= 1.0) {
        factor = 1.0;
        unit = L"s";
    } else if (spanSeconds < 0.001) {
        factor = 1000000.0;
        unit = L"µs";
    }

    const int labelStep = std::max(1, static_cast<int>(std::ceil(divisions * 54.0f / Width(plot))));
    for (int div = 0; div <= divisions; ++div) {
        const float x = plot.left + Width(plot) * div / divisions;
        if (div != 0 && div != divisions) p.Line(x, plot.top, x, plot.bottom, div * 2 == divisions ? p.colors.centerGrid : p.colors.grid);
        if (div % labelStep == 0) {
            const auto text = Number((startSeconds + spanSeconds * div / divisions) * factor, 3);
            p.Text(text, FrameRect(x - 25, plot.bottom + 4, x + 25, plot.bottom + 23),
                   p.colors.label, p.number, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
    p.Text(unit, FrameRect(plot.right + 22, plot.bottom + 4, plot.right + 50, plot.bottom + 23), p.colors.label, p.number);
}

void DrawAmplitudeAxis(const Painter& p, D2D1_RECT_F lane, const ViewChannel& channel, int index,
                       bool right, bool grid, int divisions, int skipDivision = -1) {
    const UINT labelColor = index >= 0 ? p.colors.axes[index] : p.colors.label;
    const int labelStep = std::max(1, static_cast<int>(std::ceil(divisions * 28.0f / Height(lane))));
    for (int div = 0; div <= divisions; ++div) {
        const float y = lane.top + Height(lane) * div / divisions;
        if (grid && div > 0 && div < divisions) {
            p.Line(lane.left, y, lane.right, y, div * 2 == divisions ? p.colors.centerGrid : p.colors.grid);
        }
        if (div % labelStep != 0 || div == skipDivision || index < 0) continue;
        const auto text = Number(AmplitudeAt(y, lane, channel, divisions), 3);
        const auto box = right ? FrameRect(lane.right + 7, y - 10, lane.right + 49, y + 10)
                               : FrameRect(lane.left - 49, y - 10, lane.left - 7, y + 10);
        p.Text(text, box, labelColor, p.number, right ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    if (index < 0) return;
    const float zeroY = AmplitudeY(0.0f, lane, channel, divisions);
    if (zeroY > lane.top && zeroY < lane.bottom) {
        const float x = right ? lane.right : lane.left;
        p.Line(x - 3, zeroY, x + 3, zeroY, labelColor, 2.0f);
    }
}

double FrequencyFraction(double hz, double low, double high, bool log) {
    return log ? std::log(std::max(hz, low) / low) / std::log(high / low) : (hz - low) / (high - low);
}

double FrequencyAt(double fraction, double low, double high, bool log) {
    return log ? low * std::pow(high / low, fraction) : low + (high - low) * fraction;
}

double SpectrumValue(double db, bool linear) {
    return linear ? (db <= -300.0 ? 0.0 : std::pow(10.0, db / 20.0)) : db;
}

void DrawSpectrumAxis(const Painter& p, D2D1_RECT_F plot, double lowHz, double highHz, bool log,
                      double low, double high, bool linear, int horizontal, int vertical) {
    const int verticalLabels = std::max(1, static_cast<int>(std::ceil(vertical * 25.0f / Height(plot))));
    for (int index = 0; index <= vertical; ++index) {
        const double fraction = static_cast<double>(index) / vertical;
        const auto y = plot.bottom - static_cast<float>(fraction) * Height(plot);
        if (index > 0 && index < vertical) p.Line(plot.left, y, plot.right, y, p.colors.grid);
        if (index % verticalLabels == 0) {
            p.Text(Number(low + (high - low) * fraction, linear ? 4 : 1),
                   FrameRect(plot.left - 48, y - 10, plot.left - 7, y + 10), p.colors.label, p.number,
                   DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }
    const int horizontalLabels = std::max(1, static_cast<int>(std::ceil(horizontal * 56.0f / Width(plot))));
    for (int index = 0; index <= horizontal; ++index) {
        const double fraction = static_cast<double>(index) / horizontal;
        const auto x = plot.left + static_cast<float>(fraction) * Width(plot);
        if (index > 0 && index < horizontal) p.Line(x, plot.top, x, plot.bottom, p.colors.grid);
        if (index % horizontalLabels == 0) {
            p.Text(Hertz(FrequencyAt(fraction, lowHz, highHz, log)),
                   FrameRect(x - 26, plot.bottom + 4, x + 26, plot.bottom + 23),
                   p.colors.label, p.number, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
    p.Text(L"Hz", FrameRect(plot.right + 17, plot.bottom + 4, plot.right + 49, plot.bottom + 23), p.colors.label, p.number);
}

void DrawSpectrumTrace(const Painter& p, const ViewSpectrum& spectrum, D2D1_RECT_F plot, int channel,
                       double lowHz, double highHz, bool log, double lowDb, double highDb, bool linear) {
    if (!spectrum.decibels || spectrum.decibels->empty() || !(spectrum.binHz > 0.0)) return;
    const auto& bins = *spectrum.decibels;
    const auto first = static_cast<std::size_t>(std::clamp(std::floor(lowHz / spectrum.binHz), log ? 1.0 : 0.0,
                                                               static_cast<double>(bins.size())));
    const auto last = static_cast<std::size_t>(std::clamp(std::ceil(highHz / spectrum.binHz) + 1.0, 0.0,
                                                              static_cast<double>(bins.size())));
    const auto xAt = [&](double frequency) {
        return plot.left + static_cast<float>(FrequencyFraction(frequency, lowHz, highHz, log)) * Width(plot);
    };
    const auto yAt = [&](double db) {
        const double value = std::isfinite(db) ? SpectrumValue(db, linear) : lowDb;
        const double ratio = (value - lowDb) / (highDb - lowDb);
        return plot.bottom - static_cast<float>(std::clamp(ratio, 0.0, 1.02)) * Height(plot);
    };
    std::vector<D2D1_POINT_2F> points;
    points.reserve(static_cast<std::size_t>(Width(plot)) + 4);
    for (std::size_t i = first; i < last;) {
        std::size_t peak = i;
        const int bucket = static_cast<int>(std::floor(xAt(i * spectrum.binHz) - plot.left));
        ++i;
        while (i < last && static_cast<int>(std::floor(xAt(i * spectrum.binHz) - plot.left)) == bucket) {
            if (bins[i] > bins[peak] || !std::isfinite(bins[peak])) peak = i;
            ++i;
        }
        const double db = bins[peak];
        points.push_back(D2D1::Point2F(xAt(peak * spectrum.binHz), yAt(db)));
    }
    p.Trace(points, p.colors.channels[channel], 1.5f);
    if (spectrum.peakHz >= lowHz && spectrum.peakHz <= highHz && SpectrumValue(spectrum.peakDb, linear) > lowDb) {
        const auto marker = D2D1::Point2F(xAt(spectrum.peakHz), yAt(spectrum.peakDb));
        p.target->FillEllipse(D2D1::Ellipse(marker, 3.2f, 3.2f), p.Color(p.colors.channels[channel]));
        p.target->DrawEllipse(D2D1::Ellipse(marker, 5.25f, 5.25f), p.Color(p.colors.channels[channel], 0.35f));
    }
}

void DrawSpectrumCursors(const Painter& p, const ViewFrame& frame, D2D1_RECT_F plot, const std::array<float, 2>& cursors,
                         double low, double high, bool log) {
    int selected = -1;
    for (int channel = 0; channel < 2; ++channel) {
        const ViewSpectrum& spectrum = frame.spectrum[channel];
        if (frame.spectrumVisible[channel] && spectrum.decibels && !spectrum.decibels->empty() && spectrum.binHz > 0) {
            selected = channel;
            break;
        }
    }
    std::array<std::wstring, 2> readouts;
    for (std::size_t i = 0; i < cursors.size(); ++i) {
        const float x = plot.left + cursors[i] * Width(plot);
        const auto* label = i == 0 ? L"A" : L"B";
        p.Line(x, plot.top, x, plot.bottom, p.colors.cursor, 1.0f, 0.9f, p.dashed);
        p.Marker(x, plot.top - 14, p.colors.cursor, p.colors.cursorInk, label);
        if (selected < 0) continue;
        const double requested = FrequencyAt(cursors[i], low, high, log);
        const ViewSpectrum& spectrum = frame.spectrum[selected];
        const auto& bins = *spectrum.decibels;
        const double bin = std::round(requested / spectrum.binHz);
        if (bin < 0 || bin >= static_cast<double>(bins.size())) continue;
        const double hz = bin * spectrum.binHz;
        const auto hzText = hz >= 1000.0 ? Number(hz / 1000.0, 2) + L" kHz" : Number(hz, 1) + L" Hz";
        readouts[i] = std::wstring(label) + L"   " + hzText + L"   " + Number(SpectrumValue(bins[static_cast<std::size_t>(bin)], frame.spectrumLinear), frame.spectrumLinear ? 4 : 1) +
                      (frame.spectrumLinear ? L" FS" : L" dBFS");
    }
    if (selected >= 0 && Width(plot) >= 178 && Height(plot) >= 100 && (!readouts[0].empty() || !readouts[1].empty())) {
        const auto box = FrameRect(plot.right - 169, plot.top + 9, plot.right - 8, plot.top + 50);
        p.Fill(box, p.colors.background, 0.96f);
        p.target->DrawRectangle(box, p.Color(p.colors.border));
        p.Line(box.left, box.top, box.left, box.bottom, p.colors.axes[selected], 2.0f);
        for (std::size_t i = 0; i < readouts.size(); ++i) {
            const float top = box.top + 3 + static_cast<float>(i) * 17;
            p.Text(readouts[i], FrameRect(box.left + 8, top, box.right - 3, top + 17), p.colors.title, p.number);
        }
    }
}

void DrawXy(const Painter& p, const ViewFrame& frame, D2D1_RECT_F plot, double first, double span) {
    const int horizontal = frame.xySwap ? 1 : 0;
    const int vertical = 1 - horizontal;
    const float xMiddle = (plot.left + plot.right) * 0.5f;
    const float yMiddle = (plot.top + plot.bottom) * 0.5f;
    const float range = 1.0f / std::clamp(frame.xyScale, 0.01f, 100.0f);
    const int horizontalDivisions = std::clamp(frame.timeDivisions, 2, 24);
    const int verticalDivisions = std::clamp(frame.amplitudeDivisions, 2, 24);
    const int horizontalLabelStep = std::max(1, static_cast<int>(std::ceil(horizontalDivisions * 50.0f / Width(plot))));
    const int verticalLabelStep = std::max(1, static_cast<int>(std::ceil(verticalDivisions * 25.0f / Height(plot))));
    for (int step = 0; step <= horizontalDivisions; ++step) {
        const float part = static_cast<float>(step) / horizontalDivisions;
        const float x = plot.left + Width(plot) * part;
        if (step > 0 && step < horizontalDivisions)
            p.Line(x, plot.top, x, plot.bottom, step * 2 == horizontalDivisions ? p.colors.centerGrid : p.colors.grid);
        if (step % horizontalLabelStep == 0) {
            p.Text(Number((2.0 * part - 1.0) * range, 3), FrameRect(x - 26, plot.bottom + 4, x + 26, plot.bottom + 23),
                   p.colors.axes[horizontal], p.number, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
    for (int step = 0; step <= verticalDivisions; ++step) {
        const float part = static_cast<float>(step) / verticalDivisions;
        const float y = plot.top + Height(plot) * part;
        if (step > 0 && step < verticalDivisions)
            p.Line(plot.left, y, plot.right, y, step * 2 == verticalDivisions ? p.colors.centerGrid : p.colors.grid);
        if (step % verticalLabelStep == 0) {
            p.Text(Number((1.0 - 2.0 * part) * range, 3), FrameRect(plot.left - 48, y - 10, plot.left - 7, y + 10),
                   p.colors.axes[vertical], p.number, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }

    p.Text(frame.xySwap ? L"Y · CH1  FS" : L"Y · CH2  FS",
           FrameRect(plot.left, plot.top - 22, plot.right, plot.top - 2), p.colors.axes[vertical], p.label);
    p.Text(frame.xySwap ? L"X · CH2  FS" : L"X · CH1  FS",
           FrameRect(plot.right + 10, plot.bottom + 4, plot.right + 78, plot.bottom + 23),
           p.colors.axes[horizontal], p.label);

    if (!frame.signal || frame.signal->channels < 2) {
        const wchar_t* message = frame.signal && frame.signal->channels == 1 ? L"XY 需要同一音源的两个通道" : L"等待双通道信号";
        p.Text(message, plot, p.colors.plotLabel, p.label, DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }
    const SignalWindow& signal = *frame.signal;
    const auto shown = SampleBounds(signal, first, span);
    if (shown.begin >= shown.end) return;
    const std::size_t limit = std::clamp<std::size_t>(frame.xyMaxPoints, 16, 32768);
    const std::size_t faded = static_cast<std::size_t>(std::max(16.0f, std::ceil(limit * Unit(frame.xyTrail))));
    const auto count = std::min(shown.end - shown.begin, std::min(limit, faded));
    const std::size_t begin = shown.end - count;
    const float factor = Width(plot) / (2.0f * range);
    const float xFactor = frame.xyInverted[0] ? -factor : factor;
    const float yFactor = frame.xyInverted[1] ? -factor : factor;

    p.target->PushAxisAlignedClip(plot, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (std::size_t band = 0; band < 4; ++band) {
        const auto from = begin + count * band / 4;
        const auto until = std::min(shown.end, begin + count * (band + 1) / 4 + 1);
        const float opacity = 0.24f + 0.23f * static_cast<float>(band);
        std::vector<D2D1_POINT_2F> points;
        if (!frame.xyDots) points.reserve(until - from);
        for (std::size_t i = from; i < until; ++i) {
            const float x = xMiddle + Sample(signal, i, horizontal) * xFactor;
            const float y = yMiddle - Sample(signal, i, vertical) * yFactor;
            const auto point = D2D1::Point2F(x, y);
            if (frame.xyDots) {
                p.target->FillEllipse(D2D1::Ellipse(point, 1.1f, 1.1f), p.Color(p.colors.xy, opacity));
            } else {
                points.push_back(point);
            }
        }
        if (!frame.xyDots) p.Trace(points, p.colors.xy, 1.35f, opacity, band == 3);
    }
    p.target->PopAxisAlignedClip();
}

void PlotOutline(const Painter& p, D2D1_RECT_F plot) {
    p.target->DrawRectangle(plot, p.Color(p.colors.plotBorder));
}

void Annotate(const Painter& p, D2D1_RECT_F card, std::wstring_view note) {
    if (Width(card) < 278) return;
    p.Text(note, FrameRect(card.left + 119, card.top + 6, card.right - 14, card.top + 34),
           p.colors.label, p.label, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

}  // namespace

ScopeTheme themePreset(ThemePreset preset) noexcept {
    switch (preset) {
    case ThemePreset::Phosphor:
        return {0x12241d, 0x09150f, 0x294b36, 0x80fc8c, 0xedda79, 0xff846f, 0x82d2e7, 0x9df9ad};
    case ThemePreset::Paper:
        return {0xedf0f4, 0xfcfdfe, 0xd6dee9, 0x08766b, 0xad4d14, 0xb83161, 0x334f9f, 0x5a48a7};
    case ThemePreset::Contrast:
        return {0x0f1319, 0x020305, 0x3e4a57, 0x80ffff, 0xffe347, 0xff879c, 0xc6bdff, 0x95ff9a};
    case ThemePreset::Night:
    default:
        return {};
    }
}

HRESULT ScopeView::PrepareFactories(ID2D1RenderTarget* target, IDWriteFactory* textFactory) {
    if (textFactory_.Get() != textFactory) {
        titleFormat_.Reset();
        labelFormat_.Reset();
        numberFormat_.Reset();
        textFactory_.Reset();
        const auto build = [&](const wchar_t* font, DWRITE_FONT_WEIGHT weight, float size, IDWriteTextFormat** out) {
            return textFactory->CreateTextFormat(font, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                  DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", out);
        };
        HRESULT result = build(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.0f, &titleFormat_);
        if (SUCCEEDED(result)) result = build(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, &labelFormat_);
        if (SUCCEEDED(result)) result = build(L"Consolas", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, &numberFormat_);
        if (FAILED(result)) return result;
        for (IDWriteTextFormat* format : {titleFormat_.Get(), labelFormat_.Get(), numberFormat_.Get()}) {
            format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        textFactory_ = textFactory;
    }

    ComPtr<ID2D1Factory> factory;
    target->GetFactory(&factory);
    if (drawingFactory_.Get() != factory.Get()) {
        dashed_.Reset();
        roundedTrace_.Reset();
        drawingFactory_ = factory;
        const auto options = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_DASH, 0.0f);
        factory->CreateStrokeStyle(options, nullptr, 0, &dashed_);
        const auto traceOptions = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_ROUND, 1.0f, D2D1_DASH_STYLE_SOLID, 0.0f);
        factory->CreateStrokeStyle(traceOptions, nullptr, 0, &roundedTrace_);
    }
    return S_OK;
}

HRESULT ScopeView::Draw(ID2D1RenderTarget* target, IDWriteFactory* textFactory, D2D1_RECT_F bounds, const ViewFrame& frame) {
    timePlot_ = spectrumPlot_ = xyPlot_ = triggerBand_ = {};
    triggerY_ = std::numeric_limits<float>::quiet_NaN();
    timeCursorsVisible_ = false;
    amplitudeCursorsVisible_ = false;
    amplitudeCursorPositions_ = {Unit(frame.amplitudeCursorA), Unit(frame.amplitudeCursorB)};
    amplitudeDivisions_ = std::clamp(frame.amplitudeDivisions, 2, 24);
    const int timeDivisions = std::clamp(frame.timeDivisions, 2, 24);
    spectrumCursorsVisible_ = false;
    timeCursors_ = {Unit(frame.cursorA), Unit(frame.cursorB)};
    spectrumCursors_ = {Unit(frame.spectrumCursorA), Unit(frame.spectrumCursorB)};
    if (!target || !textFactory) return E_POINTER;
    if (Width(bounds) < 150 || Height(bounds) < 130) return S_FALSE;
    const HRESULT prepared = PrepareFactories(target, textFactory);
    if (FAILED(prepared)) return prepared;
    ComPtr<ID2D1SolidColorBrush> brush;
    const PaintColors colors(frame.theme);
    const HRESULT brushResult = target->CreateSolidColorBrush(D2D1::ColorF(colors.label), &brush);
    if (FAILED(brushResult)) return brushResult;
    const Painter p{target, drawingFactory_.Get(), brush.Get(), titleFormat_.Get(), labelFormat_.Get(),
                    numberFormat_.Get(), dashed_.Get(), roundedTrace_.Get(), colors};
    p.Fill(bounds, colors.backdrop);

    sampleRate_ = frame.signal && frame.signal->sampleRate > 0 ? frame.signal->sampleRate : 48000.0;
    firstFrame_ = std::isfinite(frame.firstVisibleFrame) ? frame.firstVisibleFrame
                 : frame.signal ? static_cast<double>(frame.signal->firstFrame) : 0.0;
    const double available = frame.signal ? static_cast<double>(frame.signal->frames.size()) : 0.0;
    frameSpan_ = frame.visibleFrameCount > 0.0 ? frame.visibleFrameCount : std::max(1.0, available - 1.0);
    timeZeroFrame_ = std::isfinite(frame.timeZeroFrame) ? frame.timeZeroFrame : firstFrame_;
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    D2D1_RECT_F timeCard = bounds;
    D2D1_RECT_F spectrumCard = bounds;
    if (frame.mode == ViewMode::Split) {
        if (Width(bounds) >= 670.0f || (Width(bounds) >= 410.0f && Height(bounds) < 320.0f)) {
            const float middle = (bounds.left + bounds.right) * 0.5f;
            timeCard.right = middle - 5;
            spectrumCard.left = middle + 5;
        } else {
            const float middle = (bounds.top + bounds.bottom) * 0.5f;
            timeCard.bottom = middle - 5;
            spectrumCard.top = middle + 5;
        }
    }

    const int count = frame.signal ? std::clamp(frame.signal->channels, 0, 2) : 0;
    if (frame.mode == ViewMode::Time || frame.mode == ViewMode::Split) {
        timePlot_ = CartesianPlot(timeCard);
        if (HasArea(timePlot_)) {
            p.Card(timeCard, timePlot_, L"时域波形");
            Annotate(p, timeCard, frame.timeNote);
            const bool stacked = frame.stacked && count > 1 && frame.channels[0].visible && frame.channels[1].visible;
            const bool left = count > 0 && frame.channels[0].visible;
            const bool right = count > 1 && frame.channels[1].visible;
            const double startTime = (firstFrame_ - timeZeroFrame_) / sampleRate_;
            DrawTimeAxis(p, timePlot_, startTime, frameSpan_ / sampleRate_, timeDivisions);
            if (stacked) {
                DrawAmplitudeAxis(p, ChannelBand(timePlot_, true, 0), frame.channels[0], 0, false, true, amplitudeDivisions_, amplitudeDivisions_);
                DrawAmplitudeAxis(p, ChannelBand(timePlot_, true, 1), frame.channels[1], 1, false, true, amplitudeDivisions_, 0);
                const float mid = (timePlot_.top + timePlot_.bottom) * 0.5f;
                p.Line(timePlot_.left, mid, timePlot_.right, mid, p.colors.border, 1.5f);
            } else {
                DrawAmplitudeAxis(p, timePlot_, frame.channels[left ? 0 : 1], left ? 0 : right ? 1 : -1, false, true, amplitudeDivisions_);
                if (left && right) DrawAmplitudeAxis(p, timePlot_, frame.channels[1], 1, true, false, amplitudeDivisions_);
            }
            p.Text(L"FS", FrameRect(timeCard.left + 8, timePlot_.top - 20, timePlot_.left - 7, timePlot_.top - 2),
                   p.colors.label, p.number, DWRITE_TEXT_ALIGNMENT_TRAILING);

            for (int channel = 0; channel < count; ++channel) {
                if (!frame.channels[channel].visible) continue;
                const auto band = ChannelBand(timePlot_, stacked, channel);
                target->PushAxisAlignedClip(band, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                DrawTimeTrace(p, *frame.signal, frame.channels[channel], channel, band, firstFrame_, frameSpan_, amplitudeDivisions_);
                target->PopAxisAlignedClip();
            }
            if (!frame.signal || frame.signal->frames.empty()) {
                p.Text(L"加载音频或选择麦克风", timePlot_, p.colors.plotLabel, p.label, DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            const int channel = std::clamp(frame.triggerChannel, 0, 1);
            if (frame.showTrigger && channel < count && frame.channels[channel].visible) {
                triggerBand_ = ChannelBand(timePlot_, stacked, channel);
                triggerScale_ = frame.channels[channel];
                triggerY_ = std::clamp(AmplitudeY(frame.triggerLevel, triggerBand_, triggerScale_, amplitudeDivisions_),
                                       triggerBand_.top + 1.0f, triggerBand_.bottom - 1.0f);
                p.Line(timePlot_.left, triggerY_, timePlot_.right, triggerY_, p.colors.trigger, 1.0f, 0.88f, p.dashed);
                p.Marker(timePlot_.right + 11, triggerY_ - 8, p.colors.trigger, p.colors.triggerInk, L"T");
                const float triggerX = FrameX(timeZeroFrame_, timePlot_, firstFrame_, frameSpan_);
                if (triggerX > timePlot_.left + 10 && triggerX < timePlot_.right - 10) {
                    p.Line(triggerX, timePlot_.top, triggerX, timePlot_.bottom, p.colors.trigger, 1.0f, 0.68f, p.dashed);
                    p.Marker(triggerX, timePlot_.top - 14, p.colors.trigger, p.colors.triggerInk, L"T");
                }
            }

            timeCursorsVisible_ = frame.showCursors;
            amplitudeCursorsVisible_ = frame.showAmplitudeCursors;
            const auto drawCursors = [&](const std::array<float, 2>& positions, bool amplitude) {
                for (std::size_t i = 0; i < positions.size(); ++i) {
                    const auto mark = i == 0 ? L"A" : L"B";
                    if (amplitude) {
                        const float y = timePlot_.top + positions[i] * Height(timePlot_);
                        p.Line(timePlot_.left, y, timePlot_.right, y, p.colors.cursor, 1.0f, 0.8f, p.dashed);
                        p.Marker(timePlot_.left + 11, y - 8, p.colors.cursor, p.colors.cursorInk, mark);
                    } else {
                        const float x = timePlot_.left + positions[i] * Width(timePlot_);
                        p.Line(x, timePlot_.top, x, timePlot_.bottom, p.colors.cursor, 1.0f, 0.9f, p.dashed);
                        p.Marker(x, timePlot_.top - 14, p.colors.cursor, p.colors.cursorInk, mark);
                    }
                }
            };
            if (timeCursorsVisible_) drawCursors(timeCursors_, false);
            if (amplitudeCursorsVisible_) drawCursors(amplitudeCursorPositions_, true);
            PlotOutline(p, timePlot_);
        }
    }

    if (frame.mode == ViewMode::Spectrum || frame.mode == ViewMode::Split) {
        spectrumPlot_ = CartesianPlot(spectrumCard);
        if (HasArea(spectrumPlot_)) {
            logarithmicFrequency_ = frame.logarithmicFrequency;
            frequencyMin_ = std::clamp(frame.frequencyMin, logarithmicFrequency_ ? 1.0 : 0.0, 1.0e8);
            if (logarithmicFrequency_ && frame.frequencyMin <= 0.0) frequencyMin_ = 20.0;
            frequencyMax_ = std::clamp(frame.frequencyMax, frequencyMin_ + 1.0, 1.0e8 + 1.0);
            const double dbLow = frame.spectrumLinear ? std::max(0.0, frame.amplitudeMin) : std::clamp(frame.decibelMin, -240.0, 60.0);
            const double dbHigh = frame.spectrumLinear ? std::max(dbLow + 0.0001, frame.amplitudeMax)
                                                        : std::clamp(frame.decibelMax, dbLow + 1.0, 120.0);
            p.Card(spectrumCard, spectrumPlot_, L"FFT 频谱");
            Annotate(p, spectrumCard, frame.spectrumNote);
            DrawSpectrumAxis(p, spectrumPlot_, frequencyMin_, frequencyMax_, logarithmicFrequency_, dbLow, dbHigh,
                             frame.spectrumLinear, timeDivisions, amplitudeDivisions_);
            p.Text(frame.spectrumLinear ? L"FS" : L"dBFS", FrameRect(spectrumCard.left + 3, spectrumPlot_.top - 20, spectrumPlot_.left - 7,
                    spectrumPlot_.top - 2), p.colors.label, p.number, DWRITE_TEXT_ALIGNMENT_TRAILING);
            bool hasData = false;
            target->PushAxisAlignedClip(spectrumPlot_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            for (int channel = 0; channel < 2; ++channel) {
                if (!frame.spectrumVisible[channel] || !frame.spectrum[channel].decibels ||
                    frame.spectrum[channel].decibels->empty()) continue;
                hasData = true;
                DrawSpectrumTrace(p, frame.spectrum[channel], spectrumPlot_, channel, frequencyMin_, frequencyMax_,
                                  logarithmicFrequency_, dbLow, dbHigh, frame.spectrumLinear);
            }
            target->PopAxisAlignedClip();
            if (!hasData) {
                p.Text(L"等待可用的 FFT 样本", spectrumPlot_, p.colors.plotLabel, p.label, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            spectrumCursorsVisible_ = frame.showSpectrumCursors;
            if (spectrumCursorsVisible_) {
                DrawSpectrumCursors(p, frame, spectrumPlot_, spectrumCursors_, frequencyMin_, frequencyMax_, logarithmicFrequency_);
            }
            PlotOutline(p, spectrumPlot_);
        }
    }

    if (frame.mode == ViewMode::XY) {
        const auto layout = FrameRect(bounds.left + 55, bounds.top + 50, bounds.right - 80, bounds.bottom - 34);
        if (HasArea(layout)) {
            const float side = std::min(Width(layout), Height(layout));
            const float left = layout.left + (Width(layout) - side) * 0.5f;
            const float top = layout.top + (Height(layout) - side) * 0.5f;
            xyPlot_ = FrameRect(left, top, left + side, top + side);
            p.Card(bounds, xyPlot_, L"XY 李萨如图");
            DrawXy(p, frame, xyPlot_, firstFrame_, frameSpan_);
            PlotOutline(p, xyPlot_);
        }
    }
    return S_OK;
}

D2D1_RECT_F ScopeView::RegionBounds(GraphRegion region) const {
    switch (region) {
    case GraphRegion::Time: return timePlot_;
    case GraphRegion::Spectrum: return spectrumPlot_;
    case GraphRegion::XY: return xyPlot_;
    default: return {};
    }
}

GraphHit ScopeView::HitTest(float x, float y) const {
    if (HasArea(timePlot_) &&
        Contains(FrameRect(timePlot_.left - 4, timePlot_.top - 15, timePlot_.right + 22, timePlot_.bottom), x, y)) {
        if (std::isfinite(triggerY_) && x >= timePlot_.right - 20.0f && std::abs(y - triggerY_) <= 8.0f) {
            return {GraphRegion::Time, GraphHandle::Trigger};
        }
        float best = 7.0f;
        GraphHandle handle = GraphHandle::None;
        const auto consider = [&](const std::array<float, 2>& positions, bool amplitude) {
            for (std::size_t i = 0; i < positions.size(); ++i) {
                const float axis = amplitude ? y - timePlot_.top : x - timePlot_.left;
                const float length = amplitude ? Height(timePlot_) : Width(timePlot_);
                const float distance = std::abs(axis - length * positions[i]);
                if (distance >= best) continue;
                best = distance;
                if (amplitude) handle = i == 0 ? GraphHandle::AmplitudeCursorA : GraphHandle::AmplitudeCursorB;
                else handle = i == 0 ? GraphHandle::CursorA : GraphHandle::CursorB;
            }
        };
        if (timeCursorsVisible_) consider(timeCursors_, false);
        if (amplitudeCursorsVisible_ && y >= timePlot_.top) consider(amplitudeCursorPositions_, true);
        if (handle != GraphHandle::None) return {GraphRegion::Time, handle};
        if (std::isfinite(triggerY_) && std::abs(y - triggerY_) <= 6.0f) {
            return {GraphRegion::Time, GraphHandle::Trigger};
        }
        if (Contains(timePlot_, x, y)) return {GraphRegion::Time, GraphHandle::None};
    }

    if (HasArea(spectrumPlot_) &&
        Contains(FrameRect(spectrumPlot_.left - 4, spectrumPlot_.top - 15, spectrumPlot_.right + 4, spectrumPlot_.bottom), x, y)) {
        float best = 7.0f;
        GraphHandle handle = GraphHandle::None;
        if (spectrumCursorsVisible_) {
            for (std::size_t i = 0; i < spectrumCursors_.size(); ++i) {
                const float cursorX = spectrumPlot_.left + Width(spectrumPlot_) * spectrumCursors_[i];
                const float distance = std::abs(cursorX - x);
                if (distance < best) {
                    best = distance;
                    handle = i == 0 ? GraphHandle::CursorA : GraphHandle::CursorB;
                }
            }
        }
        if (handle != GraphHandle::None || Contains(spectrumPlot_, x, y)) return {GraphRegion::Spectrum, handle};
    }
    if (Contains(xyPlot_, x, y)) return {GraphRegion::XY, GraphHandle::None};
    return {};
}

float ScopeView::XFraction(GraphRegion region, float x) const {
    const auto plot = RegionBounds(region);
    return HasArea(plot) ? Unit((x - plot.left) / Width(plot)) : 0.0f;
}

float ScopeView::YFraction(GraphRegion region, float y) const {
    const auto plot = RegionBounds(region);
    return HasArea(plot) ? Unit((y - plot.top) / Height(plot)) : 0.0f;
}

float ScopeView::TriggerLevelAtY(float y) const {
    if (!HasArea(triggerBand_)) return 0.0f;
    return AmplitudeAt(y, triggerBand_, triggerScale_, amplitudeDivisions_);
}

double ScopeView::TimeAtX(float x) const {
    const double sample = firstFrame_ + frameSpan_ * XFraction(GraphRegion::Time, x);
    return (sample - timeZeroFrame_) / sampleRate_;
}

double ScopeView::FrequencyAtX(float x) const {
    return FrequencyAt(XFraction(GraphRegion::Spectrum, x), frequencyMin_, frequencyMax_, logarithmicFrequency_);
}

HRESULT ScopeView::SavePng(ID2D1Factory* drawingFactory, IDWriteFactory* textFactory, const wchar_t* filename,
                           UINT width, UINT height, const ViewFrame& frame, float dpi) const {
    if (!drawingFactory || !textFactory || !filename) return E_POINTER;
    if (width == 0 || height == 0 || dpi <= 0.0f) return E_INVALIDARG;
    ComPtr<IWICImagingFactory> factory;
    HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(result)) return result;
    ComPtr<IWICBitmap> bitmap;
    result = factory->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap);
    if (FAILED(result)) return result;
    ComPtr<ID2D1RenderTarget> target;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    result = drawingFactory->CreateWicBitmapRenderTarget(bitmap.Get(), props, &target);
    if (FAILED(result)) return result;

    ScopeView exporter;
    target->BeginDraw();
    target->Clear(D2D1::ColorF(Mix(frame.theme.background, frame.theme.plot, 0.75)));
    result = exporter.Draw(target.Get(), textFactory, FrameRect(1, 1, width * 96.0f / dpi - 1, height * 96.0f / dpi - 1), frame);
    const HRESULT rendered = target->EndDraw();
    if (FAILED(result)) return result;
    if (FAILED(rendered)) return rendered;
    if (result == S_FALSE) return E_INVALIDARG;

    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> image;
    ComPtr<IPropertyBag2> options;
    result = factory->CreateStream(&stream);
    if (SUCCEEDED(result)) result = stream->InitializeFromFilename(filename, GENERIC_WRITE);
    if (SUCCEEDED(result)) result = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(result)) result = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(result)) result = encoder->CreateNewFrame(&image, &options);
    if (SUCCEEDED(result)) result = image->Initialize(options.Get());
    if (SUCCEEDED(result)) result = image->SetSize(width, height);
    if (SUCCEEDED(result)) result = image->SetResolution(dpi, dpi);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(result)) result = image->SetPixelFormat(&format);
    ComPtr<IWICFormatConverter> converter;
    if (SUCCEEDED(result)) result = factory->CreateFormatConverter(&converter);
    if (SUCCEEDED(result)) result = converter->Initialize(bitmap.Get(), format, WICBitmapDitherTypeNone, nullptr,
                                                           0.0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(result)) result = image->WriteSource(converter.Get(), nullptr);
    if (SUCCEEDED(result)) result = image->Commit();
    if (SUCCEEDED(result)) result = encoder->Commit();
    return result;
}

}  // namespace scope
