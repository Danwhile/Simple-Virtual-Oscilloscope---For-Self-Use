#pragma once

#include "scope_view.hpp"

#include <dwmapi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace scope {

struct WindowPalette {
    bool dark = true;
    COLORREF canvas, card, edge, field, hover, text, muted, subtle, accent, accentInk;
    COLORREF active, activeEdge, activeInk, pressed, activePressed, track, trace;
};

inline COLORREF rgbColor(std::uint32_t rgb) {
    return RGB((rgb >> 16) & 255u, (rgb >> 8) & 255u, rgb & 255u);
}

inline COLORREF blendColor(COLORREF base, COLORREF inlay, double amount) {
    const auto mix = [amount](BYTE a, BYTE b) {
        return static_cast<BYTE>(std::lround(a + (b - a) * amount));
    };
    return RGB(mix(GetRValue(base), GetRValue(inlay)), mix(GetGValue(base), GetGValue(inlay)),
               mix(GetBValue(base), GetBValue(inlay)));
}

inline double colorLuminance(COLORREF color) {
    const auto linear = [](BYTE value) {
        const double intensity = value / 255.0;
        return intensity <= 0.04045 ? intensity / 12.92 : std::pow((intensity + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(GetRValue(color)) + 0.7152 * linear(GetGValue(color)) + 0.0722 * linear(GetBValue(color));
}

inline COLORREF readableOn(COLORREF color, COLORREF background, double targetContrast = 4.5) {
    const double backgroundLuminance = colorLuminance(background);
    const auto contrast = [backgroundLuminance](COLORREF ink) {
        const double inkLuminance = colorLuminance(ink);
        return (std::max(inkLuminance, backgroundLuminance) + 0.05) /
               (std::min(inkLuminance, backgroundLuminance) + 0.05);
    };
    if (contrast(color) >= targetContrast) return color;

    const COLORREF black = RGB(0, 0, 0);
    const COLORREF white = RGB(255, 255, 255);
    const COLORREF strong = contrast(black) >= contrast(white) ? black : white;
    double start = 0, end = 1;
    for (int i = 0; i < 9; ++i) {
        const double midpoint = (start + end) / 2;
        if (contrast(blendColor(color, strong, midpoint)) >= targetContrast) end = midpoint;
        else start = midpoint;
    }
    return blendColor(color, strong, end);
}

inline WindowPalette windowPalette(const ScopeTheme& theme) {
    const COLORREF background = rgbColor(theme.background);
    const COLORREF grid = rgbColor(theme.grid);
    const COLORREF primary = rgbColor(theme.channel1);
    const bool dark = colorLuminance(background) < 0.19;
    const COLORREF tone = dark ? RGB(218, 232, 244) : RGB(29, 45, 61);
    const COLORREF body = blendColor(background, tone, dark ? 0.04 : 0.02);
    const COLORREF card = blendColor(body, dark ? grid : RGB(255, 255, 255), dark ? 0.24 : 0.69);
    const COLORREF field = blendColor(card, tone, dark ? 0.06 : 0.035);
    const COLORREF edge = blendColor(card, tone, dark ? 0.17 : 0.24);
    const COLORREF accent = readableOn(primary, card, 3.0);
    const COLORREF accentInk = readableOn(dark ? RGB(13, 26, 30) : RGB(255, 255, 255), accent);
    const COLORREF active = blendColor(card, accent, dark ? 0.20 : 0.14);
    const COLORREF hover = blendColor(field, accent, dark ? 0.14 : 0.12);
    return {dark, body, card, edge, field, hover,
            readableOn(tone, card, 7.0),
            readableOn(blendColor(card, tone, 0.64), card),
            readableOn(blendColor(card, tone, 0.50), card),
            accent, accentInk, active, blendColor(edge, accent, 0.63), readableOn(accent, active),
            blendColor(field, accent, 0.25), blendColor(active, accent, 0.24),
            blendColor(card, tone, 0.18), blendColor(card, accent, 0.68)};
}

inline void setCaptionDark(HWND window, bool dark) {
    const BOOL value = dark ? TRUE : FALSE;
    if (FAILED(DwmSetWindowAttribute(window, 20, &value, sizeof(value)))) {
        DwmSetWindowAttribute(window, 19, &value, sizeof(value));
    }
}

} // namespace scope
