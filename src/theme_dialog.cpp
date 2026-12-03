#include "theme_dialog.hpp"
#include "window_palette.hpp"

#include <commdlg.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <vector>

namespace scope {
namespace {

constexpr int PresetBase = 100;
constexpr int ColorBase = 120;
constexpr int ClientWidth = 500;
constexpr int ClientHeight = 488;

struct PresetEntry {
    ThemePreset preset;
    const wchar_t* title;
};

constexpr std::array Presets{
    PresetEntry{ThemePreset::Night, L"深海"},
    PresetEntry{ThemePreset::Phosphor, L"磷光绿"},
    PresetEntry{ThemePreset::Paper, L"浅色纸面"},
    PresetEntry{ThemePreset::Contrast, L"高对比"},
};

struct ColorEntry {
    std::uint32_t ScopeTheme::* member;
    const wchar_t* title;
};

constexpr std::array Colors{
    ColorEntry{&ScopeTheme::background, L"窗口与图表"},
    ColorEntry{&ScopeTheme::plot, L"绘图区"},
    ColorEntry{&ScopeTheme::grid, L"网格"},
    ColorEntry{&ScopeTheme::channel1, L"CH1 波形"},
    ColorEntry{&ScopeTheme::channel2, L"CH2 波形"},
    ColorEntry{&ScopeTheme::trigger, L"触发线"},
    ColorEntry{&ScopeTheme::cursor, L"测量光标"},
    ColorEntry{&ScopeTheme::xy, L"XY 轨迹"},
};

std::uint32_t themeColor(COLORREF color) {
    return (static_cast<std::uint32_t>(GetRValue(color)) << 16) |
           (static_cast<std::uint32_t>(GetGValue(color)) << 8) |
           static_cast<std::uint32_t>(GetBValue(color));
}

bool sameColors(const ScopeTheme& lhs, const ScopeTheme& rhs) {
    return std::all_of(Colors.begin(), Colors.end(), [&](const ColorEntry& field) {
        return lhs.*field.member == rhs.*field.member;
    });
}

void fill(HDC dc, RECT bounds, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &bounds, brush);
    DeleteObject(brush);
}

void rounded(HDC dc, RECT bounds, int radius, COLORREF fillColor, COLORREF borderColor) {
    HBRUSH brush = CreateSolidBrush(fillColor);
    HPEN pen = CreatePen(PS_SOLID, 1, borderColor);
    HGDIOBJ previousBrush = SelectObject(dc, brush);
    HGDIOBJ previousPen = SelectObject(dc, pen);
    RoundRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom, radius, radius);
    SelectObject(dc, previousBrush);
    SelectObject(dc, previousPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void label(HDC dc, HFONT font, const wchar_t* text, RECT bounds, COLORREF color, UINT alignment = DT_LEFT) {
    HGDIOBJ previous = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, text, -1, &bounds, alignment | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, previous);
}

void line(HDC dc, int x1, int y1, int x2, int y2) {
    MoveToEx(dc, x1, y1, nullptr);
    LineTo(dc, x2, y2);
}

class ThemeDialog {
public:
    ThemeDialog(ScopeTheme initial, const std::function<void(const ScopeTheme&)>& preview)
        : theme_(initial), palette_(windowPalette(initial)), preview_(preview) {
        for (std::size_t i = 0; i < Colors.size(); ++i) custom_[i] = rgbColor(theme_.*Colors[i].member);
        std::fill(custom_.begin() + Colors.size(), custom_.end(), RGB(255, 255, 255));
    }

    ~ThemeDialog() {
        for (HFONT font : {titleFont_, textFont_, smallFont_}) if (font) DeleteObject(font);
    }

    static INT_PTR CALLBACK process(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_INITDIALOG) {
            auto& dialog = *reinterpret_cast<ThemeDialog*>(lp);
            SetWindowLongPtrW(hwnd, DWLP_USER, lp);
            dialog.window_ = hwnd;
            return dialog.initialize();
        }
        auto* dialog = reinterpret_cast<ThemeDialog*>(GetWindowLongPtrW(hwnd, DWLP_USER));
        return dialog ? dialog->handle(message, wp, lp) : FALSE;
    }

