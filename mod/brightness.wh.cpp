// ==WindhawkMod==
// @id              brightness
// @name            Monitor Brightness
// @description     Monitor brightness next to the taskbar clock: per-monitor sliders, hotkeys, dimming when idle
// @version         0.3.2
// @author          Hyeon
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lcomctl32 -ldwmapi -ldwrite -ldxva2 -lgdi32 -lole32 -loleaut32 -lpowrprof -lruntimeobject -lshell32 -lshlwapi -luuid -lwbemuuid
// ==/WindhawkMod==

// SPDX-License-Identifier: GPL-3.0-only
// Source code is published under The GNU General Public License v3.0.
// Third-party sources and licenses: THIRD_PARTY.md in the repository root.

// Windhawk reads the readme and the settings below line by line (the settings as YAML): never rewrapped.
// clang-format off
// ==WindhawkModReadme==
/*
# Monitor Brightness

A monitor next to the taskbar clock shows the brightness as a number and fills up with it.
The wheel over it changes every monitor at once; clicking it opens a window with a level per
monitor, contrast and power for monitors that speak DDC/CI, and the settings: the range each
monitor's 0 to 100 maps to, hotkeys, and dimming while the computer is idle. The window is
drawn in Bloom's two themes: Default and Glass.

External monitors are driven over DDC/CI, a built-in panel through WMI. All hardware
calls run on one worker thread, and only the last value per monitor is written, so a
slow monitor never holds up the taskbar.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- pill:
  - theme: system
    $name: 테마
    $description: 위젯과 창의 라이트와 다크 테마입니다. Bloom 애드온으로 쓰면 Bloom의 테마를 따릅니다
    $options:
    - system: Windows 작업표시줄 테마
    - dark: 다크
    - light: 라이트
  - glass: true
    $name: 유리 효과
    $description: 끄면 창이 블러 없이 테마 색으로 칠해집니다
  - uiStyle: default
    $name: 스타일
    $options:
    - default: 기본
    - dew: 글래스
  $name: 모양
*/
// ==/WindhawkModSettings==
// clang-format on

#include <windows.h>

#include <dwmapi.h>
#include <dwrite.h>
#include <lowlevelmonitorconfigurationapi.h>
#include <physicalmonitorenumerationapi.h>
#include <powerbase.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wbemidl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

#undef GetCurrentTime

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Interop.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/base.h>

#ifdef BLOOM_WIDGET
#include "widget_api.h"
#else
#include <windhawk_utils.h>
#endif

#include "bloom_accent.h"
#include "bloom_settings.h"
#include "bloom_xaml.h"
#ifndef BLOOM_WIDGET
#include "tray_thread.h"
#endif

namespace wf = winrt::Windows::Foundation;
namespace wdj = winrt::Windows::Data::Json;
namespace wux = winrt::Windows::UI::Xaml;
namespace wuxc = winrt::Windows::UI::Xaml::Controls;
namespace wuxm = winrt::Windows::UI::Xaml::Media;
namespace wuxs = winrt::Windows::UI::Xaml::Shapes;
namespace ui = bloom::ui;
using winrt::box_value;

namespace {

// ============================================================================
// Basics: unloading, language, paths, files
// ============================================================================

std::atomic<bool> g_unloading;

bool g_korean = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_KOREAN;
PCWSTR T(PCWSTR ko, PCWSTR en) {
    return g_korean ? ko : en;
}

std::wstring Format(PCWSTR format, ...) {
    wchar_t buffer[512];
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _TRUNCATE, format, args);
    va_end(args);
    return buffer;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path))) out = path;
    CoTaskMemFree(path);
    return out;
}

// The add-on's data folder, which Bloom also writes values.json into. The shell is asked
// for the folder above it once (it does not move while explorer runs); an answer that
// failed is not kept. From any thread.
std::wstring DataDir() {
#ifdef BLOOM_WIDGET
    return bloom::widget::folder;
#else
    static std::mutex lock;
    static std::wstring local;
    std::lock_guard guard(lock);
    if (local.empty()) local = KnownFolder(FOLDERID_LocalAppData);
    return local + L"\\Bloom\\addons\\brightness";
#endif
}

HINSTANCE ModuleInstance() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&ModuleInstance, &module);
    return module;
}

std::optional<std::wstring> ReadText(const std::wstring& path, DWORD maxBytes = 256 * 1024) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    LARGE_INTEGER size{};
    std::string bytes;
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart <= maxBytes;
    if (ok) {
        bytes.resize(size_t(size.QuadPart));
        DWORD read = 0;
        ok = bytes.empty() || (ReadFile(file, bytes.data(), DWORD(bytes.size()), &read, nullptr) && read == bytes.size());
    }
    CloseHandle(file);
    if (!ok) return std::nullopt;
    int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), int(bytes.size()), nullptr, 0);
    std::wstring text(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), int(bytes.size()), text.data(), n);
    return text;
}

// Whether there is no file at `path`; false as well when that cannot be told.
bool IsMissing(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

// Whole or not at all: a temporary file, then a rename over the old one.
bool WriteText(const std::wstring& path, const std::wstring& text) {
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string bytes(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), bytes.data(), n, nullptr, nullptr);
    std::wstring temp = path + L".tmp";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(file, bytes.data(), DWORD(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    return ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::optional<wdj::JsonObject> ParseObject(const std::optional<std::wstring>& text) {
    wdj::JsonObject object{nullptr};
    if (!text || !wdj::JsonObject::TryParse(*text, object)) return std::nullopt;
    return object;
}

// ============================================================================
// Preferences (prefs.json in the data folder, also read and written by Bloom)
// ============================================================================

struct HotKey {
    UINT mods = 0;  // MOD_CONTROL, MOD_ALT, MOD_SHIFT, MOD_WIN
    UINT vk = 0;    // 0: none
    bool operator==(const HotKey&) const = default;
};

// Each monitor's range: the hardware percents the window's 0 and 100 stand for.
struct MonPref {
    int lo = 0, hi = 100;
    bool hidden = false;
    std::wstring name;  // the monitor's name, kept for Bloom's settings page; not part of the range
    bool Plain() const { return lo == 0 && hi == 100 && !hidden; }
};

struct Prefs {
    int pillNumber = 0;  // 0: the first monitor, 1: the average
    int wheelStep = 5;
    bool link = false;
    HotKey up{MOD_CONTROL | MOD_ALT, VK_UP}, down{MOD_CONTROL | MOD_ALT, VK_DOWN};
    int keyStep = 10;
    bool idleOn = false;
    int idleMinutes = 5;
    int idleLevel = 20;
    std::map<std::wstring, MonPref> monitors;  // by monitor device path
};
Prefs g_prefs;  // taskbar thread

constexpr size_t kMaxMonitorPrefs = 32;

FILETIME g_prefsStamp;     // prefs.json's last write time after our own last read or write
bool g_prefsRead = false;  // g_prefs has what prefs.json holds; false while the file is there but was not read

// False when the file is missing.
bool PrefsStamp(FILETIME& stamp);
const std::wstring* PresentName(const std::wstring& id);  // a present monitor's current name

// A nested object, or null. A parsed object hands its members out as JSON values, not as objects to cast.
wdj::JsonObject ObjectOf(const wdj::IJsonValue& value) {
    return value && value.ValueType() == wdj::JsonValueType::Object ? value.GetObject() : nullptr;
}

// A value of another type (a file edited by hand) reads as `fallback`, as a missing one does:
// GetNamedNumber, GetNamedBoolean and GetNamedString throw on it.
double PrefNumber(const wdj::JsonObject& obj, PCWSTR name, double fallback) {
    auto value = obj.TryLookup(name);
    return value && value.ValueType() == wdj::JsonValueType::Number ? value.GetNumber() : fallback;
}
bool PrefBool(const wdj::JsonObject& obj, PCWSTR name, bool fallback) {
    auto value = obj.TryLookup(name);
    return value && value.ValueType() == wdj::JsonValueType::Boolean ? value.GetBoolean() : fallback;
}
std::wstring PrefString(const wdj::JsonObject& obj, PCWSTR name, PCWSTR fallback) {
    auto value = obj.TryLookup(name);
    return value && value.ValueType() == wdj::JsonValueType::String ? std::wstring(value.GetString())
                                                                    : std::wstring(fallback);
}
// A number held to lo..hi before it becomes an int, which one beyond int's range would not
// survive; NaN reads as `fallback`.
int PrefInt(const wdj::JsonObject& obj, PCWSTR name, int fallback, int lo, int hi) {
    double value = PrefNumber(obj, name, fallback);
    return std::isnan(value) ? fallback : int(std::clamp(value, double(lo), double(hi)));
}

HotKey ReadKey(const wdj::JsonObject& obj, PCWSTR name, HotKey fallback) {
    auto key = ObjectOf(obj.TryLookup(name));
    if (!key) return fallback;
    HotKey k;
    k.mods = UINT(PrefInt(key, L"mods", 0, 0, std::numeric_limits<int>::max())) &
             (MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN);
    k.vk = UINT(PrefInt(key, L"vk", 0, 0, 0xFF));
    if (k.vk > 0xFE) k.vk = 0;
    return k;
}

wdj::JsonObject KeyJson(const HotKey& k) {
    wdj::JsonObject o;
    o.SetNamedValue(L"mods", wdj::JsonValue::CreateNumberValue(k.mods));
    o.SetNamedValue(L"vk", wdj::JsonValue::CreateNumberValue(k.vk));
    return o;
}

std::wstring PrefsPath() {
    return DataDir() + L"\\prefs.json";
}

bool PrefsStamp(FILETIME& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(PrefsPath().c_str(), GetFileExInfoStandard, &data)) return false;
    stamp = data.ftLastWriteTime;
    return true;
}

// False when the file is there but was not read: what is in memory stays as it was.
bool LoadPrefs() {
    Prefs p;
    g_prefsRead = false;
    if (!PrefsStamp(g_prefsStamp)) g_prefsStamp = {};
    std::wstring path = PrefsPath();
    auto text = ReadText(path);
    // Only a missing file gives the defaults. A file that is there but cannot be read just now
    // (another program holds it) or does not parse keeps what is in memory, and until it is read
    // only a change by the user writes it (OnMonitors): at the start memory has the defaults, which
    // would replace the user's ranges and keys.
    if (!text && !IsMissing(path)) {
        g_prefsStamp = {};  // PollPrefs reads it again at its next look
        return false;
    }
    auto o = ParseObject(text);
    if (text && !o) return false;  // read again once the file changes
    if (o) {
        auto& obj = *o;
        p.pillNumber = PrefInt(obj, L"pillNumber", 0, 0, 1);
#ifdef BLOOM_WIDGET
        p.wheelStep = PrefInt(obj, L"wheelStep", 5, 0, 25);
#else
        p.wheelStep = PrefInt(obj, L"wheelStep", 5, 1, 25);
#endif
        p.link = PrefBool(obj, L"link", false);
        p.up = ReadKey(obj, L"keyUp", p.up);
        p.down = ReadKey(obj, L"keyDown", p.down);
        p.keyStep = PrefInt(obj, L"keyStep", 10, 1, 50);
        p.idleOn = PrefBool(obj, L"idleOn", false);
        p.idleMinutes = PrefInt(obj, L"idleMinutes", 5, 1, 120);
        p.idleLevel = PrefInt(obj, L"idleLevel", 20, 0, 100);
        if (auto mons = ObjectOf(obj.TryLookup(L"monitors"))) {
            for (auto const& entry : mons) {
                auto m = ObjectOf(entry.Value());
                if (!m || p.monitors.size() >= kMaxMonitorPrefs) continue;
                MonPref mp;
                mp.lo = PrefInt(m, L"lo", 0, 0, 99);
                mp.hi = PrefInt(m, L"hi", 100, mp.lo + 1, 100);
                mp.hidden = PrefBool(m, L"hidden", false);
                mp.name = PrefString(m, L"name", L"");
                p.monitors[std::wstring(entry.Key())] = mp;
            }
        }
    }
    g_prefs = p;
    g_prefsRead = true;
    return true;
}

void SavePrefs() {
    auto& p = g_prefs;
    wdj::JsonObject obj;
    obj.SetNamedValue(L"v", wdj::JsonValue::CreateNumberValue(1));
    obj.SetNamedValue(L"pillNumber", wdj::JsonValue::CreateNumberValue(p.pillNumber));
    obj.SetNamedValue(L"wheelStep", wdj::JsonValue::CreateNumberValue(p.wheelStep));
    obj.SetNamedValue(L"link", wdj::JsonValue::CreateBooleanValue(p.link));
    obj.SetNamedValue(L"keyUp", KeyJson(p.up));
    obj.SetNamedValue(L"keyDown", KeyJson(p.down));
    obj.SetNamedValue(L"keyStep", wdj::JsonValue::CreateNumberValue(p.keyStep));
    obj.SetNamedValue(L"idleOn", wdj::JsonValue::CreateBooleanValue(p.idleOn));
    obj.SetNamedValue(L"idleMinutes", wdj::JsonValue::CreateNumberValue(p.idleMinutes));
    obj.SetNamedValue(L"idleLevel", wdj::JsonValue::CreateNumberValue(p.idleLevel));
    wdj::JsonObject mons;
    for (auto& [id, mp] : p.monitors) {
        const std::wstring* present = PresentName(id);
        if (!present && mp.Plain()) continue;
        wdj::JsonObject m;
        m.SetNamedValue(L"lo", wdj::JsonValue::CreateNumberValue(mp.lo));
        m.SetNamedValue(L"hi", wdj::JsonValue::CreateNumberValue(mp.hi));
        m.SetNamedValue(L"hidden", wdj::JsonValue::CreateBooleanValue(mp.hidden));
        m.SetNamedValue(L"name", wdj::JsonValue::CreateStringValue(present ? *present : mp.name));
        mons.SetNamedValue(id, m);
    }
    obj.SetNamedValue(L"monitors", mons);
    SHCreateDirectoryExW(nullptr, DataDir().c_str(), nullptr);
    if (WriteText(PrefsPath(), std::wstring(obj.Stringify()))) {
        if (!PrefsStamp(g_prefsStamp)) g_prefsStamp = {};
        g_prefsRead = true;
    } else {
        Wh_Log(L"prefs not written: %u", GetLastError());
    }
}

MonPref PrefOf(const std::wstring& id) {
    auto it = g_prefs.monitors.find(id);
    return it == g_prefs.monitors.end() ? MonPref{} : it->second;
}

MonPref& EditPref(const std::wstring& id) {
    return g_prefs.monitors[id];
}

// ============================================================================
// Look: light or dark, glass and style, as Bloom hands them to its add-ons
// ============================================================================

// ---- the accent ---------------------------------------------------------------
// Bloom keeps its accent in its settings.json and does not hand it to add-ons, so it is read
// from there (bloom_accent.h). Without Bloom's settings the Windows accent is used.

using bloom::AccentPair;

std::optional<AccentPair> AskWindowsAccent() {
    try {
        winrt::Windows::UI::ViewManagement::UISettings ui;
        auto argb = [](winrt::Windows::UI::Color c) { return uint32_t(c.A) << 24 | c.R << 16 | c.G << 8 | c.B; };
        return AccentPair{argb(ui.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::AccentLight2)),
                          argb(ui.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::AccentDark1))};
    } catch (...) {
        return std::nullopt;
    }
}

// The shades Windows keeps of its accent, as a stamp of it: they change when the accent does.
struct AccentStamp {
    BYTE bytes[64];
    DWORD size = 0;  // 0: not there to read
    bool operator==(const AccentStamp& o) const { return size == o.size && memcmp(bytes, o.bytes, size) == 0; }
};

AccentStamp ReadAccentStamp() {
    AccentStamp stamp;
    DWORD size = sizeof(stamp.bytes);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                     L"AccentPalette", RRF_RT_REG_BINARY, nullptr, stamp.bytes, &size) == ERROR_SUCCESS)
        stamp.size = size;
    return stamp;
}

// How long an answer of Windows' stands while its stamp stays the same: with the stamp there
// to read this only catches a change the stamp would not show, without it this is all that
// asks again.
constexpr uint64_t kWindowsAccentMs = 10 * 60 * 1000, kWindowsAccentBlindMs = 30 * 1000;

// The Windows accent, for when Bloom's settings are not there; that is looked at every few
// seconds (Tick). Asking Windows makes a UISettings, a WinRT object, so the answer is kept
// and asked for again only once the stamp changed or the time above passed; a failed answer
// is not kept. Taskbar thread.
AccentPair WindowsAccent() {
    static std::optional<AccentPair> known;
    static AccentStamp seen;
    static uint64_t askedAt = 0;
    AccentStamp stamp = ReadAccentStamp();
    uint64_t now = GetTickCount64();
    if (known && stamp == seen && now - askedAt < (stamp.size ? kWindowsAccentMs : kWindowsAccentBlindMs))
        return *known;
    known = AskWindowsAccent();
    seen = stamp;
    askedAt = now;
    return known.value_or(bloom::kDefaultAccent);
}

