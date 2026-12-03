#include "numeric_edit.hpp"
#include "window_palette.hpp"

#include <commctrl.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <string>

namespace scope {
namespace {

constexpr UINT_PTR SubclassId = 1;
constexpr UINT_PTR DragTimerId = 0x7110;
constexpr UINT DragFrameMs = 32;
constexpr int HandleDips = 18;
constexpr int ScrubDips = 7;
constexpr wchar_t HandleTip[] = L"上拖增加，下拖减少。Shift 粗调，Ctrl 微调。也可滚轮或直接输入。";

enum class DragRate { Default, Coarse, Fine };

struct NumericEdit {
    NumericEditOptions options;
    WindowPalette palette = windowPalette(ScopeTheme{});
    UINT commitMessage = 0;
    HWND tooltip = nullptr;
    bool hovering = false;
    bool tracking = false;
    bool dragging = false;
    int dragAnchorY = 0;
    int previousY = 0;
    int dragSteps = 0;
    int wheelRemainder = 0;
    double dragAnchorValue = 0.0;
    double dragValue = 0.0;
    DragRate dragRate = DragRate::Default;
    std::optional<double> pendingValue;
    ULONGLONG lastCommit = 0;
};

int pixels(HWND hwnd, int dips) {
    const auto dpi = GetDpiForWindow(hwnd);
    return MulDiv(dips, dpi ? dpi : 96, 96);
}

RECT handleRect(HWND hwnd) {
    RECT area{};
    GetClientRect(hwnd, &area);
    area.left = std::max<LONG>(0, area.right - pixels(hwnd, HandleDips));
    return area;
}

bool overHandle(HWND hwnd, POINT clientPoint) {
    const auto area = handleRect(hwnd);
    return PtInRect(&area, clientPoint) != FALSE;
}

void refreshHandle(HWND hwnd) {
    const auto area = handleRect(hwnd);
    InvalidateRect(hwnd, &area, FALSE);
}

void reserveHandle(HWND hwnd) {
    SendMessageW(hwnd, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                 MAKELPARAM(pixels(hwnd, 4), pixels(hwnd, HandleDips + 3)));
}

void paintHandle(HWND hwnd, HDC dc, const NumericEdit& edit) {
    const RECT area = handleRect(hwnd);
    if (area.right <= area.left || area.bottom <= area.top) return;
    const auto& palette = edit.palette;
    const COLORREF fill = edit.dragging ? palette.active : edit.hovering ? palette.hover : palette.field;
    const HBRUSH background = CreateSolidBrush(fill);
    if (background) {
        FillRect(dc, &area, background);
        DeleteObject(background);
    }

    const auto line = [&](int ax, int ay, int bx, int by) {
        MoveToEx(dc, ax, ay, nullptr);
        LineTo(dc, bx, by);
    };
    const HPEN divider = CreatePen(PS_SOLID, 1, palette.edge);
    const HPEN ink = CreatePen(PS_SOLID, std::max(1, pixels(hwnd, 1)),
                              edit.dragging || edit.hovering ? palette.activeInk : palette.muted);
    if (!divider || !ink) {
        if (divider) DeleteObject(divider);
        if (ink) DeleteObject(ink);
        return;
    }
    const auto old = SelectObject(dc, divider);
    line(area.left, area.top + pixels(hwnd, 3), area.left, area.bottom - pixels(hwnd, 3));
    SelectObject(dc, ink);
    const int x = (area.left + area.right) / 2;
    const int y = (area.top + area.bottom) / 2;
    const int half = pixels(hwnd, 5);
    const int skew = pixels(hwnd, 3);
    line(x, y-half, x, y+half+1);
    line(x, y-half, x-skew, y-half+skew);
    line(x, y-half, x+skew+1, y-half+skew+1);
    line(x, y+half, x-skew, y+half-skew);
    line(x, y+half, x+skew+1, y+half-skew-1);
    SelectObject(dc, old);
    DeleteObject(ink);
    DeleteObject(divider);
}

double readNumber(HWND hwnd, double fallback) {
    wchar_t text[128]{};
    GetWindowTextW(hwnd, text, static_cast<int>(sizeof(text) / sizeof(text[0])));
    std::wistringstream input(text);
    input.imbue(std::locale::classic());
    double result = fallback;
    if (!(input >> result) || !std::isfinite(result)) return fallback;
    input >> std::ws;
    return input.eof() ? result : fallback;
}

std::wstring formatNumber(double value, int precision) {
    std::wostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(precision) << value;
    auto result = out.str();
    if (precision > 0) {
        while (!result.empty() && result.back() == L'0') result.pop_back();
        if (!result.empty() && result.back() == L'.') result.pop_back();
    }
    return result == L"-0" ? L"0" : result;
}

void commit(HWND hwnd, UINT message) {
    SendMessageW(GetParent(hwnd), message, static_cast<WPARAM>(GetDlgCtrlID(hwnd)), 0);
}

double multiplier(WORD keys) {
    if (keys & MK_CONTROL) return 0.1;
    if (keys & MK_SHIFT) return 5.0;
    return 1.0;
}

void publishValue(HWND hwnd, const NumericEdit& edit, double current, double value) {
    if (!std::isfinite(value)) return;
    const auto text = formatNumber(value, edit.options.precision);
    if (text == formatNumber(current, edit.options.precision)) return;
    const bool focused = GetFocus() == hwnd;
    DWORD selectionStart = 0, selectionEnd = 0;
    if (focused) {
        SendMessageW(hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&selectionStart), reinterpret_cast<LPARAM>(&selectionEnd));
    }
    const auto message = edit.commitMessage;
    SetWindowTextW(hwnd, text.c_str());
    commit(hwnd, message);
    if (focused && IsWindow(hwnd) && GetFocus() == hwnd) SendMessageW(hwnd, EM_SETSEL, selectionStart, selectionEnd);
}

void step(HWND hwnd, const NumericEdit& edit, double units) {
    if (units == 0) return;
    const auto current = readNumber(hwnd, edit.options.fallback);
    const auto amount = std::max(edit.options.step, std::abs(current) * edit.options.relativeStep);
    publishValue(hwnd, edit, current, current + units * amount);
}

DragRate rateFor(WORD keys) {
    if (keys & MK_CONTROL) return DragRate::Fine;
    return keys & MK_SHIFT ? DragRate::Coarse : DragRate::Default;
}

double regularIncrement(double requested) {
    const double decade = std::pow(10.0, std::floor(std::log10(requested)));
    const double factor = requested / decade + 1e-12;
    return decade * (factor >= 5.0 ? 5.0 : factor >= 2.0 ? 2.0 : 1.0);
}

double snappedDragValue(const NumericEditOptions& options, double start, int detents, DragRate rate) {
    if (detents == 0) return start;
    const bool increasing = detents > 0;
    const int coarseStride = options.dragScaleSize ? 3 : 5;
    const int steps = detents * (rate == DragRate::Coarse ? coarseStride : 1);
    if (rate == DragRate::Fine) {
        const double minimum = std::pow(10.0, -options.precision);
        const double increment = regularIncrement(std::max(options.step, std::abs(start) * options.relativeStep)) * 0.1;
        return start + steps * std::max(minimum, increment);
    }
    if (options.dragScaleSize) {
        const auto begin = options.dragScale;
        const auto end = begin + options.dragScaleSize;
        const double tolerance = std::abs(start) * 1e-7;
        const auto adjacent = increasing ? std::upper_bound(begin, end, start + tolerance)
                                         : std::lower_bound(begin, end, start - tolerance);
        const auto offset = adjacent - begin + steps - (increasing ? 1 : 0);
        return begin[std::clamp<std::ptrdiff_t>(offset, 0, end - begin - 1)];
    }
    const double baseline = options.dragStep > 0.0 ? options.dragStep : options.step;
    const double increment = std::max(baseline, regularIncrement(std::max(baseline, std::abs(start) * options.relativeStep)));
    const double coordinate = start / increment;
    const double tolerance = std::clamp(std::abs(coordinate) * 1e-10, 1e-8, 1e-4);
    const double origin = increasing ? std::floor(coordinate + tolerance) : std::ceil(coordinate - tolerance);
    return (origin + steps) * increment;
}

void commitDrag(HWND hwnd, NumericEdit& edit) {
    if (!edit.pendingValue) return;
    const double value = *edit.pendingValue;
    edit.pendingValue.reset();
    edit.lastCommit = GetTickCount64();
    publishValue(hwnd, edit, readNumber(hwnd, edit.options.fallback), value);
}

void updateDrag(HWND hwnd, NumericEdit& edit, int y, WORD keys) {
    const auto rate = rateFor(keys);
    if (rate != edit.dragRate) {
        edit.dragRate = rate;
        edit.dragAnchorY = edit.previousY;
        edit.dragAnchorValue = edit.dragValue;
        edit.dragSteps = 0;
    }
    edit.previousY = y;
    const int steps = (edit.dragAnchorY - y) / std::max(1, pixels(hwnd, ScrubDips));
    if (steps == edit.dragSteps) return;
    edit.dragSteps = steps;
    edit.dragValue = snappedDragValue(edit.options, edit.dragAnchorValue, steps, rate);
    edit.pendingValue = edit.dragValue;
    const auto elapsed = GetTickCount64() - edit.lastCommit;
    if (elapsed >= DragFrameMs) {
        KillTimer(hwnd, DragTimerId);
        commitDrag(hwnd, edit);
    } else {
        SetTimer(hwnd, DragTimerId, DragFrameMs - static_cast<UINT>(elapsed), nullptr);
    }
}

void finishDrag(HWND hwnd, NumericEdit& edit) {
    if (!edit.dragging) return;
    edit.dragging = false;
    KillTimer(hwnd, DragTimerId);
    if (GetCapture() == hwnd) ReleaseCapture();
    refreshHandle(hwnd);
    commitDrag(hwnd, edit);
}

HWND createTooltip(HWND hwnd) {
    const auto owner = GetAncestor(hwnd, GA_ROOT);
    const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
    const auto tooltip = CreateWindowExW(WS_EX_TOOLWINDOW, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT, owner, nullptr, instance, nullptr);
    if (!tooltip) return nullptr;
    TOOLINFOW info{};
    info.cbSize = sizeof(info);
    info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    info.hwnd = GetParent(hwnd);
    info.uId = reinterpret_cast<UINT_PTR>(hwnd);
    info.lpszText = const_cast<wchar_t*>(HandleTip);
    SendMessageW(tooltip, TTM_SETMAXTIPWIDTH, 0, pixels(hwnd, 265));
    if (!SendMessageW(tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info))) {
        DestroyWindow(tooltip);
        return nullptr;
    }
    return tooltip;
}

