#include "app.hpp"
#include "theme_dialog.hpp"

#include <commdlg.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string_view>
#include <type_traits>
#include <utility>

namespace scope {
namespace {

constexpr std::array<std::size_t,9> FftSizes{512, 1024, 2048, 4096, 8192, 16384, 32768, 65536, 131072};
constexpr std::array<TriggerMode,4> TriggerModes{TriggerMode::Roll, TriggerMode::Auto, TriggerMode::Single, TriggerMode::Normal};
constexpr double Pi = 3.14159265358979323846;

std::wstring textOf(HWND hwnd) {
    const int length = GetWindowTextLengthW(hwnd);
    std::wstring out(static_cast<std::size_t>(length) + 1, L'\0');
    GetWindowTextW(hwnd, out.data(), length + 1);
    out.resize(static_cast<std::size_t>(length));
    return out;
}

std::wstring decimal(double value, int digits) {
    std::wostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::fixed << std::setprecision(digits) << value;
    auto text = stream.str();
    if (digits > 0) {
        while (!text.empty() && text.back() == L'0') text.pop_back();
        if (!text.empty() && text.back() == L'.') text.pop_back();
    }
    if (text == L"-0") text = L"0";
    return text;
}

double parseNumber(const std::wstring& input, double fallback, double low, double high) {
    std::wistringstream in(input);
    in.imbue(std::locale::classic());
    double value = 0;
    if (!(in >> value) || !std::isfinite(value)) return fallback;
    in >> std::ws;
    return in.eof() ? std::clamp(value, low, high) : fallback;
}

void pack16(std::ostream& out, unsigned value) {
    char bytes[] = {static_cast<char>(value & 255u), static_cast<char>((value >> 8) & 255u)};
    out.write(bytes, 2);
}

void pack32(std::ostream& out, unsigned value) {
    pack16(out, value & 65535u);
    pack16(out, value >> 16);
}

} // namespace

DemoFiles::~DemoFiles() {
    for (const auto& path : paths) if (!path.empty()) DeleteFileW(path.c_str());
}

void ScopeApp::setText(int id, const std::wstring& value) {
    const auto item = control(id);
    if (item && textOf(item) != value) SetWindowTextW(item, value.c_str());
}

void ScopeApp::setNumber(int id, double value, int digits) { setText(id, decimal(value, digits)); }

void ScopeApp::setSelection(int id, int index) {
    const auto item = control(id);
    if (item && selection(id) != index) SendMessageW(item, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
}

int ScopeApp::selection(int id) const { return static_cast<int>(SendMessageW(control(id), CB_GETCURSEL, 0, 0)); }

double ScopeApp::number(int id, double fallback, double low, double high) const {
    return parseNumber(textOf(control(id)), fallback, low, high);
}

void ScopeApp::syncControls() {
    setNumber(TimeScale, settings_.secondsPerDiv*1000);
    setNumber(TimeDivisions, settings_.timeDivisions, 0);
    setNumber(AmplitudeDivisions, settings_.amplitudeDivisions, 0);
    setSelection(Layout, settings_.stacked ? 1 : 0);
    setNumber(Gain1, settings_.channels[0].fullScalePerDiv);
    setNumber(Offset1, settings_.channels[0].offset);
    setNumber(Gain2, settings_.channels[1].fullScalePerDiv);
    setNumber(Offset2, settings_.channels[1].offset);
    const auto mode = std::find(TriggerModes.begin(), TriggerModes.end(), settings_.trigger.mode);
    setSelection(TriggerModeControl, static_cast<int>(mode - TriggerModes.begin()));
    setSelection(TriggerChannel, settings_.trigger.channel);
    setSelection(TriggerEdgeControl, static_cast<int>(settings_.trigger.edge));
    setNumber(TriggerLevel, settings_.trigger.level);
    setNumber(TriggerPre, settings_.trigger.preTrigger*100, 2);
    setNumber(TriggerHysteresis, settings_.trigger.hysteresis);
    setNumber(TriggerHoldoff, settings_.trigger.holdoffSeconds*1000, 3);
    setSelection(CursorMode, settings_.cursorMode);
    setSelection(MeasureRange, settings_.measureSelection ? 1 : 0);
    setSelection(AmplitudeUnit, static_cast<int>(settings_.amplitudeUnit));
    const int fftIndex = static_cast<int>(std::find(FftSizes.begin(), FftSizes.end(), settings_.fftSize) - FftSizes.begin());
    setSelection(FftSize, std::clamp(fftIndex, 0, static_cast<int>(FftSizes.size()-1)));
    setNumber(FftDuration, settings_.fftDurationMs, 3);
    setSelection(FftAmplitudeScale, settings_.spectrumLinear ? 1 : 0);
    setNumber(AmpMin, settings_.ampMin, 4);
    setNumber(AmpMax, settings_.ampMax, 4);
    setSelection(FftWindowControl, static_cast<int>(settings_.fftWindow));
    setSelection(FftAxis, settings_.logarithmic ? 1 : 0);
    setSelection(FftSource, settings_.fftCapture ? 1 : 0);
    setSelection(FftCursors, settings_.fftCursors ? 1 : 0);
    setNumber(FreqMin, settings_.frequencyMin);
    setNumber(FreqMax, settings_.frequencyMax);
    setNumber(DbMin, settings_.dbMin);
    setNumber(DbMax, settings_.dbMax);
    setNumber(XyScale, settings_.xyScale);
    setNumber(XyTrail, settings_.xyTrail*100, 1);
    syncTransport();
}

void ScopeApp::syncTransport() {
    const auto enable = [&](int id, bool value) {
        const auto item = control(id);
        if (item && (IsWindowEnabled(item) != FALSE) != value) EnableWindow(item, value);
    };
    const bool file = audio_.source == AudioSource::File;
    setText(PlayPause, audio_.playing ? L"暂停" : L"播放");
    setText(Freeze, frozenDisplay_ ? L"继续  F" : L"冻结  F");
    setText(FullScreen, fullscreen_ ? L"退出全屏" : L"全屏  F11");
    setText(Monitor, audio_.monitoring ? L"关闭监听" : L"开启监听");
    setText(FollowMonitor, audio_.followMonitor ? L"跟随监听 ✓" : L"跟随监听");
    enable(PlayPause, file && !audio_.busy);
    enable(SetLoopA, file && audio_.totalFrames > 0);
    enable(SetLoopB, file && audio_.totalFrames > 0);
    enable(EnableLoop, file && hasLoopA_ && hasLoopB_ && loopB_ > loopA_);
    enable(FollowMonitor, audio_.monitoring);
    enable(Arm, settings_.trigger.mode == TriggerMode::Single);
    const auto slider = control(Volume);
    const int gain = audio_.source == AudioSource::Microphone ? settings_.monitorVolume : settings_.fileVolume;
    if (slider && SendMessageW(slider, TBM_GETPOS, 0, 0) != gain) SendMessageW(slider, TBM_SETPOS, TRUE, gain);
}

void ScopeApp::syncMapping() {
    if (audio_.availableChannels == mappedChannels_ && audio_.channel1 == mapFirst_ && audio_.channel2 == mapSecond_) return;
    mappedChannels_ = audio_.availableChannels;
    mapFirst_ = audio_.channel1;
    mapSecond_ = audio_.channel2;
    for (int id : {Map1, Map2}) {
        const auto combo = control(id);
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        const bool available = id == Map1 ? mappedChannels_ > 0 : mappedChannels_ > 1;
        if (available) {
            for (int ch = 0; ch < mappedChannels_; ++ch) {
                const auto text = L"通道 " + std::to_wstring(ch+1);
                SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
            }
        } else SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"—"));
        EnableWindow(combo, mappedChannels_ > 1);
        setSelection(id, available ? std::max(0, id == Map1 ? mapFirst_ : mapSecond_) : 0);
    }
    if (mappedChannels_ < 2 && settings_.trigger.channel == 1) {
        settings_.trigger.channel = 0;
        setSelection(TriggerChannel, 0);
    }
}