// ---- the look -----------------------------------------------------------------

// The add-on's own settings (pill.theme, pill.glass, pill.uiStyle), which Bloom sets
// to its theme and its glass.
struct Appearance {
    bool known = false;  // the theme is from Bloom; else the taskbar's own
    bool dark = true;
    bool glass = true;
    bloom::Style style = bloom::Style::kDefault;
};
Appearance g_look;  // taskbar thread

Appearance ReadLook() {
    Appearance look;
    PCWSTR theme = Wh_GetStringSetting(L"pill.theme");
    if (theme && (!wcscmp(theme, L"dark") || !wcscmp(theme, L"light"))) {
        look.known = true;
        look.dark = !wcscmp(theme, L"dark");
    }
    Wh_FreeStringSetting(theme);
    look.glass = Wh_GetIntSetting(L"pill.glass") != 0;
    PCWSTR style = Wh_GetStringSetting(L"pill.uiStyle");
    look.style = bloom::StyleOf(std::wstring_view(style ? style : L""));
    Wh_FreeStringSetting(style);
    return look;
}

// With the theme "system" the widget and its window follow the taskbar they are on.
bool DarkOn(const wux::FrameworkElement& onTaskbar) {
    return g_look.known ? g_look.dark : !onTaskbar || onTaskbar.ActualTheme() != wux::ElementTheme::Light;
}

// Bloom's transparency for the glass, and the style shown with its glass at it, for the light theme and the dark one.
int g_see = bloom::kOwnSee, g_cards = bloom::kOwnCards;
bloom::Look g_looks[2];

const bloom::Look& LookOf(bool dark) {
    return g_looks[dark];
}

// What follows the accent in the style shown, for the light theme and the dark one. Kept, as
// it takes a search to work out: MixTones is called when the accent, the glass or the style changes.
AccentPair g_accent = bloom::kDefaultAccent;
bloom::Tones g_tones[2];

void MixTones() {
    for (bool dark : {false, true}) {
        g_looks[dark] = bloom::LookFor(g_look.style, dark);
        if (g_look.glass) g_looks[dark] = bloom::GlassAt(g_looks[dark], g_see, g_cards);
        g_tones[dark] = bloom::TonesFor(g_looks[dark], g_accent);
    }
}

// Reads what Bloom's settings say again: the accent, how much the glass lets through, and what may move; true when the
// window looks different for it. While they are not there the accent is Windows', which WindowsAccent keeps between the
// looks. While they are there but were not read the last ones stay, and the next look reads them again.
bloom::PrefsFile g_bloomFile;
bool RefreshAccent() {
    if (!g_bloomFile.Changed() && g_bloomFile.Found()) return false;
    auto prefs = g_bloomFile.Read();
    if (!prefs) return false;
    if (!g_bloomFile.Found()) prefs->accent = WindowsAccent();
    bloom::SetAnimation(prefs->animation);
    bool gauge = bloom::g_gauge.exchange(prefs->gauge) != prefs->gauge;
    if (!gauge && prefs->accent == g_accent && prefs->see == g_see && prefs->cards == g_cards) return false;
    g_accent = prefs->accent;
    g_see = prefs->see;
    g_cards = prefs->cards;
    MixTones();
    return true;
}

#ifdef BLOOM_WIDGET
using bloom::widget::Taskbars;
using bloom::widget::TrayPanel;
#else
// ============================================================================
// Taskbar windows and their XAML (CTaskBand::GetTaskbarHost)
// ============================================================================

void* CTaskBand_ITaskListWndSite_vftable;
void* CSecondaryTaskBand_ITaskListWndSite_vftable;
using GetTaskbarHost_t = void*(WINAPI*)(void* pThis, void** result);
GetTaskbarHost_t CTaskBand_GetTaskbarHost_Original;
GetTaskbarHost_t CSecondaryTaskBand_GetTaskbarHost_Original;
void* TaskbarHost_FrameHeight_Original;
using Decref_t = void(WINAPI*)(void* pThis);
Decref_t std__Ref_count_base__Decref_Original;

bool HookTaskbarDll() {
    HMODULE module = LoadLibraryExW(L"taskbar.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return false;
    WindhawkUtils::SYMBOL_HOOK hooks[] = {
        {{LR"(const CTaskBand::`vftable'{for `ITaskListWndSite'})"}, &CTaskBand_ITaskListWndSite_vftable},
        {{LR"(const CSecondaryTaskBand::`vftable'{for `ITaskListWndSite'})"}, &CSecondaryTaskBand_ITaskListWndSite_vftable},
        {{LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CTaskBand::GetTaskbarHost(void)const )"},
         &CTaskBand_GetTaskbarHost_Original},
        {{LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CSecondaryTaskBand::GetTaskbarHost(void)const )"},
         &CSecondaryTaskBand_GetTaskbarHost_Original},
        {{LR"(public: int __cdecl TaskbarHost::FrameHeight(void)const )"}, &TaskbarHost_FrameHeight_Original},
        {{LR"(public: void __cdecl std::_Ref_count_base::_Decref(void))"}, &std__Ref_count_base__Decref_Original},
    };
    return WindhawkUtils::HookSymbols(module, hooks, ARRAYSIZE(hooks));
}

bool IsSecondary(HWND hwnd) {
    wchar_t cls[32];
    return GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) && _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

std::vector<HWND> Taskbars() {
    std::vector<HWND> list;
    for (PCWSTR cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        HWND hwnd = nullptr;
        while ((hwnd = FindWindowExW(nullptr, hwnd, cls, nullptr))) {
            DWORD pid = 0;
            if (GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId()) list.push_back(hwnd);
        }
    }
    return list;
}

HWND PrimaryTaskbar() {
    auto list = Taskbars();
    return list.empty() || IsSecondary(list[0]) ? nullptr : list[0];
}

// Taskbar thread.
wux::FrameworkElement TaskbarElement(HWND hwnd) {
    bool secondary = IsSecondary(hwnd);
    void* vftable = secondary ? CSecondaryTaskBand_ITaskListWndSite_vftable : CTaskBand_ITaskListWndSite_vftable;
    auto getHost = secondary ? CSecondaryTaskBand_GetTaskbarHost_Original : CTaskBand_GetTaskbarHost_Original;
    if (!vftable || !getHost || !TaskbarHost_FrameHeight_Original || !std__Ref_count_base__Decref_Original)
        return nullptr;
    HWND band = secondary ? FindWindowExW(hwnd, nullptr, L"WorkerW", nullptr) : (HWND)GetPropW(hwnd, L"TaskbandHWND");
    void* site = band ? (void*)GetWindowLongPtrW(band, 0) : nullptr;
    for (int i = 0; site && *(void**)site != vftable; i++) {
        if (i == 20) return nullptr;
        site = (void**)site + 1;
    }
    if (!site) return nullptr;
    void* host[2]{};  // std::shared_ptr<TaskbarHost>
    getHost(site, host);
    if (!host[0]) {
        if (host[1]) std__Ref_count_base__Decref_Original(host[1]);
        return nullptr;
    }
    // 48:83EC 28 | sub rsp,28 ; 48:83C1 48 | add rcx,48 <- the element's offset in TaskbarHost.
    // On any other prologue the offset is unknown, and AddRef on a guessed slot could crash
    // explorer, so there is no element.
    const BYTE* b = (const BYTE*)TaskbarHost_FrameHeight_Original;
    if (!(b[0] == 0x48 && b[1] == 0x83 && b[2] == 0xEC && b[4] == 0x48 && b[5] == 0x83 && b[6] == 0xC1 && b[7] <= 0x7F)) {
        std__Ref_count_base__Decref_Original(host[1]);
        return nullptr;
    }
    size_t offset = b[7];
    wux::FrameworkElement element{nullptr};
    winrt::copy_from_abi(element, *(void**)((BYTE*)host[0] + offset));
    std__Ref_count_base__Decref_Original(host[1]);
    return element;
}

#endif
wux::FrameworkElement Parent(const wux::FrameworkElement& e) {
    return wuxm::VisualTreeHelper::GetParent(e).try_as<wux::FrameworkElement>();
}

template <class F>
wux::FrameworkElement FindDescendant(const wux::FrameworkElement& e, F&& visit, int depth) {
    if (!e || depth <= 0) return nullptr;
    int n = wuxm::VisualTreeHelper::GetChildrenCount(e);
    for (int i = 0; i < n; i++) {
        auto child = wuxm::VisualTreeHelper::GetChild(e, i).try_as<wux::FrameworkElement>();
        if (!child) continue;
        if (visit(child)) return child;
        if (auto found = FindDescendant(child, visit, depth - 1)) return found;
    }
    return nullptr;
}

#ifndef BLOOM_WIDGET
// The tray's panel: icons, then the clock (NotificationCenterButton). It is a StackPanel on
// the Windows builds whose taskbar can stand at a side and a Grid with a column for each
// part on the ones before. Null for anything else: its layout is not known here.
wuxc::Panel TrayPanel(HWND hwnd) {
    auto element = TaskbarElement(hwnd);
    auto root = element ? element.XamlRoot() : nullptr;
    auto content = root ? root.Content().try_as<wux::FrameworkElement>() : nullptr;
    auto frame = FindDescendant(
        content, [](auto& e) { return winrt::get_class_name(e) == L"SystemTray.SystemTrayFrame"; }, 8);
    auto panel = FindDescendant(frame, [](auto& e) { return e.Name() == L"SystemTrayFrameGrid"; }, 2);
    if (!panel) return nullptr;
    auto grid = panel.try_as<wuxc::Grid>();
    if (panel.try_as<wuxc::StackPanel>() || (grid && grid.ColumnDefinitions().Size() > 0))
        return panel.try_as<wuxc::Panel>();
    static bool logged = false;
    if (!std::exchange(logged, true)) Wh_Log(L"unsupported tray panel %s", winrt::get_class_name(panel).c_str());
    return nullptr;
}
#endif

// As a column is made (`by` 1) or taken (`by` -1) at `column` of a Grid: the children from
// there on move with it, and one lying across it grows or shrinks.
void ShiftColumns(const wuxc::Grid& grid, int column, int by) {
    for (auto child : grid.Children()) {
        auto e = child.try_as<wux::FrameworkElement>();
        if (!e) continue;
        int start = wuxc::Grid::GetColumn(e), span = wuxc::Grid::GetColumnSpan(e);
        if (by > 0 ? start >= column : start > column)
            wuxc::Grid::SetColumn(e, start + by);
        else if (start < column && start + span > column)
            wuxc::Grid::SetColumnSpan(e, std::max(1, span + by));
    }
}

// Puts `element` in the tray right before its child at `index`, or at the end past the
// last one. A StackPanel takes it by order; a Grid gets a column of the element's own
// width there.
void InsertInTray(const wuxc::Panel& tray, uint32_t index, const wux::FrameworkElement& element) {
    auto children = tray.Children();
    auto grid = tray.try_as<wuxc::Grid>();
    if (!grid) {
        children.InsertAt(std::min(index, children.Size()), element);
        return;
    }
    auto columns = grid.ColumnDefinitions();
    auto before = index < children.Size() ? children.GetAt(index).try_as<wux::FrameworkElement>() : nullptr;
    int column = before ? std::clamp(wuxc::Grid::GetColumn(before), 0, int(columns.Size())) : int(columns.Size());
    wuxc::ColumnDefinition definition;
    definition.Width(wux::GridLengthHelper::Auto());
    columns.InsertAt(column, definition);
    ShiftColumns(grid, column, 1);
    wuxc::Grid::SetColumn(element, column);
    children.Append(element);
}

// Takes `element` out of the tray; a Grid loses the column made for it.
void TakeFromTray(const wux::FrameworkElement& element) {
    auto tray = Parent(element).try_as<wuxc::Panel>();
    uint32_t index;
    if (!tray || !tray.Children().IndexOf(element, index)) return;
    tray.Children().RemoveAt(index);
    auto grid = tray.try_as<wuxc::Grid>();
    if (!grid) return;
    int column = wuxc::Grid::GetColumn(element);
    auto columns = grid.ColumnDefinitions();
    if (column < 0 || column >= int(columns.Size())) return;
    columns.RemoveAt(column);
    ShiftColumns(grid, column, -1);
}

// Other Bloom add-ons find this widget by name; the memory-clean one sits right of it.
constexpr PCWSTR kWidgetName = L"BloomAddon.brightness";
constexpr PCWSTR kMemoryWidgetName = L"BloomAddon.memory-clean";

// Right before the memory-clean widget, else right before the clock.
uint32_t InsertIndex(const wuxc::Panel& tray) {
    auto children = tray.Children();
    uint32_t clock = children.Size();
    for (uint32_t i = 0; i < children.Size(); i++) {
        auto child = children.GetAt(i).try_as<wux::FrameworkElement>();
        if (!child) continue;
        if (child.Name() == kMemoryWidgetName) return i;
        if (clock == children.Size() &&
            (child.Name() == L"NotificationCenterButton" ||
             FindDescendant(child, [](auto& e) { return e.Name() == L"NotificationCenterButton"; }, 3)))
            clock = i;
    }
    return clock;
}

// Where the taskbar stands on its monitor. An auto-hidden one keeps only a sliver on its own
// monitor and reaches into a monitor stacked beside it, which MonitorFromWindow would pick: its
// monitor is the one it covers least (a shown one covers one alone). work is that monitor's work area.
struct TaskbarLook {
    RECT bar;
    RECT monitor;
    RECT work;
    LONG least;
};

TaskbarLook LookAtTaskbar(HWND taskbar) {
    TaskbarLook look{{}, {}, {}, LONG_MAX};
    if (!GetWindowRect(taskbar, &look.bar)) return look;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hm, HDC, LPRECT rc, LPARAM param) -> BOOL {
            auto& l = *(TaskbarLook*)param;
            RECT part;
            if (IntersectRect(&part, &l.bar, rc)) {
                LONG area = (part.right - part.left) * (part.bottom - part.top);
                if (area < l.least) {
                    l.least = area;
                    l.monitor = *rc;
                    MONITORINFO mi{sizeof(mi)};
                    l.work = GetMonitorInfoW(hm, &mi) ? mi.rcWork : *rc;
                }
            }
            return TRUE;
        },
        (LPARAM)&look);
    return look;
}

// Whether the taskbar is at its monitor's top.
bool TaskbarOnTop(HWND taskbar) {
    auto look = LookAtTaskbar(taskbar);
    return look.least != LONG_MAX && look.bar.top + look.bar.bottom < look.monitor.top + look.monitor.bottom;
}

// -1 when the taskbar stands along its monitor's left edge, 1 along its right edge, 0 when it
// lies along the top or bottom (Windows' own always does).
int TaskbarSide(const TaskbarLook& look) {
    if (look.least == LONG_MAX || look.bar.right - look.bar.left >= look.bar.bottom - look.bar.top) return 0;
    return look.bar.left + look.bar.right < look.monitor.left + look.monitor.right ? -1 : 1;
}

// ---- running work on the taskbar thread ---------------------------------------

using bloom::tray::HoldTaskbar;

// Work posted to the taskbar thread, and the last run on it before the DLL goes.
[[clang::no_destroy]] bloom::TaskbarThread g_thread{g_unloading};

// ============================================================================
// Hardware: one worker thread owns every monitor handle, DDC/CI call and WMI call
// ============================================================================

// What the worker hands the taskbar thread after a scan.
struct MonView {
    std::wstring id, name;
    bool internal = false, ok = false, contrastOk = false;
    int hw = -1, contrast = -1;  // hardware percents
};

enum class What { kBrightness, kContrast, kPower };

constexpr UINT kMsgScan = WM_APP + 1, kMsgWrite = WM_APP + 2, kMsgScreenOff = WM_APP + 3;
constexpr UINT_PTR kTimerRescan = 1;
constexpr PCWSTR kWorkerClass = L"Bloom.Addon.brightness.Worker";

std::atomic<HWND> g_workerWnd;
std::atomic<bool> g_scanPosted;
HANDLE g_workerThread;

// Writes waiting for the worker: only the newest value per monitor and kind survives. They are
// numbered in the order they are asked for, so that a reading taken before one was written can be
// told from one taken after it.
std::mutex g_writeLock;
std::map<std::pair<std::wstring, int>, int> g_writes;
uint64_t g_lastWrite = 0;  // the newest one's number; under g_writeLock
std::atomic<bool> g_writePosted;

// Returns the write's number.
uint64_t QueueWrite(const std::wstring& id, What what, int value) {
    uint64_t number;
    {
        std::lock_guard lock(g_writeLock);
        g_writes[{id, int(what)}] = value;
        number = ++g_lastWrite;
    }
    if (g_writePosted.exchange(true)) return number;
    HWND w = g_workerWnd;
    if (!w || !PostMessageW(w, kMsgWrite, 0, 0)) g_writePosted = false;
    return number;
}

