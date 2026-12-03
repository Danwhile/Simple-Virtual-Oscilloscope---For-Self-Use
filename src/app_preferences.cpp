#include "app.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <functional>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace scope {
namespace {
constexpr wchar_t NamedPrefix[] = L"named.";
constexpr std::array<int, 7> RefreshRates{15, 24, 30, 45, 60, 120, 0};
constexpr std::size_t MaxPresetLength = 48;
constexpr int NameField = 101;
constexpr int NameStatus = 103;
constexpr int PresetList = 201;
constexpr int RenamePreset = 202;
constexpr int CopyPreset = 203;
constexpr int DeletePreset = 204;
constexpr int ManagerStatus = 205;

std::wstring trimName(std::wstring value) {
    const auto isSpace = [](wchar_t ch) {
        WORD type = 0;
        return GetStringTypeW(CT_CTYPE1, &ch, 1, &type) && (type & C1_SPACE);
    };
    const auto start = std::find_if_not(value.begin(), value.end(), isSpace);
    const auto end = std::find_if_not(value.rbegin(), value.rend(), isSpace).base();
    return start < end ? std::wstring(start, end) : std::wstring{};
}

bool validPresetName(std::wstring_view name) {
    if (name.empty() || name.size() > MaxPresetLength) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const auto code = name[i];
        if (code < 0x20 || (code >= 0x7F && code <= 0x9F) || IS_LOW_SURROGATE(code)) return false;
        if (IS_HIGH_SURROGATE(code) && (++i == name.size() || !IS_LOW_SURROGATE(name[i]))) return false;
    }
    return true;
}

class DialogLayout {
public:
    DialogLayout(WORD count, WORD width, WORD height, const wchar_t* title) {
        dword(WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT | DS_CENTER);
        dword(0);
        word(count); word(0); word(0); word(width); word(height);
        word(0); word(0);
        text(title); word(9); text(L"Segoe UI");
    }

    void item(WORD id, DWORD style, WORD kind, WORD x, WORD y, WORD w, WORD h, const wchar_t* caption) {
        if (data_.size() % 2) word(0);
        dword(WS_CHILD | WS_VISIBLE | style); dword(0);
        word(x); word(y); word(w); word(h); word(id);
        word(0xffff); word(kind); text(caption); word(0);
    }

    const DLGTEMPLATE* get() const { return reinterpret_cast<const DLGTEMPLATE*>(data_.data()); }

private:
    void word(WORD value) { data_.push_back(value); }
    void dword(DWORD value) { word(LOWORD(value)); word(HIWORD(value)); }
    void text(const wchar_t* value) {
        for (; *value; ++value) word(static_cast<WORD>(*value));
        word(0);
    }

    std::vector<WORD> data_;
};

using NameValidator = std::function<std::wstring(const std::wstring&)>;
struct NameRequest {
    std::wstring value;
    NameValidator errorFor;
};