bool ScopeApp::buttonOn(int id) const {
    if (id >= ViewTime && id <= ViewSplit) return id == ViewTime + static_cast<int>(mode_);
    if (id >= PanelTab1 && id <= PanelTab5) {
        const auto& tabs = panelTabs();
        const auto index = static_cast<std::size_t>(id - PanelTab1);
        return index < tabs.size() && tabs[index].panel == panel_;
    }
    switch (id) {
        case Channel1: return settings_.channels[0].visible;
        case Channel2: return settings_.channels[1].visible;
        case Invert1: return settings_.channels[0].inverted;
        case Invert2: return settings_.channels[1].inverted;
        case Freeze: return frozenDisplay_ || triggerState_ == TriggerState::Frozen;
        case SetLoopA: return hasLoopA_;
        case SetLoopB: return hasLoopB_;
        case EnableLoop: return loopEnabled_;
        case Monitor: return audio_.monitoring;
        case OpenFile: return audio_.source == AudioSource::File && !isTestSource();
        case Microphone: return audio_.source == AudioSource::Microphone;
        case TestSignal: return isTestSource();
        case FollowMonitor: return audio_.followMonitor;
        case PlayPause: return audio_.playing;
        case FftAverage: return settings_.fftAverage;
        case FftHold: return settings_.fftHold;
        case FftShow1: return settings_.spectrumVisible[0];
        case FftShow2: return settings_.spectrumVisible[1];
        case XySwap: return settings_.xySwap;
        case XyDots: return settings_.xyDots;
        case XyInvertX: return settings_.xyInverted[0];
        case XyInvertY: return settings_.xyInverted[1];
        case FullScreen: return fullscreen_;
    }
    return false;
}

void ScopeApp::setView(ViewMode mode) {
    if (mode_ == mode) return;
    mode_ = mode;
    panel_ = panelByView_[static_cast<std::size_t>(mode_)];
    layout();
    tick(true);
    repaint(true);
}