void RequestScan() {
    HWND w = g_workerWnd;
    if (!w || g_scanPosted.exchange(true)) return;
    if (!PostMessageW(w, kMsgScan, 0, 0)) g_scanPosted = false;
}

// On the taskbar thread. `written` is the number of the last write the monitors had been given when
// the scan began to read them.
void OnMonitors(std::vector<MonView> list, uint64_t written);

struct HwMon {
    std::wstring id, name;
    bool internal = false, primary = false;
    RECT rc{};
    std::vector<PHYSICAL_MONITOR> phys;
    bool ok = false, contrastOk = false;
    DWORD max = 100, cmax = 100;
    int pct = -1, contrast = -1;
};
// Worker thread only.
std::vector<HwMon> w_mons;
uint64_t w_written = 0;  // the number of the last write taken from g_writes

// ---- WMI, only for a built-in panel ---------------------------------------------

winrt::com_ptr<IWbemServices> w_wmi;

bool WmiReady() {
    if (w_wmi) return true;
    winrt::com_ptr<IWbemLocator> locator;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator, locator.put_void())))
        return false;
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    HRESULT hr = locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, w_wmi.put());
    SysFreeString(ns);
    if (FAILED(hr)) {
        w_wmi = nullptr;
        return false;
    }
    CoSetProxyBlanket(w_wmi.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                      RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    return true;
}

winrt::com_ptr<IWbemClassObject> WmiFirst(PCWSTR query) {
    winrt::com_ptr<IEnumWbemClassObject> found;
    BSTR language = SysAllocString(L"WQL"), text = SysAllocString(query);
    HRESULT hr = w_wmi->ExecQuery(language, text, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                                  found.put());
    SysFreeString(language);
    SysFreeString(text);
    if (FAILED(hr) || !found) return nullptr;
    winrt::com_ptr<IWbemClassObject> object;
    ULONG count = 0;
    if (found->Next(3000, 1, object.put(), &count) != WBEM_S_NO_ERROR || !count) return nullptr;
    return object;
}

int WmiGet() {
    if (!WmiReady()) return -1;
    auto object = WmiFirst(L"SELECT CurrentBrightness FROM WmiMonitorBrightness WHERE Active=TRUE");
    if (!object) return -1;
    VARIANT value, number;
    VariantInit(&value);
    VariantInit(&number);
    int out = -1;
    if (SUCCEEDED(object->Get(L"CurrentBrightness", 0, &value, nullptr, nullptr)) &&
        SUCCEEDED(VariantChangeType(&number, &value, 0, VT_I4)))
        out = std::clamp(int(number.lVal), 0, 100);
    VariantClear(&value);
    VariantClear(&number);
    return out;
}

bool WmiSet(int percent) {
    if (!WmiReady()) return false;
    auto object = WmiFirst(L"SELECT * FROM WmiMonitorBrightnessMethods WHERE Active=TRUE");
    if (!object) return false;
    VARIANT path;
    VariantInit(&path);
    if (FAILED(object->Get(L"__PATH", 0, &path, nullptr, nullptr)) || path.vt != VT_BSTR) {
        VariantClear(&path);
        return false;
    }
    winrt::com_ptr<IWbemClassObject> cls, signature, in;
    BSTR className = SysAllocString(L"WmiMonitorBrightnessMethods");
    BSTR method = SysAllocString(L"WmiSetBrightness");
    bool ok = SUCCEEDED(w_wmi->GetObject(className, 0, nullptr, cls.put(), nullptr)) &&
              SUCCEEDED(cls->GetMethod(L"WmiSetBrightness", 0, signature.put(), nullptr)) &&
              SUCCEEDED(signature->SpawnInstance(0, in.put()));
    if (ok) {
        VARIANT timeout, level;
        VariantInit(&timeout);
        VariantInit(&level);
        timeout.vt = VT_I4;
        timeout.lVal = 0;
        level.vt = VT_UI1;
        level.bVal = BYTE(std::clamp(percent, 0, 100));
        ok = SUCCEEDED(in->Put(L"Timeout", 0, &timeout, 0)) && SUCCEEDED(in->Put(L"Brightness", 0, &level, 0)) &&
             SUCCEEDED(w_wmi->ExecMethod(path.bstrVal, method, 0, nullptr, in.get(), nullptr, nullptr));
    }
    SysFreeString(className);
    SysFreeString(method);
    VariantClear(&path);
    return ok;
}

// ---- DDC/CI ---------------------------------------------------------------------

constexpr BYTE kVcpBrightness = 0x10, kVcpContrast = 0x12, kVcpPower = 0xD6;

int Percent(DWORD value, DWORD max) {
    return max ? std::clamp(int((value * 100 + max / 2) / max), 0, 100) : 0;
}

bool ReadVcp(HANDLE monitor, BYTE code, DWORD& value, DWORD& max) {
    for (int i = 0; i < 2; i++) {
        if (GetVCPFeatureAndVCPFeatureReply(monitor, code, nullptr, &value, &max) && max) return true;
        Sleep(40);
    }
    return false;
}

void ReadDdc(HwMon& m) {
    m.ok = m.contrastOk = false;
    if (m.phys.empty()) return;
    HANDLE h = m.phys[0].hPhysicalMonitor;
    DWORD value = 0, max = 0;
    if (ReadVcp(h, kVcpBrightness, value, max)) {
        m.ok = true;
        m.max = max;
        m.pct = Percent(value, max);
    }
    if (m.ok && ReadVcp(h, kVcpContrast, value, max)) {
        m.contrastOk = true;
        m.cmax = max;
        m.contrast = Percent(value, max);
    }
}

bool SetVcp(HwMon& m, BYTE code, DWORD value) {
    bool ok = false;
    for (auto& p : m.phys) ok |= SetVCPFeature(p.hPhysicalMonitor, code, value) != FALSE;
    if (!ok) {
        Sleep(50);
        for (auto& p : m.phys) ok |= SetVCPFeature(p.hPhysicalMonitor, code, value) != FALSE;
    }
    return ok;
}

void CloseMonitors() {
    for (auto& m : w_mons)
        if (!m.phys.empty()) DestroyPhysicalMonitors(DWORD(m.phys.size()), m.phys.data());
    w_mons.clear();
}

// ---- the monitor list -----------------------------------------------------------

struct Target {
    std::wstring gdi, path, name;
    bool internal = false;
};

// Friendly names, stable ids (the monitor's device path) and which panel is built in.
std::vector<Target> DisplayTargets() {
    std::vector<Target> out;
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return out;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) !=
        ERROR_SUCCESS)
        return out;
    paths.resize(pathCount);
    for (auto& p : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = p.sourceInfo.adapterId;
        source.header.id = p.sourceInfo.id;
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = p.targetInfo.adapterId;
        target.header.id = p.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS)
            continue;
        auto tech = p.targetInfo.outputTechnology;
        out.push_back({source.viewGdiDeviceName, target.monitorDevicePath, target.monitorFriendlyDeviceName,
                       tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
                           tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
                           tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED});
    }
    return out;
}

void Scan() {
    CloseMonitors();
    struct Found {
        HMONITOR handle;
        std::wstring gdi;
        RECT rc;
        bool primary;
    };
    std::vector<Found> found;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR handle, HDC, LPRECT, LPARAM param) -> BOOL {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(handle, &mi))
                ((std::vector<Found>*)param)
                    ->push_back({handle, mi.szDevice, mi.rcMonitor, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
            return TRUE;
        },
        (LPARAM)&found);
    // The primary monitor first, then left to right.
    std::ranges::sort(found, [](const Found& a, const Found& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.rc.left != b.rc.left) return a.rc.left < b.rc.left;
        return a.rc.top < b.rc.top;
    });
    auto targets = DisplayTargets();
    int number = 0;
    for (auto& f : found) {
#ifdef BLOOM_WIDGET
        // A scan dropped the old handles. Reacquire them for any outstanding restore.
        if (g_unloading) {
            std::lock_guard lock(g_writeLock);
            if (g_writes.empty()) break;
        }
#else
        if (g_unloading) break;
#endif
        HwMon& m = w_mons.emplace_back();
        m.rc = f.rc;
        m.primary = f.primary;
        for (auto& t : targets) {
            if (_wcsicmp(t.gdi.c_str(), f.gdi.c_str()) == 0) {
                m.id = t.path;
                m.name = t.name;
                m.internal = t.internal;
                break;
            }
        }
        number++;
        if (m.id.empty()) m.id = f.gdi;
        if (m.internal) {
            m.name = T(L"내장 화면", L"Built-in display");
            m.pct = WmiGet();
            m.ok = m.pct >= 0;
        } else {
            DWORD count = 0;
            if (GetNumberOfPhysicalMonitorsFromHMONITOR(f.handle, &count) && count && count <= 8) {
                m.phys.resize(count);
                if (!GetPhysicalMonitorsFromHMONITOR(f.handle, count, m.phys.data())) m.phys.clear();
            }
            if (m.name.empty() && !m.phys.empty()) m.name = m.phys[0].szPhysicalMonitorDescription;
            ReadDdc(m);
        }
        if (m.name.empty()) m.name = Format(T(L"모니터 %d", L"Monitor %d"), number);
    }
}

void Publish() {
    std::vector<MonView> list;
    for (auto& m : w_mons) list.push_back({m.id, m.name, m.internal, m.ok, m.contrastOk, m.pct, m.contrast});
    g_thread.Post([list = std::move(list), written = w_written]() mutable { OnMonitors(std::move(list), written); });
}

// Slider changes still queued reach the hardware before the scan reads it, so a scan asked for before
// the slider moved cannot publish the old value over the new one. One made while the scan runs is
// written after it and has a number past w_written, by which OnMonitors keeps it. Before the first
// scan there is nothing to write to; the queued changes wait for their own message.
void DoWrites();
void ScanAndPublish() try {
    if (!w_mons.empty()) DoWrites();
    Scan();
    Publish();
} catch (...) {
    CloseMonitors();
    Wh_Log(L"monitor scan failed: %08X", winrt::to_hresult());
}

void DoWrites() {
    g_writePosted = false;
    std::map<std::pair<std::wstring, int>, int> writes;
    {
        std::lock_guard lock(g_writeLock);
        writes.swap(g_writes);
        w_written = g_lastWrite;
    }
    for (auto& [key, value] : writes) {
#ifdef BLOOM_WIDGET
        // A close can arrive in the middle of a hardware call. Finish queued level restores.
        if (g_unloading && What(key.second) != What::kBrightness) continue;
#else
        if (g_unloading) return;
#endif
        auto it = std::ranges::find_if(w_mons, [&](auto& m) { return m.id == key.first; });
        if (it == w_mons.end() || !it->ok) continue;
        HwMon& m = *it;
        switch (What(key.second)) {
            case What::kBrightness:
                if (m.internal ? WmiSet(value) : SetVcp(m, kVcpBrightness, DWORD((value * m.max + 50) / 100)))
                    m.pct = value;
                else
                    Wh_Log(L"brightness not set on %s", m.name.c_str());
                break;
            case What::kContrast:
                if (m.contrastOk && SetVcp(m, kVcpContrast, DWORD((value * m.cmax + 50) / 100))) m.contrast = value;
                break;
            case What::kPower:
                // 5: off until the monitor's own power button; monitors without it take 4 (standby).
                if (!m.internal && !SetVcp(m, kVcpPower, 5)) SetVcp(m, kVcpPower, 4);
                break;
        }
    }
}

LRESULT CALLBACK WorkerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case kMsgScan:
            g_scanPosted = false;
            ScanAndPublish();
            return 0;
        case kMsgWrite:
            DoWrites();
            return 0;
        case kMsgScreenOff:
#ifdef BLOOM_WIDGET
            if (!bloom::widget::screenOffRequested.exchange(false) || g_unloading) return 0;
#endif
            Sleep(500);  // the click that asked for it must not wake the screens again
#ifdef BLOOM_WIDGET
            if (g_unloading) return 0;
#endif
            DefWindowProcW(hwnd, WM_SYSCOMMAND, SC_MONITORPOWER, 2);
            return 0;
        case WM_DISPLAYCHANGE:
            SetTimer(hwnd, kTimerRescan, 2000, nullptr);  // several arrive while monitors come and go
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC) SetTimer(hwnd, kTimerRescan, 3000, nullptr);
            return TRUE;
        case WM_TIMER:
            if (wParam == kTimerRescan) {
                KillTimer(hwnd, kTimerRescan);
                ScanAndPublish();
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            g_workerWnd = nullptr;
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

DWORD WINAPI WorkerMain(void*) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HINSTANCE instance = ModuleInstance();
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WorkerProc;
    wc.hInstance = instance;
    wc.lpszClassName = kWorkerClass;
    RegisterClassExW(&wc);
    // A hidden top-level window: display changes are broadcast to those only.
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kWorkerClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr,
                                nullptr, instance, nullptr);
    if (hwnd) {
        g_workerWnd = hwnd;
        if (!g_unloading) ScanAndPublish();
        MSG msg;
        while (!g_unloading && GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
#ifdef BLOOM_WIDGET
        if (g_unloading) DoWrites();
#endif
        if (g_workerWnd) DestroyWindow(hwnd);
    } else {
        Wh_Log(L"worker window not created: %u", GetLastError());
    }
    g_workerWnd = nullptr;
    CloseMonitors();
    w_wmi = nullptr;
    UnregisterClassW(kWorkerClass, instance);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

void StartWorker() {
    if (!g_workerThread) g_workerThread = CreateThread(nullptr, 0, WorkerMain, nullptr, 0, nullptr);
}

void StopWorker() {
    if (!g_workerThread) return;
    if (HWND w = g_workerWnd) PostMessageW(w, WM_CLOSE, 0, 0);
    // A DDC/CI call in flight finishes first; a monitor that never answers leaves the thread
    // here, and the runtime then keeps the mod loaded rather than freeing code in use.
    if (WaitForSingleObject(g_workerThread, 6000) == WAIT_TIMEOUT) Wh_Log(L"worker still busy");
    CloseHandle(g_workerThread);
    g_workerThread = nullptr;
}

// ============================================================================
// Monitors as the taskbar thread sees them
// ============================================================================

struct Mon {
    std::wstring id, name;
    bool internal = false, ok = false, contrastOk = false;
    int hw = -1, value = -1, contrast = -1;  // value: the window's 0..100 within the range
    // The numbers of the last writes made here (QueueWrite), 0 once a scan has read past them.
    uint64_t valueWrite = 0, contrastWrite = 0;
};
std::vector<Mon> g_mons;
bool g_scanned = false;
uint64_t g_scannedAt = 0;  // GetTickCount64 when the last scan's monitors arrived
// A scan that arrived this recently still is what the monitors have: opening the window
// does not read them all again then.
constexpr uint64_t kFreshScanMs = 5000;

const std::wstring* PresentName(const std::wstring& id) {
    for (auto& m : g_mons)
        if (m.id == id) return &m.name;
    return nullptr;
}

int ToHw(const Mon& m, int value) {
    MonPref p = PrefOf(m.id);
    return std::clamp(int(std::lround(p.lo + (p.hi - p.lo) * value / 100.0)), 0, 100);
}

int FromHw(const Mon& m, int hw) {
    if (hw < 0) return -1;
    MonPref p = PrefOf(m.id);
    return std::clamp(int(std::lround((hw - p.lo) * 100.0 / std::max(1, p.hi - p.lo))), 0, 100);
}

bool Shown(const Mon& m) {
    return m.ok && !PrefOf(m.id).hidden;
}

// The number on the taskbar: the first shown monitor's, or the average; -1 when none.
int PillNumber() {
    int sum = 0, count = 0;
    for (auto& m : g_mons) {
        if (!Shown(m) || m.value < 0) continue;
        if (g_prefs.pillNumber == 0) return m.value;
        sum += m.value;
        count++;
    }
    return count ? (sum + count / 2) / count : -1;
}

void SetValue(Mon& m, int value) {
    m.value = std::clamp(value, 0, 100);
    m.hw = ToHw(m, m.value);
    m.valueWrite = QueueWrite(m.id, What::kBrightness, m.hw);
}

void PaintWidgets(bool force = false);
void RefreshMain(bool glide = false);
void Undim();
void FollowChange(const Mon& m);

// Wheel notches from a delta: a fine wheel or a touchpad sends parts of one.
int Notches(int& carry, int delta) {
    carry += delta;
    int notches = carry / WHEEL_DELTA;
    carry -= notches * WHEEL_DELTA;
    return notches;
}

// A slider moved: that monitor, and with "all together" every shown one, to the same value.
void ChangeOne(const std::wstring& id, int value) {
    Undim();
    for (auto& m : g_mons) {
        if (m.id != id && !(g_prefs.link && Shown(m))) continue;
        SetValue(m, value);
        FollowChange(m);
    }
    PaintWidgets();
    RefreshMain();
}

// The widget's wheel and the hotkeys: every shown monitor by the same step.
void StepAll(int delta) {
    Undim();
    for (auto& m : g_mons) {
        if (!Shown(m) || m.value < 0) continue;
        SetValue(m, m.value + delta);
        FollowChange(m);
    }
    PaintWidgets();
    RefreshMain(true);
}

void ChangeContrast(const std::wstring& id, int value) {
    for (auto& m : g_mons) {
        if (m.id != id || !m.contrastOk) continue;
        m.contrast = std::clamp(value, 0, 100);
        m.contrastWrite = QueueWrite(m.id, What::kContrast, m.contrast);
    }
}

// ============================================================================
// The widget: a monitor with the brightness in it, left of the memory-clean widget
// ============================================================================

// 25:18, the same box as the memory-clean add-on's RAM module next to it.
constexpr double kW = 25, kH = 18;
constexpr double kBodyX = 1.15, kBodyY = 0.95, kBodyW = kW - 2.3, kBodyH = 13.3, kRadius = 3.2, kStroke = 1.3;
constexpr double kNeckW = 2.8, kBaseW = 10, kBaseH = 1.3, kBaseY = kH - 1.45;

// The ink of bold Segoe UI text, from DirectWrite: x from the text's left edge, y from
// its baseline (up is negative), and where the baseline sits under the line's top.
struct InkBox {
    double left, top, right, bottom, baseline;
};
// The widget shows few texts, so each is measured once and
// kept by text and size; a measuring that failed is not kept. Taskbar thread.
constexpr size_t kInkKept = 256;
std::optional<InkBox> MeasureInk(const std::wstring& s, double size) {
    static std::map<std::pair<std::wstring, double>, InkBox> kept;
    std::pair<std::wstring, double> key{s, size};
    if (auto it = kept.find(key); it != kept.end()) return it->second;
    winrt::com_ptr<IDWriteFactory> factory;
    winrt::com_ptr<IDWriteTextFormat> format;
    winrt::com_ptr<IDWriteTextLayout> layout;
    DWRITE_OVERHANG_METRICS o{};
    DWRITE_LINE_METRICS line{};
    UINT32 lines = 0;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(factory.put()))) ||
        FAILED(factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, float(size), L"", format.put())) ||
        FAILED(format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP)) ||
        FAILED(factory->CreateTextLayout(s.c_str(), UINT32(s.size()), format.get(), 0, 0, layout.put())) ||
        FAILED(layout->GetOverhangMetrics(&o)) || FAILED(layout->GetLineMetrics(&line, 1, &lines)) || !lines)
        return std::nullopt;
    InkBox box{-o.left, -o.top - line.baseline, o.right, o.bottom - line.baseline, line.baseline};
    if (kept.size() >= kInkKept) kept.clear();
    kept.emplace(std::move(key), box);
    return box;
}