    ScopeTheme theme() const { return theme_; }
    bool changed() const { return changed_; }

private:
    INT_PTR initialize() {
        dpi_ = GetDpiForWindow(window_);
        SetWindowTextW(window_, L"画面配色");
        setCaptionDark(window_, palette_.dark);
        for (std::size_t i = 0; i < Presets.size(); ++i)
            button(PresetBase + static_cast<int>(i), Presets[i].title, 20 + static_cast<int>(i) * 117, 78, 108, 32);
        for (std::size_t i = 0; i < Colors.size(); ++i) {
            const int x = 20 + static_cast<int>(i % 2) * 235;
            const int y = 260 + static_cast<int>(i / 2) * 41;
            button(ColorBase + static_cast<int>(i), Colors[i].title, x, y, 225, 33);
        }
        button(IDCANCEL, L"取消", 299, 438, 82, 32);
        button(IDOK, L"应用", 391, 438, 89, 32);
        SendMessageW(window_, DM_SETDEFID, IDOK, 0);
        updateFonts();
        position();
        return TRUE;
    }

    INT_PTR handle(UINT message, WPARAM wp, LPARAM lp) {
        switch (message) {
            case WM_COMMAND: {
                const int id = LOWORD(wp);
                if (id == IDOK || id == IDCANCEL) {
                    EndDialog(window_, id);
                    return TRUE;
                }
                if (HIWORD(wp) != BN_CLICKED) return FALSE;
                if (id >= PresetBase && id < PresetBase + static_cast<int>(Presets.size())) {
                    theme_ = themePreset(Presets[static_cast<std::size_t>(id - PresetBase)].preset);
                    applyPreview();
                    return TRUE;
                }
                if (id >= ColorBase && id < ColorBase + static_cast<int>(Colors.size())) {
                    selectColor(Colors[static_cast<std::size_t>(id - ColorBase)]);
                    return TRUE;
                }
                return FALSE;
            }
            case WM_CLOSE: EndDialog(window_, IDCANCEL); return TRUE;
            case WM_ERASEBKGND: return TRUE;
            case WM_PAINT: paint(); return TRUE;
            case WM_DRAWITEM: return drawButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            case WM_DPICHANGED: {
                dpi_ = HIWORD(wp);
                updateFonts();
                const auto& proposed = *reinterpret_cast<const RECT*>(lp);
                resize(proposed.left, proposed.top);
                for (const auto& item : buttons_) place(item);
                InvalidateRect(window_, nullptr, TRUE);
                return TRUE;
            }
        }
        return FALSE;
    }

    struct ButtonPlacement {
        HWND button;
        int x, y, width, height;
    };