void ScopeApp::command(int id, int note) {
    if (note == EN_KILLFOCUS) { commitEdit(id); return; }
    if (note == CBN_SELCHANGE) {
        const int choice = selection(id);
        if (choice < 0) return;
        bool reset = false;
        switch (id) {
            case Layout: settings_.stacked = choice == 1; break;
            case Map1:
            case Map2: {
                if (mappedChannels_ < 2) return;
                int first = selection(Map1), second = selection(Map2);
                if (first == second) {
                    if (id == Map1) second = mapFirst_;
                    else first = mapSecond_;
                }
                if (first >= 0 && second >= 0 && first != second) engine_.setChannels(first, second);
                setSelection(Map1, first);
                setSelection(Map2, second);
                return;
            }
            case TriggerModeControl:
                settings_.trigger.mode = TriggerModes[static_cast<std::size_t>(choice)];
                reset = true;
                panFrames_ = 0;
                if (frozenDisplay_) { frozenDisplay_ = false; frozen_ = {}; frozenLive_ = {}; }
                break;
            case TriggerChannel:
                settings_.trigger.channel = audio_.channels < 2 ? 0 : choice;
                reset = true;
                break;
            case TriggerEdgeControl: settings_.trigger.edge = static_cast<TriggerEdge>(choice); reset = true; break;
            case CursorMode: settings_.cursorMode = choice; break;
            case MeasureRange: settings_.measureSelection = choice == 1; break;
            case AmplitudeUnit: settings_.amplitudeUnit = static_cast<Unit>(choice); break;
            case FftAmplitudeScale:
                settings_.spectrumLinear = choice == 1;
                layout();
                break;
            case FftSize: settings_.fftSize = FftSizes[static_cast<std::size_t>(choice)]; fft_ = {}; break;
            case FftWindowControl: settings_.fftWindow = static_cast<FftWindow>(choice); fft_ = {}; break;
            case FftAxis: settings_.logarithmic = choice == 1; break;
            case FftSource: settings_.fftCapture = choice == 1; fft_ = {}; break;
            case FftCursors: settings_.fftCursors = choice == 1; break;
            default: return;
        }
        if (id == FftSize || id == FftWindowControl || id == FftSource) { averaged_ = {}; peakHeld_ = {}; }
        syncControls();
        changeSettings(reset);
        return;
    }
    if (note != BN_CLICKED) return;
    if (id >= ViewTime && id <= ViewSplit) {
        setView(static_cast<ViewMode>(id - ViewTime));
        return;
    }
    if (id >= PanelTab1 && id <= PanelTab5) {
        const auto& tabs = panelTabs();
        const auto index = static_cast<std::size_t>(id - PanelTab1);
        if (index >= tabs.size() || panel_ == tabs[index].panel) return;
        panel_ = tabs[index].panel;
        panelByView_[static_cast<std::size_t>(mode_)] = panel_;
        layout();
        tick(true);
        repaint(true);
        return;
    }
    switch (id) {
        case OpenFile: openFile(); return;
        case Microphone: chooseDevice(true); return;
        case TestSignal: chooseTestSignal(); return;
        case AudioOutput: chooseDevice(false); return;
        case More: showActions(); return;
        case Theme: chooseTheme(); return;
        case Export: {
            const auto option = popup(Export, {L"当前图表  PNG", L"当前波形样本  CSV"});
            if (option >= 0) exportData(option == 0);
            return;
        }
        case AutoSetup: autoSetup(); return;
        case PlayPause: playPause(); return;
        case Freeze: toggleFreeze(); return;
        case FullScreen: toggleFullscreen(); return;
        case SetLoopA:
        case SetLoopB:
            if (audio_.sampleRate && audio_.source == AudioSource::File) {
                const double time = static_cast<double>(audio_.positionFrame) / audio_.sampleRate;
                if (id == SetLoopA) { loopA_ = time; hasLoopA_ = true; }
                else { loopB_ = time; hasLoopB_ = true; }
                if (hasLoopA_ && hasLoopB_ && loopB_ <= loopA_) showNotice(L"B 点需要晚于 A 点");
                setLoop();
            }
            return;
        case EnableLoop:
            loopEnabled_ = !loopEnabled_;
            setLoop();
            return;
        case Monitor:
            if (!audio_.monitoring) showNotice(L"建议戴耳机监听，避免扬声器反馈");
            engine_.setMonitor(!audio_.monitoring);
            break;
        case FollowMonitor: engine_.setFollowMonitor(!audio_.followMonitor); break;
        case Channel1: settings_.channels[0].visible = !settings_.channels[0].visible; break;
        case Channel2: settings_.channels[1].visible = !settings_.channels[1].visible; break;
        case Invert1: settings_.channels[0].inverted = !settings_.channels[0].inverted; break;
        case Invert2: settings_.channels[1].inverted = !settings_.channels[1].inverted; break;
        case Arm:
            if (frozenDisplay_) { frozenDisplay_ = false; frozen_ = {}; frozenLive_ = {}; }
            panFrames_ = 0;
            pausedViewStart_.reset();
            triggerViewOffset_.reset();
            detector_.arm();
            break;
        case FftAverage: settings_.fftAverage = !settings_.fftAverage; averaged_ = {}; peakHeld_ = {}; break;
        case FftHold: settings_.fftHold = !settings_.fftHold; peakHeld_ = {}; break;
        case FftShow1: settings_.spectrumVisible[0] = !settings_.spectrumVisible[0]; break;
        case FftShow2: settings_.spectrumVisible[1] = !settings_.spectrumVisible[1]; break;
        case XySwap: settings_.xySwap = !settings_.xySwap; break;
        case XyDots: settings_.xyDots = !settings_.xyDots; break;
        case XyInvertX: settings_.xyInverted[0] = !settings_.xyInverted[0]; break;
        case XyInvertY: settings_.xyInverted[1] = !settings_.xyInverted[1]; break;
        default: return;
    }
    syncTransport();
    changeSettings();
}