// Puts a TextBlock on its Canvas with the ink of its text, not its line box, centred on
// (cx, cy): a line box keeps room above the digits, so centring it puts them low. XAML draws
// text pushed down to whole pixels, so the top goes on a whole pixel and the baseline is
// counted from it in whole pixels. units: pixels per canvas unit before the XAML root's scale.
void PlaceInk(const wuxc::TextBlock& text, double cx, double cy, double units = 1) {
    auto s = std::wstring(text.Text());
    double size = text.FontSize();
    text.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
    auto ink = MeasureInk(s, size);
    if (!ink) ink = InkBox{0, -0.7 * size, text.DesiredSize().Width, 0, 1.08 * size};
    double baseline = text.BaselineOffset() > 0 ? text.BaselineOffset() : ink->baseline;
    auto root = text.XamlRoot();
    double px = units * (root && root.RasterizationScale() > 0 ? root.RasterizationScale() : 1.0);
    double drop = std::ceil(baseline * px - 0.01);    // whole pixels from the top to the drawn baseline
    double goal = cy - (ink->top + ink->bottom) / 2;  // the baseline that centres the ink
    wuxc::Canvas::SetLeft(text, cx - (ink->left + ink->right) / 2);
    wuxc::Canvas::SetTop(text, std::round(goal * px - drop) / px);
    ui::FitWidgetNumber(text, ink->left, ink->right);
}

std::wstring NumberWords(int value) {
    return value < 0 ? std::wstring(L"–") : std::to_wstring(value);
}

// One drawing of the icon.
struct MonIcon {
    wuxc::Canvas canvas{nullptr};
    wuxs::Rectangle body{nullptr}, neck{nullptr}, base{nullptr};
    wuxc::TextBlock text{nullptr};
    wux::FrameworkElement::Loaded_revoker loaded;

    void Build() {
        canvas = wuxc::Canvas();
        canvas.Width(kW);
        canvas.Height(kH);
        body = wuxs::Rectangle();
        body.Width(kBodyW);
        body.Height(kBodyH);
        body.RadiusX(kRadius);
        body.RadiusY(kRadius);
        wuxc::Canvas::SetLeft(body, kBodyX);
        wuxc::Canvas::SetTop(body, kBodyY);
        body.StrokeThickness(kStroke);
        double neckTop = kBodyY + kBodyH - kStroke / 2;
        neck = wuxs::Rectangle();
        neck.Width(kNeckW);
        neck.Height(kBaseY - neckTop);
        wuxc::Canvas::SetLeft(neck, kW / 2 - kNeckW / 2);
        wuxc::Canvas::SetTop(neck, neckTop);
        base = wuxs::Rectangle();
        base.Width(kBaseW);
        base.Height(kBaseH);
        base.RadiusX(kBaseH / 2);
        base.RadiusY(kBaseH / 2);
        wuxc::Canvas::SetLeft(base, kW / 2 - kBaseW / 2);
        wuxc::Canvas::SetTop(base, kBaseY - kBaseH / 2);
        canvas.Children().Append(neck);
        canvas.Children().Append(base);
        canvas.Children().Append(body);
        text = wuxc::TextBlock();
        text.IsTextScaleFactorEnabled(false);  // part of the fixed-size glyph measured by DirectWrite
        text.FontFamily(wuxm::FontFamily(ui::kFont));
        text.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
        canvas.Children().Append(text);
        // The pixel grid is known once the icon is on a taskbar.
        loaded = canvas.Loaded(winrt::auto_revoke, [t = text](auto&&, auto&&) { PlaceText(t); });
    }

    static void PlaceText(const wuxc::TextBlock& t) { PlaceInk(t, kBodyX + kBodyW / 2, kBodyY + kBodyH / 2); }

    // Keep the digits on a single ground; the level is drawn below the monitor.
    void Paint(int value, uint32_t ink) {
        auto brush = ui::Brush(ink);
        body.Stroke(brush);
        neck.Fill(brush);
        base.Fill(brush);
        text.Text(NumberWords(value));
        text.FontSize(10);
        text.Foreground(brush);
        PlaceText(text);
    }
};

struct Widget {
    HWND taskbar = nullptr;
    wuxc::Grid root{nullptr};     // as tall as the tray's own icons, so a press at the screen's edge lands on it
    wuxc::Border plate{nullptr};  // lit in it under the pointer
    wuxc::Button button{nullptr};
    wuxc::Border rail{nullptr};
    ui::Bar level;
    MonIcon icon;
    int shown = -2;
    const bloom::Look* look = nullptr;  // painted with
    double scale = 0;                   // the pixel grid the number was placed on
    std::wstring tip;                   // the tooltip and name as last set
    bool hover = false, fitted = false;
    bool column = false;  // fitted to a tray that is a column
    int wheel = 0;        // part of a notch not yet used
    // XAML may keep the root after it leaves the tray; its handlers live in this DLL.
    wux::UIElement::PointerEntered_revoker entered;
    wux::UIElement::PointerExited_revoker exited;
    ui::Handlers clicks;
    wux::UIElement::PointerWheelChanged_revoker wheeled;
};
std::vector<std::unique_ptr<Widget>> g_widgets;  // taskbar thread
void TogglePanel(Widget& w);

// ---- fitting the taskbar ----------------------------------------------------------
// Everything about how the widget and its window sit on the taskbar is here: the
// widget's size and hover, and where the window opens. The memory-clean add-on behaves
// the same way, so the two are kept alike.

// A tray that stacks its parts in a column, as the taskbar's does at a screen's side.
bool IsColumn(const wux::FrameworkElement& tray) {
    auto stack = tray.try_as<wuxc::StackPanel>();
    return stack && stack.Orientation() == wuxc::Orientation::Vertical;
}

// In a column every add-on's widget is one cell of this, as each memory-clean icon is,
// whatever the tray's own icons measure there (it changes as the taskbar turns), so the
// icons stand on one pitch.
constexpr double kColumnCell = 32;

// The tallest a plate under the pointer is: that of the app buttons beside the tray.
constexpr double kPlateMost = 40;

// In a row, the height of the tray's own icons, so the hover box lines up with theirs.
bool FitToTray(Widget& w, const wuxc::Panel& tray) {
    w.column = IsColumn(tray);
    if (w.column) {
        w.root.Height(kColumnCell);
        w.plate.Height(kColumnCell);
        return true;
    }
    auto icon = FindDescendant(
        tray,
        [](auto& e) {
            auto cls = winrt::get_class_name(e);
            return (cls == L"SystemTray.ChevronIconView" || cls == L"SystemTray.NotifyIconView") &&
                   e.ActualHeight() > 0;
        },
        8);
    if (!icon) return false;
    auto grid = FindDescendant(icon, [](auto& e) { return e.Name() == L"ContainerGrid"; }, 2).try_as<wuxc::Grid>();
    double height = grid && grid.ActualHeight() > 0 ? grid.ActualHeight() : icon.ActualHeight();
    if (height < 16 || height > 64) return false;
    w.root.Height(height);
    w.plate.Height(std::min(height, kPlateMost));
    return true;
}

// Opens the window on the screen's side of a taskbar along the monitor's left (side -1) or right
// (side 1) edge, kGap clear of the taskbar's edge as for a taskbar along the top or bottom.
// Along the taskbar it is centred on the widget but kept kGap inside the monitor's work area.
void ShowFlyoutBeside(Widget& w, const wuxc::Flyout& flyout, const TaskbarLook& look, int side) {
    constexpr double kGap = 8;
    double toEdge = 0, shift = 0;
    try {
        if (auto root = w.root.XamlRoot()) {
            auto box = w.root.TransformToVisual(nullptr).TransformBounds(
                {0, 0, float(w.root.ActualWidth()), float(w.root.ActualHeight())});
            toEdge = std::max(0.0, side < 0 ? root.Size().Width - (box.X + box.Width) : double(box.X));
            double scale = root.RasterizationScale();
            auto content = flyout.Content().try_as<wux::FrameworkElement>();
            if (content && scale > 0) {
                content.Measure({float(content.Width()), INFINITY});
                double center = look.bar.top / scale + box.Y + box.Height / 2,
                       half = content.DesiredSize().Height / 2;
                double top = look.work.top / scale + kGap, bottom = look.work.bottom / scale - kGap;
                if (center + half > bottom) shift = bottom - (center + half);
                if (center + shift - half < top) shift = top - (center - half);
            }
        }
    } catch (...) {
    }
    wuxc::Primitives::FlyoutShowOptions options;
    options.Placement(side < 0 ? wuxc::Primitives::FlyoutPlacementMode::Right
                               : wuxc::Primitives::FlyoutPlacementMode::Left);
    options.Position(wf::IReference<wf::Point>(wf::Point{
        float(side < 0 ? w.root.ActualWidth() + toEdge + kGap : -(toEdge + kGap)),
        float(w.root.ActualHeight() / 2 + shift)}));
    flyout.ShowAt(w.root, options);
}

// Opens the window over the widget, or under it when the taskbar is at the top, kGap clear
// of the taskbar's edge rather than of the widget in its middle: the widget's distance to
// that edge is measured in the taskbar's XAML root. Sideways it is centred on the widget but
// kept kGap inside the monitor, as Windows' tray windows are near the screen's corner, counted
// with the `widest` it gets, so it stays in its place when another page is wider.
void ShowFlyout(Widget& w, const wuxc::Flyout& flyout, double widest) {
    auto look = LookAtTaskbar(w.taskbar);
    if (int side = TaskbarSide(look)) {
        ShowFlyoutBeside(w, flyout, look, side);
        return;
    }
    constexpr double kGap = 8;
    bool below = TaskbarOnTop(w.taskbar);
    double toEdge = 0, shift = 0;
    try {
        if (auto root = w.root.XamlRoot()) {
            auto box = w.root.TransformToVisual(nullptr).TransformBounds(
                {0, 0, float(w.root.ActualWidth()), float(w.root.ActualHeight())});
            toEdge = std::max(0.0, below ? root.Size().Height - (box.Y + box.Height) : double(box.Y));
            RECT bar{};
            MONITORINFO mi{sizeof(mi)};
            double scale = root.RasterizationScale();
            if (scale > 0 && GetWindowRect(w.taskbar, &bar) &&
                GetMonitorInfoW(MonitorFromWindow(w.taskbar, MONITOR_DEFAULTTONEAREST), &mi)) {
                double center = bar.left / scale + box.X + box.Width / 2, half = widest / 2;
                double left = mi.rcMonitor.left / scale + kGap, right = mi.rcMonitor.right / scale - kGap;
                if (center + half > right) shift = right - (center + half);
                if (center + shift - half < left) shift = left - (center - half);
            }
        }
    } catch (...) {
    }
    wuxc::Primitives::FlyoutShowOptions options;
    options.Placement(below ? wuxc::Primitives::FlyoutPlacementMode::Bottom : wuxc::Primitives::FlyoutPlacementMode::Top);
    options.Position(wf::IReference<wf::Point>(wf::Point{
        float(w.root.ActualWidth() / 2 + shift),
        float(below ? w.root.ActualHeight() + toEdge + kGap : -(toEdge + kGap))}));
    flyout.ShowAt(w.root, options);
}

std::wstring Tip() {
    std::wstring tip;
    for (auto& m : g_mons) {
        if (!Shown(m) || m.value < 0) continue;
        if (!tip.empty()) tip += L"\n";
        tip += Format(L"%s  %d %%", m.name.c_str(), m.value);
    }
    if (tip.empty()) tip = g_scanned ? T(L"밝기를 바꿀 수 있는 모니터가 없습니다", L"No monitors with adjustable brightness found")
                                     : T(L"모니터를 찾는 중…", L"Searching for monitors…");
    return std::wstring(T(L"밝기", L"Brightness")) + L"\n" + tip;
}

// The pixel grid the widget is on: PlaceInk puts the number on whole pixels of it.
double GridOf(const Widget& w) {
    auto root = w.root.XamlRoot();
    return root ? root.RasterizationScale() : 0;
}

// The tooltip and the name read out, set only when their text changed.
void ShowTip(Widget& w) {
    std::wstring tip = Tip();
    if (tip == w.tip) return;
    ui::SetTip(w.button, tip);
    w.tip = std::move(tip);
#ifdef BLOOM_WIDGET
    bloom::widget::Invalidate();
#endif
}

void PaintWidget(Widget& w, bool force) {
    const bloom::Look& look = LookOf(DarkOn(w.root));
    int number = PillNumber();
    double grid = GridOf(w);
#ifdef BLOOM_WIDGET
    // A second monitor can change without changing the first monitor's tray number.
    if (!force && w.shown == number && w.look == &look && w.scale == grid) return ShowTip(w);
#else
    if (!force && w.shown == number && w.look == &look && w.scale == grid) return;
#endif
    if (force || w.look != &look) {
        auto ink = g_tones[look.dark].accent;
        w.level = ui::WidgetLevel(look, ink, kW);
        w.rail.Child(w.level.root);
        ui::FocusRing(w.button, look, bloom::Corner(look, float(w.plate.Height())), 0);
    }
    w.rail.Visibility(number < 0 ? wux::Visibility::Collapsed : wux::Visibility::Visible);
    w.level.Set(number / 100.0);
    w.shown = number;
    w.look = &look;
    w.scale = grid;
    w.icon.Paint(number, bloom::BarInkOf(look).text);
    w.plate.CornerRadius(ui::Round(bloom::Corner(look, float(w.plate.Height()))));
    w.plate.Background(ui::Brush(w.hover ? look.plane1 : 0));
    ShowTip(w);
#ifdef BLOOM_WIDGET
    bloom::widget::Invalidate();
#endif
}

void PaintWidgets(bool force) {
    for (auto& w : g_widgets) PaintWidget(*w, force);
}

// The mouse came over the widget or left it. Only the fill behind the icon changes, and the
// tooltip when another monitor's number did; the icon is drawn again only if what it shows
// (the number, the look, the pixel grid) is no longer what was drawn.
void HoverWidget(Widget& w, bool hover) {
    w.hover = hover;
    w.plate.Background(ui::Brush(hover ? LookOf(DarkOn(w.root)).plane1 : 0));
    PaintWidget(w, false);
    ShowTip(w);
}

