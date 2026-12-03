#include "app.hpp"
#include "numeric_edit.hpp"

#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace scope {
namespace {

constexpr int InputGroupWidth = 382;

bool inputButton(UINT id) { return id == OpenFile || id == Microphone || id == TestSignal; }

void fill(HDC dc, const RECT& bounds, COLORREF color) {
    HBRUSH h = CreateSolidBrush(color);
    FillRect(dc, &bounds, h);
    DeleteObject(h);
}

void rounded(HDC dc, const RECT& area, int radius, COLORREF color, COLORREF border) {
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, area.left, area.top, area.right, area.bottom, radius, radius);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);
}

template <class Paint>
void bufferedPaint(HDC target, const RECT& invalid, Paint paint) {
    const int width = invalid.right - invalid.left;
    const int height = invalid.bottom - invalid.top;
    if (width <= 0 || height <= 0) return;
    HDC buffer = CreateCompatibleDC(target);
    HBITMAP bitmap = buffer ? CreateCompatibleBitmap(target, width, height) : nullptr;
    if (bitmap) {
        const auto previous = SelectObject(buffer, bitmap);
        SetWindowOrgEx(buffer, invalid.left, invalid.top, nullptr);
        paint(buffer);
        BitBlt(target, invalid.left, invalid.top, width, height, buffer, invalid.left, invalid.top, SRCCOPY);
        SelectObject(buffer, previous);
        DeleteObject(bitmap);
    } else {
        paint(target);
    }
    if (buffer) DeleteDC(buffer);
}

void label(HDC dc, HFONT font, std::wstring text, RECT area, COLORREF color, UINT alignment = DT_LEFT) {
    HGDIOBJ old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &area,
              alignment | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, old);
}

std::wstring widgetText(HWND hwnd) {
    const int len = GetWindowTextLengthW(hwnd);
    std::wstring text(static_cast<std::size_t>(len) + 1, L'\0');
    GetWindowTextW(hwnd, text.data(), len + 1);
    text.resize(static_cast<std::size_t>(len));
    return text;
}

const wchar_t* panelTitle(Panel panel) {
    switch (panel) {
        case Panel::Channels: return L"时基与通道";
        case Panel::Trigger: return L"边沿触发";
        case Panel::Measure: return L"测量与光标";
        case Panel::FFT: return L"频谱分析";
        case Panel::FftChannels: return L"频谱通道";
        case Panel::FftMeasure: return L"频谱光标";
        case Panel::XY: return L"李萨如图坐标轴";
        case Panel::XyInputs: return L"XY 信号输入";
    }
    return L"";
}

const std::vector<PanelRow> channelRows{
    {TimeScale, 0, L"时基  ms/div"}, {Layout, 0, L"波形布局"},
    {Channel1, Invert1, L"CH1"}, {Gain1, Offset1, L"刻度 / 偏移  FS"},
    {Channel2, Invert2, L"CH2"}, {Gain2, Offset2, L"刻度 / 偏移  FS"},
    {Map1, Map2, L"CH1 / CH2 来源"}, {TimeDivisions, AmplitudeDivisions, L"网格  横 / 纵"}
};
const std::vector<PanelRow> triggerRows{
    {TriggerModeControl, 0, L"采集模式"}, {TriggerChannel, 0, L"触发源"},
    {TriggerEdgeControl, 0, L"边沿方向"}, {TriggerLevel, 0, L"触发电平  FS"},
    {TriggerPre, 0, L"预触发  %"}, {TriggerHysteresis, 0, L"滞回  FS"},
    {TriggerHoldoff, 0, L"释抑  ms"}, {Arm, 0, L"单次捕获"}
};
const std::vector<PanelRow> measureRows{
    {CursorMode, 0, L"双光标"}, {MeasureRange, 0, L"测量范围"},
    {AmplitudeUnit, 0, L"幅度单位"}
};
const std::vector<PanelRow> fftRows{
    {FftSize, 0, L"FFT 点数"}, {FftDuration, 0, L"窗长 ms（0=点数）"}, {FftWindowControl, 0, L"窗函数"},
    {FftAxis, 0, L"频率坐标"}, {FftSource, 0, L"取样末端"}, {FftAmplitudeScale, 0, L"幅度坐标"},
    {FreqMin, FreqMax, L"频率范围  Hz"}, {DbMin, DbMax, L"幅度范围  dB"},
    {FftAverage, FftHold, L"频谱处理"}
};
const std::vector<PanelRow> splitFftRows = [] {
    auto rows = fftRows;
    rows.push_back({FftShow1, FftShow2, L"频谱显示"});
    return rows;
}();
const auto linearRows = [](std::vector<PanelRow> rows) {
    for (auto& row : rows) {
        if (row.first == DbMin) row = {AmpMin, AmpMax, L"幅值范围  FS"};
    }
    return rows;
};
const auto fftLinearRows = linearRows(fftRows);
const auto splitFftLinearRows = linearRows(splitFftRows);
const std::vector<PanelRow> fftChannelRows{
    {FftShow1, FftShow2, L"频谱显示"}, {Map1, Map2, L"CH1 / CH2 来源"}
};
const std::vector<PanelRow> fftMeasureRows{
    {FftCursors, 0, L"频率双光标"}
};
const std::vector<PanelRow> xyRows{
    {XySwap, XyDots, L"绘图选项"}, {XyScale, 0, L"放大倍率  ×"},
    {XyTrail, 0, L"余辉强度  %"}
};
const std::vector<PanelRow> xyInputRows{
    {Map1, Map2, L"CH1 / CH2 来源"}, {XyInvertX, XyInvertY, L"坐标轴反相"}
};

const std::array<std::vector<PanelTab>, 4> tabsByView{{
    {{Panel::Channels, L"通道"}, {Panel::Trigger, L"触发"}, {Panel::Measure, L"测量"}},
    {{Panel::FftChannels, L"通道"}, {Panel::FFT, L"频谱"}, {Panel::FftMeasure, L"光标"}},
    {{Panel::XyInputs, L"信号输入"}, {Panel::XY, L"坐标轴"}},
    {{Panel::Channels, L"时域"}, {Panel::Trigger, L"触发"}, {Panel::Measure, L"测量"},
     {Panel::FFT, L"频谱"}, {Panel::FftMeasure, L"光标"}}
}};