    void button(int id, const wchar_t* text, int x, int y, int width, int height) {
        const auto child = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 0, 0, window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(window_, GWLP_HINSTANCE)), nullptr);
        if (child) buttons_.push_back({child, x, y, width, height});
    }

    int px(int dip) const { return MulDiv(dip, static_cast<int>(dpi_ ? dpi_ : 96), 96); }
    RECT rect(int x, int y, int w, int h) const { return {px(x), px(y), px(x+w), px(y+h)}; }

    RECT outerSize() const {
        RECT bounds = rect(0, 0, ClientWidth, ClientHeight);
        const auto style = static_cast<DWORD>(GetWindowLongPtrW(window_, GWL_STYLE));
        const auto exStyle = static_cast<DWORD>(GetWindowLongPtrW(window_, GWL_EXSTYLE));
        AdjustWindowRectExForDpi(&bounds, style, FALSE, exStyle, dpi_ ? dpi_ : 96);
        return bounds;
    }

    void position() {
        const auto owner = GetWindow(window_, GW_OWNER);
        RECT ownerBounds{};
        GetWindowRect(owner, &ownerBounds);
        const auto size = outerSize();
        const auto width = size.right-size.left;
        const auto height = size.bottom-size.top;
        MONITORINFO monitor{};
        monitor.cbSize = sizeof monitor;
        LONG left = ownerBounds.right-width-px(30);
        LONG top = ownerBounds.top+(ownerBounds.bottom-ownerBounds.top-height)/2;
        if (GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor)) {
            left = std::clamp(left, monitor.rcWork.left, std::max(monitor.rcWork.left, monitor.rcWork.right-width));
            top = std::clamp(top, monitor.rcWork.top, std::max(monitor.rcWork.top, monitor.rcWork.bottom-height));
        }
        resize(left, top);
        for (const auto& item : buttons_) place(item);
    }

    void resize(int x, int y) {
        const auto size = outerSize();
        SetWindowPos(window_, nullptr, x, y, size.right-size.left, size.bottom-size.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void place(const ButtonPlacement& item) {
        const auto area = rect(item.x, item.y, item.width, item.height);
        SetWindowPos(item.button, nullptr, area.left, area.top, area.right-area.left, area.bottom-area.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void updateFonts() {
        const auto replace = [&](HFONT& font, int size, int weight) {
            const HFONT previous = font;
            font = CreateFontW(-px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            if (previous) DeleteObject(previous);
        };
        replace(titleFont_, 23, FW_SEMIBOLD);
        replace(textFont_, 14, FW_SEMIBOLD);
        replace(smallFont_, 12, FW_NORMAL);
        for (const auto& item : buttons_) SendMessageW(item.button, WM_SETFONT, reinterpret_cast<WPARAM>(smallFont_), TRUE);
    }

    void paint() {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window_, &paint);
        if (!dc) return;
        RECT bounds{};
        GetClientRect(window_, &bounds);
        fill(dc, bounds, palette_.canvas);
        label(dc, titleFont_, L"画面配色", rect(20, 13, 288, 35), palette_.text);
        label(dc, textFont_, L"主题预设", rect(20, 49, 200, 24), palette_.text);
        label(dc, textFont_, L"自定义颜色", rect(20, 223, 180, 27), palette_.text);
        label(dc, smallFont_, L"点击颜色按钮设置 RGB", rect(230, 225, 250, 25), palette_.muted, DT_RIGHT);
        drawPreview(dc);
        label(dc, smallFont_, L"图表配色也用于 PNG 导出", rect(20, 441, 277, 27), palette_.muted);
        EndPaint(window_, &paint);
    }

    void drawPreview(HDC dc) const {
        rounded(dc, rect(20, 123, 460, 89), px(12), rgbColor(theme_.background), palette_.edge);
        const RECT plot = rect(30, 133, 440, 69);
        fill(dc, plot, rgbColor(theme_.plot));
        const int width = plot.right-plot.left;
        const int height = plot.bottom-plot.top;
        HPEN grid = CreatePen(PS_SOLID, 1, rgbColor(theme_.grid));
        HGDIOBJ previous = SelectObject(dc, grid);
        for (int n = 0; n <= 10; ++n) {
            const int x = plot.left + n*(width-1)/10;
            line(dc, x, plot.top, x, plot.bottom);
        }
        for (int n = 0; n <= 4; ++n) {
            const int y = plot.top + n*(height-1)/4;
            line(dc, plot.left, y, plot.right, y);
        }
        SelectObject(dc, previous);
        DeleteObject(grid);

        const auto guide = [&](COLORREF color, int x1, int y1, int x2, int y2) {
            HPEN pen = CreatePen(PS_DOT, 1, color);
            HGDIOBJ oldPen = SelectObject(dc, pen);
            SetBkMode(dc, TRANSPARENT);
            line(dc, x1, y1, x2, y2);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        };
        guide(rgbColor(theme_.trigger), plot.left, plot.top + height/2, plot.right, plot.top + height/2);
        guide(rgbColor(theme_.cursor), plot.left + width*7/10, plot.top, plot.left + width*7/10, plot.bottom);

        const auto waveform = [&](COLORREF color, double phase) {
            HPEN pen = CreatePen(PS_SOLID, std::max(1, px(2)), color);
            HGDIOBJ oldPen = SelectObject(dc, pen);
            std::array<POINT, 151> vertices{};
            for (std::size_t i = 0; i < vertices.size(); ++i) {
                const double t = static_cast<double>(i) / static_cast<double>(vertices.size()-1);
                vertices[i] = {plot.left + static_cast<int>(t*(width-1)),
                               plot.top + static_cast<int>((0.5-0.34*std::sin(25.133*t+phase))*height)};
            }
            Polyline(dc, vertices.data(), static_cast<int>(vertices.size()));
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        };
        waveform(rgbColor(theme_.channel1), 0.0);
        waveform(rgbColor(theme_.channel2), 1.57);
    }

    bool drawButton(const DRAWITEMSTRUCT& item) const {
        if (item.CtlType != ODT_BUTTON) return false;
        RECT area = item.rcItem;
        fill(item.hDC, area, palette_.canvas);
        const int id = static_cast<int>(item.CtlID);
        const bool pressed = (item.itemState & ODS_SELECTED) != 0;
        const bool focused = (item.itemState & ODS_FOCUS) != 0;
        if (id >= PresetBase && id < PresetBase + static_cast<int>(Presets.size())) {
            const auto& entry = Presets[static_cast<std::size_t>(id - PresetBase)];
            const auto colors = themePreset(entry.preset);
            const bool selected = sameColors(colors, theme_);
            const auto interior = selected ? (pressed ? palette_.activePressed : palette_.active)
                                           : (pressed ? palette_.pressed : palette_.field);
            const auto border = selected || focused ? palette_.activeEdge : palette_.edge;
            rounded(item.hDC, area, px(8), interior, border);
            const int y = (area.top+area.bottom)/2;
            const RECT marker{area.left+px(9), y-px(5), area.left+px(19), y+px(5)};
            const auto markerColor = rgbColor(colors.channel1);
            rounded(item.hDC, marker, px(7), markerColor, readableOn(markerColor, interior, 2.5));
            area.left += px(26);
            label(item.hDC, smallFont_, entry.title, area, selected ? palette_.activeInk : palette_.text);
            return true;
        }
        if (id >= ColorBase && id < ColorBase + static_cast<int>(Colors.size())) {
            const auto& field = Colors[static_cast<std::size_t>(id - ColorBase)];
            const auto value = theme_.*field.member;
            rounded(item.hDC, area, px(8), pressed ? palette_.pressed : palette_.field,
                    focused ? palette_.activeEdge : palette_.edge);
            RECT swatch = area;
            swatch.left += px(8); swatch.right = swatch.left+px(22);
            swatch.top += px(7); swatch.bottom -= px(7);
            rounded(item.hDC, swatch, px(5), rgbColor(value), palette_.muted);
            RECT title = area;
            title.left += px(39); title.right -= px(90);
            label(item.hDC, smallFont_, field.title, title, palette_.text);
            area.right -= px(10); area.left += px(130);
            wchar_t hex[8]{};
            swprintf_s(hex, L"#%06X", static_cast<unsigned>(value & 0xffffffu));
            label(item.hDC, smallFont_, hex, area, palette_.muted, DT_RIGHT);
            return true;
        }
        if (id != IDOK && id != IDCANCEL) return false;
        const bool accepted = id == IDOK;
        const auto surface = accepted ? (pressed ? palette_.activePressed : palette_.accent)
                                      : (pressed ? palette_.pressed : palette_.field);
        const auto text = accepted ? (pressed ? palette_.activeInk : palette_.accentInk) : palette_.text;
        const auto border = accepted || focused ? palette_.activeEdge : palette_.edge;
        rounded(item.hDC, area, px(8), surface, border);
        label(item.hDC, textFont_, accepted ? L"应用" : L"取消", area, text, DT_CENTER);
        if (accepted && focused) {
            InflateRect(&area, -px(4), -px(4));
            DrawFocusRect(item.hDC, &area);
        }
        return true;
    }

    void selectColor(const ColorEntry& field) {
        CHOOSECOLORW select{};
        select.lStructSize = sizeof select;
        select.hwndOwner = window_;
        select.rgbResult = rgbColor(theme_.*field.member);
        select.lpCustColors = custom_.data();
        select.Flags = CC_RGBINIT | CC_FULLOPEN;
        if (!ChooseColorW(&select)) return;
        theme_.*field.member = themeColor(select.rgbResult);
        applyPreview();
    }

    void applyPreview() {
        changed_ = true;
        const bool wasDark = palette_.dark;
        palette_ = windowPalette(theme_);
        if (wasDark != palette_.dark) setCaptionDark(window_, palette_.dark);
        RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
        if (preview_) preview_(theme_);
    }

    HWND window_ = nullptr;
    UINT dpi_ = 96;
    HFONT titleFont_ = nullptr;
    HFONT textFont_ = nullptr;
    HFONT smallFont_ = nullptr;
    std::vector<ButtonPlacement> buttons_;
    ScopeTheme theme_;
    WindowPalette palette_;
    const std::function<void(const ScopeTheme&)>& preview_;
    std::array<COLORREF, 16> custom_{};
    bool changed_ = false;
};

struct alignas(DWORD) DialogTemplate {
    DLGTEMPLATE dialog;
    WORD menu = 0;
    WORD windowClass = 0;
    WORD title = 0;
};
static_assert(offsetof(DialogTemplate, menu) == sizeof(DLGTEMPLATE));

} // namespace

bool showThemeDialog(HWND owner, ScopeTheme& theme, const std::function<void(const ScopeTheme&)>& preview) {
    const ScopeTheme original = theme;
    DialogTemplate layout{};
    layout.dialog.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | DS_MODALFRAME;
    layout.dialog.dwExtendedStyle = WS_EX_CONTROLPARENT;
    ThemeDialog dialog(original, preview);
    const auto result = DialogBoxIndirectParamW(reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(owner, GWLP_HINSTANCE)),
        &layout.dialog, owner, ThemeDialog::process, reinterpret_cast<LPARAM>(&dialog));
    if (result != IDOK) {
        if (dialog.changed()) {
            theme = original;
            if (preview) preview(original);
        }
        return false;
    }
    theme = dialog.theme();
    return true;
}

} // namespace scope