std::unique_ptr<Widget> BuildWidget(HWND taskbar) {
    auto w = std::make_unique<Widget>();
    w->taskbar = taskbar;
    w->root = wuxc::Grid();
    w->root.Name(kWidgetName);
    w->root.Height(32);
    w->root.Margin({2, 0, 2, 0});
    w->root.VerticalAlignment(wux::VerticalAlignment::Center);
    w->root.Background(ui::Brush(0));
    w->plate = wuxc::Border();
    w->plate.VerticalAlignment(wux::VerticalAlignment::Center);
    w->plate.Height(32);
    w->root.Children().Append(w->plate);
    w->icon.Build();
    w->rail = wuxc::Border();
    w->rail.Width(kW);
    w->rail.Margin({0, ui::kWidgetGap, 0, 0});
    auto content = ui::VStack(0);
    content.Background(ui::Brush(0));
    content.Children().Append(w->icon.canvas);
    content.Children().Append(w->rail);
    wuxc::Viewbox fit;
    fit.StretchDirection(wuxc::StretchDirection::DownOnly);
    fit.VerticalAlignment(wux::VerticalAlignment::Center);
    fit.HorizontalAlignment(wux::HorizontalAlignment::Center);
    fit.Margin({6, 0, 6, 0});
    fit.Child(content);
    w->button = ui::impl::Plain<wuxc::Button>(w->clicks, LookOf(DarkOn(nullptr)), fit, 0);
    w->root.Children().Append(w->button);
    Widget* raw = w.get();
    w->entered = w->root.PointerEntered(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, true); });
    w->exited = w->root.PointerExited(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, false); });
    ui::OnClick(w->clicks, w->button, [raw] { TogglePanel(*raw); });
    w->wheeled = w->root.PointerWheelChanged(winrt::auto_revoke, [raw](auto&&, wux::Input::PointerRoutedEventArgs const& args) {
        args.Handled(true);
        int notches = Notches(raw->wheel, args.GetCurrentPoint(raw->root).Properties().MouseWheelDelta());
        if (notches) StepAll(notches * g_prefs.wheelStep);
    });
    return w;
}

void RemoveWidget(Widget& w) {
    if (w.root) TakeFromTray(w.root);
}

// For a widget going for good: its handlers first, then off the tray.
void DropWidget(Widget& w) {
    w.entered.revoke();
    w.exited.revoke();
    w.clicks.clear();
    w.wheeled.revoke();
    try {
        RemoveWidget(w);
    } catch (...) {
        Wh_Log(L"widget not taken off the tray: %08X", winrt::to_hresult());
    }
}

// Every taskbar gets one; ones whose tray was rebuilt go in again.
void PlaceWidgets() {
    auto taskbars = Taskbars();
    std::erase_if(g_widgets, [&](auto& w) {
        bool gone = std::ranges::find(taskbars, w->taskbar) == taskbars.end();
        if (gone) DropWidget(*w);
        return gone;
    });
    for (HWND hwnd : taskbars) {
        auto it = std::ranges::find_if(g_widgets, [&](auto& w) { return w->taskbar == hwnd; });
        auto parent = it != g_widgets.end() ? Parent((*it)->root) : nullptr;
        if (parent && (*it)->root.IsLoaded()) {
            // Fitted again when the taskbar turned between a row and a column.
            if (auto tray = parent.try_as<wuxc::Panel>(); tray && (!(*it)->fitted || IsColumn(tray) != (*it)->column)) {
                (*it)->fitted = FitToTray(**it, tray);
                PaintWidget(**it, true);
            }
            continue;
        }
        auto tray = TrayPanel(hwnd);
        if (!tray) continue;
        if (it == g_widgets.end()) {
            g_widgets.push_back(BuildWidget(hwnd));
            it = g_widgets.end() - 1;
        } else {
            RemoveWidget(**it);
        }
        // A widget of an earlier load of this mod would be a stranger now.
        for (uint32_t i = tray.Children().Size(); i-- > 0;)
            if (auto e = tray.Children().GetAt(i).try_as<wux::FrameworkElement>(); e && e.Name() == kWidgetName)
                TakeFromTray(e);
        InsertInTray(tray, InsertIndex(tray), (*it)->root);
        (*it)->fitted = FitToTray(**it, tray);
        PaintWidget(**it, true);
        Wh_Log(L"widget placed on %p", hwnd);
    }
}

// ============================================================================
// Levels to turn: a slider and its number
// ============================================================================

constexpr PCWSTR kGlyphMonitor = L"\uE7F4", kGlyphLaptop = L"\uE7F8", kGlyphLink = L"\uE71B", kGlyphPower = L"\uE7E8",
                 kGlyphSettings = L"\uE713", kGlyphMore = L"\uE712", kGlyphIdle = L"\uE708", kGlyphKeys = L"\uE765",
                 kGlyphView = L"\uE890", kGlyphHide = L"\uED1A", kGlyphSun = L"\uE706";

// Handlers of the open page's elements, revoked when the page is rebuilt or the window closes.
ui::Handlers g_keep;

// Drops the page's handlers once the event that asked for it has finished.
void ReleaseHandlers() {
    if (g_keep.empty()) return;
    auto old = std::make_shared<std::vector<std::shared_ptr<void>>>(std::move(g_keep));
    g_keep.clear();
    if (!g_thread.Post([old] { old->clear(); })) old->clear();
}

// A value from 0 to 100 that is dragged, turned with the wheel, moved with the arrows or typed. It has two parts, made
// by the functions below: the line and the number.
struct Slider {
    struct State {
        int value = 0, wheel = 0;
        bool typing = false;
        ui::LevelLine line;
        wuxc::Grid number{nullptr};
        wuxc::Button edit{nullptr};
        wuxc::TextBlock text{nullptr};
        wuxc::TextBox box{nullptr};
        std::function<void(int)> changed;
    };
    std::shared_ptr<State> s = std::make_shared<State>();

    bool Held() const { return s->line.s && s->line.s->held; }

    // While a number is typed the level goes on, and so does the box as long as the number in it
    // is still the level's: closing it then never brings an older level back.
    static void Show(State& s, int v, bool glide) {
        if (s.typing && v >= 0 && v != s.value && s.box.Text() == std::to_wstring(s.value)) {
            s.box.Text(std::to_wstring(v));
            s.box.SelectAll();
        }
        s.value = v;
        s.line.Show(std::clamp(v, 0, 100), glide);
        auto value = NumberWords(v);
        s.text.Text(value);
        s.edit.IsEnabled(v >= 0);
        wux::Automation::AutomationProperties::SetItemStatus(s.edit, value + (v >= 0 ? L"%" : L""));
    }
    // What the monitor has now. A line that is held stands where the pointer is, whatever else changes the monitor (a
    // hotkey, a scan): once it is let go RefreshMain comes here again.
    void Set(int v, bool glide) const {
        if (!Held()) Show(*s, v, glide);
    }
    // From the user: tells of it when it is another value.
    static void Turn(State& s, int v) {
        v = std::clamp(v, 0, 100);
        if (v == s.value) return;
        Show(s, v, false);
        s.changed(v);
    }
};

// The number and its sign, at the right end of its place. A press on it opens a box to type one into; Enter or leaving
// it takes that, Escape drops it.
wuxc::Grid NumberOf(const Slider& slider,
                    const bloom::Look& look,
                    const bloom::Tones& tones,
                    const std::wstring& name) {
    const auto& type = look.type.level;
    auto s = slider.s;
    wuxc::Grid host;
    s->number = host;
    host.VerticalAlignment(wux::VerticalAlignment::Center);
    host.Background(ui::Brush(0));
    wuxc::Border edge;  // shows that it can be typed into
    edge.Margin({-6, -4, -6, -4});
    edge.CornerRadius(ui::Round(look.corner.key));
    edge.BorderThickness({1, 1, 1, 1});
    edge.IsHitTestVisible(false);
    constexpr double kSignGap = 2;
    auto words = ui::HStack(kSignGap);
    words.HorizontalAlignment(wux::HorizontalAlignment::Right);
    s->text = ui::Figure(L"100", type);
    words.Children().Append(s->text);
    auto sign = ui::Unit(L"%", look.type.unit, type.size);
    words.Children().Append(sign);
    // Reserve the largest reading in the current font, including its percent sign.
    words.Measure({INFINITY, INFINITY});
    host.Width(std::ceil(words.DesiredSize().Width) + 2);
    host.Height(std::max<double>(type.size, std::ceil(words.DesiredSize().Height)));
    s->edit = ui::impl::Plain<wuxc::Button>(g_keep, look, words, look.corner.key);
    // Repage restores focus by name. Keep the number distinct from its slider.
    wux::Automation::AutomationProperties::SetName(s->edit, name + L" (%)");
    s->box = wuxc::TextBox();
    ui::BareTextBox(s->box, look, tones, type.size);
    wux::Automation::AutomationProperties::SetName(s->box, name + L" (%)");
    s->box.FontWeight({uint16_t(type.weight)});
    s->box.CharacterSpacing(s->text.CharacterSpacing());
    auto margin = s->text.Margin();
    margin.Right += sign.DesiredSize().Width + kSignGap;  // the sign stays beside what is typed
    s->box.Margin(margin);
    s->box.TextAlignment(wux::TextAlignment::Right);
    wux::Input::InputScope scope;
    wux::Input::InputScopeName number;
    number.NameValue(wux::Input::InputScopeNameValue::Number);
    scope.Names().Append(number);
    s->box.InputScope(scope);
    s->box.Visibility(wux::Visibility::Collapsed);
    host.Children().Append(edge);
    host.Children().Append(s->edit);
    host.Children().Append(s->box);

    auto lined = [edge, s, line = look.line, focus = look.text](bool on) {
        edge.BorderBrush(ui::Brush(s->typing ? focus : on ? line : 0));
    };
    ui::OnHover(g_keep, host, [s, lined] { lined(s->value >= 0); }, [s, lined] { lined(s->typing); });
    auto end = [s, lined](bool keep) {
        if (!s->typing) return;
        s->typing = false;
        std::wstring typed(s->box.Text());
        wchar_t* rest = nullptr;
        long v = wcstol(typed.c_str(), &rest, 10);
        s->box.Visibility(wux::Visibility::Collapsed);
        s->edit.IsTabStop(true);
        s->text.Opacity(1);
        lined(false);
        if (keep && rest != typed.c_str()) Slider::Turn(*s, int(std::clamp(v, 0L, 100L)));
    };
    ui::OnClick(g_keep, s->edit, [s, lined] {
        if (s->typing || s->value < 0) return;
        s->typing = true;
        s->edit.IsTabStop(false);
        s->box.Text(std::to_wstring(s->value));
        s->text.Opacity(0);
        s->box.Visibility(wux::Visibility::Visible);
        lined(true);
        s->box.Focus(wux::FocusState::Programmatic);
        s->box.SelectAll();
    });
    ui::Keep(g_keep, s->box.LostFocus(winrt::auto_revoke, [end](auto&&, auto&&) { end(true); }));
    ui::Keep(g_keep, s->box.KeyDown(winrt::auto_revoke, [s, end](auto&&, wux::Input::KeyRoutedEventArgs const& args) {
        auto key = args.Key();
        if (key == winrt::Windows::System::VirtualKey::Enter || key == winrt::Windows::System::VirtualKey::Escape) {
            args.Handled(true);
            end(key == winrt::Windows::System::VirtualKey::Enter);
            s->edit.Focus(wux::FocusState::Keyboard);
        }
    }));
    return host;
}

// The slider's line, `width` wide.
wuxc::Slider LineOf(const Slider& slider,
                    const bloom::Look& look,
                    const bloom::Tones& tones,
                    double width,
                    const std::wstring& name) {
    // through a weak one, as the line that calls it is the slider's own
    std::weak_ptr<Slider::State> state = slider.s;
    slider.s->line = ui::MakeLevelLine(g_keep, look, tones, width,
                                       {.name = name,
                                        .moved =
                                            [state](int v) {
                                                if (auto s = state.lock()) Slider::Turn(*s, v);
                                            },
                                        .settled = [] { RefreshMain(); }});
    return slider.s->line.root;
}

// The wheel anywhere over `area` turns the slider by 1 a notch.
void Wheel(const Slider& slider, const wuxc::Panel& area) {
    area.Background(ui::Brush(0));
    ui::Keep(g_keep, area.PointerWheelChanged(winrt::auto_revoke, [s = slider.s, area](auto&&, auto const& args) {
        args.Handled(true);
        int notches = Notches(s->wheel, args.GetCurrentPoint(area).Properties().MouseWheelDelta());
        if (notches && s->value >= 0) Slider::Turn(*s, s->value + notches);
    }));
}

// ============================================================================
// Hotkeys and the one-flyout rule, on a message-only window of the taskbar thread
// ============================================================================

// This window is the add-on's part of ui::FlyoutRule (its title and message, with a class of its
// own), and has a procedure of its own as the hotkeys come to it too.
constexpr PCWSTR kFlyoutClass = L"Bloom.Addon.brightness.Flyout";
constexpr int kKeyUp = 1, kKeyDown = 2;

HWND g_flyoutWnd;  // taskbar thread
bool g_keyBusy[2];  // registering failed: another program holds the combination
int g_recording;    // 0, or kKeyUp / kKeyDown while that field waits for a combination

void ClosePanel();

void RegisterKeys() {
    if (!g_flyoutWnd) return;
    UnregisterHotKey(g_flyoutWnd, kKeyUp);
    UnregisterHotKey(g_flyoutWnd, kKeyDown);
    g_keyBusy[0] = g_keyBusy[1] = false;
    if (g_recording) return;  // the combination being pressed must reach the field
    if (g_prefs.up.vk) g_keyBusy[0] = !RegisterHotKey(g_flyoutWnd, kKeyUp, g_prefs.up.mods, g_prefs.up.vk);
    if (g_prefs.down.vk) g_keyBusy[1] = !RegisterHotKey(g_flyoutWnd, kKeyDown, g_prefs.down.mods, g_prefs.down.vk);
    Wh_Log(L"hotkeys %x+%x %x+%x, in use elsewhere: %d %d", g_prefs.up.mods, g_prefs.up.vk, g_prefs.down.mods,
           g_prefs.down.vk, g_keyBusy[0], g_keyBusy[1]);
}

LRESULT CALLBACK FlyoutWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) try {
    if (msg == ui::FlyoutRule::CloseMessage()) {
        if (!g_unloading) ClosePanel();
        return 0;
    }
    if (msg == WM_HOTKEY) {
        if (!g_unloading && (wParam == kKeyUp || wParam == kKeyDown))
            StepAll(wParam == kKeyUp ? g_prefs.keyStep : -g_prefs.keyStep);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
} catch (...) {
    Wh_Log(L"flyout message %u failed: %08X", msg, winrt::to_hresult());
    return 0;
}

void CreateFlyoutWindow() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = FlyoutWndProc;
    wc.hInstance = ModuleInstance();
    wc.lpszClassName = kFlyoutClass;
    RegisterClassExW(&wc);
    g_flyoutWnd = CreateWindowExW(0, kFlyoutClass, ui::FlyoutRule::kTitle, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                  wc.hInstance, nullptr);
    if (!g_flyoutWnd) Wh_Log(L"flyout window not created: %u", GetLastError());
    RegisterKeys();
}

void DestroyFlyoutWindow() {
    if (g_flyoutWnd) {
        UnregisterHotKey(g_flyoutWnd, kKeyUp);
        UnregisterHotKey(g_flyoutWnd, kKeyDown);
        DestroyWindow(g_flyoutWnd);
        g_flyoutWnd = nullptr;
    }
    UnregisterClassW(kFlyoutClass, ModuleInstance());
}

std::wstring KeyName(UINT vk) {
    switch (vk) {
        case VK_UP: return L"↑";
        case VK_DOWN: return L"↓";
        case VK_LEFT: return L"←";
        case VK_RIGHT: return L"→";
    }
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LONG lparam = LONG(scan << 16);
    if (vk == VK_PRIOR || vk == VK_NEXT || vk == VK_END || vk == VK_HOME || vk == VK_INSERT || vk == VK_DELETE)
        lparam |= 1 << 24;
    wchar_t name[64];
    if (scan && GetKeyNameTextW(lparam, name, ARRAYSIZE(name)) > 0) return name;
    return Format(L"0x%02X", vk);
}

std::vector<std::wstring> KeyParts(const HotKey& k) {
    std::vector<std::wstring> parts;
    if (k.mods & MOD_CONTROL) parts.push_back(L"Ctrl");
    if (k.mods & MOD_ALT) parts.push_back(L"Alt");
    if (k.mods & MOD_SHIFT) parts.push_back(L"Shift");
    if (k.mods & MOD_WIN) parts.push_back(L"Win");
    parts.push_back(KeyName(k.vk));
    return parts;
}