LRESULT CALLBACK numericProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    auto& edit = *reinterpret_cast<NumericEdit*>(data);
    switch (msg) {
        case WM_GETDLGCODE:
            if (wp == VK_RETURN) return DLGC_WANTALLKEYS;
            return DefSubclassProc(hwnd, msg, wp, lp) | DLGC_WANTARROWS;
        case WM_KEYDOWN:
            if (wp == VK_RETURN) {
                commit(hwnd, edit.commitMessage);
                return 0;
            }
            if (wp == VK_UP || wp == VK_DOWN) {
                WORD keys = 0;
                if (GetKeyState(VK_SHIFT) & 0x8000) keys |= MK_SHIFT;
                if (GetKeyState(VK_CONTROL) & 0x8000) keys |= MK_CONTROL;
                step(hwnd, edit, (wp == VK_UP ? 1.0 : -1.0) * multiplier(keys));
                return 0;
            }
            if (wp == VK_ESCAPE && edit.dragging) {
                finishDrag(hwnd, edit);
                return 0;
            }
            break;
        case WM_CHAR:
            if (wp == VK_RETURN) return 0;
            break;
        case WM_MOUSEWHEEL: {
            POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            RECT bounds{};
            GetWindowRect(hwnd, &bounds);
            if (!PtInRect(&bounds, point)) {
                edit.wheelRemainder = 0;
                break;
            }
            edit.wheelRemainder += GET_WHEEL_DELTA_WPARAM(wp);
            const int detents = edit.wheelRemainder / WHEEL_DELTA;
            edit.wheelRemainder %= WHEEL_DELTA;
            step(hwnd, edit, detents * multiplier(GET_KEYSTATE_WPARAM(wp)));
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            const POINT at{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (!overHandle(hwnd, at)) break;
            edit.dragging = true;
            edit.dragAnchorY = edit.previousY = at.y;
            edit.dragSteps = 0;
            edit.dragAnchorValue = edit.dragValue = readNumber(hwnd, edit.options.fallback);
            edit.dragRate = rateFor(GET_KEYSTATE_WPARAM(wp));
            edit.lastCommit = GetTickCount64() - DragFrameMs;
            edit.pendingValue.reset();
            SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
            SetCapture(hwnd);
            if (edit.tooltip) SendMessageW(edit.tooltip, TTM_POP, 0, 0);
            refreshHandle(hwnd);
            return 0;
        }
        case WM_LBUTTONUP:
            if (edit.dragging) {
                updateDrag(hwnd, edit, GET_Y_LPARAM(lp), GET_KEYSTATE_WPARAM(wp));
                finishDrag(hwnd, edit);
                return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            const POINT at{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (!edit.tracking) {
                TRACKMOUSEEVENT request{sizeof(request), TME_LEAVE, hwnd, 0};
                edit.tracking = TrackMouseEvent(&request) != FALSE;
            }
            const bool hovering = overHandle(hwnd, at);
            if (hovering != edit.hovering) {
                edit.hovering = hovering;
                refreshHandle(hwnd);
            }
            if (edit.dragging) {
                updateDrag(hwnd, edit, at.y, GET_KEYSTATE_WPARAM(wp));
                return 0;
            }
            break;
        }
        case WM_MOUSELEAVE:
            edit.tracking = false;
            edit.hovering = false;
            edit.wheelRemainder = 0;
            refreshHandle(hwnd);
            break;
        case WM_TIMER:
            if (wp == DragTimerId) {
                KillTimer(hwnd, DragTimerId);
                commitDrag(hwnd, edit);
                return 0;
            }
            break;
        case WM_CAPTURECHANGED:
            if (edit.dragging && reinterpret_cast<HWND>(lp) != hwnd) finishDrag(hwnd, edit);
            break;
        case WM_CANCELMODE:
            if (edit.dragging) finishDrag(hwnd, edit);
            break;
        case WM_SETCURSOR: {
            POINT at{};
            if (GetCursorPos(&at) && ScreenToClient(hwnd, &at) &&
                (edit.dragging || overHandle(hwnd, at))) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
                return TRUE;
            }
            break;
        }
        case WM_PAINT: {
            const auto result = DefSubclassProc(hwnd, msg, wp, lp);
            if (const HDC dc = GetDC(hwnd)) {
                paintHandle(hwnd, dc, edit);
                ReleaseDC(hwnd, dc);
            }
            return result;
        }
        case WM_PRINTCLIENT: {
            const auto result = DefSubclassProc(hwnd, msg, wp, lp);
            if (wp) paintHandle(hwnd, reinterpret_cast<HDC>(wp), edit);
            return result;
        }
        case WM_NCPAINT: {
            const auto result = DefSubclassProc(hwnd, msg, wp, lp);
            if (const HDC dc = GetWindowDC(hwnd)) {
                RECT bounds{};
                GetWindowRect(hwnd, &bounds);
                OffsetRect(&bounds, -bounds.left, -bounds.top);
                if (const HBRUSH edge = CreateSolidBrush(GetFocus() == hwnd ? edit.palette.activeEdge : edit.palette.edge)) {
                    FrameRect(dc, &bounds, edge);
                    DeleteObject(edge);
                }
                ReleaseDC(hwnd, dc);
            }
            return result;
        }
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
            break;
        case WM_DPICHANGED_AFTERPARENT:
            reserveHandle(hwnd);
            refreshHandle(hwnd);
            break;
        case WM_NCDESTROY: {
            KillTimer(hwnd, DragTimerId);
            if (edit.tooltip && IsWindow(edit.tooltip)) DestroyWindow(edit.tooltip);
            RemoveWindowSubclass(hwnd, numericProc, id);
            const auto result = DefSubclassProc(hwnd, msg, wp, lp);
            delete &edit;
            return result;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

} // namespace

bool InstallNumericEdit(HWND hwnd, UINT commitMessage, NumericEditOptions options) {
    if (!hwnd || !commitMessage || !std::isfinite(options.step) || options.step <= 0 ||
        !std::isfinite(options.relativeStep) || options.relativeStep < 0 || !std::isfinite(options.fallback) ||
        !std::isfinite(options.dragStep) || options.dragStep < 0 || (options.dragScaleSize && !options.dragScale)) return false;
    DWORD_PTR existing = 0;
    if (GetWindowSubclass(hwnd, numericProc, SubclassId, &existing)) return false;
    auto edit = std::unique_ptr<NumericEdit>(new (std::nothrow) NumericEdit);
    if (!edit) return false;
    options.precision = std::clamp(options.precision, 0, 12);
    edit->options = options;
    edit->commitMessage = commitMessage;
    if (!SetWindowSubclass(hwnd, numericProc, SubclassId, reinterpret_cast<DWORD_PTR>(edit.get()))) return false;
    edit->tooltip = createTooltip(hwnd);
    if (edit->tooltip) SetWindowTheme(edit->tooltip, L"", L"");
    reserveHandle(hwnd);
    edit.release();
    return true;
}

void SetNumericEditPalette(HWND hwnd, const WindowPalette& palette) {
    DWORD_PTR data = 0;
    if (!GetWindowSubclass(hwnd, numericProc, SubclassId, &data)) return;
    auto& edit = *reinterpret_cast<NumericEdit*>(data);
    edit.palette = palette;
    if (edit.tooltip) {
        SendMessageW(edit.tooltip, TTM_SETTIPBKCOLOR, palette.card, 0);
        SendMessageW(edit.tooltip, TTM_SETTIPTEXTCOLOR, palette.text, 0);
    }
    RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
}

bool RouteNumericEditWheel(HWND owner, WPARAM wheel, LPARAM screenPoint) {
    const POINT at{GET_X_LPARAM(screenPoint), GET_Y_LPARAM(screenPoint)};
    const HWND edit = WindowFromPoint(at);
    DWORD_PTR state = 0;
    if (!edit || !IsChild(owner, edit) || !IsWindowEnabled(edit) ||
        !GetWindowSubclass(edit, numericProc, SubclassId, &state)) return false;
    SendMessageW(edit, WM_MOUSEWHEEL, wheel, screenPoint);
    return true;
}

bool FinishNumericEditDrag(HWND owner) {
    const HWND captured = GetCapture();
    DWORD_PTR state = 0;
    if (!captured || !IsChild(owner, captured) || !GetWindowSubclass(captured, numericProc, SubclassId, &state))
        return false;
    auto& edit = *reinterpret_cast<NumericEdit*>(state);
    if (!edit.dragging) return false;
    finishDrag(captured, edit);
    return true;
}

} // namespace scope