INT_PTR CALLBACK presetNameProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, lp);
        const auto& request = *reinterpret_cast<const NameRequest*>(lp);
        SetDlgItemTextW(window, NameField, request.value.c_str());
        SendDlgItemMessageW(window, NameField, EM_LIMITTEXT, MaxPresetLength, 0);
        SetFocus(GetDlgItem(window, NameField));
        SendDlgItemMessageW(window, NameField, EM_SETSEL, 0, -1);
        return FALSE;
    }
    if (msg == WM_COMMAND && LOWORD(wp) == IDOK) {
        wchar_t name[MaxPresetLength + 1]{};
        GetDlgItemTextW(window, NameField, name, static_cast<int>(std::size(name)));
        auto& request = *reinterpret_cast<NameRequest*>(GetWindowLongPtrW(window, DWLP_USER));
        auto value = trimName(name);
        std::wstring error;
        if (!validPresetName(value)) error = value.empty() ? L"请输入预设名称。" : L"名称包含无效字符，请重新输入。";
        else if (request.errorFor) error = request.errorFor(value);
        if (!error.empty()) {
            SetDlgItemTextW(window, NameStatus, error.c_str());
            MessageBeep(MB_ICONWARNING);
            SetFocus(GetDlgItem(window, NameField));
            SendDlgItemMessageW(window, NameField, EM_SETSEL, 0, -1);
        } else {
            request.value = std::move(value);
            EndDialog(window, IDOK);
        }
        return TRUE;
    }
    if ((msg == WM_COMMAND && LOWORD(wp) == IDCANCEL) || msg == WM_CLOSE) {
        EndDialog(window, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

std::wstring requestPresetName(HINSTANCE instance, HWND owner, const wchar_t* title = L"保存参数预设",
                               std::wstring initial = {}, NameValidator errorFor = {}) {
    DialogLayout layout(5, 226, 89, title);
    layout.item(102, SS_LEFT, 0x82, 10, 10, 206, 10, L"预设名称");
    layout.item(NameField, WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, 0x81, 10, 24, 206, 14, L"");
    layout.item(NameStatus, SS_LEFT, 0x82, 10, 44, 206, 13, L"");
    layout.item(IDOK, WS_TABSTOP | BS_DEFPUSHBUTTON, 0x80, 108, 63, 51, 16, L"确定");
    layout.item(IDCANCEL, WS_TABSTOP | BS_PUSHBUTTON, 0x80, 165, 63, 51, 16, L"取消");

    NameRequest request{std::move(initial), std::move(errorFor)};
    const auto result = DialogBoxIndirectParamW(instance, layout.get(), owner,
                                                presetNameProc, reinterpret_cast<LPARAM>(&request));
    return result == IDOK ? std::move(request.value) : std::wstring{};
}

std::wstring presetSection(std::wstring_view name) {
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring section = NamedPrefix;
    for (const wchar_t character : name) {
        const auto value = static_cast<unsigned>(character);
        for (const unsigned shift : {12u, 8u, 4u, 0u}) section.push_back(hex[(value >> shift) & 15u]);
    }
    return section;
}

std::wstring presetName(std::wstring_view section) {
    const std::wstring_view prefix = NamedPrefix;
    const auto prefixLength = static_cast<int>(prefix.size());
    if (section.size() < prefix.size() ||
        CompareStringOrdinal(section.data(), prefixLength, prefix.data(), prefixLength, TRUE) != CSTR_EQUAL) return {};
    section.remove_prefix(prefix.size());
    if (section.size() % 4 != 0 || section.size() > MaxPresetLength * 4) return {};
    std::wstring name;
    for (std::size_t i = 0; i < section.size(); i += 4) {
        unsigned code = 0;
        for (unsigned digit = 0; digit < 4; ++digit) {
            const wchar_t c = section[i + digit];
            if (c >= L'0' && c <= L'9') code = code * 16 + (c - L'0');
            else if (c >= L'A' && c <= L'F') code = code * 16 + (c - L'A' + 10);
            else if (c >= L'a' && c <= L'f') code = code * 16 + (c - L'a' + 10);
            else return {};
        }
        if (code == 0) return {};
        name.push_back(static_cast<wchar_t>(code));
    }
    return name;
}

struct Preset {
    std::wstring name;
    std::wstring section;
};

std::vector<Preset> presets(const std::wstring& path) {
    if (path.empty()) return {};
    std::vector<wchar_t> buffer(2048);
    for (;;) {
        const auto size = static_cast<DWORD>(buffer.size());
        const auto read = GetPrivateProfileSectionNamesW(buffer.data(), size, path.c_str());
        if (read < size - 2 || size >= 65536) break;
        buffer.resize(buffer.size() * 2);
    }
    std::vector<Preset> items;
    for (const auto* section = buffer.data(); *section; section += std::wcslen(section) + 1) {
        if (auto name = presetName(section); !name.empty()) items.push_back({std::move(name), section});
    }
    std::sort(items.begin(), items.end(), [](const Preset& a, const Preset& b) { return a.name < b.name; });
    if (GetPrivateProfileIntW(L"preset", L"version", 0, path.c_str()))
        items.push_back({L"旧版单组预设", L"preset"});
    return items;
}

bool equalOrdinal(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool legacyPreset(const Preset& item) {
    return item.section == L"preset";
}

std::wstring presetLabel(const Preset& item) {
    auto label = item.name;
    for (auto& ch : label) {
        if (ch == L'\t' || ch == L'\r' || ch == L'\n') ch = L' ';
    }
    return label;
}

std::optional<Preset> matchingNamedPreset(const std::vector<Preset>& items, const std::wstring& name,
                                         const std::wstring& excludedSection = {}) {
    const auto match = std::find_if(items.begin(), items.end(), [&](const Preset& item) {
        return !legacyPreset(item) && !equalOrdinal(item.section, excludedSection) && equalOrdinal(item.name, name);
    });
    return match == items.end() ? std::nullopt : std::optional<Preset>(*match);
}

class PresetWriteLock {
public:
    PresetWriteLock() {
        handle_ = CreateMutexW(nullptr, FALSE, L"Local\\VirtualScope.PresetWrite");
        if (!handle_) return;
        const auto status = WaitForSingleObject(handle_, 300);
        acquired_ = status == WAIT_OBJECT_0 || status == WAIT_ABANDONED;
    }

    ~PresetWriteLock() {
        if (acquired_) ReleaseMutex(handle_);
        if (handle_) CloseHandle(handle_);
    }

    PresetWriteLock(const PresetWriteLock&) = delete;
    PresetWriteLock& operator=(const PresetWriteLock&) = delete;
    explicit operator bool() const { return acquired_; }

private:
    HANDLE handle_ = nullptr;
    bool acquired_ = false;
};

std::optional<std::vector<wchar_t>> readPresetSection(const std::wstring& path, const std::wstring& section) {
    if (path.empty() || !GetPrivateProfileIntW(section.c_str(), L"version", 0, path.c_str())) return std::nullopt;
    // Whole-section writes accept at most 65,535 bytes including the final NUL.
    constexpr std::size_t maxWriteCharacters = 65535 / sizeof(wchar_t);
    std::vector<wchar_t> contents(1024);
    for (;;) {
        const auto size = static_cast<DWORD>(contents.size());
        const auto length = GetPrivateProfileSectionW(section.c_str(), contents.data(), size, path.c_str());
        if (!length) return std::nullopt;
        if (length < size - 2) {
            if (length + 1 > maxWriteCharacters) return std::nullopt;
            contents.resize(static_cast<std::size_t>(length) + 1);
            return contents;
        }
        if (contents.size() >= maxWriteCharacters + 2) return std::nullopt;
        contents.resize(std::min(contents.size() * 2, maxWriteCharacters + 2));
    }
}

enum class TransferResult { Done, Unchanged, Busy, Conflict, SourceUnavailable, WriteFailed, VerifyFailed, SourceKept };

TransferResult transferPreset(const std::wstring& path, const Preset& source, const std::wstring& newName, bool rename) {
    const auto target = presetSection(newName);
    if (equalOrdinal(source.section, target)) return rename ? TransferResult::Unchanged : TransferResult::Conflict;
    const PresetWriteLock lock;
    if (!lock) return TransferResult::Busy;
    const auto items = presets(path);
    if (std::none_of(items.begin(), items.end(), [&](const Preset& item) { return equalOrdinal(item.section, source.section); }))
        return TransferResult::SourceUnavailable;
    if (matchingNamedPreset(items, newName, rename ? source.section : L"")) return TransferResult::Conflict;
    const auto sourceData = readPresetSection(path, source.section);
    if (!sourceData) return TransferResult::SourceUnavailable;
    if (!WritePrivateProfileSectionW(target.c_str(), sourceData->data(), path.c_str())) return TransferResult::WriteFailed;
    if (readPresetSection(path, target) != sourceData) return TransferResult::VerifyFailed;
    if (rename && (readPresetSection(path, source.section) != sourceData ||
                   !WritePrivateProfileStringW(source.section.c_str(), nullptr, nullptr, path.c_str())))
        return TransferResult::SourceKept;
    return TransferResult::Done;
}

enum class RemoveResult { Done, Busy, Unavailable, Failed };

RemoveResult removePreset(const std::wstring& path, const Preset& source) {
    const PresetWriteLock lock;
    if (!lock) return RemoveResult::Busy;
    const auto items = presets(path);
    if (std::none_of(items.begin(), items.end(), [&](const Preset& item) { return equalOrdinal(item.section, source.section); }))
        return RemoveResult::Unavailable;
    return WritePrivateProfileStringW(source.section.c_str(), nullptr, nullptr, path.c_str()) ?
        RemoveResult::Done : RemoveResult::Failed;
}

struct PresetManager {
    HINSTANCE instance;
    const std::wstring& path;
    std::vector<Preset> items;
    bool changed = false;
};

void updatePresetButtons(HWND window) {
    const auto selection = SendDlgItemMessageW(window, PresetList, LB_GETCURSEL, 0, 0);
    for (const int id : {RenamePreset, CopyPreset, DeletePreset}) EnableWindow(GetDlgItem(window, id), selection != LB_ERR);
}

void fillPresetManager(HWND window, PresetManager& manager, const std::wstring& preferredSection = {}, int previousIndex = 0) {
    manager.items = presets(manager.path);
    const auto list = GetDlgItem(window, PresetList);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    int selected = std::min(previousIndex, static_cast<int>(manager.items.size()) - 1);
    int horizontalExtent = 0;
    const auto dc = GetDC(list);
    const auto font = reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0));
    const auto old = dc && font ? SelectObject(dc, font) : nullptr;
    bool loaded = true;
    for (std::size_t i = 0; i < manager.items.size(); ++i) {
        const auto label = presetLabel(manager.items[i]);
        if (SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())) != static_cast<LRESULT>(i)) {
            loaded = false;
            break;
        }
        if (equalOrdinal(manager.items[i].section, preferredSection)) selected = static_cast<int>(i);
        SIZE text{};
        if (dc && GetTextExtentPoint32W(dc, label.c_str(), static_cast<int>(label.size()), &text))
            horizontalExtent = std::max(horizontalExtent, static_cast<int>(text.cx));
    }
    if (old) SelectObject(dc, old);
    if (dc) ReleaseDC(list, dc);
    if (!loaded) {
        SendMessageW(list, LB_RESETCONTENT, 0, 0);
        manager.items.clear();
        selected = -1;
    }
    SendMessageW(list, LB_SETHORIZONTALEXTENT, static_cast<WPARAM>(horizontalExtent + 12), 0);
    if (selected >= 0) SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(selected), 0);
    updatePresetButtons(window);
}