// ============================================================================
// Dimming while idle
// ============================================================================

winrt::Windows::System::DispatcherQueueTimer g_idleTimer{nullptr};
bool g_dimmed = false;
DWORD g_dimInputAt = 0;  // GetLastInputInfo's time when the dim began
// The values to go back to, by monitor. One stays after the dim has ended until its monitor is
// read at that value: a monitor that takes no write when the input comes (its screen off, or
// just back on) is written again once it answers. They are in dim.json for as long, so a dim
// that a restart of Windows or of explorer cut short is undone at the next load.
std::map<std::wstring, int> g_dimFrom;
uint64_t g_backUntil = 0;  // GetTickCount64 until which monitors not back yet are read each second
bool g_backRead = false;   // a read was asked for and has not arrived
constexpr uint64_t kBackMs = 30000;
// The dim waits for a fresh read: a level set on the monitor's own buttons or by another program
// since the last read would otherwise be lost, the dim going back to the older one.
bool g_dimOnRead = false;
// A read that found nothing to dim is not asked for again half a minute later: while the
// last input stays the one it was for, the monitors are read again after kNoDimFirstMs and
// from then on every kNoDimLaterMs, which still finds a level raised meanwhile on a
// monitor's own buttons or by another program. Any other read that shows a monitor above
// the level, and preferences changed under us, end the wait (OnMonitors, PollPrefs).
bool g_noDim = false;
DWORD g_noDimInputAt = 0;   // GetLastInputInfo's time that read was for
uint64_t g_noDimUntil = 0;  // GetTickCount64 of the next read
constexpr uint64_t kNoDimFirstMs = 5 * 60000, kNoDimLaterMs = 15 * 60000;

bool DisplayRequired() {
    EXECUTION_STATE state = 0;
    return CallNtPowerInformation(SystemExecutionState, nullptr, 0, &state, sizeof(state)) == 0 &&
           (state & ES_DISPLAY_REQUIRED);
}

std::wstring DimPath() {
    return DataDir() + L"\\dim.json";
}

// dim.json holds g_dimFrom, and is not there when that is empty.
void SaveDim() {
    if (g_dimFrom.empty()) {
        DeleteFileW(DimPath().c_str());
        return;
    }
    wdj::JsonObject obj;
    for (auto& [id, value] : g_dimFrom) obj.SetNamedValue(id, wdj::JsonValue::CreateNumberValue(value));
    SHCreateDirectoryExW(nullptr, DataDir().c_str(), nullptr);
    if (!WriteText(DimPath(), std::wstring(obj.Stringify()))) Wh_Log(L"dim.json not written: %u", GetLastError());
}

// At the start: the values a dim left behind when the last run ended, to go back to now.
void LoadDim() {
    auto o = ParseObject(ReadText(DimPath()));
    if (!o) return;
    for (auto const& entry : *o) {
        if (entry.Value().ValueType() != wdj::JsonValueType::Number || g_dimFrom.size() >= kMaxMonitorPrefs) continue;
        double value = entry.Value().GetNumber();  // held to 0..100 before it becomes an int
        if (std::isnan(value)) continue;
        g_dimFrom[std::wstring(entry.Key())] = int(std::clamp(value, 0.0, 100.0));
    }
    Wh_Log(L"%d monitors left dimmed by the last run", int(g_dimFrom.size()));
    g_backUntil = GetTickCount64() + kBackMs;
    if (g_dimFrom.empty()) SaveDim();  // a file with nothing to go by
}

// Each second while dimmed or while monitors are on their way back, else every half minute
// while the dimming is on.
void SetIdleInterval() {
    if (!g_idleTimer) return;
    bool busy = !g_dimFrom.empty();
    if (busy || g_prefs.idleOn) {
        g_idleTimer.Interval(std::chrono::seconds(busy ? 1 : 30));
        g_idleTimer.Start();
    } else {
        g_idleTimer.Stop();
    }
}

// Back to the values from before the dim; a key or wheel that wakes it acts on those.
void Undim() {
    if (!g_dimmed) return;
    g_dimmed = false;
    g_backUntil = GetTickCount64() + kBackMs;
    for (auto& m : g_mons)
        if (auto it = g_dimFrom.find(m.id); it != g_dimFrom.end() && m.ok) SetValue(m, it->second);
}

// A value set by hand is the one a monitor on its way back from a dim goes to.
void FollowChange(const Mon& m) {
    if (auto it = g_dimFrom.find(m.id); it != g_dimFrom.end()) it->second = m.value;
}

// A read of the monitors arrived. Of those on their way back from a dim, one read at its value
// is back; one read at another value after the last write to it is written again.
void BackFromDim(uint64_t written) {
    g_backRead = false;
    if (g_dimmed || g_dimFrom.empty()) return;
    bool back = false;
    for (auto& m : g_mons) {
        auto it = g_dimFrom.find(m.id);
        if (it == g_dimFrom.end() || !m.ok || m.valueWrite > written) continue;
        if (m.hw == ToHw(m, it->second)) {
            g_dimFrom.erase(it);
            back = true;
        } else {
            SetValue(m, it->second);
        }
    }
    if (!back) return;
    SaveDim();
    SetIdleInterval();
}

bool IdleLongEnough(const LASTINPUTINFO& input) {
    return g_prefs.idleOn && GetTickCount() - input.dwTime >= DWORD(g_prefs.idleMinutes) * 60000 &&
           !DisplayRequired();
}

void IdleTick() {
    LASTINPUTINFO input{sizeof(input)};
    if (!GetLastInputInfo(&input)) return;
    if (g_dimmed) {
        if (input.dwTime == g_dimInputAt) return;
        Undim();
        PaintWidgets();
        RefreshMain();
        return;
    }
    if (!g_dimFrom.empty()) {
        if (GetTickCount64() < g_backUntil) {
            if (!std::exchange(g_backRead, true)) RequestScan();
            return;
        }
        Wh_Log(L"%d monitors not back from the dim", int(g_dimFrom.size()));
        g_dimFrom.clear();
        g_backRead = false;
        SaveDim();
        SetIdleInterval();
    }
    if (!IdleLongEnough(input)) return;
    // Read for this stretch away already, with nothing to dim: not again until it is due.
    if (g_noDim && input.dwTime == g_noDimInputAt && GetTickCount64() < g_noDimUntil) return;
    g_dimOnRead = true;
    RequestScan();
}

// A read, asked for by anyone, shows a monitor the dim would lower.
bool AnythingToDim() {
    return std::ranges::any_of(g_mons, [](auto& m) { return Shown(m) && m.value > g_prefs.idleLevel; });
}

// The read asked for by IdleTick arrived: dim from the levels the monitors have now.
void DimAfterRead() {
    if (!std::exchange(g_dimOnRead, false) || g_dimmed || !g_dimFrom.empty()) return;
    LASTINPUTINFO input{sizeof(input)};
    if (!GetLastInputInfo(&input) || !IdleLongEnough(input)) return;
    bool allOk = true;
    for (auto& m : g_mons) {
        if (!PrefOf(m.id).hidden && !m.ok) allOk = false;
        if (!Shown(m) || m.value <= g_prefs.idleLevel) continue;
        g_dimFrom[m.id] = m.value;
        Wh_Log(L"dim %s from %d", m.name.c_str(), m.value);
        SetValue(m, g_prefs.idleLevel);
    }
    if (g_dimFrom.empty()) {
        if (!allOk) {
            g_noDim = false;
            return;
        }
        // Nothing above the level. The first such read of a stretch away waits the shorter
        // time, each one after it the longer.
        bool again = g_noDim && g_noDimInputAt == input.dwTime;
        g_noDim = true;
        g_noDimInputAt = input.dwTime;
        g_noDimUntil = GetTickCount64() + (again ? kNoDimLaterMs : kNoDimFirstMs);
        return;
    }
    g_noDim = false;
    g_dimmed = true;
    g_dimInputAt = input.dwTime;
    Wh_Log(L"dimmed after %u s idle", (GetTickCount() - input.dwTime) / 1000);
    SaveDim();
    SetIdleInterval();
}

// ============================================================================
// The window: the monitors and the settings, as a flyout over the widget
// ============================================================================

enum class Page { kMain, kMonitor, kSettings, kConfirmOff };

struct PanelState {
    HWND taskbar = nullptr;
    bool dark = true;
    double room = INFINITY;  // the tallest the window may be on its monitor
    wuxc::Flyout flyout{nullptr};
    wuxc::Border bubble{nullptr}, headHost{nullptr}, pageHost{nullptr};
    Page page = Page::kMain;
    std::wstring moreId;  // the monitor whose contrast and power are shown
    std::map<std::wstring, Slider> sliders, contrasts;
    std::vector<std::wstring> listed;  // ids on the page, to tell when to rebuild it
    bool stale = false;                // the page is to be built again once a drag on it is over
    std::wstring offId;                // the monitor the confirm page turns off; empty = every screen
    // Revoked before Hide: Closed comes after it, by when an unload may have freed the handler.
    wuxc::Primitives::FlyoutBase::Opened_revoker opened;
    wuxc::Primitives::FlyoutBase::Closing_revoker closing;
    wuxc::Primitives::FlyoutBase::Closed_revoker closed;
    bloom::DewShade shade;  // the window's shadows, while the flyout is open
};
std::unique_ptr<PanelState> g_panel;

void CALLBACK ShadeMoved(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG, DWORD, DWORD) {
    if (object == OBJID_WINDOW && g_panel && window == g_panel->shade.popup) g_panel->shade.Follow();
}

uint64_t g_panelClosedAt = 0;

void ShowPage(Page page);

const Mon* Find(const std::wstring& id) {
    auto it = std::ranges::find_if(g_mons, [&](auto& m) { return m.id == id; });
    return it == g_mons.end() ? nullptr : &*it;
}

// Turning screens off asks first; `id` names one monitor, empty means every screen.
void ConfirmOff(const std::wstring& id) {
    if (!g_panel) return;
    g_panel->offId = id;
    ShowPage(Page::kConfirmOff);
}

// "은" or "는" after a name, by how its last letter is read.
PCWSTR Topic(const std::wstring& name) {
    if (name.empty()) return L"는";
    wchar_t last = name.back();
    if (last >= 0xAC00 && last <= 0xD7A3) return (last - 0xAC00) % 28 ? L"은" : L"는";
    if (wcschr(L"013678LMNRlmnr", last)) return L"은";
    return L"는";
}

std::vector<std::wstring> ListedIds() {
    std::vector<std::wstring> ids;
    for (auto& m : g_mons) ids.push_back(m.id + (m.ok ? L"+" : L"-") + (m.contrastOk ? L"c" : L"") +
                                         (PrefOf(m.id).hidden ? L"h" : L""));
    return ids;
}

// ---- the main page ----------------------------------------------------------------------

double InnerWidth(const bloom::Look& look) {
    return ui::Inner(look, look.size.window);
}

// The hotkeys as words, a line for each that is set.
std::wstring KeysTip() {
    std::wstring tip;
    for (auto [key, name] :
         {std::pair{&g_prefs.up, T(L"밝게", L"Brighter")}, {&g_prefs.down, T(L"어둡게", L"Dimmer")}}) {
        if (!key->vk) continue;
        if (!tip.empty()) tip += L"\n";
        tip += name;
        PCWSTR between = L"  ";
        for (auto& part : KeyParts(*key)) {
            tip += between + part;
            between = L"+";
        }
    }
    return tip;
}

// A level: its name, a key beside that where it has one, and its number, over its line.
wuxc::StackPanel RowOf(const Slider& slider,
                       const bloom::Look& look,
                       const bloom::Tones& tones,
                       const std::wstring& name,
                       const wux::FrameworkElement& key,
                       int value) {
    constexpr double kGap = 8, kKeyGap = 2;
    const double width = InnerWidth(look);
    auto number = NumberOf(slider, look, tones, name);
    auto title = ui::Text(name, look.type.row);
    ui::SetTip(look, title, name);
    auto lead = ui::Columns({-1, 0}, key ? kKeyGap : 0);
    lead.HorizontalAlignment(wux::HorizontalAlignment::Left);
    lead.Children().Append(title);
    if (key) lead.Children().Append(ui::InColumn(key, 1));
    auto top = ui::Columns({-1, 0}, kGap);
    top.MinHeight(look.size.iconButton);
    top.Children().Append(lead);
    top.Children().Append(ui::InColumn(number, 1));
    // The slider already has a full pointer target above and below the track.
    auto row = ui::VStack(0);
    row.Children().Append(top);
    row.Children().Append(LineOf(slider, look, tones, width, name));
    Wheel(slider, row);
    Slider::Show(*slider.s, value, false);
    return row;
}

// The way to what a monitor has besides its brightness.
wux::FrameworkElement MoreKey(const Mon& m, const bloom::Look& look, const bloom::Tones& tones) {
    return ui::IconButton(g_keep, look, tones, kGlyphMore, T(L"대비와 전원", L"Contrast & power"),
                          [id = m.id] {
                              if (!g_panel) return;
                              g_panel->moreId = id;
                              ShowPage(Page::kMonitor);
                          })
        .root;
}

// The monitors, one under another. A built-in panel has nothing besides its brightness.
wuxc::StackPanel LevelsOf(const std::vector<const Mon*>& shown, const bloom::Look& look, const bloom::Tones& tones) {
    auto rows = ui::VStack(look.size.apart);
    for (auto* m : shown) {
        Slider slider;
        slider.s->changed = [id = m->id](int v) { ChangeOne(id, v); };
        rows.Children().Append(
            RowOf(slider, look, tones, m->name, m->internal ? nullptr : MoreKey(*m, look, tones), m->value));
        if (auto keys = KeysTip(); !keys.empty()) ui::SetTip(look, slider.s->number, keys);
        g_panel->sliders[m->id] = slider;
    }
    return rows;
}

// The page of one monitor: its brightness, its contrast if that can be set, and its power.
wuxc::StackPanel BuildMonitor(const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    p.sliders.clear();
    p.contrasts.clear();
    p.listed = ListedIds();
    const Mon& m = *Find(p.moreId);
    auto levels = ui::VStack(look.size.apart);
    Slider brightness;
    brightness.s->changed = [id = m.id](int v) { ChangeOne(id, v); };
    levels.Children().Append(RowOf(brightness, look, tones, T(L"밝기", L"Brightness"), nullptr, m.value));
    p.sliders[m.id] = brightness;
    if (m.contrastOk) {
        Slider contrast;
        contrast.s->changed = [id = m.id](int v) { ChangeContrast(id, v); };
        levels.Children().Append(RowOf(contrast, look, tones, T(L"대비", L"Contrast"), nullptr, m.contrast));
        p.contrasts[m.id] = contrast;
    }
    auto off = ui::MakeButton(g_keep, look, tones, ui::Kind::kPlain, L"", T(L"끄기", L"Turn off"),
                              [id = m.id] { ConfirmOff(id); });
    auto power = ui::OptionRow(look, nullptr, T(L"이 모니터 끄기", L"Turn off this monitor"),
                               T(L"전원 버튼으로 다시 켭니다", L"Use the monitor's power button to turn it back on"),
                               {off.root});
    return ui::Groups(look, {{.content = levels}, {.content = ui::Rows(look, {power}), .rows = true}});
}

// In the monitors' place while there are none to show.
wux::FrameworkElement NoMonitors(const bloom::Look& look, bool silent) {
    auto stack = ui::VStack(12);
    stack.Padding({0, 16, 0, 16});
    stack.Children().Append(ui::Glyph(kGlyphMonitor, 28, look.faint));
    auto words = ui::Wrapped(
        !g_scanned ? T(L"모니터를 찾는 중…", L"Searching for monitors…")
        : silent   ? T(L"밝기를 바꿀 수 있는 모니터가 없습니다.", L"No monitors with adjustable brightness found.")
                   : T(L"보이게 둔 모니터가 없습니다. 설정에서 고릅니다.",
                       L"No monitors are set to visible. Choose monitors in Settings."),
        look.type.row.size, look.dim);
    words.TextAlignment(wux::TextAlignment::Center);
    words.HorizontalAlignment(wux::HorizontalAlignment::Center);
    stack.Children().Append(words);
    return stack;
}

// Monitors that do not answer: why, and a way to look again.
wux::FrameworkElement Notice(const bloom::Look& look,
                             const bloom::Tones& tones,
                             const std::vector<std::wstring>& silent) {
    std::wstring names;
    for (auto& n : silent) names += (names.empty() ? L"" : L", ") + n;
    auto stack = ui::VStack(12);
    stack.Children().Append(ui::Wrapped(
        g_korean ? Format(L"%s%s DDC/CI가 꺼져 있어 밝기를 바꿀 수 없습니다. 모니터 메뉴에서 켜십시오.", names.c_str(),
                          Topic(names))
                 : Format(L"%s: DDC/CI is off, so its brightness cannot be set. Turn it on in the monitor's menu.",
                          names.c_str()),
        look.type.note.size, look.dim));
    stack.Children().Append(ui::MakeButton(g_keep, look, tones, ui::Kind::kPlain, L"", T(L"다시 찾기", L"Rescan"), [] {
                                RequestScan();
                            }).root);
    return stack;
}