void ScopeApp::commitEdit(int id) {
    bool change = false, reset = false;
    const auto assign = [&](auto& field, double scale, double low, double high, int precision = 4) {
        using Value = std::remove_reference_t<decltype(field)>;
        const auto newValue = static_cast<Value>(number(id, static_cast<double>(field)*scale, low, high) / scale);
        change = std::abs(static_cast<double>(field)-newValue) > 1e-8;
        if (change) field = newValue;
        setNumber(id, static_cast<double>(field) * scale, precision);
    };
    switch (id) {
        case TimeScale: assign(settings_.secondsPerDiv, 1000, 0.1, 1000); break;
        case TimeDivisions: assign(settings_.timeDivisions, 1, 2, 24, 0); break;
        case AmplitudeDivisions: assign(settings_.amplitudeDivisions, 1, 2, 24, 0); break;
        case FftDuration:
            assign(settings_.fftDurationMs, 1, 0, 2000, 3);
            if (change) { fft_ = {}; averaged_ = {}; peakHeld_ = {}; }
            break;
        case AmpMin: assign(settings_.ampMin, 1, 0, settings_.ampMax - 0.0001); break;
        case AmpMax: assign(settings_.ampMax, 1, settings_.ampMin + 0.0001, 256); break;
        case Gain1: assign(settings_.channels[0].fullScalePerDiv, 1, 0.002, 10); break;
        case Gain2: assign(settings_.channels[1].fullScalePerDiv, 1, 0.002, 10); break;
        case Offset1: assign(settings_.channels[0].offset, 1, -5, 5); break;
        case Offset2: assign(settings_.channels[1].offset, 1, -5, 5); break;
        case TriggerLevel: assign(settings_.trigger.level, 1, -4, 4); reset = true; break;
        case TriggerPre: assign(settings_.trigger.preTrigger, 100, 0, 90, 2); reset = true; break;
        case TriggerHysteresis: assign(settings_.trigger.hysteresis, 1, 0, 2); reset = true; break;
        case TriggerHoldoff: assign(settings_.trigger.holdoffSeconds, 1000, 0, 10000, 3); reset = true; break;
        case FreqMin: assign(settings_.frequencyMin, 1, 0, settings_.frequencyMax-1); break;
        case FreqMax: assign(settings_.frequencyMax, 1, settings_.frequencyMin+1, 192000); break;
        case DbMin: assign(settings_.dbMin, 1, -180, settings_.dbMax-3); break;
        case DbMax: assign(settings_.dbMax, 1, settings_.dbMin+3, 48); break;
        case XyScale: assign(settings_.xyScale, 1, 0.01, 10); break;
        case XyTrail: assign(settings_.xyTrail, 100, 0, 100, 2); break;
        default: return;
    }
    if (!change) return;
    if (id == TimeScale || id == TimeDivisions) resizeTimeViewport(0.5);
    else changeSettings(reset);
}

void ScopeApp::setLoop() {
    if (!hasLoopA_ || !hasLoopB_ || loopB_ <= loopA_) loopEnabled_ = false;
    engine_.setLoop(loopEnabled_, loopA_, loopB_);
    syncTransport();
    repaint(true);
}

void ScopeApp::showNotice(const std::wstring& message) {
    notice_ = message;
    noticeUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    updateStatusText();
}

int ScopeApp::popup(int anchor, const std::vector<std::wstring>& options, int checked, int alsoChecked) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return -1;
    HBRUSH background = CreateSolidBrush(palette_.card);
    if (background) {
        MENUINFO info{};
        info.cbSize = sizeof(info);
        info.fMask = MIM_BACKGROUND;
        info.hbrBack = background;
        SetMenuInfo(menu, &info);
    }
    for (std::size_t i = 0; i < options.size(); ++i) {
        MENUITEMINFOW item{};
        item.cbSize = sizeof(item);
        if (options[i].empty()) {
            item.fMask = MIIM_FTYPE;
            item.fType = MFT_SEPARATOR;
            InsertMenuItemW(menu, static_cast<UINT>(i), TRUE, &item);
            continue;
        }
        item.fMask = MIIM_FTYPE | MIIM_ID | MIIM_STATE | MIIM_DATA | MIIM_STRING;
        item.fType = MFT_OWNERDRAW;
        item.fState = checked == static_cast<int>(i) || alsoChecked == static_cast<int>(i) ? MFS_CHECKED : MFS_UNCHECKED;
        item.wID = static_cast<UINT>(i + 1);
        item.dwTypeData = const_cast<wchar_t*>(options[i].c_str());
        item.dwItemData = reinterpret_cast<ULONG_PTR>(options[i].c_str());
        InsertMenuItemW(menu, static_cast<UINT>(i), TRUE, &item);
    }
    RECT bounds{};
    GetWindowRect(control(anchor), &bounds);
    const auto selected = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_NONOTIFY,
                                          bounds.left, bounds.bottom + pixels(3), hwnd_, nullptr);
    DestroyMenu(menu);
    if (background) DeleteObject(background);
    return static_cast<int>(selected) - 1;
}