NumericEditOptions numericOptions(int id) {
    static constexpr std::array timeScales{0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0, 20.0, 50.0, 100.0, 200.0, 500.0, 1000.0};
    static constexpr std::array channelScales{0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0};
    static constexpr std::array xyScales{0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0};
    switch (id) {
        case TimeScale: return {0.01, 0.10, 2.0, 4, 0.0, timeScales.data(), timeScales.size()};
        case TimeDivisions: return {1.0, 0.0, 10.0, 0};
        case AmplitudeDivisions: return {1.0, 0.0, 8.0, 0};
        case FftDuration: return {1.0, 0.08, 0.0, 3, 5.0};
        case AmpMin: return {0.005, 0.08, 0.0, 4, 0.01};
        case AmpMax: return {0.005, 0.08, 1.0, 4, 0.01};
        case Gain1: case Gain2: return {0.001, 0.08, 0.25, 4, 0.0, channelScales.data(), channelScales.size()};
        case Offset1: case Offset2: return {0.02, 0.0, 0.0, 4, 0.05};
        case TriggerLevel: return {0.01, 0.0, 0.0, 4};
        case TriggerPre: return {1.0, 0.0, 35.0, 2};
        case TriggerHysteresis: return {0.001, 0.10, 0.02, 4};
        case TriggerHoldoff: return {0.1, 0.10, 0.0, 3};
        case FreqMin: return {0.5, 0.06, 20.0, 3, 1.0};
        case FreqMax: return {1.0, 0.06, 20000.0, 3};
        case DbMin: return {1.0, 0.0, -105.0, 2};
        case DbMax: return {1.0, 0.0, 0.0, 2};
        case XyScale: return {0.01, 0.08, 1.0, 4, 0.0, xyScales.data(), xyScales.size()};
        case XyTrail: return {1.0, 0.0, 60.0, 2};
    }
    return {};
}

} // namespace

ScopeApp::ScopeApp(HINSTANCE instance) : instance_(instance) {}

ScopeApp::~ScopeApp() {
    engine_.stop();
    stopRefresh();
    if (headerIcon_) DestroyIcon(headerIcon_);
    for (HFONT font : {font_, smallFont_, titleFont_, sectionFont_}) {
        if (font) DeleteObject(font);
    }
    if (editBrush_) DeleteObject(editBrush_);
}

bool ScopeApp::start(int showCommand, const std::wstring& initialFile) {
    INITCOMMONCONTROLSEX common{sizeof(common), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&common);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) return false;
    icon_ = LoadIconW(instance_, MAKEINTRESOURCEW(1));
    std::array<wchar_t, 32768> local{};
    const DWORD localLength = GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), static_cast<DWORD>(local.size()));
    if (localLength && localLength < local.size()) {
        const std::wstring configDirectory = std::wstring(local.data(), localLength) + L"\\VirtualScope";
        settingsPath_ = configDirectory + L"\\settings.ini";
    }
    settingsFile(L"last", false);

    const auto registerWindow = [&](const wchar_t* name, WNDPROC procedure, bool main) {
        WNDCLASSEXW cls{};
        cls.cbSize = sizeof(cls);
        cls.style = CS_DBLCLKS;
        cls.lpfnWndProc = procedure;
        cls.hInstance = instance_;
        cls.hIcon = main ? icon_ : nullptr;
        cls.hIconSm = main ? icon_ : nullptr;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.lpszClassName = name;
        return RegisterClassExW(&cls) != 0;
    };
    if (!registerWindow(MainClass, mainProc, true) ||
        !registerWindow(GraphClass, graphProc, false) ||
        !registerWindow(TimelineClass, timelineProc, false)) return false;

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const auto systemScale = static_cast<double>(GetDpiForSystem()) / 96.0;
    const int w = std::min<int>(static_cast<int>(1280 * systemScale), work.right - work.left);
    const int h = std::min<int>(static_cast<int>(835 * systemScale), work.bottom - work.top);
    const int x = work.left + (work.right - work.left - w) / 2;
    const int y = work.top + (work.bottom - work.top - h) / 2;
    hwnd_ = CreateWindowExW(WS_EX_CONTROLPARENT, MainClass, L"虚拟示波器", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        x, y, w, h, nullptr, nullptr, instance_, this);
    if (!hwnd_) return false;

    ShowWindow(hwnd_, showCommand);
    UpdateWindow(hwnd_);
    if (!initialFile.empty()) openPath(initialFile, false);
    else if (const auto signal = generateTestFile(1); !signal.empty()) openPath(signal, false);
    tick(true);
    return true;
}