wuxc::Border KeyCap(const bloom::Look& look, const std::wstring& label) {
    auto cap = ui::Box(look.corner.key, look.cap);
    cap.Height(20);
    cap.MinWidth(22);
    cap.Padding({6, 0, 6, 0});
    auto words = ui::Text(label, 11.5, look.dim);
    words.TextTrimming(wux::TextTrimming::None);
    words.HorizontalAlignment(wux::HorizontalAlignment::Center);
    cap.Child(words);
    return cap;
}

// A line at the foot of the page: an icon, words, and what stands at the right.
wuxc::Grid FootRow(const bloom::Look& look, PCWSTR glyph, PCWSTR name, const wux::FrameworkElement& right) {
    return ui::OptionRow(look, ui::Glyph(glyph, look.size.icon, look.dim), name, L"", {right});
}

wuxc::StackPanel KeyCaps(const bloom::Look& look, const std::vector<std::wstring>& parts) {
    auto caps = ui::HStack(4);
    for (auto& part : parts) caps.Children().Append(KeyCap(look, part));
    return caps;
}

// The hotkeys: in one row while both have the same keys to hold and that fits, else in two.
std::vector<wuxc::Grid> KeyRows(const bloom::Look& look, double width) {
    // The icon and the name before the caps, in English too.
    const double name = look.size.icon + 2 * look.size.iconGap + 5.2 * look.type.row.size;
    auto &up = g_prefs.up, &down = g_prefs.down;
    std::vector<wuxc::Grid> rows;
    if (up.vk && down.vk && up.mods == down.mods) {
        auto parts = KeyParts(up);
        parts.push_back(KeyName(down.vk));
        auto caps = KeyCaps(look, parts);
        caps.Measure({INFINITY, INFINITY});
        if (caps.DesiredSize().Width <= width - name) {
            rows.push_back(FootRow(look, kGlyphKeys, T(L"단축키", L"Shortcuts"), caps));
            return rows;
        }
    }
    for (auto [key, name] : {std::pair{&up, T(L"밝게", L"Brighter")}, {&down, T(L"어둡게", L"Dimmer")}})
        if (key->vk) rows.push_back(FootRow(look, kGlyphKeys, name, KeyCaps(look, KeyParts(*key))));
    return rows;
}

// "5분 뒤 20 %"
std::wstring IdleWords() {
    return Format(T(L"%d분 뒤 %d %%", L"%d %% after %d min"), g_korean ? g_prefs.idleMinutes : g_prefs.idleLevel,
                  g_korean ? g_prefs.idleLevel : g_prefs.idleMinutes);
}

PCWSTR IdleName() {
    return T(L"유휴 시 어둡게", L"Dim when idle");
}

// Under the monitors: the hotkeys, and how the idle dimming is set while it is on. Null when neither is.
wux::FrameworkElement FootOf(const bloom::Look& look, double width) {
    auto rows = KeyRows(look, width);
    if (g_prefs.idleOn) {
        auto idle = FootRow(look, kGlyphIdle, IdleName(), ui::Text(IdleWords(), look.type.aside));
        idle.Background(ui::Brush(0));  // so the tooltip shows anywhere on the row
        ui::SetTip(look, idle, IdleName());
        rows.push_back(idle);
    }
    if (rows.empty()) return nullptr;
    return ui::Rows(look, {rows.begin(), rows.end()});
}

wuxc::StackPanel BuildMain(const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    p.sliders.clear();
    p.contrasts.clear();
    p.listed = ListedIds();
    std::vector<const Mon*> shown;
    std::vector<std::wstring> silent;
    for (auto& m : g_mons) {
        if (!m.ok)
            silent.push_back(m.name);
        else if (Shown(m))
            shown.push_back(&m);
    }
    std::vector<ui::Group> groups;
    if (shown.empty()) groups.push_back({.content = NoMonitors(look, !silent.empty())});
    if (!shown.empty()) groups.push_back({.content = LevelsOf(shown, look, tones)});
    if (!silent.empty()) groups.push_back({.content = Notice(look, tones, silent)});
    if (auto foot = FootOf(look, InnerWidth(look))) groups.push_back({.content = foot, .rows = true});
    return ui::Groups(look, groups);
}

// Whether the page shows levels.
bool OnLevels() {
    return g_panel && (g_panel->page == Page::kMain || g_panel->page == Page::kMonitor);
}

// Whether the pointer holds a level of a monitor that is still there to show.
bool Dragging() {
    if (!OnLevels()) return false;
    auto held = [](const std::map<std::wstring, Slider>& sliders, const Mon& m) {
        auto it = sliders.find(m.id);
        return it != sliders.end() && it->second.Held();
    };
    return std::ranges::any_of(g_mons, [&](auto& m) {
        return Shown(m) && (held(g_panel->sliders, m) || (m.contrastOk && held(g_panel->contrasts, m)));
    });
}

// Builds the open page again, as something it was built from has changed. That would take a level
// being dragged from the pointer that holds it, so until that lets go the page stays, and this is
// false.
bool RebuildPage() {
    if (!g_panel) return false;
    if (Dragging()) {
        g_panel->stale = true;
        return false;
    }
    ShowPage(g_panel->page);
    return true;
}

// New numbers into the open page; a changed list rebuilds it. `glide`: the lines go to them, as they come from
// elsewhere; not while the pointer holds one that others go along with.
void RefreshMain(bool glide) {
    if (!OnLevels()) return;
    auto& p = *g_panel;
    if ((p.stale || p.listed != ListedIds()) && RebuildPage()) return;
    glide = glide && !Dragging();
    for (auto& m : g_mons) {
        if (auto it = p.sliders.find(m.id); it != p.sliders.end()) it->second.Set(m.value, glide);
        if (auto it = p.contrasts.find(m.id); it != p.contrasts.end()) it->second.Set(m.contrast, glide);
    }
}

// ---- the settings page ------------------------------------------------------------------

// A hotkey field: its key caps; pressed, it waits for the next combination.
wuxc::UserControl HotKeyField(const bloom::Look& look, int which) {
    const double kHeight = look.size.button;
    HotKey key = which == kKeyUp ? g_prefs.up : g_prefs.down;
    bool recording = g_recording == which;
    wuxc::UserControl field;
    double corner = bloom::Corner(look, float(kHeight));
    field.IsTabStop(true);
    ui::FocusRing(field, look, corner);
    wux::Automation::AutomationProperties::SetName(field,
                                                   which == kKeyUp ? T(L"밝게", L"Brighter") : T(L"어둡게", L"Dimmer"));
    auto box = ui::MakePlate(look.field, corner, -36, kHeight).root;
    uint32_t line = bloom::Faded(look.text, 0.25);
    wuxc::Border edge;
    edge.CornerRadius(ui::Round(corner));
    edge.BorderThickness({1, 1, 1, 1});
    edge.BorderBrush(ui::Brush(recording ? look.text : 0));
    edge.IsHitTestVisible(false);
    box.Children().Append(edge);
    auto row = ui::HStack(4);
    row.VerticalAlignment(wux::VerticalAlignment::Center);
    bool words = recording || !key.vk;
    row.Margin({words ? 12.0 : 5.0, 0, words ? 12.0 : 5.0, 0});
    if (recording) {
        row.Children().Append(ui::Text(T(L"키를 누르십시오", L"Press keys"), look.type.key));
    } else if (key.vk) {
        for (auto& part : KeyParts(key)) row.Children().Append(KeyCap(look, part));
    } else {
        row.Children().Append(ui::Text(T(L"없음", L"None"), look.type.note));
    }
    box.Children().Append(row);
    field.Content(box);
    if (!recording)
        ui::OnHover(
            g_keep, box, [edge, line] { edge.BorderBrush(ui::Brush(line)); },
            [edge] { edge.BorderBrush(ui::Brush(0)); });
    auto press = [which] {
        if (!g_panel) return;  // posted by a key, and the window went first: nothing would end the recording
        g_recording = g_recording == which ? 0 : which;
        RegisterKeys();
        ShowPage(Page::kSettings);
    };
    ui::OnClick(g_keep, box, press);
    if (!recording)
        ui::Keep(g_keep, field.KeyDown(winrt::auto_revoke, [press](auto&&, wux::Input::KeyRoutedEventArgs const& args) {
            using winrt::Windows::System::VirtualKey;
            if (args.Key() != VirtualKey::Enter && args.Key() != VirtualKey::Space) return;
            args.Handled(true);
            g_thread.Post(press);  // once the key is through, or it would be the first one the field takes
        }));
    if (recording) {
        ui::Keep(g_keep, field.Loaded(winrt::auto_revoke,
                                      [field](auto&&, auto&&) { field.Focus(wux::FocusState::Programmatic); }));
        ui::Keep(g_keep, field.LostFocus(winrt::auto_revoke, [](auto&&, auto&&) {
            if (!g_recording) return;
            g_recording = 0;
            RegisterKeys();
            g_thread.Post([] {
                if (g_panel && g_panel->page == Page::kSettings) ShowPage(Page::kSettings);
            });
        }));
        ui::Keep(g_keep, field.PreviewKeyDown(winrt::auto_revoke, [which](auto&&,
                                                                          wux::Input::KeyRoutedEventArgs const& args) {
            args.Handled(true);
            UINT vk = UINT(args.Key());
            if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT || vk == VK_LWIN || vk == VK_RWIN ||
                vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LMENU || vk == VK_RMENU || vk == VK_LSHIFT ||
                vk == VK_RSHIFT)
                return;  // wait for the key that completes it
            UINT mods = 0;
            if (GetKeyState(VK_CONTROL) < 0) mods |= MOD_CONTROL;
            if (GetKeyState(VK_MENU) < 0) mods |= MOD_ALT;
            if (GetKeyState(VK_SHIFT) < 0) mods |= MOD_SHIFT;
            if (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) mods |= MOD_WIN;
            bool function = vk >= VK_F1 && vk <= VK_F24;
            HotKey& target = which == kKeyUp ? g_prefs.up : g_prefs.down;
            if (vk == VK_ESCAPE && !mods) {
                // keep the old one
            } else if ((vk == VK_BACK || vk == VK_DELETE) && !mods) {
                target = {};
                SavePrefs();
            } else if (mods || function) {
                target = {mods, vk};
                SavePrefs();
            } else {
                return;  // a plain key alone would take that key from every program
            }
            g_recording = 0;
            RegisterKeys();
            g_thread.Post([] {
                if (g_panel && g_panel->page == Page::kSettings) ShowPage(Page::kSettings);
            });
        }));
    }
    return field;
}

void PrefsChanged() {
    SavePrefs();
    for (auto& m : g_mons) m.value = FromHw(m, m.hw);
    PaintWidgets(true);
}

wuxc::StackPanel BuildSettings(const bloom::Look& look, const bloom::Tones& tones) {
    std::vector<ui::Group> groups;
    auto section = [&](PCWSTR title, const std::vector<wux::FrameworkElement>& rows) {
        groups.push_back({.content = ui::Rows(look, rows), .title = title, .rows = true});
    };
    auto row = [&](PCWSTR title, PCWSTR sub, const std::vector<wux::FrameworkElement>& right) {
        return ui::OptionRow(look, nullptr, title, sub, right);
    };
    auto field = [&](const std::wstring& name, int value, int lo, int hi, PCWSTR unit, std::function<void(int)> changed,
                     double width = 0) {
        auto control = ui::MakeNumberField(
            g_keep, look, tones,
            {.value = value, .lo = lo, .hi = hi, .unit = unit, .width = width, .changed = std::move(changed)});
        wux::Automation::AutomationProperties::SetName(control.box, name);
        return control.root;
    };

    auto number =
        ui::MakeSegment(g_keep, look, {T(L"첫 모니터", L"First monitor"), T(L"평균", L"Average")}, g_prefs.pillNumber,
                        [](int i) {
                            g_prefs.pillNumber = i;
                            PrefsChanged();
                        },
                        {.pad = 12});
    PCWSTR wheelStep = T(L"휠 한 칸", L"Wheel step");
    auto wheel = field(wheelStep, g_prefs.wheelStep, 1, 25, L"%", [](int v) {
        g_prefs.wheelStep = v;
        SavePrefs();
    });
    section(T(L"작업표시줄", L"Taskbar"),
            {row(T(L"알약 숫자", L"Pill number"), L"", {number.root}), row(wheelStep, L"", {wheel})});

    if (!g_mons.empty()) {
        std::vector<wux::FrameworkElement> rows;
        for (auto& m : g_mons) {
            std::wstring id = m.id;
            MonPref mp = PrefOf(id);
            constexpr double kField = 46;
            auto range = ui::HStack(4);
            range.Children().Append(field(
                m.name + L" 0%", mp.lo, 0, 99, L"",
                [id](int v) {
                    auto& e = EditPref(id);
                    e.lo = v;
                    e.hi = std::max(e.hi, v + 1);
                    PrefsChanged();
                },
                kField));
            range.Children().Append(ui::Text(L"–", 12, look.faint));
            range.Children().Append(field(
                m.name + L" 100%", mp.hi, 1, 100, L"",
                [id](int v) {
                    auto& e = EditPref(id);
                    e.hi = v;
                    e.lo = std::min(e.lo, v - 1);
                    PrefsChanged();
                },
                kField));
            auto eye = ui::IconButton(
                g_keep, look, tones, mp.hidden ? kGlyphHide : kGlyphView,
                mp.hidden ? T(L"창에 보이기", L"Show in window") : T(L"창에서 숨기기", L"Hide from window"), [id] {
                    auto& e = EditPref(id);
                    e.hidden = !e.hidden;
                    PrefsChanged();
                    ShowPage(Page::kSettings);
                });
            eye.root.Margin({-4, 0, -ui::PastIcon(look), 0});
            auto lead = ui::Glyph(m.internal ? kGlyphLaptop : kGlyphMonitor, look.size.icon, look.dim);
            auto line =
                ui::OptionRow(look, lead, m.name, m.ok ? L"" : T(L"DDC/CI 꺼짐", L"DDC/CI off"), {range, eye.root});
            ui::SetTip(look, line, m.name);  // a long one is cut
            if (mp.hidden) line.Opacity(0.6);
            rows.push_back(line);
        }
        section(T(L"범위 맞추기", L"Brightness range"), rows);
    }

    auto keyRow = [&](int which, PCWSTR title) {
        bool busy = g_keyBusy[which - 1];
        return row(title, busy ? T(L"다른 프로그램이 사용 중", L"Used by another app") : L"",
                   {HotKeyField(look, which)});
    };
    PCWSTR keyStep = T(L"한 번에", L"Step size");
    auto step = field(keyStep, g_prefs.keyStep, 1, 50, L"%", [](int v) {
        g_prefs.keyStep = v;
        SavePrefs();
    });
    section(T(L"단축키", L"Shortcuts"), {keyRow(kKeyUp, T(L"밝게", L"Brighter")),
                                         keyRow(kKeyDown, T(L"어둡게", L"Dimmer")), row(keyStep, L"", {step})});

    auto idle = ui::Switch(
        g_keep, look, tones, g_prefs.idleOn,
        [](bool on) {
            g_prefs.idleOn = on;
            SavePrefs();
            SetIdleInterval();
        },
        IdleName());
    PCWSTR waitTime = T(L"기다리는 시간", L"Wait time"), dimTo = T(L"어둡게 할 밝기", L"Dimmed brightness");
    auto minutes = field(waitTime, g_prefs.idleMinutes, 1, 120, T(L"분", L"min"), [](int v) {
        g_prefs.idleMinutes = v;
        SavePrefs();
    });
    auto level = field(dimTo, g_prefs.idleLevel, 0, 100, L"%", [](int v) {
        g_prefs.idleLevel = v;
        SavePrefs();
    });
    section(IdleName(),
            {row(T(L"쓰기", L"Enable"),
                 T(L"입력이 오면 원래 밝기로 돌아갑니다", L"Restores original brightness on input"), {idle}),
             row(waitTime, L"", {minutes}), row(dimTo, L"", {level}),
             row(L"",
                 T(L"동영상처럼 화면을 켜 두는 프로그램이 있으면 어둡게 하지 않습니다.",
                   L"Does not dim while an app like a video player is keeping the screen awake."),
                 {})});
    return ui::Groups(look, groups);
}

// ---- before a screen goes dark ----------------------------------------------------------

// Back from a page to the one that led there.
void LeavePage() {
    if (!g_panel) return;
    if (g_recording) {
        g_recording = 0;
        RegisterKeys();
    }
    ShowPage(g_panel->page == Page::kConfirmOff && !g_panel->offId.empty() ? Page::kMonitor : Page::kMain);
}