std::wstring copySuggestion(const std::wstring& name) {
    constexpr std::wstring_view suffix = L" 副本";
    auto initial = name.substr(0, MaxPresetLength - suffix.size());
    if (!initial.empty() && IS_HIGH_SURROGATE(initial.back())) initial.pop_back();
    return initial.append(suffix);
}

void manageTransfer(HWND window, PresetManager& manager, int index, const Preset& source, bool rename) {
    const auto title = rename ? L"重命名参数预设" : L"复制参数预设";
    const auto newName = requestPresetName(manager.instance, window, title,
        rename ? source.name : copySuggestion(source.name), [&](const std::wstring& candidate) -> std::wstring {
            return matchingNamedPreset(presets(manager.path), candidate, rename ? source.section : L"") ?
                L"已有同名预设，请另取一个名称。" : L"";
        });
    if (newName.empty()) return;

    const auto result = transferPreset(manager.path, source, newName, rename);
    const wchar_t* message = L"";
    bool preferTarget = false;
    switch (result) {
        case TransferResult::Done:
            message = rename ? L"已重命名预设。" : L"已复制预设。";
            preferTarget = manager.changed = true;
            break;
        case TransferResult::Unchanged: message = L"名称未发生变化。"; break;
        case TransferResult::Busy: message = L"另一个窗口正在保存预设，请稍后重试。"; break;
        case TransferResult::Conflict: message = L"已有同名预设，请另取一个名称。"; break;
        case TransferResult::SourceUnavailable: message = L"原预设不存在或无法读取。"; break;
        case TransferResult::WriteFailed: message = L"无法保存新名称，原预设已保留。"; break;
        case TransferResult::VerifyFailed: message = L"新预设无法校验，原预设已保留。"; break;
        case TransferResult::SourceKept:
            message = L"新预设已保存，原预设无法删除。";
            preferTarget = manager.changed = true;
            break;
    }
    fillPresetManager(window, manager, preferTarget ? presetSection(newName) : source.section, index);
    SetDlgItemTextW(window, ManagerStatus, message);
}