void ScopeApp::chooseDevice(bool input) {
    const auto devices = engine_.devices(input);
    std::vector<std::wstring> options{input ? L"系统默认麦克风" : L"系统默认输出"};
    int active = 0;
    const auto& current = input ? audio_.inputId : audio_.outputId;
    for (const auto& device : devices) {
        if (device.id.empty()) continue;
        options.push_back(device.name.empty() ? device.id : device.name);
        if (current == device.id) active = static_cast<int>(options.size()-1);
    }
    const bool capturing = input && audio_.source == AudioSource::Microphone;
    int sharedMode = -1;
    int stop = -1;
    if (input) {
        options.emplace_back();
        sharedMode = static_cast<int>(options.size());
        options.push_back(L"共享模式");
        options.push_back(L"独占低延迟");
        if (capturing) {
            options.emplace_back();
            stop = static_cast<int>(options.size());
            options.push_back(L"停止采集");
        }
    }
    const int checkedMode = input ? sharedMode + static_cast<int>(microphoneExclusive_) : -1;
    const auto clicked = popup(input ? Microphone : AudioOutput, options, active, checkedMode);
    if (clicked < 0) return;
    if (clicked == stop) {
        engine_.stop();
        showNotice(L"已停止采集");
        return;
    }
    if (input && (clicked == sharedMode || clicked == sharedMode + 1)) {
        const bool exclusive = clicked == sharedMode + 1;
        const bool reconnect = exclusive != microphoneExclusive_ || exclusive != audio_.captureExclusive;
        microphoneExclusive_ = exclusive;
        if (audio_.source == AudioSource::Microphone && reconnect) {
            engine_.startMicrophone(audio_.inputId, microphoneExclusive_);
        }
        if (!settingsFile(L"last", true)) showNotice(L"无法保存麦克风采集模式");
        return;
    }
    std::wstring selected;
    int index = 0;
    for (const auto& device : devices) {
        if (!device.id.empty() && ++index == clicked) { selected = device.id; break; }
    }
    if (input) {
        frozenDisplay_ = false;
        frozen_ = {};
        frozenLive_ = {};
        panFrames_ = 0;
        detector_.reset();
        engine_.setMonitorVolume(static_cast<float>(settings_.monitorVolume)/100.0f);
        engine_.startMicrophone(std::move(selected), microphoneExclusive_);
    } else engine_.setOutputDevice(std::move(selected));
    changeSettings(true);
}

void ScopeApp::chooseTestSignal() {
    const auto clicked = popup(TestSignal, {L"750 Hz  ·  同相", L"750 Hz  ·  相差 90°", L"750 Hz  ·  反相", L"750 Hz / 1500 Hz"});
    if (clicked < 0) return;
    const auto path = generateTestFile(clicked);
    if (path.empty()) showNotice(L"无法生成测试信号");
    else openPath(path, false);
}

bool ScopeApp::isTestSource() const {
    return audio_.source == AudioSource::File && !audio_.path.empty() &&
           std::find(demoFiles_.paths.begin(), demoFiles_.paths.end(), audio_.path) != demoFiles_.paths.end();
}

void ScopeApp::chooseTheme() {
    const auto preview = [this](const ScopeTheme& candidate) {
        settings_.theme = candidate;
        applyTheme();
    };
    if (showThemeDialog(hwnd_, settings_.theme, preview)) settingsFile(L"last", true);
}

void ScopeApp::openPath(const std::wstring& path, bool play) {
    frozenDisplay_ = false;
    frozen_ = {};
    frozenLive_ = {};
    display_ = {};
    latest_ = {};
    panFrames_ = 0;
    loopEnabled_ = hasLoopA_ = hasLoopB_ = false;
    fft_ = {};
    averaged_ = peakHeld_ = {};
    overview_.clear();
    lastOverview_ = {};
    engine_.setVolume(static_cast<float>(settings_.fileVolume)/100.0f);
    engine_.loadFile(path);
    if (play) engine_.play();
    changeSettings(true);
}

void ScopeApp::openFile() {
    std::array<wchar_t,32768> name{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd_;
    dialog.lpstrFile = name.data();
    dialog.nMaxFile = static_cast<DWORD>(name.size());
    dialog.lpstrFilter = L"音频文件 (WAV, MP3, FLAC, M4A, AAC)\0*.wav;*.mp3;*.flac;*.m4a;*.aac\0所有文件\0*.*\0";
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&dialog)) openPath(name.data(), true);
}

void ScopeApp::playPause() {
    if (audio_.source != AudioSource::File) return;
    if (audio_.playing) engine_.pause();
    else engine_.play();
}

std::wstring ScopeApp::saveDialog(const wchar_t* filter, const wchar_t* extension, const wchar_t* title) {
    std::array<wchar_t,32768> name{};
    std::filesystem::path suggestion(title);
    if (audio_.source == AudioSource::File &&
        std::find(demoFiles_.paths.begin(), demoFiles_.paths.end(), audio_.path) == demoFiles_.paths.end()) {
        suggestion = std::filesystem::path(audio_.path).parent_path() / suggestion;
    }
    lstrcpynW(name.data(), suggestion.c_str(), static_cast<int>(name.size()));
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd_;
    dialog.lpstrFile = name.data();
    dialog.nMaxFile = static_cast<DWORD>(name.size());
    dialog.lpstrFilter = filter;
    dialog.lpstrDefExt = extension;
    dialog.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
    return GetSaveFileNameW(&dialog) ? name.data() : L"";
}