// Screens go dark at once, so both power buttons ask first.
wuxc::StackPanel BuildConfirmOff(const bloom::Look& look, const bloom::Tones& tones) {
    std::wstring id = g_panel->offId, name;
    for (auto& m : g_mons)
        if (m.id == id) name = m.name;
    auto page = ui::VStack(16);
    auto ask = ui::VStack(6);
    ask.Children().Append(ui::Text(T(L"정말 끌까요?", L"Turn off now?"), look.type.name));
    ask.Children().Append(ui::Wrapped(
        id.empty() ? std::wstring(T(L"모든 모니터 화면을 끕니다. 마우스나 키보드를 쓰면 다시 켜집니다.",
                                    L"Turns off all monitor screens. Move the mouse or press a key to wake them."))
        : g_korean ? Format(L"%s 화면을 끕니다. 모니터의 전원 버튼으로 다시 켭니다.", name.c_str())
                   : Format(L"Turns off %s. Use the monitor's power button to turn it back on.", name.c_str()),
        look.type.note.size, look.dim));
    page.Children().Append(ask);
    auto buttons = ui::HStack(8);
    buttons.HorizontalAlignment(wux::HorizontalAlignment::Right);
    auto button = [&](ui::Kind kind, PCWSTR label, std::function<void()> action) {
        buttons.Children().Append(
            ui::MakeButton(g_keep, look, tones, kind, L"", label, std::move(action), look.size.main).root);
    };
    button(ui::Kind::kPlain, T(L"취소", L"Cancel"), [] { LeavePage(); });
    button(ui::Kind::kMain, T(L"끄기", L"Turn off"), [id] {
        if (!id.empty()) {
            QueueWrite(id, What::kPower, 0);
            ShowPage(Page::kMain);
            return;
        }
        ClosePanel();
#ifdef BLOOM_WIDGET
        if (HWND w = g_workerWnd) {
            bloom::widget::screenOffRequested = true;
            if (!PostMessageW(w, kMsgScreenOff, 0, 0)) bloom::widget::screenOffRequested = false;
        }
#else
        if (HWND w = g_workerWnd) PostMessageW(w, kMsgScreenOff, 0, 0);
#endif
    });
    page.Children().Append(buttons);
    return ui::Groups(look, {{.content = page}});
}

// ---- the head and the frame -------------------------------------------------------------

// The title with 모두 함께, 화면 끄기 and 설정, or a way back and the page's name.
wux::UIElement BuildHead(const bloom::Look& look, const bloom::Tones& tones, Page page) {
    if (page == Page::kMain) {
        auto icon = ui::Glyph(kGlyphSun, look.size.headIcon, look.text);
        auto link = ui::ToggleKey(g_keep, look, kGlyphLink, T(L"모두 함께", L"Link all"), g_prefs.link, [](bool on) {
            g_prefs.link = on;
            SavePrefs();
        });
        auto off = ui::IconButton(g_keep, look, tones, kGlyphPower, T(L"화면 끄기", L"Turn Off Display"),
                                  [] { ConfirmOff(L""); });
        auto settings = ui::IconButton(g_keep, look, tones, kGlyphSettings, T(L"설정", L"Settings"),
                                       [] { ShowPage(Page::kSettings); });
        return ui::Head(look, ui::Seat(look, icon), T(L"모니터 밝기", L"Brightness"),
                        {ui::HeadButtons(look, {link, off.root, settings.root})});
    }
    auto back = ui::BackButton(g_keep, look, tones, T(L"뒤로", L"Back"), [] { LeavePage(); });
    const Mon* m = Find(page == Page::kMonitor ? g_panel->moreId : g_panel->offId);
    return ui::Head(look, back,
                    page == Page::kSettings       ? T(L"밝기 설정", L"Brightness Settings")
                    : page == Page::kMonitor && m ? m->name
                    : g_panel->offId.empty()      ? T(L"화면 끄기", L"Turn Off Display")
                                                  : T(L"이 모니터 끄기", L"Turn off this monitor"),
                    {});
}

void ShowPage(Page page) {
    if (!g_panel) return;
    auto& p = *g_panel;
    const bloom::Look& look = LookOf(p.dark);
    const bloom::Tones& tones = g_tones[p.dark];
    constexpr double kSettingsRoom = 520;
    // a monitor may have gone while its page was open
    const Mon* more = Find(p.moreId);
    if (page == Page::kMonitor && !(more && more->ok)) page = Page::kMain;
    p.page = page;
    p.stale = false;
    double room = ui::PageRoom(look, p.room);
    if (page == Page::kSettings) room = std::min(room, kSettingsRoom);
    ui::Repage(p.bubble, [&] {
        ReleaseHandlers();
        auto content = page == Page::kMain       ? BuildMain(look, tones)
                       : page == Page::kMonitor  ? BuildMonitor(look, tones)
                       : page == Page::kSettings ? BuildSettings(look, tones)
                                                 : BuildConfirmOff(look, tones);
        p.headHost.Child(BuildHead(look, tones, page));
        p.pageHost.Child(ui::FitRoom(look, content, InnerWidth(look), room));
        p.bubble.Width(ui::BubbleWidth(look.size.window));
        ui::FitBubble(look, g_look.glass, p.bubble);
    });
}

// The window for the state in g_panel, with its first page. It is the flyout's content.
void BuildPanel(Page page) {
    auto& p = *g_panel;
    auto frame = ui::VStack(0);
    p.headHost = wuxc::Border();
    p.pageHost = wuxc::Border();
    frame.Children().Append(p.headHost);
    frame.Children().Append(p.pageHost);
    const bloom::Look& look = LookOf(p.dark);
    p.bubble = ui::Bubble(look, g_look.glass, look.size.window, frame);
    ShowPage(page);
}

void ClosePanel() {
    if (g_recording) {
        g_recording = 0;
        RegisterKeys();
    }
    if (!g_panel) return;
    auto panel = std::move(g_panel);
    g_panelClosedAt = GetTickCount64();
    HoldTaskbar(nullptr);
    ReleaseHandlers();
    panel->opened.revoke();
    panel->closing.revoke();
    panel->closed.revoke();
    panel->shade.Drop();
    try {
        if (panel->flyout) panel->flyout.Hide();
    } catch (...) {
    }
}

// The tray level follows the accent even while the window is closed.
void RefreshAccentLook() {
    if (!RefreshAccent()) return;
    PaintWidgets(true);
    if (!g_recording) RebuildPage();
}

// With the theme "system" the widgets and an open window go with Windows' theme as it changes. A
// window in use by a drag or by a hotkey being pressed waits for a later look.
void FollowTheme() {
    PaintWidgets();
    if (!g_panel || g_recording || Dragging()) return;
    auto& p = *g_panel;
    auto w = std::ranges::find_if(g_widgets, [&](auto& w) { return w->taskbar == p.taskbar; });
    if (w == g_widgets.end() || DarkOn((*w)->root) == p.dark) return;
    p.dark = !p.dark;
    // The bubble stays, as the flyout shows it and the shadows go by it: it takes what is in a new one.
    auto shown = p.bubble;
    BuildPanel(p.page);
    auto fresh = std::exchange(p.bubble, shown);
    auto glass = fresh.Child();
    fresh.Child(nullptr);
    shown.Child(glass);
    shown.RequestedTheme(fresh.RequestedTheme());
    shown.Width(fresh.Width());
    p.shade.ink = ui::ShadowInk(LookOf(p.dark));
    p.shade.drawn = {};  // the tick's Follow lays them again
}

void TogglePanel(Widget& w) {
    if (g_panel) {
        ClosePanel();
        return;
    }
    if (GetTickCount64() - g_panelClosedAt < 300) return;  // the press that just closed it
    RefreshAccentLook();
    ui::FlyoutRule{.window = g_flyoutWnd}.CloseOthers();
    HoldTaskbar(w.taskbar);
    g_panel = std::make_unique<PanelState>();
    auto& p = *g_panel;
    p.taskbar = w.taskbar;
    p.dark = DarkOn(w.root);
    auto bar = LookAtTaskbar(w.taskbar);
    p.room = ui::FlyoutRoom(w.root, bar.monitor, bar.work, bar.bar, TaskbarSide(bar) != 0);
    BuildPanel(Page::kMain);
    p.flyout = ui::BareFlyout(p.bubble);
    p.opened = p.flyout.Opened(winrt::auto_revoke, [](auto&&, auto&&) {
        ui::AllowHostBackdrop();
        if (!g_panel) return;
        const bloom::Look& look = LookOf(g_panel->dark);
        g_panel->shade.Show(g_panel->bubble, g_panel->taskbar, ui::ShadowInk(look), ShadeMoved, g_thread.Queue(),
                            ui::ShadowForm(look));
    });
    // The shadows go as the window starts to: Closed comes only once it has faded out.
    p.closing = p.flyout.Closing(winrt::auto_revoke, [](wf::IInspectable const& sender, auto&&) {
        if (g_panel && g_panel->flyout == sender.try_as<wuxc::Flyout>()) g_panel->shade.Drop();
    });
    p.closed = p.flyout.Closed(winrt::auto_revoke, [](wf::IInspectable const& sender, auto&&) {
        if (g_panel && g_panel->flyout == sender.try_as<wuxc::Flyout>()) {
            g_panel.reset();
            g_panelClosedAt = GetTickCount64();
            HoldTaskbar(nullptr);
            if (g_recording) {
                g_recording = 0;
                RegisterKeys();
            }
            ReleaseHandlers();
        }
    });
    const bloom::Look& look = LookOf(p.dark);
    ShowFlyout(w, p.flyout, ui::BubbleWidth(look.size.window));
    // The list and the numbers as the monitors have them now.
    if (!g_scanned || GetTickCount64() - g_scannedAt >= kFreshScanMs) RequestScan();
}

// ============================================================================
// Monitors arriving from the worker; the tick that keeps the widget in place
// ============================================================================

void PollPrefs();

void OnMonitors(std::vector<MonView> list, uint64_t written) {
    std::vector<Mon> next;
    for (auto& v : list) {
        Mon m;
        m.id = v.id;
        m.name = v.name;
        m.internal = v.internal;
        m.ok = v.ok;
        m.contrastOk = v.contrastOk;
        m.hw = v.hw;
        m.contrast = v.contrast;
        auto old = std::ranges::find_if(g_mons, [&](auto& o) { return o.id == v.id; });
        // A change the monitor had not been given when the scan began is newer than what was read.
        if (old != g_mons.end() && old->valueWrite > written) {
            m.hw = old->hw;
            m.valueWrite = old->valueWrite;
        }
        if (old != g_mons.end() && old->contrastWrite > written) {
            m.contrast = old->contrast;
            m.contrastWrite = old->contrastWrite;
        }
        m.value = FromHw(m, m.hw);
        next.push_back(std::move(m));
    }
    g_mons = std::move(next);
    g_scanned = true;
    g_scannedAt = GetTickCount64();
    // Bloom's page lists the ranges by name: record every present monitor once. prefs.json is
    // written whole, so what Bloom's page put there and the watch has not read yet is read
    // first, or this write would put the older values back. Should PollPrefs's redraw fail,
    // the rest below (the way back from a dim) still runs.
    try {
        PollPrefs();
    } catch (...) {
        Wh_Log(L"prefs.json reread failed: %08X", winrt::to_hresult());
    }
    // Not while the file is there but was not read: what is in memory would go over settings not
    // read yet. A scan after it was read records the names.
    if (g_prefsRead || IsMissing(PrefsPath())) {
        bool named = false;
        for (auto& m : g_mons) {
            auto it = g_prefs.monitors.find(m.id);
            if (it != g_prefs.monitors.end() && it->second.name == m.name) continue;
            EditPref(m.id).name = m.name;
            named = true;
        }
        if (named) SavePrefs();
    }
    Wh_Log(L"%d monitors", int(g_mons.size()));
    BackFromDim(written);
    if (g_noDim && AnythingToDim()) g_noDim = false;  // a monitor came, or was turned up
    DimAfterRead();
    PaintWidgets(true);
    RefreshMain(true);
}

winrt::Windows::System::DispatcherQueueTimer g_timer{nullptr};
winrt::Windows::System::DispatcherQueueTimer::Tick_revoker g_timerTick, g_idleTick;

// The widget uses the theme's ink, not the accent. TogglePanel reads the latter before opening.
void Tick() {
    if (g_unloading) return;
    bloom::tray::CheckPrefs(PollPrefs);
    RefreshAccentLook();
    PlaceWidgets();
    FollowTheme();
    if (g_panel) g_panel->shade.Follow();
}

// prefs.json changed under us (Bloom's settings page): load it and redo what depends on it.
void PollPrefs() {
    FILETIME stamp;
    if (g_unloading || !PrefsStamp(stamp) || CompareFileTime(&stamp, &g_prefsStamp) == 0) return;
    Wh_Log(L"prefs.json changed; read again");
    if (!LoadPrefs()) return;  // nothing new in memory: nothing to redo
    for (auto& m : g_mons) m.value = FromHw(m, m.hw);
    g_noDim = false;  // the level, the ranges or what is shown may differ now
    if (!g_recording) RegisterKeys();
    SetIdleInterval();
    PaintWidgets(true);
    if (!g_recording) RebuildPage();
}

void Start() {
    if (!g_thread.Take()) {
        Wh_Log(L"no dispatcher queue on the taskbar thread");
        return;
    }
    auto queue = g_thread.Queue();
    LoadPrefs();
    LoadDim();
    g_look = ReadLook();
    MixTones();
    RefreshAccent();
    CreateFlyoutWindow();
    PlaceWidgets();
    g_timer = queue.CreateTimer();
    g_timer.Interval(std::chrono::seconds(5));
    g_timerTick = g_timer.Tick(winrt::auto_revoke, [](auto&&, auto&&) { Tick(); });
    g_timer.Start();
    g_idleTimer = queue.CreateTimer();
    g_idleTick = g_idleTimer.Tick(winrt::auto_revoke, [](auto&&, auto&&) {
        if (!g_unloading) IdleTick();
    });
    SetIdleInterval();
}

void Stop() {
    for (auto* tick : {&g_timerTick, &g_idleTick}) tick->revoke();
    for (auto* timer : {&g_timer, &g_idleTimer}) {
        if (*timer) {
            timer->Stop();
            *timer = nullptr;
        }
    }
    ClosePanel();
    for (auto& w : g_widgets) DropWidget(*w);
    g_widgets.clear();
    DestroyFlyoutWindow();
}

}  // namespace

#ifndef BLOOM_WIDGET
BOOL Wh_ModInit() {
    Wh_Log(L">");
    if (!HookTaskbarDll()) {
        Wh_Log(L"taskbar symbols missing");
        return FALSE;
    }
    return TRUE;
}

void Wh_ModAfterInit() {
    Wh_Log(L">");
    bloom::tray::StartOn<Start>(PrimaryTaskbar());
    StartWorker();
}

void Wh_ModBeforeUninit() {
    Wh_Log(L">");
    // Monitors dimmed while idle go back to their levels before anything stops: no load may
    // follow, and one that does only finishes from dim.json what did not get through here. The
    // writes run before g_unloading is set, which makes the worker skip them; a monitor slow on
    // DDC/CI gets a bounded wait. The taskbar thread is asked by its queue, which it has also while
    // Explorer makes its taskbar anew and there is no window to send to.
    struct Back {
        winrt::handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        std::atomic<bool> wasDimmed = false;
    };
    auto back = std::make_shared<Back>();
    if (back->done && g_thread.Post([back] {
            back->wasDimmed = g_dimmed;
            Undim();
            SetEvent(back->done.get());
        }))
        WaitForSingleObject(back->done.get(), 2000);
    if (back->wasDimmed) {
        HWND worker = g_workerWnd;
        DWORD_PTR result = 0;
        if (!worker || !SendMessageTimeoutW(worker, kMsgWrite, 0, 0, SMTO_NORMAL | SMTO_ABORTIFHUNG, 2500, &result))
            Wh_Log(L"dimmed monitors not restored before unloading");
    }
    g_unloading = true;
    g_thread.Finish(Stop);
}

void Wh_ModUninit() {
    Wh_Log(L">");
    StopWorker();
    g_thread.Drain(3000);
}

void Bloom_PrefsChanged() {
    bloom::tray::PostPrefs(g_thread, PollPrefs);
}
#endif

BOOL Wh_ModSettingsChanged(BOOL* bReload) {
    *bReload = FALSE;
    Appearance look = ReadLook();
    g_thread.Post([look] {
        bool restyled = look.style != g_look.style || look.glass != g_look.glass;
        g_look = look;
        if (restyled) MixTones();
        PaintWidgets(true);
        ClosePanel();  // the window opens again in the new look
    });
    return TRUE;
}