void manageRemoval(HWND window, PresetManager& manager, int index, const Preset& source) {
    const auto question = L"删除预设「" + presetLabel(source) + L"」？";
    if (MessageBoxW(window, question.c_str(), L"删除参数预设", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return;
    const auto result = removePreset(manager.path, source);
    const wchar_t* message = L"";
    switch (result) {
        case RemoveResult::Done: message = L"已删除预设。"; manager.changed = true; break;
        case RemoveResult::Busy: message = L"另一个窗口正在保存预设，请稍后重试。"; break;
        case RemoveResult::Unavailable: message = L"此预设已不存在。"; break;
        case RemoveResult::Failed: message = L"无法删除预设。"; break;
    }
    fillPresetManager(window, manager, source.section, index);
    SetDlgItemTextW(window, ManagerStatus, message);
}

INT_PTR CALLBACK presetManagerProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, lp);
        auto& manager = *reinterpret_cast<PresetManager*>(lp);
        fillPresetManager(window, manager);
        if (manager.items.empty()) SetDlgItemTextW(window, ManagerStatus, L"暂无预设，可先使用「保存参数预设」。");
        return TRUE;
    }
    if (msg == WM_CLOSE || (msg == WM_COMMAND && (LOWORD(wp) == IDCANCEL || LOWORD(wp) == IDOK))) {
        EndDialog(window, IDOK);
        return TRUE;
    }
    if (msg != WM_COMMAND) return FALSE;
    const auto id = LOWORD(wp);
    if (id == PresetList && HIWORD(wp) == LBN_SELCHANGE) {
        updatePresetButtons(window);
        return TRUE;
    }
    if (id != RenamePreset && id != CopyPreset && id != DeletePreset) return FALSE;
    auto& manager = *reinterpret_cast<PresetManager*>(GetWindowLongPtrW(window, DWLP_USER));
    const auto selection = SendDlgItemMessageW(window, PresetList, LB_GETCURSEL, 0, 0);
    if (selection < 0 || static_cast<std::size_t>(selection) >= manager.items.size()) return TRUE;
    const auto source = manager.items[static_cast<std::size_t>(selection)];
    const auto index = static_cast<int>(selection);
    if (id == DeletePreset) manageRemoval(window, manager, index, source);
    else manageTransfer(window, manager, index, source, id == RenamePreset);
    return TRUE;
}