void ScopeApp::applyTheme() {
    palette_ = windowPalette(settings_.theme);
    if (const auto brush = CreateSolidBrush(palette_.field)) {
        if (editBrush_) DeleteObject(editBrush_);
        editBrush_ = brush;
    }
    if (!hwnd_) return;
    setCaptionDark(hwnd_, palette_.dark);
    for (const auto& item : controls_) SetNumericEditPalette(item.window, palette_);
    RedrawWindow(hwnd_, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
    repaint(true);
}

int ScopeApp::run() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_MOUSEWHEEL) {
            if (RouteNumericEditWheel(hwnd_, msg.wParam, msg.lParam)) continue;
            if (msg.hwnd != graph_ && WindowFromPoint(fromLParam(msg.lParam)) == graph_) {
                graphWheel(msg.wParam, msg.lParam);
                continue;
            }
        }
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_ESCAPE && FinishNumericEditDrag(hwnd_)) continue;
            const bool edit = [&] {
                wchar_t classname[12]{};
                GetClassNameW(msg.hwnd, classname, static_cast<int>(std::size(classname)));
                return lstrcmpiW(classname, L"Edit") == 0 || lstrcmpiW(classname, L"ComboBox") == 0;
            }();
            if (msg.wParam == 'O' && (GetKeyState(VK_CONTROL) & 0x8000)) { openFile(); continue; }
            if (msg.wParam == VK_F11) { toggleFullscreen(); continue; }
            if (msg.wParam == VK_ESCAPE && fullscreen_) { toggleFullscreen(); continue; }
            if (!edit && msg.wParam == 'F') { toggleFreeze(); continue; }
            if (!edit && msg.wParam == VK_SPACE && (msg.hwnd == graph_ || msg.hwnd == hwnd_ || msg.hwnd == timeline_)) {
                playPause();
                continue;
            }
        }
        if (!IsDialogMessageW(hwnd_, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK ScopeApp::mainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* app = static_cast<ScopeApp*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        app->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    auto* app = reinterpret_cast<ScopeApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return app ? app->onMain(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK ScopeApp::graphProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* app = static_cast<ScopeApp*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        app->graph_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    auto* app = reinterpret_cast<ScopeApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return app ? app->onGraph(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK ScopeApp::timelineProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* app = static_cast<ScopeApp*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        app->timeline_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    auto* app = reinterpret_cast<ScopeApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return app ? app->onTimeline(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK ScopeApp::comboProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR token, DWORD_PTR data) {
    auto* app = reinterpret_cast<ScopeApp*>(data);
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        RECT bounds{};
        GetClientRect(hwnd, &bounds);
        const bool focused = GetFocus() == hwnd;
        const auto& palette = app->palette_;
        fill(dc, bounds, palette.card);
        rounded(dc, bounds, app->pixels(8), palette.field, focused ? palette.activeEdge : palette.edge);
        const auto index = SendMessageW(hwnd, CB_GETCURSEL, 0, 0);
        const auto length = SendMessageW(hwnd, CB_GETLBTEXTLEN, index, 0);
        if (index >= 0 && length >= 0) {
            std::wstring selected(static_cast<std::size_t>(length) + 1, L'\0');
            SendMessageW(hwnd, CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(selected.data()));
            selected.resize(static_cast<std::size_t>(length));
            RECT textArea = bounds;
            textArea.left += app->pixels(8);
            textArea.right -= app->pixels(22);
            label(dc, app->smallFont_, std::move(selected), textArea, IsWindowEnabled(hwnd) ? palette.text : palette.subtle);
        }
        const int x = bounds.right - app->pixels(12);
        const int y = bounds.bottom / 2;
        HPEN arrow = CreatePen(PS_SOLID, app->pixels(1), focused ? palette.activeInk : palette.muted);
        HGDIOBJ old = SelectObject(dc, arrow);
        MoveToEx(dc, x-app->pixels(3), y-app->pixels(1), nullptr);
        LineTo(dc, x, y+app->pixels(2));
        LineTo(dc, x+app->pixels(4), y-app->pixels(2));
        SelectObject(dc, old);
        DeleteObject(arrow);
        EndPaint(hwnd, &paint);
        return 0;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, comboProc, token);
    const auto result = DefSubclassProc(hwnd, msg, wp, lp);
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_ENABLE || msg == CB_SETCURSEL || msg == CB_SHOWDROPDOWN)
        InvalidateRect(hwnd, nullptr, FALSE);
    return result;
}

LRESULT ScopeApp::onMain(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            updateDpi();
            if (!createControls()) return -1;
            applyTheme();
            DragAcceptFiles(hwnd_, TRUE);
            configureRefresh();
            return 0;
        case WM_DPICHANGED: {
            dpi_ = HIWORD(wp);
            updateDpi();
            const auto* requested = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd_, nullptr, requested->left, requested->top,
                         requested->right-requested->left, requested->bottom-requested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
            return 0;
        }
        case WM_SIZE: layout(); return 0;
        case WM_GETMINMAXINFO: {
            auto& info = *reinterpret_cast<MINMAXINFO*>(lp);
            const HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
            MONITORINFO work{};
            work.cbSize = sizeof(work);
            if (GetMonitorInfoW(monitor, &work)) {
                info.ptMinTrackSize.x = std::min<int>(pixels(930), work.rcWork.right - work.rcWork.left);
                info.ptMinTrackSize.y = std::min<int>(pixels(715), work.rcWork.bottom - work.rcWork.top);
            }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(hwnd_, &paint);
            bufferedPaint(dc, paint.rcPaint, [this](HDC buffer) { paintMain(buffer); });
            EndPaint(hwnd_, &paint);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_DRAWITEM: {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            if (item.CtlType == ODT_MENU) paintMenu(item);
            else paintButton(item);
            return TRUE;
        }
        case WM_MEASUREITEM: {
            auto& item = *reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (item.CtlType == ODT_MENU) { measureMenu(item); return TRUE; }
            break;
        }
        case WM_NOTIFY: {
            const auto& info = *reinterpret_cast<const NMHDR*>(lp);
            if (info.idFrom == Volume && info.code == NM_CUSTOMDRAW) {
                const auto& drawing = *reinterpret_cast<const NMCUSTOMDRAW*>(lp);
                if (drawing.dwDrawStage == CDDS_PREPAINT) {
                    paintSlider(drawing);
                    return CDRF_SKIPDEFAULT;
                }
            }
            break;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORSTATIC: {
            auto dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, palette_.text);
            SetBkColor(dc, palette_.field);
            return reinterpret_cast<LRESULT>(editBrush_);
        }
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lp) == control(Volume)) {
                const int gain = static_cast<int>(SendMessageW(control(Volume), TBM_GETPOS, 0, 0));
                if (audio_.source == AudioSource::Microphone) {
                    settings_.monitorVolume = gain;
                    engine_.setMonitorVolume(static_cast<float>(gain) / 100.0f);
                } else {
                    settings_.fileVolume = gain;
                    engine_.setVolume(static_cast<float>(gain) / 100.0f);
                }
                syncTransport();
                const auto volume = rectangle(width_ - 229, bottomY_ + 70, 68, 28);
                InvalidateRect(hwnd_, &volume, FALSE);
                return 0;
            }
            break;
        case WM_COMMAND:
            command(LOWORD(wp), HIWORD(wp));
            return 0;
        case CommitEditMessage:
            commitEdit(static_cast<int>(wp));
            return 0;
        case WM_DROPFILES: {
            HDROP drop = reinterpret_cast<HDROP>(wp);
            const UINT chars = DragQueryFileW(drop, 0, nullptr, 0);
            std::wstring path(static_cast<std::size_t>(chars) + 1, L'\0');
            DragQueryFileW(drop, 0, path.data(), chars + 1);
            DragFinish(drop);
            path.resize(chars);
            if (chars) openPath(path, true);
            return 0;
        }
        case RefreshMessage:
            if (wp != 0) {
                stopRefresh();
                refreshUseWindowTimer_ = true;
                configureRefresh();
                return 0;
            }
            ++refreshUiCount_;
            tick();
            if (graph_ && !IsIconic(hwnd_)) UpdateWindow(graph_);
            refreshPosted_.store(false);
            return 0;
        case WM_TIMER:
            if (wp == 1) {
                ++refreshWakeCount_;
                ++refreshUiCount_;
                tick();
            }
            return 0;
        case WM_DESTROY:
            stopRefresh();
            settingsFile(L"last", true);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

LRESULT ScopeApp::onGraph(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: paintGraph(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_SIZE:
            if (renderTarget_ && LOWORD(lp) && HIWORD(lp) &&
                FAILED(renderTarget_->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp))))) renderTarget_.Reset();
            return 0;
        case WM_LBUTTONDOWN: graphPress(lp); return 0;
        case WM_MOUSEMOVE: graphDrag(lp); return 0;
        case WM_LBUTTONUP:
            graphDragging_ = false;
            if (GetCapture() == graph_) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            graphDragging_ = false;
            return 0;
        case WM_MOUSEWHEEL: graphWheel(wp, lp); return 0;
        case WM_LBUTTONDBLCLK:
            panFrames_ = 0;
            pausedViewStart_.reset();
            triggerViewOffset_.reset();
            changeSettings();
            return 0;
    }
    return DefWindowProcW(graph_, msg, wp, lp);
}