void ScopeApp::exportData(bool image) {
    if (image) {
        const auto name = saveDialog(L"PNG 图像\0*.png\0", L"png", L"示波器");
        if (name.empty()) return;
        RECT bounds{};
        GetClientRect(graph_, &bounds);
        const auto hr = view_.SavePng(d2d_.Get(), dwrite_.Get(), name.c_str(),
            static_cast<UINT>(bounds.right), static_cast<UINT>(bounds.bottom), makeView(), static_cast<float>(dpi_));
        showNotice(SUCCEEDED(hr) ? L"图表已导出" : L"无法保存 PNG");
        return;
    }
    const auto range = selectionRange();
    if (!range.second || !display_.sampleRate) { showNotice(L"当前选区没有可导出的波形"); return; }
    const auto name = saveDialog(L"CSV 数据\0*.csv\0", L"csv", L"波形");
    if (name.empty()) return;
    std::ofstream out(std::filesystem::path(name), std::ios::binary | std::ios::trunc);
    out.imbue(std::locale::classic());
    out << "time_s,ch1_FS";
    if (display_.channels > 1) out << ",ch2_FS";
    out << "\r\n" << std::setprecision(10);
    for (std::size_t i = range.first; i < range.first + range.second; ++i) {
        const auto sample = display_.frames[i];
        out << static_cast<double>(display_.firstFrame + i)/display_.sampleRate << ',' << sample.ch1;
        if (display_.channels > 1) out << ',' << sample.ch2;
        out << "\r\n";
    }
    out.close();
    showNotice(out ? L"波形数据已导出" : L"无法保存 CSV");
}