bool openPresetManager(HINSTANCE instance, HWND owner, const std::wstring& path) {
    DialogLayout layout(7, 274, 180, L"管理参数预设");
    layout.item(206, SS_LEFT, 0x82, 10, 10, 254, 11, L"选中预设后可重命名、复制或删除。");
    layout.item(PresetList, WS_TABSTOP | WS_BORDER | WS_VSCROLL | WS_HSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                0x83, 10, 25, 254, 115, L"");
    layout.item(ManagerStatus, SS_LEFT, 0x82, 10, 144, 254, 12, L"");
    layout.item(RenamePreset, WS_TABSTOP | BS_PUSHBUTTON, 0x80, 10, 157, 57, 16, L"重命名…");
    layout.item(CopyPreset, WS_TABSTOP | BS_PUSHBUTTON, 0x80, 73, 157, 50, 16, L"复制…");
    layout.item(DeletePreset, WS_TABSTOP | BS_PUSHBUTTON, 0x80, 129, 157, 46, 16, L"删除");
    layout.item(IDCANCEL, WS_TABSTOP | BS_DEFPUSHBUTTON, 0x80, 215, 157, 49, 16, L"关闭");
    PresetManager manager{instance, path, {}};
    DialogBoxIndirectParamW(instance, layout.get(), owner, presetManagerProc, reinterpret_cast<LPARAM>(&manager));
    return manager.changed;
}

} // namespace