LRESULT ScopeApp::onTimeline(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(timeline_, &ps);
            bufferedPaint(dc, ps.rcPaint, [this](HDC buffer) { paintTimeline(buffer); });
            EndPaint(timeline_, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_LBUTTONDOWN:
            if (audio_.source == AudioSource::File && audio_.totalFrames) {
                SetFocus(timeline_);
                SetCapture(timeline_);
                timelineDragging_ = true;
                timelineSeek(lp);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (timelineDragging_) timelineSeek(lp);
            return 0;
        case WM_LBUTTONUP:
            if (timelineDragging_) {
                timelineSeek(lp);
                timelineDragging_ = false;
                ReleaseCapture();
                engine_.seek(timelineTarget_);
                panFrames_ = 0;
                if (frozenDisplay_) toggleFreeze();
                else changeSettings(true);
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (timelineDragging_) {
                timelineDragging_ = false;
                InvalidateRect(timeline_, nullptr, FALSE);
            }
            return 0;
    }
    return DefWindowProcW(timeline_, msg, wp, lp);
}

HWND ScopeApp::makeButton(int id, const wchar_t* value) {
    HWND item = CreateWindowExW(0, L"BUTTON", value,
        WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 0, 0,
        hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
    if (item) controls_.push_back({item, id});
    return item;
}

HWND ScopeApp::makeEdit(int id) {
    HWND item = CreateWindowExW(0, L"EDIT", L"",
        WS_CHILD | WS_TABSTOP | WS_BORDER | ES_LEFT | ES_AUTOHSCROLL, 0, 0, 0, 0,
        hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
    if (item) {
        SendMessageW(item, EM_LIMITTEXT, 19, 0);
        InstallNumericEdit(item, CommitEditMessage, numericOptions(id));
        controls_.push_back({item, id});
    }
    return item;
}

HWND ScopeApp::makeCombo(int id, std::initializer_list<const wchar_t*> options) {
    HWND item = CreateWindowExW(0, L"COMBOBOX", L"",
        WS_CHILD | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS,
        0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
    if (item) {
        controls_.push_back({item, id});
        for (const wchar_t* option : options) SendMessageW(item, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(option));
        SendMessageW(item, CB_SETCURSEL, 0, 0);
        SetWindowSubclass(item, comboProc, 1, reinterpret_cast<DWORD_PTR>(this));
    }
    return item;
}

bool ScopeApp::createControls() {
    graph_ = CreateWindowExW(0, GraphClass, L"波形绘图区", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        0, 0, 0, 0, hwnd_, nullptr, instance_, this);
    timeline_ = CreateWindowExW(0, TimelineClass, L"播放进度", WS_CHILD | WS_VISIBLE,
        0, 0, 0, 0, hwnd_, nullptr, instance_, this);
    for (auto button : {
        std::pair{OpenFile, L"打开音频"}, {Microphone, L"麦克风 ▾"}, {TestSignal, L"测试信号 ▾"},
        {AudioOutput, L"输出设备 ▾"}, {More, L"更多 ▾"}, {Export, L"导出 ▾"}, {Theme, L"窗口配色"}, {AutoSetup, L"自动设置"},
        {ViewTime, L"时域"}, {ViewFrequency, L"频谱"}, {ViewXY, L"XY"}, {ViewSplit, L"时域 + 频谱"},
        {Freeze, L"冻结  F"}, {FullScreen, L"全屏  F11"},
        {PanelTab1, L""}, {PanelTab2, L""}, {PanelTab3, L""}, {PanelTab4, L""}, {PanelTab5, L""},
        {PlayPause, L"播放"}, {SetLoopA, L"设 A"}, {SetLoopB, L"设 B"}, {EnableLoop, L"A/B 循环"},
        {Monitor, L"监听"}, {FollowMonitor, L"跟随监听"},
        {Channel1, L"显示"}, {Invert1, L"反相"}, {Channel2, L"显示"}, {Invert2, L"反相"},
        {Arm, L"等待单次"}, {FftAverage, L"平均"}, {FftHold, L"峰值保持"}, {FftShow1, L"CH1"}, {FftShow2, L"CH2"},
        {XySwap, L"交换 X/Y"}, {XyDots, L"散点"}, {XyInvertX, L"X 反相"}, {XyInvertY, L"Y 反相"}
    }) makeButton(button.first, button.second);

    makeCombo(Layout, {L"叠加", L"上下分轨"});
    makeCombo(Map1, {L"通道 1"}); makeCombo(Map2, {L"—"});
    makeCombo(TriggerModeControl, {L"关闭", L"自动", L"单次", L"多次"});
    makeCombo(TriggerChannel, {L"CH1", L"CH2"});
    makeCombo(TriggerEdgeControl, {L"上升沿", L"下降沿"});
    makeCombo(CursorMode, {L"关闭", L"时间", L"幅度", L"时间 + 幅度"});
    makeCombo(MeasureRange, {L"整段显示", L"光标选区"});
    makeCombo(AmplitudeUnit, {L"FS", L"%FS", L"dBFS"});
    makeCombo(FftSize, {L"512", L"1024", L"2048", L"4096", L"8192", L"16384", L"32768", L"65536", L"131072"});
    makeCombo(FftWindowControl, {L"矩形", L"Hann", L"平顶"});
    makeCombo(FftAxis, {L"线性", L"对数"});
    makeCombo(FftSource, {L"实时样本末端", L"当前时域末端"});
    makeCombo(FftAmplitudeScale, {L"分贝 dBFS", L"幅值 FS"});
    makeCombo(FftCursors, {L"关闭", L"开启"});

    for (int id : {TimeScale, Gain1, Offset1, Gain2, Offset2, TriggerLevel, TriggerPre, TriggerHysteresis,
                   TriggerHoldoff, FreqMin, FreqMax, DbMin, DbMax, XyScale, XyTrail,
                   TimeDivisions, AmplitudeDivisions, FftDuration, AmpMin, AmpMax}) makeEdit(id);

    const HWND slider = CreateWindowExW(0, TRACKBAR_CLASSW, L"音量",
        WS_CHILD | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
        0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(Volume), instance_, nullptr);
    if (slider) {
        SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(slider, TBM_SETLINESIZE, 0, 2);
        SendMessageW(slider, TBM_SETPAGESIZE, 0, 10);
        controls_.push_back({slider, Volume});
    }
    layoutReady_ = graph_ && timeline_ && slider && controls_.size() >= 55;
    updateDpi();
    syncControls();
    layout();
    return layoutReady_;
}

HWND ScopeApp::control(int id) const {
    const auto it = std::find_if(controls_.begin(), controls_.end(), [id](const Control& c) { return c.id == id; });
    return it == controls_.end() ? nullptr : it->window;
}

void ScopeApp::updateDpi() {
    dpi_ = GetDpiForWindow(hwnd_);
    if (!dpi_) dpi_ = 96;
    const int iconSize = pixels(42);
    if (const auto icon = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                                        iconSize, iconSize, LR_DEFAULTCOLOR))) {
        if (headerIcon_) DestroyIcon(headerIcon_);
        headerIcon_ = icon;
    }
    const auto newFont = [&](HFONT& font, int size, int weight) {
        if (font) DeleteObject(font);
        font = CreateFontW(-pixels(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    };
    newFont(font_, 14, FW_NORMAL);
    newFont(smallFont_, 12, FW_NORMAL);
    newFont(titleFont_, 26, FW_SEMIBOLD);
    newFont(sectionFont_, 16, FW_SEMIBOLD);
    for (const auto& item : controls_) {
        SendMessageW(item.window, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
        wchar_t classname[16]{};
        GetClassNameW(item.window, classname, static_cast<int>(std::size(classname)));
        if (!lstrcmpiW(classname, L"ComboBox")) {
            SendMessageW(item.window, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), pixels(24));
            SendMessageW(item.window, CB_SETITEMHEIGHT, 0, pixels(25));
        }
    }
    if (renderTarget_) renderTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
}

void ScopeApp::place(int id, int x, int y, int w, int h, bool visible, bool wideDropdown) {
    const HWND item = control(id);
    if (!item) return;
    placeWindow(item, x, y, w, h, visible);
    if (wideDropdown) SendMessageW(item, CB_SETDROPPEDWIDTH, pixels(std::max(w, 115)), 0);
}

void ScopeApp::placeWindow(HWND item, int x, int y, int w, int h, bool visible) {
    if (!item) return;
    if (!visible) {
        if (IsWindowVisible(item)) ShowWindow(item, SW_HIDE);
        return;
    }
    SetWindowPos(item, nullptr, pixels(x), pixels(y), pixels(std::max(w, 1)), pixels(std::max(h, 1)),
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

const std::vector<PanelRow>& ScopeApp::panelRows() const {
    switch (panel_) {
        case Panel::Channels: return channelRows;
        case Panel::Trigger: return triggerRows;
        case Panel::Measure: return measureRows;
        case Panel::FFT:
            if (settings_.spectrumLinear) return mode_ == ViewMode::Split ? splitFftLinearRows : fftLinearRows;
            return mode_ == ViewMode::Split ? splitFftRows : fftRows;
        case Panel::FftChannels: return fftChannelRows;
        case Panel::FftMeasure: return fftMeasureRows;
        case Panel::XY: return xyRows;
        case Panel::XyInputs: return xyInputRows;
    }
    return triggerRows;
}

const std::vector<PanelTab>& ScopeApp::panelTabs() const {
    return tabsByView[static_cast<std::size_t>(mode_)];
}

void ScopeApp::layout() {
    if (!layoutReady_ || IsIconic(hwnd_)) return;
    RECT client{};
    GetClientRect(hwnd_, &client);
    width_ = static_cast<int>(dips(client.right));
    height_ = static_cast<int>(dips(client.bottom));
    contentY_ = 112;
    bottomY_ = height_ - 120;
    sideX_ = width_ - 306;
    rowTop_ = contentY_ + (height_ < 690 ? 81 : 92);
    rowSpacing_ = height_ < 690 ? 29 : 36;
    measureTop_ = rowTop_ + rowSpacing_ * 3 + 11;
    placeWindow(graph_, 22, contentY_, sideX_ - 36, std::max(bottomY_ - contentY_ - 14, 120));
    placeWindow(timeline_, 34, bottomY_ + 34, width_ - 68, 27);

    int x = width_ - 22;
    for (auto item : {std::pair{More, 70}, {AudioOutput, 94}}) {
        x -= item.second;
        place(item.first, x, 22, item.second, 34);
        x -= 8;
    }
    inputX_ = x - InputGroupWidth - 7;
    x = inputX_ + 63;
    for (auto item : {std::pair{OpenFile, 96}, {Microphone, 90}, {TestSignal, 104}}) {
        place(item.first, x, 20, item.second, 32);
        x += item.second + 6;
    }
    x = 22;
    for (auto item : {std::pair{ViewTime, 76}, {ViewFrequency, 76}, {ViewXY, 58}, {ViewSplit, 116}}) {
        place(item.first, x, 68, item.second, 34);
        x += item.second + 6;
    }
    x = width_ - 22;
    for (auto item : {std::pair{FullScreen, 90}, {Export, 68}, {Theme, 82}, {Freeze, 78}, {AutoSetup, 82}}) {
        x -= item.second;
        const bool relevant = item.first != AutoSetup || mode_ == ViewMode::Time || mode_ == ViewMode::Split;
        place(item.first, x, 68, item.second, 34, relevant);
        if (!relevant) x += item.second + 7;
        x -= 7;
    }
    const auto& tabs = panelTabs();
    const int count = static_cast<int>(tabs.size());
    const int tabWidth = (262 - (count - 1) * 4) / count;
    for (int i = 0; i < 5; ++i) {
        const bool visible = i < count;
        if (visible) setText(PanelTab1 + i, tabs[static_cast<std::size_t>(i)].label);
        place(PanelTab1 + i, sideX_ + 11 + i * (tabWidth + 4), contentY_ + 11, tabWidth, 31, visible);
    }
    const auto& activeRows = panelRows();
    const auto isActiveControl = [&](int id) {
        return std::any_of(activeRows.begin(), activeRows.end(), [id](const PanelRow& row) {
            return row.first == id || row.second == id;
        });
    };
    for (const auto* rows : {&channelRows, &triggerRows, &measureRows, &fftRows, &splitFftRows, &fftLinearRows, &splitFftLinearRows, &fftChannelRows,
                             &fftMeasureRows, &xyRows, &xyInputRows}) {
        if (rows == &activeRows) continue;
        for (const auto& row : *rows) {
            if (!isActiveControl(row.first)) place(row.first, 0, 0, 0, 0, false);
            if (row.second && !isActiveControl(row.second)) place(row.second, 0, 0, 0, 0, false);
        }
    }
    for (std::size_t i = 0; i < activeRows.size(); ++i) {
        const auto& row = activeRows[i];
        const int y = rowTop_ + static_cast<int>(i) * rowSpacing_;
        place(row.first, sideX_ + (row.second ? 116 : 132), y, row.second ? 76 : 140, 27, true, true);
        if (row.second) place(row.second, sideX_ + 196, y, 76, 27, true, true);
    }

    const int transportY = bottomY_ + 69;
    const bool mic = audio_.source == AudioSource::Microphone;
    place(PlayPause, 34, transportY, 90, 29, !mic);
    place(SetLoopA, 132, transportY, 55, 29, !mic);
    place(SetLoopB, 193, transportY, 55, 29, !mic);
    place(EnableLoop, 254, transportY, 94, 29, !mic);
    place(Monitor, 34, transportY, 112, 29, mic);
    place(FollowMonitor, 154, transportY, 106, 29, mic);
    place(Volume, width_ - 159, transportY - 1, 122, 32);
    InvalidateRect(hwnd_, nullptr, FALSE);
    InvalidateRect(graph_, nullptr, FALSE);
    InvalidateRect(timeline_, nullptr, FALSE);
}

void ScopeApp::paintMain(HDC dc) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const auto& p = palette_;
    fill(dc, client, p.canvas);
    if (headerIcon_) DrawIconEx(dc, pixels(20), pixels(17), headerIcon_, pixels(42), pixels(42), 0, nullptr, DI_NORMAL);
    label(dc, titleFont_, L"虚拟示波器", rectangle(72, 14, 200, 34), p.text);
    label(dc, smallFont_, sourceLabel_, rectangle(73, 47, std::max(0, inputX_ - 84), 14), p.muted);
    rounded(dc, rectangle(inputX_, 13, InputGroupWidth, 46), pixels(12), p.card, p.edge);
    label(dc, smallFont_, L"输入源", rectangle(inputX_ + 13, 20, 48, 32), p.muted);

    rounded(dc, rectangle(sideX_, contentY_, 284, bottomY_ - contentY_ - 14), pixels(14), p.card, p.edge);
    label(dc, sectionFont_, panelTitle(panel_), rectangle(sideX_ + 16, contentY_ + 56, 246, 28), p.text);
    const auto& rows = panelRows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        COLORREF color = p.muted;
        if (rows[i].first == Channel1) color = readableOn(rgbColor(settings_.theme.channel1), p.card);
        if (rows[i].first == Channel2) color = readableOn(rgbColor(settings_.theme.channel2), p.card);
        label(dc, smallFont_, rows[i].label, rectangle(sideX_ + 16, rowTop_ + static_cast<int>(i) * rowSpacing_, rows[i].second ? 98 : 114, 27), color);
    }
    if (panel_ == Panel::Measure) drawMeasurement(dc, rectangle(sideX_ + 14, measureTop_, 256, bottomY_ - measureTop_ - 14));
    if (panel_ == Panel::FftMeasure) {
        const int top = rowTop_ + rowSpacing_ + 16;
        drawSpectrumReadings(dc, rectangle(sideX_ + 14, top, 256, bottomY_ - top - 14));
    }
    if (panel_ == Panel::Trigger && bottomY_ - 48 >= rowTop_ + 8*rowSpacing_) {
        const wchar_t* hint = settings_.trigger.mode == TriggerMode::Roll ? L"关闭触发时跟随播放或采集位置" : L"在波形区拖动虚线调整电平";
        label(dc, smallFont_, hint, rectangle(sideX_ + 16, bottomY_ - 48, 252, 18), p.subtle);
    }
    if (panel_ == Panel::XyInputs) {
        const wchar_t* mapping = settings_.xySwap ? L"X 取 CH2，Y 取 CH1" : L"X 取 CH1，Y 取 CH2";
        label(dc, smallFont_, mapping, rectangle(sideX_ + 16, rowTop_ + 2*rowSpacing_ + 8, 248, 24), p.subtle);
    }
    rounded(dc, rectangle(22, bottomY_, width_ - 44, 107), pixels(14), p.card, p.edge);
    label(dc, font_, fileLabel_, rectangle(35, bottomY_ + 8, std::max(160, width_ - 320), 22), p.text);
    label(dc, smallFont_, timelineLabel_, rectangle(width_ - 265, bottomY_ + 9, 231, 21), p.muted, DT_RIGHT);
    label(dc, smallFont_, statusLabel_, rectangle(367, bottomY_ + 70, std::max(95, width_ - 762), 29), p.muted);
    label(dc, smallFont_, refreshLabel_, rectangle(width_ - 387, bottomY_ + 70, 150, 29), p.muted, DT_RIGHT);
    const int volume = audio_.source == AudioSource::Microphone ? settings_.monitorVolume : settings_.fileVolume;
    label(dc, smallFont_, L"音量 " + std::to_wstring(volume) + L"%", rectangle(width_ - 229, bottomY_ + 70, 68, 28), p.muted);
}

void ScopeApp::paintButton(const DRAWITEMSTRUCT& item) {
    const auto& p = palette_;
    if (item.CtlType == ODT_COMBOBOX) {
        const bool selected = (item.itemState & ODS_SELECTED) != 0;
        fill(item.hDC, item.rcItem, selected ? p.active : p.field);
        if (item.itemID == static_cast<UINT>(-1)) return;
        const auto count = static_cast<int>(SendMessageW(item.hwndItem, CB_GETLBTEXTLEN, item.itemID, 0));
        if (count < 0) return;
        std::wstring value(static_cast<std::size_t>(count) + 1, L'\0');
        SendMessageW(item.hwndItem, CB_GETLBTEXT, item.itemID, reinterpret_cast<LPARAM>(value.data()));
        value.resize(static_cast<std::size_t>(count));
        RECT area = item.rcItem;
        area.left += pixels(7);
        label(item.hDC, smallFont_, std::move(value), area, selected ? p.activeInk : p.text);
        return;
    }
    if (item.CtlType != ODT_BUTTON) return;
    RECT area = item.rcItem;
    const bool isInput = inputButton(item.CtlID);
    fill(item.hDC, area, item.CtlID >= PanelTab1 || isInput ? p.card : p.canvas);
    const bool active = buttonOn(static_cast<int>(item.CtlID));
    COLORREF fillColor = active ? p.active : p.field;
    COLORREF border = active ? p.activeEdge : p.edge;
    COLORREF textColor = active ? p.activeInk : p.text;
    if (isInput && active) { fillColor = p.accent; border = p.accent; textColor = p.accentInk; }
    if (item.itemState & ODS_SELECTED) {
        fillColor = active && isInput ? blendColor(p.accent, p.card, 0.12) : active ? p.activePressed : p.pressed;
        textColor = readableOn(textColor, fillColor);
    }
    if (item.itemState & ODS_DISABLED) { fillColor = p.card; border = p.edge; textColor = p.subtle; }
    rounded(item.hDC, area, pixels(9), fillColor, border);
    if (item.itemState & ODS_FOCUS) {
        RECT outline = area;
        InflateRect(&outline, -pixels(4), -pixels(4));
        DrawFocusRect(item.hDC, &outline);
    }
    label(item.hDC, smallFont_, widgetText(item.hwndItem), area, textColor, DT_CENTER);
}

void ScopeApp::measureMenu(MEASUREITEMSTRUCT& item) {
    const auto* title = reinterpret_cast<const wchar_t*>(item.itemData);
    SIZE size{};
    if (title) {
        if (HDC dc = GetDC(hwnd_)) {
            const auto font = SelectObject(dc, font_);
            GetTextExtentPoint32W(dc, title, lstrlenW(title), &size);
            SelectObject(dc, font);
            ReleaseDC(hwnd_, dc);
        }
    }
    item.itemWidth = static_cast<UINT>(std::clamp<LONG>(size.cx + pixels(50), pixels(164), pixels(460)));
    item.itemHeight = static_cast<UINT>(pixels(31));
}

void ScopeApp::paintMenu(const DRAWITEMSTRUCT& item) {
    const auto* title = reinterpret_cast<const wchar_t*>(item.itemData);
    const auto& p = palette_;
    const bool selected = (item.itemState & ODS_SELECTED) != 0;
    fill(item.hDC, item.rcItem, selected ? p.active : p.card);
    RECT textArea = item.rcItem;
    textArea.left += pixels(26);
    textArea.right -= pixels(10);
    if (title) label(item.hDC, font_, title, textArea, selected ? p.activeInk : p.text);
    if (item.itemState & ODS_CHECKED) {
        RECT check = item.rcItem;
        check.right = check.left + pixels(25);
        label(item.hDC, smallFont_, L"✓", check, selected ? p.activeInk : p.muted, DT_CENTER);
    }
}

void ScopeApp::paintGraph() {
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(graph_, &paint);
    RECT bounds{};
    GetClientRect(graph_, &bounds);
    if (!renderTarget_ && bounds.right > 0 && bounds.bottom > 0) {
        auto prop = D2D1::RenderTargetProperties();
        prop.dpiX = static_cast<float>(dpi_);
        prop.dpiY = static_cast<float>(dpi_);
        d2d_->CreateHwndRenderTarget(prop, D2D1::HwndRenderTargetProperties(
            graph_, D2D1::SizeU(static_cast<UINT>(bounds.right), static_cast<UINT>(bounds.bottom))),
            renderTarget_.GetAddressOf());
    }
    if (renderTarget_) {
        const auto size = renderTarget_->GetSize();
        renderTarget_->BeginDraw();
        renderTarget_->Clear(D2D1::ColorF(settings_.theme.background));
        const auto draw = view_.Draw(renderTarget_.Get(), dwrite_.Get(), D2D1::RectF(0, 0, size.width, size.height), makeView());
        const auto endDrawStart = std::chrono::steady_clock::now();
        const HRESULT present = renderTarget_->EndDraw();
        if (FAILED(present)) renderTarget_.Reset();
        else if (draw == S_OK && !IsIconic(hwnd_)) recordPaint(std::chrono::steady_clock::now() - endDrawStart);
    } else {
        fill(dc, bounds, palette_.card);
        label(dc, font_, L"正在初始化绘图", bounds, palette_.muted, DT_CENTER);
    }
    EndPaint(graph_, &paint);
}

void ScopeApp::paintSlider(const NMCUSTOMDRAW& drawing) {
    const auto hwnd = drawing.hdr.hwndFrom;
    RECT area{}, channel{}, thumb{};
    GetClientRect(hwnd, &area);
    SendMessageW(hwnd, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&channel));
    SendMessageW(hwnd, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
    const auto& p = palette_;
    fill(drawing.hdc, area, p.card);
    const LONG mid = (thumb.top + thumb.bottom) / 2;
    const LONG x = (thumb.left + thumb.right) / 2;
    rounded(drawing.hdc, RECT{channel.left, mid-pixels(2), channel.right, mid+pixels(3)}, pixels(4), p.track, p.track);
    if (x > channel.left + 1)
        rounded(drawing.hdc, RECT{channel.left, mid-pixels(2), x, mid+pixels(3)}, pixels(4), p.trace, p.trace);
    rounded(drawing.hdc, RECT{x-pixels(5), mid-pixels(5), x+pixels(6), mid+pixels(6)}, pixels(10), p.accent, p.accent);
    if (GetFocus() == hwnd) DrawFocusRect(drawing.hdc, &area);
}

void ScopeApp::paintTimeline(HDC dc) {
    RECT bounds{};
    GetClientRect(timeline_, &bounds);
    const auto& p = palette_;
    const COLORREF markerB = readableOn(rgbColor(settings_.theme.channel2), p.canvas, 3.0);
    fill(dc, bounds, p.card);
    rounded(dc, bounds, pixels(8), p.canvas, p.edge);
    const int w = bounds.right - 2;
    const int h = bounds.bottom;
    if (w <= 0 || h <= 0) return;

    const auto drawLine = [&](int x1, int y1, int x2, int y2, COLORREF color) {
        HPEN pen = CreatePen(PS_SOLID, 1, color);
        HGDIOBJ old = SelectObject(dc, pen);
        MoveToEx(dc, x1, y1, nullptr);
        LineTo(dc, x2, y2);
        SelectObject(dc, old);
        DeleteObject(pen);
    };
    if (audio_.source != AudioSource::File || !audio_.totalFrames || !audio_.sampleRate) {
        if (audio_.source == AudioSource::Microphone && !latest_.frames.empty()) {
            const auto level = [&](int channel) {
                float max = 0;
                const auto n = std::min<std::size_t>(latest_.frames.size(), audio_.sampleRate / 10);
                for (std::size_t i = latest_.frames.size() - n; i < latest_.frames.size(); ++i) {
                    const auto s = latest_.frames[i];
                    max = std::max(max, std::abs(channel == 0 ? s.ch1 : s.ch2));
                }
                return std::clamp(max, 0.0f, 1.0f);
            };
            const int base = pixels(7);
            const int mid = h / 2;
            const float run = static_cast<float>(w - base * 2);
            fill(dc, RECT{base, 4, base + static_cast<int>(run * level(0)), std::max(mid - 1, 5)}, p.accent);
            if (audio_.channels > 1) fill(dc, RECT{base, mid + 1, base + static_cast<int>(run * level(1)), h - 4}, markerB);
        } else {
            label(dc, smallFont_, L"载入音频后可拖动时间轴定位", bounds, p.subtle, DT_CENTER);
        }
        return;
    }
    const double duration = static_cast<double>(audio_.totalFrames) / audio_.sampleRate;
    const auto at = [&](double time) { return 1 + static_cast<int>(std::clamp(time / duration, 0.0, 1.0) * (w - 1)); };
    if (hasLoopA_ && hasLoopB_ && loopB_ > loopA_) {
        fill(dc, RECT{at(loopA_), 2, at(loopB_), h - 2}, loopEnabled_ ? p.activePressed : p.active);
    }
    const int mid = h / 2;
    drawLine(1, mid, w, mid, p.track);
    if (!overview_.empty()) {
        HPEN pen = CreatePen(PS_SOLID, 1, p.trace);
        HGDIOBJ old = SelectObject(dc, pen);
        for (int x = 1; x < w; ++x) {
            const auto& data = overview_[static_cast<std::size_t>(x-1) * overview_.size() / static_cast<std::size_t>(w-1)];
            if (!data.valid) continue;
            const int top = mid - static_cast<int>(std::clamp(std::max(data.max1, data.max2), -1.0f, 1.0f) * static_cast<float>(mid - 2));
            const int bottom = mid - static_cast<int>(std::clamp(std::min(data.min1, data.min2), -1.0f, 1.0f) * static_cast<float>(mid - 2));
            MoveToEx(dc, x, top, nullptr);
            LineTo(dc, x, std::max(top+1, bottom));
        }
        SelectObject(dc, old);
        DeleteObject(pen);
    }
    if (hasLoopA_) drawLine(at(loopA_), 1, at(loopA_), h - 1, markerB);
    if (hasLoopB_) drawLine(at(loopB_), 1, at(loopB_), h - 1, markerB);
    const double time = timelineDragging_ ? timelineTarget_ : static_cast<double>(audio_.positionFrame) / audio_.sampleRate;
    const int cursor = at(time);
    drawLine(cursor, 1, cursor, h - 1, p.accent);
    fill(dc, RECT{std::max(1, cursor - 3), 1, std::min(w, cursor + 4), pixels(5)}, p.accent);
}

int ScopeApp::pixels(double value) const { return static_cast<int>(std::round(value * dpi_ / 96.0)); }
double ScopeApp::dips(int value) const { return value * 96.0 / dpi_; }

RECT ScopeApp::rectangle(int x, int y, int w, int h) const {
    return RECT{pixels(x), pixels(y), pixels(x+w), pixels(y+h)};
}

POINT ScopeApp::fromLParam(LPARAM lp) const {
    return POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
}

} // namespace scope