void ScopeApp::toggleFullscreen() {
    if (!fullscreen_) {
        GetWindowPlacement(hwnd_, &previousPlacement_);
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (!GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        fullscreen_ = true;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPos(hwnd_, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top, monitor.rcMonitor.right-monitor.rcMonitor.left,
                     monitor.rcMonitor.bottom-monitor.rcMonitor.top, SWP_FRAMECHANGED);
    } else {
        fullscreen_ = false;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPlacement(hwnd_, &previousPlacement_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    syncTransport();
    layout();
}

void ScopeApp::timelineSeek(LPARAM lp) {
    if (!audio_.sampleRate || !audio_.totalFrames) return;
    RECT client{};
    GetClientRect(timeline_, &client);
    const double progress = std::clamp(static_cast<double>(GET_X_LPARAM(lp)) / std::max<LONG>(client.right-1, 1), 0.0, 1.0);
    timelineTarget_ = progress * static_cast<double>(audio_.totalFrames)/audio_.sampleRate;
    updateStatusText();
    InvalidateRect(timeline_, nullptr, FALSE);
}

void ScopeApp::graphPress(LPARAM lp) {
    SetFocus(graph_);
    const auto p = fromLParam(lp);
    drag_ = view_.HitTest(static_cast<float>(dips(p.x)), static_cast<float>(dips(p.y)));
    if (drag_.region == GraphRegion::None) return;
    graphDragging_ = true;
    dragStartX_ = p.x;
    dragStartFrame_ = visibleStart_;
    SetCapture(graph_);
}

void ScopeApp::graphDrag(LPARAM lp) {
    const auto p = fromLParam(lp);
    const float x = static_cast<float>(dips(p.x));
    const float y = static_cast<float>(dips(p.y));
    if (!graphDragging_) {
        const auto hit = view_.HitTest(x, y);
        if (hit.handle != GraphHandle::None) {
            const bool vertical = hit.handle == GraphHandle::Trigger || hit.handle == GraphHandle::AmplitudeCursorA ||
                                  hit.handle == GraphHandle::AmplitudeCursorB;
            SetCursor(LoadCursorW(nullptr, vertical ? IDC_SIZENS : IDC_SIZEWE));
        }
        return;
    }
    if (drag_.handle == GraphHandle::Trigger) {
        settings_.trigger.level = std::clamp(view_.TriggerLevelAtY(y), -4.0f, 4.0f);
        setNumber(TriggerLevel, settings_.trigger.level);
        changeSettings(true);
    } else if (drag_.handle == GraphHandle::AmplitudeCursorA || drag_.handle == GraphHandle::AmplitudeCursorB) {
        auto& cursor = drag_.handle == GraphHandle::AmplitudeCursorA ? settings_.amplitudeCursorA : settings_.amplitudeCursorB;
        cursor = view_.YFraction(GraphRegion::Time, y);
        repaint(panel_ == Panel::Measure);
    } else if (drag_.handle == GraphHandle::CursorA || drag_.handle == GraphHandle::CursorB) {
        double value = view_.XFraction(drag_.region, x);
        if (drag_.region == GraphRegion::Time && viewFrames_ < 1200) {
            const double span = static_cast<double>(viewFrames_);
            value = std::clamp((std::round(visibleStart_ + value * span) - visibleStart_) / span, 0.0, 1.0);
        }
        const bool first = drag_.handle == GraphHandle::CursorA;
        if (drag_.region == GraphRegion::Spectrum) {
            auto& cursor = first ? settings_.spectrumCursorA : settings_.spectrumCursorB;
            cursor = value;
            repaint(panel_ == Panel::FftMeasure);
            return;
        }
        auto& cursor = first ? settings_.cursorA : settings_.cursorB;
        cursor = value;
        changeSettings();
    } else if (drag_.region == GraphRegion::Time && canPanTimeViewport() && std::abs(p.x-dragStartX_) > 2) {
        const double ratio = view_.XFraction(GraphRegion::Time, x) -
                             view_.XFraction(GraphRegion::Time, static_cast<float>(dips(dragStartX_)));
        setTimeViewportStart(dragStartFrame_ - ratio * static_cast<double>(viewFrames_), viewFrames_);
        changeSettings();
    }
}

void ScopeApp::graphWheel(WPARAM wp, LPARAM lp) {
    POINT point = fromLParam(lp);
    ScreenToClient(graph_, &point);
    const float x = static_cast<float>(dips(point.x));
    const float y = static_cast<float>(dips(point.y));
    const auto hit = view_.HitTest(x, y);
    const double rotation = static_cast<double>(GET_WHEEL_DELTA_WPARAM(wp))/WHEEL_DELTA;
    const double scale = std::pow(1.25, -rotation);
    if (hit.region == GraphRegion::Time) {
        const auto value = std::clamp(settings_.secondsPerDiv * scale, 0.0001, 1.0);
        if (value == settings_.secondsPerDiv) return;
        settings_.secondsPerDiv = value;
        setNumber(TimeScale, settings_.secondsPerDiv * 1000);
        resizeTimeViewport(view_.XFraction(GraphRegion::Time, x));
        return;
    } else if (hit.region == GraphRegion::Spectrum) {
        const auto frame = makeView();
        const double center = view_.FrequencyAtX(x);
        const auto lo = frame.frequencyMin, hi = frame.frequencyMax;
        const auto zoom = [&](double value) {
            return settings_.logarithmic ? center * std::pow(value / center, scale) : center+(value-center)*scale;
        };
        const double end = (audio_.sampleRate ? audio_.sampleRate : 48000) * 0.5;
        settings_.frequencyMin = std::clamp(zoom(lo), settings_.logarithmic ? 1.0 : 0.0, end-1);
        settings_.frequencyMax = std::clamp(zoom(hi), settings_.frequencyMin+1, end);
    } else if (hit.region == GraphRegion::XY) {
        settings_.xyScale = std::clamp(settings_.xyScale/scale, 0.01, 10.0);
    } else return;
    syncControls();
    changeSettings();
}

bool ScopeApp::settingsFile(const wchar_t* section, bool write) {
    if (settingsPath_.empty()) return false;
    std::wstring contents;
    if (write) {
        const auto dir = std::filesystem::path(settingsPath_).parent_path().wstring();
        CreateDirectoryW(dir.c_str(), nullptr);
        contents.append(L"version=2");
        contents.push_back(L'\0');
    }
    const auto field = [&](const wchar_t* key, auto& value, double minimum, double maximum) {
        using Value = std::remove_reference_t<decltype(value)>;
        if (write) {
            const auto text = decimal(static_cast<double>(value), 9);
            contents.append(key);
            contents.push_back(L'=');
            contents.append(text);
            contents.push_back(L'\0');
        } else {
            wchar_t buffer[48]{};
            if (GetPrivateProfileStringW(section, key, L"", buffer, static_cast<DWORD>(std::size(buffer)), settingsPath_.c_str())) {
                value = static_cast<Value>(parseNumber(buffer, static_cast<double>(value), minimum, maximum));
            }
        }
    };
    field(L"secondsPerDiv", settings_.secondsPerDiv, 0.0001, 1);
    field(L"timeDivisions", settings_.timeDivisions, 2, 24);
    field(L"amplitudeDivisions", settings_.amplitudeDivisions, 2, 24);
    field(L"gain1", settings_.channels[0].fullScalePerDiv, 0.002, 10);
    field(L"gain2", settings_.channels[1].fullScalePerDiv, 0.002, 10);
    field(L"offset1", settings_.channels[0].offset, -5, 5);
    field(L"offset2", settings_.channels[1].offset, -5, 5);
    field(L"show1", settings_.channels[0].visible, 0, 1);
    field(L"show2", settings_.channels[1].visible, 0, 1);
    field(L"inv1", settings_.channels[0].inverted, 0, 1);
    field(L"inv2", settings_.channels[1].inverted, 0, 1);
    field(L"triggerMode", settings_.trigger.mode, 0, 3);
    field(L"triggerChannel", settings_.trigger.channel, 0, 1);
    field(L"triggerEdge", settings_.trigger.edge, 0, 1);
    field(L"triggerLevel", settings_.trigger.level, -4, 4);
    field(L"triggerPre", settings_.trigger.preTrigger, 0, 0.9);
    field(L"triggerHysteresis", settings_.trigger.hysteresis, 0, 2);
    field(L"triggerHoldoff", settings_.trigger.holdoffSeconds, 0, 10);
    field(L"fftSize", settings_.fftSize, 512, 131072);
    field(L"fftDurationMs", settings_.fftDurationMs, 0, 2000);
    field(L"spectrumLinear", settings_.spectrumLinear, 0, 1);
    field(L"ampMax", settings_.ampMax, 0.0001, 256);
    field(L"ampMin", settings_.ampMin, 0, settings_.ampMax - 0.0001);
    field(L"fftWindow", settings_.fftWindow, 0, 2);
    field(L"frequencyMax", settings_.frequencyMax, 1, 192000);
    field(L"frequencyMin", settings_.frequencyMin, 0, settings_.frequencyMax-1);
    field(L"dbMax", settings_.dbMax, -100, 48);
    field(L"dbMin", settings_.dbMin, -180, settings_.dbMax-3);
    field(L"stacked", settings_.stacked, 0, 1);
    field(L"logarithmic", settings_.logarithmic, 0, 1);
    field(L"fftCapture", settings_.fftCapture, 0, 1);
    field(L"fftAverage", settings_.fftAverage, 0, 1);
    field(L"fftHold", settings_.fftHold, 0, 1);
    field(L"fftCursors", settings_.fftCursors, 0, 1);
    field(L"fftShow1", settings_.spectrumVisible[0], 0, 1);
    field(L"fftShow2", settings_.spectrumVisible[1], 0, 1);
    field(L"spectrumCursorA", settings_.spectrumCursorA, 0, 1);
    field(L"spectrumCursorB", settings_.spectrumCursorB, 0, 1);
    field(L"xySwap", settings_.xySwap, 0, 1);
    field(L"xyDots", settings_.xyDots, 0, 1);
    field(L"xyScale", settings_.xyScale, 0.01, 10);
    field(L"xyTrail", settings_.xyTrail, 0, 1);
    field(L"xyInvertX", settings_.xyInverted[0], 0, 1);
    field(L"xyInvertY", settings_.xyInverted[1], 0, 1);
    field(L"cursorMode", settings_.cursorMode, 0, 3);
    field(L"amplitudeCursorA", settings_.amplitudeCursorA, 0, 1);
    field(L"amplitudeCursorB", settings_.amplitudeCursorB, 0, 1);
    field(L"cursorA", settings_.cursorA, 0, 1);
    field(L"cursorB", settings_.cursorB, 0, 1);
    if (!write && settings_.cursorMode == 2 && GetPrivateProfileIntW(section, L"version", 0, settingsPath_.c_str()) < 2) {
        settings_.amplitudeCursorA = settings_.cursorA;
        settings_.amplitudeCursorB = settings_.cursorB;
    }
    field(L"measureSelection", settings_.measureSelection, 0, 1);
    field(L"amplitudeUnit", settings_.amplitudeUnit, 0, 2);
    field(L"fileVolume", settings_.fileVolume, 0, 100);
    field(L"refreshRate", settings_.refreshRate, 0, 120);
    field(L"monitorVolume", settings_.monitorVolume, 0, 100);
    if (std::wstring_view(section) == L"last") field(L"microphoneExclusive", microphoneExclusive_, 0, 1);
    field(L"colorBackground", settings_.theme.background, 0, 0xffffff);
    field(L"colorPlot", settings_.theme.plot, 0, 0xffffff);
    field(L"colorGrid", settings_.theme.grid, 0, 0xffffff);
    field(L"colorChannel1", settings_.theme.channel1, 0, 0xffffff);
    field(L"colorChannel2", settings_.theme.channel2, 0, 0xffffff);
    field(L"colorTrigger", settings_.theme.trigger, 0, 0xffffff);
    field(L"colorCursor", settings_.theme.cursor, 0, 0xffffff);
    field(L"colorXY", settings_.theme.xy, 0, 0xffffff);
    if (std::find(FftSizes.begin(), FftSizes.end(), settings_.fftSize) == FftSizes.end()) settings_.fftSize = 4096;
    if (!write) return GetPrivateProfileIntW(section, L"version", 0, settingsPath_.c_str()) != 0;
    contents.push_back(L'\0');
    return WritePrivateProfileSectionW(section, contents.c_str(), settingsPath_.c_str()) != FALSE;
}

std::wstring ScopeApp::generateTestFile(int choice) {
    if (choice < 0 || choice >= static_cast<int>(demoFiles_.paths.size())) return L"";
    auto& stored = demoFiles_.paths[static_cast<std::size_t>(choice)];
    if (!stored.empty()) return stored;
    wchar_t temp[MAX_PATH+1]{};
    wchar_t name[MAX_PATH+1]{};
    const auto length = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
    if (!length || length >= std::size(temp) || !GetTempFileNameW(temp, L"VSO", 0, name)) return L"";
    std::wstring path(name);
    path.replace(path.size()-4, 4, L".wav");
    if (!MoveFileW(name, path.c_str())) { DeleteFileW(name); return L""; }
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!out) { DeleteFileW(path.c_str()); return L""; }

    constexpr unsigned rate = 48000, count = rate*8, bytes = count*4;
    out.write("RIFF",4); pack32(out,36+bytes); out.write("WAVEfmt ",8); pack32(out,16);
    pack16(out,1); pack16(out,2); pack32(out,rate); pack32(out,rate*4); pack16(out,4); pack16(out,16);
    out.write("data",4); pack32(out,bytes);
    const double phase[] = {0, Pi/2, Pi, Pi/4};
    for (unsigned i = 0; i < count; ++i) {
        const double angle = 2*Pi*750.0 * i/rate;
        const int left = static_cast<int>(std::lround(16384*std::sin(angle)));
        const int right = static_cast<int>(std::lround(16384*std::sin(angle*(choice == 3 ? 2 : 1) + phase[choice])));
        pack16(out, static_cast<unsigned>(left));
        pack16(out, static_cast<unsigned>(right));
    }
    out.close();
    if (!out) { DeleteFileW(path.c_str()); return L""; }
    stored = path;
    return stored;
}

} // namespace scope

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int show) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int result = 1;
    try {
        std::wstring initial;
        int argc = 0;
        LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (arguments) {
            if (argc > 1) initial = arguments[1];
            LocalFree(arguments);
        }
        scope::ScopeApp app(instance);
        if (app.start(show, initial)) result = app.run();
        else MessageBoxW(nullptr, L"无法初始化图形或窗口组件。", L"虚拟示波器", MB_ICONERROR | MB_OK);
    } catch (...) {
        MessageBoxW(nullptr, L"应用启动或运行时发生错误。", L"虚拟示波器", MB_ICONERROR | MB_OK);
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return result;
}