void ScopeApp::showActions() {
    switch (popup(More, {L"保存参数预设…", L"载入参数预设", L"管理参数预设…", L"刷新率", L"恢复默认参数", L"采集与刷新诊断"})) {
        case 0: {
            auto name = requestPresetName(instance_, hwnd_);
            if (name.empty()) return;
            const auto existing = matchingNamedPreset(presets(settingsPath_), name);
            if (existing && MessageBoxW(hwnd_, (L"覆盖预设「" + existing->name + L"」？").c_str(), L"保存参数预设",
                                        MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return;
            const PresetWriteLock lock;
            if (!lock) {
                showNotice(L"另一个窗口正在保存预设，请稍后重试");
                return;
            }
            const auto current = matchingNamedPreset(presets(settingsPath_), name);
            if (current && (!existing || !equalOrdinal(existing->section, current->section))) {
                showNotice(L"已有同名预设，请重新选择名称");
                return;
            }
            const auto section = current ? current->section : presetSection(name);
            const auto savedName = current ? current->name : name;
            showNotice(settingsFile(section.c_str(), true) ? L"已保存预设「" + savedName + L"」" : L"无法保存参数预设");
            return;
        }
        case 1: {
            const auto items = presets(settingsPath_);
            if (items.empty()) { showNotice(L"还没有保存参数预设"); return; }
            std::vector<std::wstring> names;
            for (const auto& item : items) names.push_back(presetLabel(item));
            const auto index = popup(More, names);
            if (index < 0) return;
            const auto previous = settings_;
            settings_ = Settings{};
            if (!settingsFile(items[static_cast<std::size_t>(index)].section.c_str(), false)) {
                settings_ = previous;
                showNotice(L"无法载入参数预设");
                return;
            }
            break;
        }
        case 2:
            if (openPresetManager(instance_, hwnd_, settingsPath_)) showNotice(L"参数预设已更新");
            return;
        case 3: {
            std::vector<std::wstring> options;
            int selected = -1;
            for (const int rate : RefreshRates) {
                if (rate == settings_.refreshRate) selected = static_cast<int>(options.size());
                options.push_back(rate ? std::to_wstring(rate) + L" FPS" : L"最高");
            }
            const auto index = popup(More, options, selected);
            if (index < 0) return;
            settings_.refreshRate = RefreshRates[static_cast<std::size_t>(index)];
            configureRefresh();
            return;
        }
        case 4: settings_ = Settings{}; break;
        case 5: {
            const auto capture = captureDiagnostics();
            const auto refresh = refreshDiagnostics_.empty() ? L"等待刷新统计" : refreshDiagnostics_;
            const auto details = capture.empty() ? refresh : capture + L"\n\n" + refresh;
            MessageBoxW(hwnd_, details.c_str(), L"采集与刷新诊断", MB_OK | MB_ICONINFORMATION);
            return;
        }
        default: return;
    }
    applyTheme();
    configureRefresh();
    layout();
    engine_.setVolume(static_cast<float>(settings_.fileVolume)/100.0f);
    engine_.setMonitorVolume(static_cast<float>(settings_.monitorVolume)/100.0f);
    syncControls();
    fft_ = {};
    averaged_ = peakHeld_ = {};
    changeSettings(true);
}

void ScopeApp::refreshLoop(HWND window) {
    using Clock = std::chrono::steady_clock;
    using Nanoseconds = std::chrono::nanoseconds;
    using TimerTicks = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;
    const HANDLE signals[] = {refreshChanged_, refreshTimer_};
    auto period = Nanoseconds(refreshPeriodNs_.load());
    auto deadline = Clock::now() + period;
    while (period.count() > 0) {
        const auto remaining = std::chrono::ceil<TimerTicks>(deadline - Clock::now()).count();
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<std::int64_t>(1, remaining);
        if (!SetWaitableTimer(refreshTimer_, &due, 0, nullptr, nullptr, FALSE)) break;
        const auto result = WaitForMultipleObjects(2, signals, FALSE, INFINITE);
        if (result == WAIT_OBJECT_0) {
            period = Nanoseconds(refreshPeriodNs_.load());
            deadline = Clock::now() + period;
            continue;
        }
        if (result != WAIT_OBJECT_0 + 1) break;

        ++refreshWakeCount_;
        if (!refreshPosted_.exchange(true) && !PostMessageW(window, RefreshMessage, 0, 0)) {
            refreshPosted_.store(false);
        }
        deadline += period;
        const auto now = Clock::now();
        if (deadline <= now) deadline += period * ((now - deadline) / period + 1);
    }
    if (refreshPeriodNs_.load() > 0) PostMessageW(window, RefreshMessage, 1, 0);
}

void ScopeApp::configureRefresh() {
    if (!hwnd_) return;
    using namespace std::chrono;
    const int rate = settings_.refreshRate;
    const auto requested = rate > 0 ? nanoseconds(std::llround(1000000000.0 / rate)) : nanoseconds(milliseconds(4));
    const bool streaming = !IsIconic(hwnd_) && (audio_.playing || audio_.source == AudioSource::Microphone);
    const auto interval = streaming ? requested : std::max(nanoseconds(milliseconds(40)), requested);
    if (interval.count() == refreshPeriodNs_.load()) return;
    refreshPeriodNs_.store(interval.count());
    if (refreshWorker_.joinable()) {
        SetEvent(refreshChanged_);
        return;
    }
    if (!refreshUseWindowTimer_) {
        refreshChanged_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        constexpr DWORD access = TIMER_MODIFY_STATE | SYNCHRONIZE;
        refreshTimer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, access);
        refreshHighResolution_ = refreshTimer_ != nullptr;
        if (!refreshTimer_) refreshTimer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, access);
        if (refreshChanged_ && refreshTimer_) {
            try {
                refreshWorker_ = std::thread(&ScopeApp::refreshLoop, this, hwnd_);
                return;
            } catch (const std::system_error&) {
                // The window timer remains usable when a dedicated thread cannot be started.
            }
        }
        stopRefresh();
        refreshPeriodNs_.store(interval.count());
        refreshUseWindowTimer_ = true;
    }
    SetTimer(hwnd_, 1, static_cast<UINT>(ceil<milliseconds>(interval).count()), nullptr);
}

void ScopeApp::stopRefresh() {
    const bool wasScheduled = refreshPeriodNs_.exchange(0) > 0;
    if (refreshChanged_) SetEvent(refreshChanged_);
    if (refreshWorker_.joinable()) refreshWorker_.join();
    if (refreshTimer_) {
        CloseHandle(refreshTimer_);
        refreshTimer_ = nullptr;
    }
    if (refreshChanged_) {
        CloseHandle(refreshChanged_);
        refreshChanged_ = nullptr;
    }
    if (refreshUseWindowTimer_ && wasScheduled && hwnd_) KillTimer(hwnd_, 1);
    refreshPosted_.store(false);
}

void ScopeApp::recordPaint(std::chrono::steady_clock::duration endDrawTime) {
    ++graphPaintCount_;
    graphEndDrawTime_ += endDrawTime;
}

void ScopeApp::updateRefreshStatus() {
    configureRefresh();
    if (audio_.source != AudioSource::None) {
        const auto position = std::make_pair(audio_.epoch, audio_.positionFrame);
        if (refreshInputPosition_ && *refreshInputPosition_ != position) ++refreshInputCount_;
        refreshInputPosition_ = position;
    } else {
        refreshInputPosition_.reset();
    }
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration<double>(now - refreshPeriodStart_).count();
    if (refreshPeriodStart_ != std::chrono::steady_clock::time_point{} && elapsed < 0.9) return;
    const bool started = refreshPeriodStart_ != std::chrono::steady_clock::time_point{};
    const auto perSecond = [started, elapsed](unsigned count) {
        return started ? static_cast<unsigned>(std::lround(count / elapsed)) : 0u;
    };
    const auto fps = perSecond(graphPaintCount_);
    const auto wakes = perSecond(refreshWakeCount_.exchange(0));
    const auto processed = perSecond(refreshUiCount_);
    const auto inputUpdates = perSecond(refreshInputCount_);
    std::wostringstream diagnostics;
    diagnostics << L"计时器：" << (refreshUseWindowTimer_ ? L"窗口定时器" : refreshHighResolution_ ? L"高精度等待定时器" : L"系统等待定时器")
                << L"\n调度唤醒：" << wakes << L" 次/秒"
                << L"\n界面更新：" << processed << L" 次/秒"
                << L"\n界面观察到的输入位置更新：" << inputUpdates << L" 次/秒"
                << L"\n成功绘图：" << fps << L" FPS\nEndDraw 平均耗时：";
    if (graphPaintCount_ != 0) {
        const auto average = std::chrono::duration<double, std::milli>(graphEndDrawTime_).count() / graphPaintCount_;
        diagnostics << std::fixed << std::setprecision(2) << average << L" ms";
    } else {
        diagnostics << L"—";
    }
    refreshDiagnostics_ = diagnostics.str();
    graphPaintCount_ = 0;
    refreshUiCount_ = 0;
    refreshInputCount_ = 0;
    graphEndDrawTime_ = {};
    refreshPeriodStart_ = now;
    const auto target = settings_.refreshRate > 0 ? std::to_wstring(settings_.refreshRate) : L"最高";
    const auto label = std::to_wstring(fps) + L" / " + target + L" FPS";
    if (refreshLabel_ != label) {
        refreshLabel_ = label;
        const auto region = rectangle(width_ - 387, bottomY_ + 70, 150, 29);
        InvalidateRect(hwnd_, &region, FALSE);
    }
}

} // namespace scope
