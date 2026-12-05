// ==WindhawkMod==
// @id              brightness
// @name            Monitor Brightness
// @description     Monitor brightness next to the taskbar clock: per-monitor sliders, hotkeys, dimming when idle
// @version         0.3.0
// @author          Hyeon
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lcomctl32 -ldwmapi -ldwrite -ldxva2 -lgdi32 -lole32 -loleaut32 -lpowrprof -lruntimeobject -lshell32 -lshlwapi -luuid -lwbemuuid
// ==/WindhawkMod==

// SPDX-License-Identifier: GPL-3.0-only
// Source code is published under The GNU General Public License v3.0.
// Third-party sources and licenses: THIRD_PARTY.md in the repository root.

// ==WindhawkModReadme==
/*
# Monitor Brightness

A monitor next to the taskbar clock shows the brightness. The wheel over it changes
every monitor at once; clicking it opens a window with a slider per monitor, contrast
and power for monitors that speak DDC/CI, and the settings: the range each monitor's
0 to 100 maps to, hotkeys, and dimming while the computer is idle.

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
    $description: 위젯과 창의 라이트·다크. Bloom 애드온으로 쓰면 Bloom의 테마를 따릅니다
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
    - dew: 이슬
  $name: 모양
*/
// ==/WindhawkModSettings==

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
#include <set>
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

#include <windhawk_utils.h>

#include "bloom_accent.h"

namespace wf = winrt::Windows::Foundation;
namespace wdj = winrt::Windows::Data::Json;
namespace wux = winrt::Windows::UI::Xaml;
namespace wuxc = winrt::Windows::UI::Xaml::Controls;
namespace wuxm = winrt::Windows::UI::Xaml::Media;
namespace wuxs = winrt::Windows::UI::Xaml::Shapes;
using winrt::box_value;

namespace {

// ============================================================================
// Basics: unloading, language, paths, files
// ============================================================================

std::atomic<bool> g_unloading;
std::atomic<int> g_pending;  // queued taskbar work still to run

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
    static std::mutex lock;
    static std::wstring local;
    std::lock_guard guard(lock);
    if (local.empty()) local = KnownFolder(FOLDERID_LocalAppData);
    return local + L"\\Bloom\\addons\\brightness";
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

FILETIME g_prefsStamp;  // prefs.json's last write time after our own last read or write

// False when the file is missing.
bool PrefsStamp(FILETIME& stamp);
const std::wstring* PresentName(const std::wstring& id);  // a present monitor's current name

// A nested object, or null. A parsed object hands its members out as JSON values, not as objects to cast.
wdj::JsonObject ObjectOf(const wdj::IJsonValue& value) {
    return value && value.ValueType() == wdj::JsonValueType::Object ? value.GetObject() : nullptr;
}

HotKey ReadKey(const wdj::JsonObject& obj, PCWSTR name, HotKey fallback) {
    auto key = ObjectOf(obj.TryLookup(name));
    if (!key) return fallback;
    HotKey k;
    k.mods = UINT(key.GetNamedNumber(L"mods", 0)) & (MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN);
    k.vk = UINT(key.GetNamedNumber(L"vk", 0));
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

void LoadPrefs() {
    Prefs p;
    if (!PrefsStamp(g_prefsStamp)) g_prefsStamp = {};
    if (auto o = ParseObject(ReadText(PrefsPath()))) {
        auto& obj = *o;
        p.pillNumber = std::clamp(int(obj.GetNamedNumber(L"pillNumber", 0)), 0, 1);
        p.wheelStep = std::clamp(int(obj.GetNamedNumber(L"wheelStep", 5)), 1, 25);
        p.link = obj.GetNamedBoolean(L"link", false);
        p.up = ReadKey(obj, L"keyUp", p.up);
        p.down = ReadKey(obj, L"keyDown", p.down);
        p.keyStep = std::clamp(int(obj.GetNamedNumber(L"keyStep", 10)), 1, 50);
        p.idleOn = obj.GetNamedBoolean(L"idleOn", false);
        p.idleMinutes = std::clamp(int(obj.GetNamedNumber(L"idleMinutes", 5)), 1, 120);
        p.idleLevel = std::clamp(int(obj.GetNamedNumber(L"idleLevel", 20)), 0, 100);
        if (auto mons = ObjectOf(obj.TryLookup(L"monitors"))) {
            for (auto const& entry : mons) {
                auto m = ObjectOf(entry.Value());
                if (!m || p.monitors.size() >= kMaxMonitorPrefs) continue;
                MonPref mp;
                mp.lo = std::clamp(int(m.GetNamedNumber(L"lo", 0)), 0, 99);
                mp.hi = std::clamp(int(m.GetNamedNumber(L"hi", 100)), mp.lo + 1, 100);
                mp.hidden = m.GetNamedBoolean(L"hidden", false);
                mp.name = std::wstring(m.GetNamedString(L"name", L""));
                p.monitors[std::wstring(entry.Key())] = mp;
            }
        }
    }
    g_prefs = p;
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

struct DewInk;

// Bloom's design tokens: zinc greys and one ink whose alpha makes every overlay. The
// accent is the one picked in Bloom (ReadAccent), rose until it is read.
struct Palette {
    uint32_t win, pop, btn, btnHover, fg, muted, faint, ink, accent;
    double tintOpacity, tintLuminosity;
    DewInk* dew = nullptr;  // 이슬's own colours; none in the default style
};
Palette kDark{0xFF18181B, 0xFF27272A, 0xFF3F3F46, 0xFF52525B, 0xFFECEDEE, 0xFFA1A1AA,
                        0x99ECEDEE, 0x00FFFFFF, bloom::kDefaultAccent.dark, 0.75, 0.85};
Palette kLight{0xFFF4F4F5, 0xFFFAFAFA, 0xFFFFFFFF, 0xFFF4F4F5, 0xFF11181C, 0xFF3F3F46,
                         0xFF52525B, 0x00111111, bloom::kDefaultAccent.light, 0.75, 0.9};

// ---- 이슬 (Dew) ------------------------------------------------------------------
// Bloom's other style. The window keeps its parts and their places and is drawn another
// way: frosted glass with a dark line round it and a light just inside its edge, modules
// that rise from the glass by a lighter fill and a light along their top, controls up to
// kDewCapsuleMax tall as capsules, and a thick slider whose fill carries its glyph. The
// accent stays the one picked in Bloom.

constexpr uint32_t kOffWhite = 0xFFFAFAFA;  // the glyph or words on a chosen fill, in both themes

// OKLCH: lightness (0-1), chroma and hue (degrees) in a space where equal steps look
// equal, so a colour darkened here keeps the hue it is seen as.
struct Oklch {
    double l, c, h;
};

Oklch ToOklch(uint32_t argb) {
    auto linear = [](BYTE v) {
        double x = v / 255.0;
        return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
    };
    double r = linear(BYTE(argb >> 16)), g = linear(BYTE(argb >> 8)), b = linear(BYTE(argb));
    double l = std::cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    double m = std::cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    double s = std::cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    double a = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    double bb = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
    double hue = std::atan2(bb, a) * 180 / std::numbers::pi;
    return {0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s, std::sqrt(a * a + bb * bb), hue < 0 ? hue + 360 : hue};
}

// The linear sRGB of `o`; false where sRGB cannot show it.
bool OklchFits(const Oklch& o, double rgb[3]) {
    double rad = o.h * std::numbers::pi / 180, a = o.c * std::cos(rad), b = o.c * std::sin(rad);
    auto cube = [](double v) { return v * v * v; };
    double l = cube(o.l + 0.3963377774 * a + 0.2158037573 * b);
    double m = cube(o.l - 0.1055613458 * a - 0.0638541728 * b);
    double s = cube(o.l - 0.0894841775 * a - 1.2914855480 * b);
    rgb[0] = 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    rgb[1] = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    rgb[2] = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
    constexpr double kSlack = 1e-6;  // the matrices' rounding
    return std::all_of(rgb, rgb + 3, [](double v) { return v >= -kSlack && v <= 1 + kSlack; });
}

// The sRGB colour of `o`. Where its chroma is past what sRGB shows at that lightness, the
// most chroma sRGB can show there (hue and lightness kept), found by halving.
uint32_t FromOklch(Oklch o) {
    double rgb[3];
    if (!OklchFits(o, rgb)) {
        double lo = 0, hi = o.c;
        for (int i = 0; i < 20; i++) {
            o.c = (lo + hi) / 2;
            (OklchFits(o, rgb) ? lo : hi) = o.c;
        }
        o.c = lo;
        OklchFits(o, rgb);
    }
    auto byte = [](double linear) {
        double x = std::clamp(linear, 0.0, 1.0);
        return uint32_t(std::nearbyint((x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055) * 255));
    };
    return 0xFF000000u | byte(rgb[0]) << 16 | byte(rgb[1]) << 8 | byte(rgb[2]);
}

// WCAG contrast of two colours, 1 to 21.
double Contrast(uint32_t a, uint32_t b) {
    auto luminance = [](uint32_t argb) {
        auto linear = [](BYTE v) {
            double x = v / 255.0;
            return x <= 0.03928 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear(BYTE(argb >> 16)) + 0.7152 * linear(BYTE(argb >> 8)) + 0.0722 * linear(BYTE(argb));
    };
    double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

// The frost: the glass's tint, and the window's fill without glass.
constexpr uint32_t kDewGlassDark = 0xFF202025, kDewGlassLight = 0xFFF2F2F6;

// The fill of a chosen control, by Bloom's own steps (its Accents.SelectionShade): the
// accent darkened a step of OKLCH lightness at a time along its own hue until off-white on
// it reaches kSelContrast; one dark enough stays as it is. In the dark theme a shade that
// would melt into the glass (under kSelStandOut against it) is lifted the same way for as
// long as off-white still reads on it.
constexpr double kSelContrast = 4.5, kSelStandOut = 1.4, kShadeStep = 0.01;

uint32_t SelectionShade(uint32_t accent, bool dark) {
    uint32_t c = accent | 0xFF000000u;
    if (Contrast(c, kOffWhite) < kSelContrast) {
        Oklch o = ToOklch(c);
        for (int k = 1; o.l - k * kShadeStep > 0; k++) {
            c = FromOklch({o.l - k * kShadeStep, o.c, o.h});
            if (Contrast(c, kOffWhite) >= kSelContrast) break;
        }
    }
    if (!dark || Contrast(c, kDewGlassDark) >= kSelStandOut) return c;
    Oklch o = ToOklch(c);
    for (int k = 1; o.l + k * kShadeStep < 1; k++) {
        uint32_t lighter = FromOklch({o.l + k * kShadeStep, o.c, o.h});
        if (Contrast(lighter, kOffWhite) < kSelContrast) break;
        c = lighter;
    }
    return c;
}

// The glyph on an accent fill, which keeps the accent as it is: off-white where that stands
// out (3:1, a mark and not words), else a dark tone of the accent's own hue.
uint32_t OnAccent(uint32_t accent) {
    if (Contrast(kOffWhite, accent) >= 3) return kOffWhite;
    Oklch o = ToOklch(accent);
    return FromOklch({0.28, std::min(o.c, 0.09), o.h});
}

struct DewInk {
    uint32_t edge, rimTop, rimMid, rimEnd;  // the dark line round the window; the light inside its edge, top to bottom
    uint32_t mod, lit;                      // a module on the glass; the light along the top of a raised face
    uint32_t ctl, ctlHover, ctlRing;        // a button, one under the pointer, and the line round it (see Raise)
    uint32_t field, wash;                   // a field to type or pick in; the wash under the pointer where no face is
    uint32_t well, wellTop;                 // a thick slider's groove; the shade along a groove's top
    uint32_t seg, segOn;                    // a segmented choice's groove and its chosen item
    uint32_t off, knob, knobShade;          // a switch while off, its knob, the shade under the knob
    uint32_t kbd, line;                     // a key cap; the line between a module's rows
    uint32_t fillTop, fillBottom;           // on an accent fill: the light along its top, the shade along its bottom
    uint32_t castWide, castFoot;            // the window's shadows: the wide one under it, the short one at its foot
    uint32_t sel = 0, onAccent = 0;         // from the accent (ShadeDew): a chosen control's fill, a glyph on the accent
    uint32_t knobOn = 0;                    // from the accent (ShadeDew): the knob of a switch that is on
};
DewInk kDewInkDark{.edge = 0x8C040408, .rimTop = 0x3DFFFFFF, .rimMid = 0x12FFFFFF, .rimEnd = 0x0AFFFFFF,
                   .mod = 0x12FFFFFF, .lit = 0x1CFFFFFF, .ctl = 0x1FFFFFFF, .ctlHover = 0x2BFFFFFF,
                   .ctlRing = 0, .field = 0x1FFFFFFF, .wash = 0x1FFFFFFF, .well = 0x1AFFFFFF,
                   .wellTop = 0x3D040408, .seg = 0x12FFFFFF, .segOn = 0x30FFFFFF, .off = 0x33FFFFFF,
                   .knob = 0xFFF4F4F5, .knobShade = 0x4D040408, .kbd = 0x1AFFFFFF, .line = 0x12FFFFFF,
                   .fillTop = 0x2EFFFFFF, .fillBottom = 0x1F040408, .castWide = 0x80060414, .castFoot = 0x4D060414};
DewInk kDewInkLight{.edge = 0x21111111, .rimTop = 0xF0F8F8F8, .rimMid = 0x80F8F8F8, .rimEnd = 0x4DF8F8F8,
                    .mod = 0x94FAFAFA, .lit = 0xE6FAFAFA, .ctl = 0xD1FAFAFA, .ctlHover = 0xF2FAFAFA,
                    .ctlRing = 0x17111111, .field = 0x11111111, .wash = 0x12111111, .well = 0x17111111,
                    .wellTop = 0x17040408, .seg = 0x11111111, .segOn = 0xFFFAFAFA, .off = 0x26111111,
                    .knob = 0xFFFAFAFA, .knobShade = 0x4D040408, .kbd = 0x12111111, .line = 0x0F111111,
                    .fillTop = 0x33FAFAFA, .fillBottom = 0x1A040408, .castWide = 0x3828183C, .castFoot = 0x1F28183C};

// The default palettes with 이슬's frost and its quieter greys.
Palette kDewDark{0xFF18181B, kDewGlassDark, 0xFF3F3F46, 0xFF52525B, 0xFFECEDEE, 0xFFCDCDD5,
                 0xFFBDBDC7, 0x00FFFFFF, bloom::kDefaultAccent.dark, 0.72, 0.85, &kDewInkDark};
Palette kDewLight{0xFFF4F4F5, kDewGlassLight, 0xFFFFFFFF, 0xFFF4F4F5, 0xFF11181C, 0xFF3F3F46,
                  0xFF4C4C55, 0x00111111, bloom::kDefaultAccent.light, 0.74, 0.9, &kDewInkLight};

// The knob of a switch that is on: the light knob, or where the accent is too close to it to
// show it (gray, a pale colour of one's own: under kSelStandOut) the glyph ink on the accent,
// as Bloom's own switch does.
uint32_t KnobOn(const DewInk& d, uint32_t accent) {
    return Contrast(d.knob, accent) >= kSelStandOut ? d.knob : d.onAccent;
}

// 이슬's colours that come from the accent. The chosen fill is shaded from the light theme's
// accent in both themes, as Bloom's is, so the dark theme's paler accent does not change it.
void ShadeDew() {
    kDewInkDark.sel = SelectionShade(kDewLight.accent, true);
    kDewInkLight.sel = SelectionShade(kDewLight.accent, false);
    kDewInkDark.onAccent = OnAccent(kDewDark.accent);
    kDewInkLight.onAccent = OnAccent(kDewLight.accent);
    kDewInkDark.knobOn = KnobOn(kDewInkDark, kDewDark.accent);
    kDewInkLight.knobOn = KnobOn(kDewInkLight, kDewLight.accent);
}

// Sizes: the window's corner, how far a module sits in from its edge (so the module's corner
// runs beside the window's), a key cap's corner, the tallest control that is a capsule, and
// the thick slider.
constexpr double kDewWindow = 16, kDewGap = 4, kDewModule = kDewWindow - kDewGap, kDewKey = 6, kDewCapsuleMax = 36,
                 kDewFat = 24;

// The window's shadows, as Bloom's own 이슬 windows cast theirs: how far down each lies and how
// far it fades out from there (twice a Gaussian's deviation, as a box-shadow counts it).
struct DewCast {
    double down, blur;
};
constexpr DewCast kDewWide{28, 70}, kDewFoot{2, 8};
// How far the shadows' window reaches past the glass, in the wide one's blurs. At one blur the
// wide shadow still darkens white by about 3 levels, a straight cut that shows; here it is
// under half a level.
constexpr double kDewReach = 1.35;

// The corner of a control `height` tall: `def` in the default style; in 이슬 a capsule up to
// kDewCapsuleMax and a module's corner above it.
double Corner(const Palette& c, double def, double height) {
    return !c.dew ? def : height <= kDewCapsuleMax ? height / 2 : kDewModule;
}

// ---- the accent ---------------------------------------------------------------
// Bloom keeps its accent in its settings.json ("accent": a preset, or "custom" with
// "accentCustom" #RRGGBB, the light theme's colour) and does not hand it to add-ons, so
// it is read from there, with Bloom's own pairs. Without Bloom's settings the Windows
// accent is used.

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

AccentPair ReadAccent() {
    if (auto text = ReadText(bloom::SettingsPath(), 4 * 1024 * 1024)) {
        std::wstring s = *text;
        if (!s.empty() && s[0] == 0xFEFF) s.erase(0, 1);
        if (auto o = ParseObject(s)) {
            auto key = std::wstring(o->GetNamedString(bloom::kSettingsAccent, bloom::kAccentPresets[0].key));
            auto custom = std::wstring(o->GetNamedString(bloom::kSettingsAccentCustom, L""));
            return bloom::ResolveAccent(key, custom).value_or(bloom::kDefaultAccent);
        }
    }
    return WindowsAccent();
}

// Puts the accent into the palettes and works out 이슬's shades of it; true when it changed.
bool ApplyAccent(const AccentPair& a) {
    bool same = kDark.accent == a.dark && kLight.accent == a.light;
    if (same && kDewInkDark.sel) return false;  // shaded already
    kDark.accent = kDewDark.accent = a.dark;
    kLight.accent = kDewLight.accent = a.light;
    ShadeDew();
    return !same;
}

// Bloom's settings file is looked at again only when its time changed. While it is not
// there the accent is Windows', which WindowsAccent keeps between the looks.
FILETIME g_bloomSettingsTime{};
bool RefreshAccent() {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    FILETIME t{};
    if (GetFileAttributesExW(bloom::SettingsPath().c_str(), GetFileExInfoStandard, &data)) t = data.ftLastWriteTime;
    bool there = t.dwLowDateTime || t.dwHighDateTime;
    if (there && !CompareFileTime(&t, &g_bloomSettingsTime)) return false;
    g_bloomSettingsTime = t;
    return ApplyAccent(there ? ReadAccent() : WindowsAccent());
}

struct Look {
    bool known = false;  // from Bloom; else the taskbar's own theme
    bool dark = true;
    bool glass = true;
    bool dew = false;  // Bloom's style: 이슬, else the default
};
Look g_look;

// The add-on's own settings (pill.theme, pill.glass, pill.uiStyle), which Bloom sets to its
// own look. With "system" the widget follows the taskbar it sits on. A Bloom from before
// the styles writes no pill.uiStyle, which reads as the default.
Look ReadLook() {
    Look look;
    PCWSTR theme = Wh_GetStringSetting(L"pill.theme");
    if (theme && (!wcscmp(theme, L"dark") || !wcscmp(theme, L"light"))) {
        look.known = true;
        look.dark = !wcscmp(theme, L"dark");
    }
    Wh_FreeStringSetting(theme);
    look.glass = Wh_GetIntSetting(L"pill.glass") != 0;
    PCWSTR style = Wh_GetStringSetting(L"pill.uiStyle");
    look.dew = style && !wcscmp(style, L"dew");
    Wh_FreeStringSetting(style);
    return look;
}

const Palette& PaletteFor(const wux::FrameworkElement& onTaskbar) {
    bool dark = g_look.known ? g_look.dark : !onTaskbar || onTaskbar.ActualTheme() != wux::ElementTheme::Light;
    if (g_look.dew) return dark ? kDewDark : kDewLight;
    return dark ? kDark : kLight;
}

bool IsLight(const Palette& c) {
    return &c == &kLight || &c == &kDewLight;
}

wuxm::SolidColorBrush Brush(uint32_t argb) {
    return wuxm::SolidColorBrush(winrt::Windows::UI::Color{BYTE(argb >> 24), BYTE(argb >> 16), BYTE(argb >> 8), BYTE(argb)});
}

// A Thickness or CornerRadius boxed by XAML itself. box_value boxes these XAML structs in
// this DLL, and a style or resource dictionary that keeps the box would release it after
// the DLL is unloaded.
wf::IInspectable XamlBox(wux::Thickness t) {
    wuxc::Border b;
    b.Padding(t);
    return b.GetValue(wuxc::Border::PaddingProperty());
}

wf::IInspectable XamlBox(wux::CornerRadius r) {
    wuxc::Border b;
    b.CornerRadius(r);
    return b.GetValue(wuxc::Border::CornerRadiusProperty());
}

uint32_t WithAlpha(uint32_t argb, BYTE alpha) {
    return (argb & 0x00FFFFFF) | (uint32_t(alpha) << 24);
}

// The ink at a percent of alpha: the w5, w8, w10, w15 and w25 overlays.
uint32_t Ink(const Palette& c, int percent) {
    return WithAlpha(c.ink, BYTE(percent * 255 / 100));
}

wuxm::Brush GlassBrush(const Palette& c) {
    if (!g_look.glass) return Brush(c.pop);
    auto color = Brush(c.pop).Color();
    wuxm::AcrylicBrush glass;
    glass.BackgroundSource(wuxm::AcrylicBackgroundSource::HostBackdrop);
    glass.TintColor(color);
    glass.TintOpacity(c.tintOpacity);
    glass.TintLuminosityOpacity(c.tintLuminosity);
    glass.FallbackColor(color);
    return glass;
}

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
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            wchar_t cls[32];
            DWORD pid = 0;
            if (GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId() &&
                GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) &&
                (_wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0))
                ((std::vector<HWND>*)param)->push_back(hwnd);
            return TRUE;
        },
        (LPARAM)&list);
    std::ranges::stable_partition(list, [](HWND h) { return !IsSecondary(h); });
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

UINT RunMsg() {
    static UINT msg = RegisterWindowMessageW(L"MonitorBrightness_Run");
    return msg;
}

// An auto-hiding taskbar stays out while the window is open on it, as it does for
// Windows' own tray windows: the tray's hide check (timer 2, as TrayUI::_SetAutoHideTimer
// sets it) skips its ticks then. While the taskbar is in front Windows keeps it out by
// itself, so those ticks go on.
constexpr UINT_PTR kTrayHideTimer = 2;
HWND g_holdTaskbar;  // taskbar thread

LRESULT CALLBACK TaskbarSubclass(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, DWORD_PTR) {
    if (msg == WM_TIMER && wParam == kTrayHideTimer && hwnd == g_holdTaskbar && GetForegroundWindow() != hwnd)
        return 0;
    if (msg == RunMsg() && lParam) {
        try {
            (*(std::function<void()>*)lParam)();
        } catch (...) {
            Wh_Log(L"taskbar work failed: %08X", winrt::to_hresult());
        }
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

HWND g_subclassed;

// Holds `taskbar` out (null lets go). Called on the taskbar thread.
void HoldTaskbar(HWND taskbar) {
    if (g_holdTaskbar == taskbar) return;
    if (g_holdTaskbar && g_holdTaskbar != g_subclassed)
        WindhawkUtils::RemoveWindowSubclassFromAnyThread(g_holdTaskbar, TaskbarSubclass);
    g_holdTaskbar = nullptr;
    if (taskbar && (taskbar == g_subclassed ||
                    WindhawkUtils::SetWindowSubclassFromAnyThread(taskbar, TaskbarSubclass, 0)))
        g_holdTaskbar = taskbar;
}

// Runs `work` on the window's thread and waits for it.
bool RunOn(HWND hwnd, std::function<void()> work) {
    if (!hwnd) return false;
    if (g_subclassed != hwnd) {
        if (g_subclassed) WindhawkUtils::RemoveWindowSubclassFromAnyThread(g_subclassed, TaskbarSubclass);
        g_subclassed = nullptr;
        if (!WindhawkUtils::SetWindowSubclassFromAnyThread(hwnd, TaskbarSubclass, 0)) return false;
        g_subclassed = hwnd;
    }
    SendMessageW(hwnd, RunMsg(), 0, (LPARAM)&work);
    return true;
}

winrt::Windows::System::DispatcherQueue g_queue{nullptr};  // the taskbar thread's, set there

// Runs `work` on the taskbar thread later, from any thread.
bool Post(std::function<void()> work) {
    auto queue = g_queue;
    if (g_unloading || !queue) return false;
    g_pending++;
    bool queued = false;
    try {
        queued = queue.TryEnqueue([work = std::move(work)]() mutable {
            // What the work holds is let go of before the count drops, so Wh_ModUninit never
            // returns while a destructor in this DLL is still to run on the taskbar thread.
            if (auto run = std::move(work); !g_unloading) {
                try {
                    run();
                } catch (...) {
                    Wh_Log(L"posted work failed: %08X", winrt::to_hresult());
                }
            }
            g_pending--;
        });
    } catch (...) {
    }
    if (!queued) g_pending--;
    return queued;
}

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
HANDLE g_workerThread;

// Writes waiting for the worker: only the newest value per monitor and kind survives.
std::mutex g_writeLock;
std::map<std::pair<std::wstring, int>, int> g_writes;
std::atomic<bool> g_writePosted;

void QueueWrite(const std::wstring& id, What what, int value) {
    {
        std::lock_guard lock(g_writeLock);
        g_writes[{id, int(what)}] = value;
    }
    if (g_writePosted.exchange(true)) return;
    HWND w = g_workerWnd;
    if (!w || !PostMessageW(w, kMsgWrite, 0, 0)) g_writePosted = false;
}

void RequestScan() {
    if (HWND w = g_workerWnd) PostMessageW(w, kMsgScan, 0, 0);
}

void OnMonitors(std::vector<MonView> list, uint64_t readAt);  // taskbar thread

struct HwMon {
    std::wstring id, name;
    bool internal = false, primary = false;
    RECT rc{};
    std::vector<PHYSICAL_MONITOR> phys;
    bool ok = false, contrastOk = false;
    DWORD max = 100, cmax = 100;
    int pct = -1, contrast = -1;
};
std::vector<HwMon> w_mons;  // worker thread only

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
        if (g_unloading) break;
        HwMon m;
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
        w_mons.push_back(std::move(m));
    }
}

void Publish(uint64_t readAt) {
    std::vector<MonView> list;
    for (auto& m : w_mons) list.push_back({m.id, m.name, m.internal, m.ok, m.contrastOk, m.pct, m.contrast});
    Post([list = std::move(list), readAt]() mutable { OnMonitors(std::move(list), readAt); });
}

void ScanAndPublish() {
    uint64_t readAt = GetTickCount64();
    Scan();
    Publish(readAt);
}

void DoWrites() {
    g_writePosted = false;
    std::map<std::pair<std::wstring, int>, int> writes;
    {
        std::lock_guard lock(g_writeLock);
        writes.swap(g_writes);
    }
    for (auto& [key, value] : writes) {
        if (g_unloading) return;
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
            ScanAndPublish();
            return 0;
        case kMsgWrite:
            DoWrites();
            return 0;
        case kMsgScreenOff:
            Sleep(500);  // the click that asked for it must not wake the screens again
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
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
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
    for (int i = 0; i < 100 && !g_workerWnd && WaitForSingleObject(g_workerThread, 0) == WAIT_TIMEOUT; i++) Sleep(10);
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
    uint64_t changedAt = 0;                  // GetTickCount64 of the last change made here
};
std::vector<Mon> g_mons;
bool g_scanned = false;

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
    m.changedAt = GetTickCount64();
    QueueWrite(m.id, What::kBrightness, m.hw);
}

void PaintWidgets(bool force = false);
void RefreshMain();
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
    RefreshMain();
}

void ChangeContrast(const std::wstring& id, int value) {
    for (auto& m : g_mons) {
        if (m.id != id || !m.contrastOk) continue;
        m.contrast = std::clamp(value, 0, 100);
        m.changedAt = GetTickCount64();
        QueueWrite(m.id, What::kContrast, m.contrast);
    }
}

// ============================================================================
// The widget: a monitor with the brightness in it, left of the memory-clean widget
// ============================================================================

// 25:18, the same box as the memory-clean add-on's RAM module next to it.
constexpr double kW = 25, kH = 18;
constexpr double kBodyX = 1.15, kBodyY = 0.95, kBodyW = kW - 2.3, kBodyH = 12.6, kRadius = 3.2, kStroke = 1.3;
constexpr double kNeckW = 2.8, kBaseW = 10, kBaseH = 1.3, kBaseY = kH - 1.45;
constexpr PCWSTR kFont = L"Segoe UI, Malgun Gothic";  // Bloom's own pair

winrt::Windows::UI::Text::FontWeight Weight(int weight) {
    return {uint16_t(weight)};
}

// The ink of bold Segoe UI text, from DirectWrite: x from the text's left edge, y from
// its baseline (up is negative), and where the baseline sits under the line's top.
struct InkBox {
    double left, top, right, bottom, baseline;
};
// The widget shows few texts (a number, in one of two sizes), so each is measured once and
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
    double drop = std::ceil(baseline * px - 0.01);  // whole pixels from the top to the drawn baseline
    double goal = cy - (ink->top + ink->bottom) / 2;  // the baseline that centres the ink
    wuxc::Canvas::SetLeft(text, cx - (ink->left + ink->right) / 2);
    wuxc::Canvas::SetTop(text, std::round(goal * px - drop) / px);
}

// One drawing of the icon.
struct MonIcon {
    wuxc::Canvas canvas{nullptr};
    wuxs::Rectangle body{nullptr}, fill{nullptr}, neck{nullptr}, base{nullptr};
    wuxc::TextBlock text{nullptr};
    wux::FrameworkElement::Loaded_revoker loaded;

    void Build() {
        canvas = wuxc::Canvas();
        canvas.Width(kW);
        canvas.Height(kH);
        fill = wuxs::Rectangle();
        body = wuxs::Rectangle();
        for (auto* r : {&fill, &body}) {
            r->Width(kBodyW);
            r->Height(kBodyH);
            r->RadiusX(kRadius);
            r->RadiusY(kRadius);
            wuxc::Canvas::SetLeft(*r, kBodyX);
            wuxc::Canvas::SetTop(*r, kBodyY);
        }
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
        canvas.Children().Append(fill);
        canvas.Children().Append(neck);
        canvas.Children().Append(base);
        canvas.Children().Append(body);
        text = wuxc::TextBlock();
        text.FontFamily(wuxm::FontFamily(kFont));
        text.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
        canvas.Children().Append(text);
        // The pixel grid is known once the icon is on a taskbar.
        loaded = canvas.Loaded(winrt::auto_revoke, [t = text](auto&&, auto&&) { PlaceText(t); });
    }

    static void PlaceText(const wuxc::TextBlock& t) { PlaceInk(t, kBodyX + kBodyW / 2, kBodyY + kBodyH / 2); }

    // The screen fills as bright as the monitor is.
    void Paint(int value, const Palette& c) {
        auto brush = Brush(c.fg);
        body.Stroke(brush);
        neck.Fill(brush);
        base.Fill(brush);
        fill.Fill(Brush(WithAlpha(c.fg, 0x40)));
        wuxm::RectangleGeometry clip;
        clip.Rect({0, 0, float(kBodyW * std::clamp(value, 0, 100) / 100.0), float(kBodyH)});
        fill.Clip(clip);
        text.Text(value < 0 ? std::wstring(L"–") : std::to_wstring(value));
        text.FontSize(value >= 100 ? 7.8 : 10);
        text.Foreground(brush);
        PlaceText(text);
    }
};

struct Widget {
    HWND taskbar = nullptr;
    wuxc::Grid root{nullptr};
    MonIcon icon;
    int shown = -2;
    const Palette* palette = nullptr;
    double scale = 0;  // the pixel grid the number was placed on
    std::wstring tip;  // the tooltip and name as last set
    bool hover = false, fitted = false;
    bool column = false;  // fitted to a tray that is a column
    int wheel = 0;  // part of a notch not yet used
    // XAML may keep the root after it leaves the tray; its handlers live in this DLL.
    wux::UIElement::PointerEntered_revoker entered;
    wux::UIElement::PointerExited_revoker exited;
    wux::UIElement::Tapped_revoker tapped;
    wux::UIElement::PointerWheelChanged_revoker wheeled;
};
std::vector<std::unique_ptr<Widget>> g_widgets;  // taskbar thread
void TogglePanel(Widget& w);

// ---- fitting the taskbar ----------------------------------------------------------
// Everything about how the widget and its window sit on the taskbar is here: the
// widget's size and hover, and where the window opens. The memory-clean add-on behaves
// the same way, so the two are kept alike.

// A tray that stacks its parts in a column, as the taskbar's does at a screen's side.
bool InColumn(const wux::FrameworkElement& tray) {
    auto stack = tray.try_as<wuxc::StackPanel>();
    return stack && stack.Orientation() == wuxc::Orientation::Vertical;
}

// In a column every add-on's widget is one cell of this, as each memory-clean icon is,
// whatever the tray's own icons measure there (it changes as the taskbar turns), so the
// icons stand on one pitch.
constexpr double kColumnCell = 32;

// In a row, height and corners of the tray's own icons, so the hover box lines up with theirs.
bool FitToTray(Widget& w, const wuxc::Panel& tray) {
    w.column = InColumn(tray);
    if (w.column) {
        w.root.Height(kColumnCell);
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
    wux::CornerRadius radius = grid ? grid.CornerRadius() : wux::CornerRadius{};
    if (radius.TopLeft <= 0)
        if (auto control = icon.try_as<wuxc::Control>()) radius = control.CornerRadius();
    if (height < 16 || height > 64) return false;
    w.root.Height(height);
    if (radius.TopLeft > 0) w.root.CornerRadius(radius);
    return true;
}

// The tray icons' hover: Windows' subtle fill, by the taskbar's own theme.
uint32_t TrayHover(const wux::FrameworkElement& e) {
    return e.ActualTheme() == wux::ElementTheme::Light ? 0x09000000 : 0x0FFFFFFF;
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
// kept kGap inside the monitor, as Windows' tray windows are near the screen's corner.
void ShowFlyout(Widget& w, const wuxc::Flyout& flyout) {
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
            auto content = flyout.Content().try_as<wux::FrameworkElement>();
            if (content && scale > 0 && GetWindowRect(w.taskbar, &bar) &&
                GetMonitorInfoW(MonitorFromWindow(w.taskbar, MONITOR_DEFAULTTONEAREST), &mi)) {
                double center = bar.left / scale + box.X + box.Width / 2, half = content.Width() / 2;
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
    wuxc::ToolTipService::SetToolTip(w.root, box_value(tip));
    wux::Automation::AutomationProperties::SetName(w.root, tip);
    w.tip = std::move(tip);
}

void PaintWidget(Widget& w, bool force) {
    const Palette& c = PaletteFor(w.root);
    int number = PillNumber();
    if (!force && w.shown == number && w.palette == &c) return;
    w.shown = number;
    w.palette = &c;
    w.scale = GridOf(w);
    w.icon.Paint(number, c);
    w.root.Background(Brush(w.hover ? TrayHover(w.root) : 0));
    ShowTip(w);
}

void PaintWidgets(bool force) {
    for (auto& w : g_widgets) PaintWidget(*w, force);
}

// The mouse came over the widget or left it. Only the fill behind the icon changes, and the
// tooltip when another monitor's number did; the icon is drawn again only if what it shows
// (the number, the palette, the pixel grid) is no longer what was drawn.
void HoverWidget(Widget& w, bool hover) {
    w.hover = hover;
    if (w.shown != PillNumber() || w.palette != &PaletteFor(w.root) || w.scale != GridOf(w)) {
        PaintWidget(w, true);
        return;
    }
    w.root.Background(Brush(hover ? TrayHover(w.root) : 0));
    ShowTip(w);
}

std::unique_ptr<Widget> BuildWidget(HWND taskbar) {
    auto w = std::make_unique<Widget>();
    w->taskbar = taskbar;
    w->root = wuxc::Grid();
    w->root.Name(kWidgetName);
    w->root.Height(32);
    w->root.Padding({6, 0, 6, 0});
    w->root.Margin({2, 0, 2, 0});
    w->root.CornerRadius({4, 4, 4, 4});
    w->root.VerticalAlignment(wux::VerticalAlignment::Center);
    w->root.Background(Brush(0));
    w->icon.Build();
    w->icon.canvas.VerticalAlignment(wux::VerticalAlignment::Center);
    w->root.Children().Append(w->icon.canvas);
    Widget* raw = w.get();
    w->entered = w->root.PointerEntered(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, true); });
    w->exited = w->root.PointerExited(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, false); });
    w->tapped = w->root.Tapped(winrt::auto_revoke, [raw](auto&&, wux::Input::TappedRoutedEventArgs const& args) {
        args.Handled(true);
        TogglePanel(*raw);
    });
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
    w.tapped.revoke();
    w.wheeled.revoke();
    w.icon.loaded.revoke();
    RemoveWidget(w);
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
        if (it != g_widgets.end() && Parent((*it)->root) && (*it)->root.IsLoaded()) {
            // Fitted again when the taskbar turned between a row and a column.
            if (auto tray = Parent((*it)->root).try_as<wuxc::Panel>();
                tray && (!(*it)->fitted || InColumn(tray) != (*it)->column))
                (*it)->fitted = FitToTray(**it, tray);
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
// Parts in Bloom's design: buttons, segments, switch, number box, panels, row slider
// ============================================================================

constexpr double kWidth = 348;
constexpr double kInner = 326;  // the window's 348 less its border and padding
constexpr double kDewInner = kWidth - 2 * (kDewGap + 1);  // 이슬: less the line round it and kDewGap
constexpr double kTrack = kInner - 24;

const Palette* g_c = &kDark;  // the palette the open window is drawn with

constexpr PCWSTR kGlyphMonitor = L"\uE7F4", kGlyphLaptop = L"\uE7F8", kGlyphLink = L"\uE71B",
                 kGlyphPower = L"\uE7E8", kGlyphSettings = L"\uE713", kGlyphBack = L"\uE72B",
                 kGlyphDown = L"\uE70D", kGlyphUp = L"\uE70E", kGlyphContrast = L"\uE7A1", kGlyphIdle = L"\uE708",
                 kGlyphView = L"\uE890", kGlyphHide = L"\uED1A", kGlyphSun = L"\uE706";

wuxc::TextBlock Text(const std::wstring& s, double size, uint32_t color, int weight = 400) {
    wuxc::TextBlock t;
    t.Text(s);
    t.FontFamily(wuxm::FontFamily(kFont));
    t.FontSize(size);
    t.Foreground(Brush(color));
    if (weight != 400) t.FontWeight(Weight(weight));
    t.TextTrimming(wux::TextTrimming::CharacterEllipsis);
    t.VerticalAlignment(wux::VerticalAlignment::Center);
    return t;
}

wuxc::TextBlock Wrapped(const std::wstring& s, double size, uint32_t color) {
    auto t = Text(s, size, color);
    t.TextWrapping(wux::TextWrapping::Wrap);
    t.TextTrimming(wux::TextTrimming::None);
    return t;
}

// A glyph from Segoe Fluent Icons (Segoe MDL2 Assets on older systems).
wuxc::TextBlock Glyph(PCWSTR glyph, double size, uint32_t color) {
    wuxc::TextBlock t;
    t.Text(glyph);
    t.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
    t.FontSize(size);
    t.Foreground(Brush(color));
    t.VerticalAlignment(wux::VerticalAlignment::Center);
    t.HorizontalAlignment(wux::HorizontalAlignment::Center);
    return t;
}

wuxc::Border Box(double radius, uint32_t background) {
    wuxc::Border b;
    b.CornerRadius({radius, radius, radius, radius});
    b.Background(Brush(background));
    return b;
}

// 이슬: a line along the top of `b` that follows its corners, the light on a raised face or
// the shade in a groove. The fill lies under the line, and the child stays where it was.
void TopLine(const wuxc::Border& b, uint32_t color) {
    b.BorderThickness({0, 1, 0, 0});
    b.BorderBrush(Brush(color));
    b.BackgroundSizing(wuxc::BackgroundSizing::OuterBorderEdge);
    if (auto child = b.Child().try_as<wux::FrameworkElement>()) {
        auto margin = child.Margin();
        margin.Top -= 1;
        child.Margin(margin);
    }
}

// 이슬: a raised face, a button on a module or on the glass. The dark theme's has the light
// along its top. The light theme's is white on a module that is nearly white, where that
// light would not show, so a faint line goes round it instead.
void Raise(const wuxc::Border& b, const DewInk& d) {
    if (!d.ctlRing) {
        TopLine(b, d.lit);
        return;
    }
    b.BorderThickness({1, 1, 1, 1});
    b.BorderBrush(Brush(d.ctlRing));
    b.BackgroundSizing(wuxc::BackgroundSizing::OuterBorderEdge);
}

// A brush that runs down an element through `stops`: where (0 its top, 1 its bottom) and the colour there.
wuxm::LinearGradientBrush Downward(std::initializer_list<std::pair<double, uint32_t>> stops) {
    wuxm::LinearGradientBrush brush;
    brush.StartPoint({0, 0});
    brush.EndPoint({0, 1});
    for (auto [at, argb] : stops) {
        wuxm::GradientStop stop;
        stop.Offset(at);
        stop.Color(Brush(argb).Color());
        brush.GradientStops().Append(stop);
    }
    return brush;
}

wuxc::StackPanel HStack(double spacing) {
    wuxc::StackPanel s;
    s.Orientation(wuxc::Orientation::Horizontal);
    s.Spacing(spacing);
    return s;
}

wuxc::StackPanel VStack(double spacing) {
    wuxc::StackPanel s;
    s.Spacing(spacing);
    return s;
}

// Columns: > 0 pixels, 0 auto, < 0 star.
wuxc::Grid Columns(std::initializer_list<double> widths, double spacing) {
    wuxc::Grid g;
    g.ColumnSpacing(spacing);
    for (double w : widths) {
        wuxc::ColumnDefinition col;
        col.Width(w > 0 ? wux::GridLength{w, wux::GridUnitType::Pixel}
                  : w == 0 ? wux::GridLengthHelper::Auto()
                           : wux::GridLength{-w, wux::GridUnitType::Star});
        g.ColumnDefinitions().Append(col);
    }
    return g;
}

template <class E>
E InColumn(E e, int column) {
    wuxc::Grid::SetColumn(e, column);
    return e;
}

// Handlers of the window's elements, revoked when the page is rebuilt or the window
// closes: a handler holding its own element would otherwise keep it alive for good.
std::vector<std::shared_ptr<void>> g_keep;

template <class R>
void Keep(R&& revoker) {
    g_keep.push_back(std::make_shared<std::decay_t<R>>(std::forward<R>(revoker)));
}

// Drops the page's handlers once the event that asked for it has finished.
void ReleaseHandlers() {
    if (g_keep.empty()) return;
    auto old = std::make_shared<std::vector<std::shared_ptr<void>>>(std::move(g_keep));
    g_keep.clear();
    if (!Post([old] { old->clear(); })) old->clear();
}

template <class E, class F>
void OnClick(const E& e, F&& action) {
    Keep(e.Tapped(winrt::auto_revoke, [action = std::forward<F>(action)](auto&&, wux::Input::TappedRoutedEventArgs const& args) {
        args.Handled(true);
        action();
    }));
}

template <class E, class In, class Out>
void OnHover(const E& e, In&& enter, Out&& leave) {
    Keep(e.PointerEntered(winrt::auto_revoke, [enter = std::forward<In>(enter)](auto&&, auto&&) { enter(); }));
    Keep(e.PointerExited(winrt::auto_revoke, [leave = std::forward<Out>(leave)](auto&&, auto&&) { leave(); }));
}

void SetTip(const wux::FrameworkElement& e, const std::wstring& tip) {
    wuxc::ToolTipService::SetToolTip(e, box_value(tip));
    wux::Automation::AutomationProperties::SetName(e, tip);
}

// ---- buttons ------------------------------------------------------------------------

enum class Kind { kSolid, kGhost };

struct Button {
    wuxc::Border root{nullptr};
    wuxc::TextBlock glyph{nullptr}, label{nullptr};
};

// Height 32 (28 small), radius 8. An empty label makes a square icon button (28, or `square`).
// 이슬: a capsule (a circle for an icon); a solid one is a raised face with a light along its top.
Button MakeButton(Kind kind, PCWSTR glyph, const std::wstring& label, bool small, std::function<void()> action,
                  double square = 28) {
    const Palette& c = *g_c;
    Button b;
    bool iconOnly = label.empty();
    double height = iconOnly ? square : small ? 28 : 32;
    b.root = Box(Corner(c, 8, height), 0);
    b.root.Height(height);
    if (iconOnly) b.root.Width(square);
    else b.root.Padding({small ? 10.0 : 12.0, 0, small ? 10.0 : 12.0, 0});
    uint32_t text = kind == Kind::kGhost ? c.muted : c.fg;
    uint32_t bg = kind != Kind::kSolid ? 0 : c.dew ? c.dew->ctl : c.btn;
    uint32_t hover = kind == Kind::kSolid ? (c.dew ? c.dew->ctlHover : c.btnHover) : c.dew ? c.dew->wash : Ink(c, 8);
    b.root.Background(Brush(bg));
    if (kind == Kind::kSolid && &c == &kLight) {
        b.root.BorderThickness({1, 1, 1, 1});
        b.root.BorderBrush(Brush(Ink(c, 10)));
    }
    auto content = HStack(6);
    content.HorizontalAlignment(wux::HorizontalAlignment::Center);
    content.VerticalAlignment(wux::VerticalAlignment::Center);
    if (glyph) {
        b.glyph = Glyph(glyph, iconOnly && square < 28 ? 11 : small ? 12 : 14, text);
        content.Children().Append(b.glyph);
    }
    if (!iconOnly) {
        b.label = Text(label, small ? 12 : 13, text, 500);
        content.Children().Append(b.label);
    }
    b.root.Child(content);
    if (c.dew && kind == Kind::kSolid) Raise(b.root, *c.dew);
    auto root = b.root;
    auto parts = b;
    OnHover(
        b.root,
        [root, parts, hover, kind, cp = &c] {
            root.Background(Brush(hover));
            if (kind == Kind::kGhost) {
                if (parts.glyph) parts.glyph.Foreground(Brush(cp->fg));
                if (parts.label) parts.label.Foreground(Brush(cp->fg));
            }
        },
        [root, parts, bg, text] {
            root.Background(Brush(bg));
            if (parts.glyph) parts.glyph.Foreground(Brush(text));
            if (parts.label) parts.label.Foreground(Brush(text));
        });
    OnClick(b.root, std::move(action));
    return b;
}

// An icon button that stays on: a w10 ground and the accent glyph, no lit line under it.
// 이슬: a circle, filled with the chosen shade of the accent while on.
wuxc::Border MakeIconToggle(PCWSTR glyph, bool on, const std::wstring& tip, std::function<void(bool)> changed) {
    const Palette& c = *g_c;
    auto root = Box(Corner(c, 8, 28), 0);
    root.Width(28);
    root.Height(28);
    auto mark = Glyph(glyph, 14, c.muted);
    root.Child(mark);
    SetTip(root, tip);
    auto state = std::make_shared<bool>(on);
    auto hover = std::make_shared<bool>(false);
    auto paint = [root, mark, state, hover, cp = &c] {
        bool v = *state;
        if (const DewInk* d = cp->dew) {
            root.Background(Brush(v ? d->sel : *hover ? d->wash : 0));
            mark.Foreground(Brush(v ? kOffWhite : *hover ? cp->fg : cp->muted));
            return;
        }
        root.Background(Brush(v ? Ink(*cp, 10) : *hover ? Ink(*cp, 8) : 0));
        mark.Foreground(Brush(v ? cp->accent : *hover ? cp->fg : cp->muted));
    };
    paint();
    OnHover(
        root,
        [hover, paint] {
            *hover = true;
            paint();
        },
        [hover, paint] {
            *hover = false;
            paint();
        });
    OnClick(root, [state, paint, changed] {
        *state = !*state;
        paint();
        changed(*state);
    });
    return root;
}

// ---- segments -------------------------------------------------------------------------

struct Segment {
    struct State {
        std::vector<wuxc::Border> items;
        std::vector<wuxc::TextBlock> labels;
        int on = 0;
    };
    std::shared_ptr<State> s;
    wuxc::Border root{nullptr};

    // The words of an item that is not the chosen one.
    static uint32_t Quiet(const Palette& c) { return c.dew ? c.muted : c.faint; }

    void Select(int index) {
        const Palette& c = *g_c;
        s->on = index;
        for (size_t i = 0; i < s->items.size(); i++) {
            bool sel = int(i) == index;
            s->items[i].Background(Brush(!sel ? 0 : c.dew ? c.dew->segOn : Ink(c, 15)));
            s->labels[i].Foreground(Brush(sel ? c.fg : Quiet(c)));
        }
    }
};

// w5 track, radius 8, 2 inside; items radius 6, 12 px 500. 이슬: a capsule groove with capsule items.
Segment MakeSegment(std::initializer_list<std::wstring> names, int on, std::function<void(int)> picked) {
    const Palette& c = *g_c;
    Segment seg;
    seg.s = std::make_shared<Segment::State>();
    seg.root = Box(Corner(c, 8, 28), c.dew ? c.dew->seg : Ink(c, 5));
    seg.root.Padding({2, 2, 2, 2});
    auto row = HStack(2);
    int i = 0;
    for (auto& name : names) {
        auto item = Box(Corner(c, 6, 24), 0);
        item.Height(24);
        item.Padding({c.dew ? 14.0 : 10.0, 0, c.dew ? 14.0 : 10.0, 0});
        auto label = Text(name, 12, Segment::Quiet(c), 500);
        label.HorizontalAlignment(wux::HorizontalAlignment::Center);
        item.Child(label);
        row.Children().Append(item);
        seg.s->items.push_back(item);
        seg.s->labels.push_back(label);
        auto state = seg.s;
        OnHover(
            item, [label, cp = &c] { label.Foreground(Brush(cp->fg)); },
            [label, state, i, cp = &c] { label.Foreground(Brush(state->on == i ? cp->fg : Segment::Quiet(*cp))); });
        OnClick(item, [seg, i, picked] {
            auto copy = seg;
            copy.Select(i);
            picked(i);
        });
        i++;
    }
    seg.root.Child(row);
    if (c.dew) TopLine(seg.root, c.dew->wellTop);
    seg.Select(on);
    return seg;
}

// ---- the switch: 40 x 22, lit line inside and a lit knob when on ------------------

// 이슬's: a 38 x 22 capsule, the accent while on, with a knob of 18 and a shade under it. On an
// accent too close to the knob, the knob takes the accent's glyph ink (knobOn).
wuxc::Border MakeDewSwitch(bool on, std::function<void(bool)> changed) {
    const Palette& c = *g_c;
    auto track = Box(11, 0);
    track.Width(38);
    track.Height(22);
    wuxc::Canvas canvas;
    wuxs::Ellipse shade, knob;
    for (auto* e : {&shade, &knob}) {
        e->Width(18);
        e->Height(18);
        canvas.Children().Append(*e);
    }
    shade.Fill(Brush(c.dew->knobShade));
    wuxc::Canvas::SetTop(shade, 3);
    wuxc::Canvas::SetTop(knob, 2);
    track.Child(canvas);
    auto state = std::make_shared<bool>(on);
    auto paint = [track, shade, knob, state, cp = &c] {
        track.Background(Brush(*state ? cp->accent : cp->dew->off));
        knob.Fill(Brush(*state ? cp->dew->knobOn : cp->dew->knob));
        for (auto* e : {&shade, &knob}) wuxc::Canvas::SetLeft(*e, *state ? 18 : 2);
    };
    paint();
    OnClick(track, [state, paint, changed] {
        *state = !*state;
        paint();
        changed(*state);
    });
    return track;
}

wuxc::Border MakeSwitch(bool on, std::function<void(bool)> changed) {
    const Palette& c = *g_c;
    if (c.dew) return MakeDewSwitch(on, std::move(changed));
    auto track = Box(11, 0);
    track.Width(40);
    track.Height(22);
    track.BorderThickness({1, 1, 1, 1});
    wuxc::Canvas canvas;
    wuxs::Rectangle glowLine, line;
    for (auto* r : {&glowLine, &line}) {
        r->Fill(Brush(r == &line ? c.accent : WithAlpha(c.accent, 0x40)));
        r->RadiusX(1);
        r->RadiusY(1);
        canvas.Children().Append(*r);
    }
    line.Height(2);
    wuxc::Canvas::SetLeft(line, 6);
    wuxc::Canvas::SetTop(line, 9);
    glowLine.Height(6);
    wuxc::Canvas::SetLeft(glowLine, 4);
    wuxc::Canvas::SetTop(glowLine, 7);
    wuxs::Ellipse halo, knob;
    halo.Width(22);
    halo.Height(22);
    halo.Fill(Brush(WithAlpha(c.accent, 0x30)));
    halo.IsHitTestVisible(false);
    knob.Width(14);
    knob.Height(14);
    knob.StrokeThickness(1.5);
    wuxc::Canvas::SetTop(halo, -1);
    wuxc::Canvas::SetTop(knob, 3);
    canvas.Children().Append(halo);
    canvas.Children().Append(knob);
    track.Child(canvas);
    auto state = std::make_shared<bool>(on);
    auto paint = [track, line, glowLine, halo, knob, state, cp = &c] {
        bool v = *state;
        track.BorderBrush(Brush(Ink(*cp, v ? 15 : 25)));
        line.Width(v ? 18 : 0);
        glowLine.Width(v ? 22 : 0);
        halo.Visibility(v ? wux::Visibility::Visible : wux::Visibility::Collapsed);
        wuxc::Canvas::SetLeft(halo, v ? 17 : -1);
        wuxc::Canvas::SetLeft(knob, v ? 21 : 3);
        knob.Fill(Brush(v ? cp->accent : 0));
        knob.Stroke(Brush(v ? cp->accent : cp->faint));
    };
    paint();
    track.Background(Brush(0));
    OnClick(track, [state, paint, changed] {
        *state = !*state;
        paint();
        changed(*state);
    });
    return track;
}

// ---- the number box: press to type, the wheel over it steps by 1 --------------------------

void StyleTextBox(const wuxc::TextBox& box, const Palette& c) {
    box.FontFamily(wuxm::FontFamily(kFont));
    box.FontSize(12);
    box.Padding({0, 0, 0, 0});
    box.MinWidth(0);
    box.MinHeight(0);
    box.BorderThickness({0, 0, 0, 0});
    box.VerticalAlignment(wux::VerticalAlignment::Center);
    box.IsSpellCheckEnabled(false);
    auto res = box.Resources();
    for (auto [key, argb] : std::initializer_list<std::pair<PCWSTR, uint32_t>>{
             {L"TextControlBackground", 0}, {L"TextControlBackgroundPointerOver", 0},
             {L"TextControlBackgroundFocused", 0}, {L"TextControlBorderBrush", 0},
             {L"TextControlBorderBrushPointerOver", 0}, {L"TextControlBorderBrushFocused", 0},
             {L"TextControlForeground", c.fg}, {L"TextControlForegroundPointerOver", c.fg},
             {L"TextControlForegroundFocused", c.fg},
             {L"TextControlSelectionHighlightColor", c.dew ? c.dew->sel : c.accent}})
        res.Insert(box_value(key), Brush(argb));
    res.Insert(box_value(L"TextControlThemeMinHeight"), box_value(0.0));
    res.Insert(box_value(L"TextControlThemeMinWidth"), box_value(0.0));
    res.Insert(box_value(L"TextControlThemePadding"), XamlBox(wux::Thickness{0, 0, 0, 0}));
    res.Insert(box_value(L"TextControlBorderThemeThickness"), XamlBox(wux::Thickness{0, 0, 0, 0}));
}

wux::Input::InputScope NumberScope() {
    wux::Input::InputScope scope;
    wux::Input::InputScopeName name;
    name.NameValue(wux::Input::InputScopeNameValue::Number);
    scope.Names().Append(name);
    return scope;
}

// Reads the number typed into `box`, or `fallback`.
int TypedNumber(const wuxc::TextBox& box, int fallback) {
    std::wstring text(box.Text());
    wchar_t* end = nullptr;
    long v = wcstol(text.c_str(), &end, 10);
    return end && end != text.c_str() ? int(v) : fallback;
}

// w8 field, height 28, radius 8: the number, then its unit in the faint colour. A `width`
// gives a fixed field with the number in the middle (the range fields). 이슬: a capsule.
wuxc::Border NumberBox(int value, int lo, int hi, PCWSTR unit, std::function<void(int)> changed, double width = 0) {
    const Palette& c = *g_c;
    auto field = Box(Corner(c, 8, 28), c.dew ? c.dew->field : Ink(c, 8));
    field.Height(28);
    field.BorderThickness({1, 1, 1, 1});
    field.BorderBrush(Brush(0));
    if (width) field.Width(width);
    else field.Padding({10, 0, 10, 0});
    auto row = HStack(3);
    row.VerticalAlignment(wux::VerticalAlignment::Center);
    row.HorizontalAlignment(wux::HorizontalAlignment::Center);
    wuxc::TextBox box;
    StyleTextBox(box, c);
    int digits = hi >= 1000 ? 4 : hi >= 100 ? 3 : 2;
    box.Width(7.0 * digits);
    box.TextAlignment(width ? wux::TextAlignment::Center : wux::TextAlignment::Right);
    box.InputScope(NumberScope());
    box.Text(std::to_wstring(value));
    row.Children().Append(box);
    if (unit && *unit) row.Children().Append(Text(unit, 12, c.faint));
    field.Child(row);
    auto current = std::make_shared<int>(value);
    auto set = [box, current, lo, hi, changed](int v) {
        v = std::clamp(v, lo, hi);
        box.Text(std::to_wstring(v));
        if (v == *current) return;
        *current = v;
        changed(v);
    };
    auto commit = [box, current, set] { set(TypedNumber(box, *current)); };
    OnHover(
        field, [field, cp = &c] { field.BorderBrush(Brush(Ink(*cp, 25))); }, [field] { field.BorderBrush(Brush(0)); });
    OnClick(field, [box] {
        box.Focus(wux::FocusState::Programmatic);
        box.SelectAll();
    });
    Keep(box.GotFocus(winrt::auto_revoke, [box](auto&&, auto&&) { box.SelectAll(); }));
    Keep(box.LostFocus(winrt::auto_revoke, [commit](auto&&, auto&&) { commit(); }));
    Keep(box.KeyDown(winrt::auto_revoke, [commit](auto&&, wux::Input::KeyRoutedEventArgs const& args) {
        if (args.Key() == winrt::Windows::System::VirtualKey::Enter) {
            args.Handled(true);
            commit();
        }
    }));
    Keep(field.PointerWheelChanged(winrt::auto_revoke, [field, current, set](auto&&, wux::Input::PointerRoutedEventArgs const& args) {
        args.Handled(true);
        int delta = args.GetCurrentPoint(field).Properties().MouseWheelDelta();
        if (delta) set(*current + (delta > 0 ? 1 : -1));
    }));
    return field;
}

// ---- panels, rows, section heads ----------------------------------------------------------

// A w5 panel, radius 12; its rows are parted by a w5 line. 이슬: a module, a lighter face
// with a light along its top, whose line between rows stops short of its sides; without
// `lines` the rows only stand apart.
wuxc::Border PanelOf(const std::vector<wux::FrameworkElement>& rows, bool lines = true) {
    const Palette& c = *g_c;
    auto panel = Box(c.dew ? kDewModule : 12, c.dew ? c.dew->mod : Ink(c, 5));
    auto stack = VStack(0);
    for (size_t i = 0; i < rows.size(); i++) {
        if (c.dew) {
            if (i && lines) {
                auto line = Box(0, c.dew->line);
                line.Height(1);
                line.Margin({12, 0, 12, 0});
                stack.Children().Append(line);
            }
            stack.Children().Append(rows[i]);
            continue;
        }
        wuxc::Border wrap;
        if (i) {
            wrap.BorderThickness({0, 1, 0, 0});
            wrap.BorderBrush(Brush(Ink(c, 5)));
        }
        wrap.Child(rows[i]);
        stack.Children().Append(wrap);
    }
    panel.Child(stack);
    if (c.dew) TopLine(panel, c.dew->lit);
    return panel;
}

// Title (13, 500) with a quieter line under it, then controls at the right.
wuxc::Grid OptionRow(const wux::FrameworkElement& lead, const std::wstring& title, const std::wstring& sub,
                     const std::vector<wux::FrameworkElement>& right) {
    const Palette& c = *g_c;
    wuxc::Grid g;
    g.ColumnSpacing(12);
    g.Padding({12, 8, 12, 8});
    g.MinHeight(48);
    int column = 0;
    auto add = [&](const wux::FrameworkElement& e, bool star) {
        wuxc::ColumnDefinition col;
        col.Width(star ? wux::GridLength{1, wux::GridUnitType::Star} : wux::GridLengthHelper::Auto());
        g.ColumnDefinitions().Append(col);
        e.VerticalAlignment(wux::VerticalAlignment::Center);
        wuxc::Grid::SetColumn(e, column++);
        g.Children().Append(e);
    };
    if (lead) add(lead, false);
    auto texts = VStack(1);
    if (!title.empty()) texts.Children().Append(Text(title, 13, c.fg, 500));
    if (!sub.empty()) texts.Children().Append(Wrapped(sub, 12, c.faint));
    add(texts, true);
    for (auto& e : right) add(e, false);
    return g;
}

wuxc::Grid SectionHead(const std::wstring& title) {
    const Palette& c = *g_c;
    auto g = Columns({-1}, 8);
    // 이슬 sets the title over the rows' words, which stand 12 inside their module.
    g.Margin(c.dew ? wux::Thickness{12, 14, 12, 6} : wux::Thickness{2, 16, 2, 6});
    g.Children().Append(Text(title, 12, c.muted, 600));
    return g;
}

// A key cap: w8, radius 4, height 20, 11 px 500 in the muted colour. 이슬: radius kDewKey (a
// capsule would read as a badge, not a key) and the words' own colour.
wuxc::Border KeyCap(const std::wstring& label) {
    const Palette& c = *g_c;
    auto cap = Box(c.dew ? kDewKey : 4, c.dew ? c.dew->kbd : Ink(c, 8));
    cap.Height(20);
    cap.Padding({6, 0, 6, 0});
    cap.Child(Text(label, 11, c.dew ? c.fg : c.muted, 500));
    return cap;
}

// ---- the row slider: name and value on one line, a thin track, a tick at the value -------
// 이슬: a quiet line of name and value over a thick capsule whose fill carries a glyph.

struct Slider {
    struct State {
        int value = 0, wheel = 0;
        bool dragging = false, typing = false;
        wuxc::Border fill{nullptr}, tick{nullptr};
        wuxc::TextBlock text{nullptr}, mark{nullptr};  // mark: 이슬's glyph in the fill
        wuxc::TextBox box{nullptr};
        bool percent = true;
        // The track's width, and how much of it the fill has at 0: nothing, or in 이슬 its
        // round end, which the value moves from one end of the track to the other.
        double track = kTrack, cap = 0;
        const Palette* c = nullptr;
        std::function<void(int)> changed;
    };
    std::shared_ptr<State> s;
    wuxc::StackPanel root{nullptr};

    static void Show(State& s, int v) {
        s.value = v;
        double x = s.cap + (s.track - s.cap) * std::clamp(v, 0, 100) / 100.0;
        s.fill.Width(v < 0 ? 0 : x);
        if (s.tick) s.tick.Margin({std::clamp(x - 1, 0.0, s.track - 2), 0, 0, 0});
        if (s.mark) s.mark.Foreground(Brush(v < 0 ? s.c->faint : s.c->dew->onAccent));
        s.text.Text(v < 0 ? std::wstring(L"—") : s.percent ? Format(L"%d %%", v) : std::to_wstring(v));
    }
    void Set(int v) {
        if (!s->dragging && !s->typing) Show(*s, v);
    }
};

// The value: a number, or a box to type one into after a press.
void ValueField(Slider::State& s, const wuxc::Grid& host, double size, uint32_t color, int weight) {
    host.Background(Brush(0));
    s.text = Text(L"", size, color, weight);
    s.text.HorizontalAlignment(wux::HorizontalAlignment::Right);
    s.box = wuxc::TextBox();
    StyleTextBox(s.box, *s.c);
    s.box.FontWeight(Weight(weight));
    s.box.FontSize(size);
    s.box.Width(30);
    s.box.TextAlignment(wux::TextAlignment::Right);
    s.box.InputScope(NumberScope());
    s.box.Visibility(wux::Visibility::Collapsed);
    host.Children().Append(s.text);
    host.Children().Append(s.box);
}

// The default style's slider: a glyph, the name and the value, then a thin track with a tick.
void DressSlider(Slider& sl, const wuxc::Grid& valueHost, const wuxc::Grid& track, PCWSTR glyph,
                 const std::wstring& name, bool sub, const wux::FrameworkElement& extra) {
    auto& s = *sl.s;
    const Palette& c = *s.c;
    auto top = Columns({0, -1, 0, 0}, 8);
    top.Height(sub ? 20 : 22);
    top.Children().Append(Glyph(glyph, 14, c.muted));
    top.Children().Append(InColumn(Text(name, sub ? 12 : 13, sub ? c.muted : c.fg), 1));
    ValueField(s, valueHost, sub ? 12 : 13, c.fg, 600);
    top.Children().Append(InColumn(valueHost, 2));
    if (extra) top.Children().Append(InColumn(extra, 3));
    sl.root.Children().Append(top);

    track.Height(14);
    track.Width(kTrack);
    track.HorizontalAlignment(wux::HorizontalAlignment::Left);
    track.Background(Brush(0));
    auto line = Box(2, Ink(c, 8));
    line.Height(4);
    line.VerticalAlignment(wux::VerticalAlignment::Center);
    s.fill = Box(2, c.accent);
    s.fill.HorizontalAlignment(wux::HorizontalAlignment::Left);
    line.Child(s.fill);
    s.tick = Box(1, c.fg);
    s.tick.Width(2);
    s.tick.Height(14);
    s.tick.HorizontalAlignment(wux::HorizontalAlignment::Left);
    s.tick.IsHitTestVisible(false);
    track.Children().Append(line);
    track.Children().Append(s.tick);
    sl.root.Children().Append(track);
}

// 이슬's slider: the name and the value in the quiet colour, then a groove kDewFat tall with
// the accent filling it up to the value. The fill is never shorter than its round end, so
// the glyph in it always lies on the accent.
void DressDewSlider(Slider& sl, const wuxc::Grid& valueHost, const wuxc::Grid& track, PCWSTR glyph,
                    const std::wstring& name, const wux::FrameworkElement& extra) {
    auto& s = *sl.s;
    const Palette& c = *s.c;
    const DewInk& d = *c.dew;
    s.track = kDewInner - 24;
    s.cap = kDewFat;
    auto top = Columns({-1, 0, 0}, 8);
    top.Height(20);
    sl.root.Spacing(2);  // with the name's line of 16 in that 20, 4 from the name to the groove
    top.Children().Append(Text(name, 12, c.muted));
    ValueField(s, valueHost, 12, c.muted, 400);
    top.Children().Append(InColumn(valueHost, 1));
    if (extra) top.Children().Append(InColumn(extra, 2));
    sl.root.Children().Append(top);

    track.Height(kDewFat);
    track.Width(s.track);
    track.HorizontalAlignment(wux::HorizontalAlignment::Left);
    track.Background(Brush(0));
    auto well = Box(kDewFat / 2, d.well);
    TopLine(well, d.wellTop);
    s.fill = Box(kDewFat / 2, c.accent);
    s.fill.HorizontalAlignment(wux::HorizontalAlignment::Left);
    s.fill.BorderThickness({0, 1, 0, 1});
    s.fill.BorderBrush(Downward({{0, d.fillTop}, {1, d.fillBottom}}));
    s.fill.BackgroundSizing(wuxc::BackgroundSizing::OuterBorderEdge);
    s.mark = Glyph(glyph, 14, d.onAccent);
    s.mark.Width(kDewFat);
    s.mark.TextAlignment(wux::TextAlignment::Center);
    s.mark.HorizontalAlignment(wux::HorizontalAlignment::Left);
    s.mark.IsHitTestVisible(false);
    track.Children().Append(well);
    track.Children().Append(s.fill);
    track.Children().Append(s.mark);
    sl.root.Children().Append(track);
}

// `sub`: the quieter contrast line under a monitor (20 high, 12 px, the value in fg). In 이슬
// the monitor's own slider carries the sun and a `sub` one its own glyph.
Slider MakeSlider(PCWSTR glyph, const std::wstring& name, int value, bool percent, bool sub,
                  const wux::FrameworkElement& extra, std::function<void(int)> changed) {
    const Palette& c = *g_c;
    Slider sl;
    sl.s = std::make_shared<Slider::State>();
    auto s = sl.s;
    s->percent = percent;
    s->c = &c;
    s->changed = std::move(changed);
    sl.root = VStack(4);
    wuxc::Grid valueHost, track;
    if (c.dew) DressDewSlider(sl, valueHost, track, sub ? glyph : kGlyphSun, name, extra);
    else DressSlider(sl, valueHost, track, glyph, name, sub, extra);
    Slider::Show(*s, value);

    auto setTo = [s](int v) {
        v = std::clamp(v, 0, 100);
        if (v == s->value) return;
        Slider::Show(*s, v);
        s->changed(v);
    };
    auto atX = [s, setTo](double x) { setTo(int(std::lround((x - s->cap / 2) / (s->track - s->cap) * 100))); };
    Keep(track.PointerPressed(winrt::auto_revoke, [s, track, atX](auto&&, wux::Input::PointerRoutedEventArgs const& args) {
        args.Handled(true);
        s->dragging = track.CapturePointer(args.Pointer());
        atX(args.GetCurrentPoint(track).Position().X);
    }));
    Keep(track.PointerMoved(winrt::auto_revoke, [s, track, atX](auto&&, wux::Input::PointerRoutedEventArgs const& args) {
        if (s->dragging) atX(args.GetCurrentPoint(track).Position().X);
    }));
    Keep(track.PointerReleased(winrt::auto_revoke, [s, track](auto&&, wux::Input::PointerRoutedEventArgs const& args) {
        s->dragging = false;
        track.ReleasePointerCapture(args.Pointer());
    }));
    Keep(track.PointerCaptureLost(winrt::auto_revoke, [s](auto&&, auto&&) { s->dragging = false; }));
    Keep(sl.root.PointerWheelChanged(winrt::auto_revoke, [s, setTo, root = sl.root](auto&&, wux::Input::PointerRoutedEventArgs const& args) {
        args.Handled(true);
        int notches = Notches(s->wheel, args.GetCurrentPoint(root).Properties().MouseWheelDelta());
        if (notches && s->value >= 0) setTo(s->value + notches);
    }));
    // Pressing the value types one; Enter or leaving keeps it, Escape drops it.
    auto endTyping = [s, setTo](bool keep) {
        if (!s->typing) return;
        s->typing = false;
        int v = TypedNumber(s->box, s->value);
        s->box.Visibility(wux::Visibility::Collapsed);
        s->text.Visibility(wux::Visibility::Visible);
        if (keep) setTo(v);
    };
    OnClick(valueHost, [s] {
        if (s->typing || s->value < 0) return;
        s->typing = true;
        s->box.Text(std::to_wstring(s->value));
        s->text.Visibility(wux::Visibility::Collapsed);
        s->box.Visibility(wux::Visibility::Visible);
        s->box.Focus(wux::FocusState::Programmatic);
        s->box.SelectAll();
    });
    Keep(s->box.LostFocus(winrt::auto_revoke, [endTyping](auto&&, auto&&) { endTyping(true); }));
    Keep(s->box.KeyDown(winrt::auto_revoke, [endTyping](auto&&, wux::Input::KeyRoutedEventArgs const& args) {
        auto key = args.Key();
        if (key == winrt::Windows::System::VirtualKey::Enter || key == winrt::Windows::System::VirtualKey::Escape) {
            args.Handled(true);
            endTyping(key == winrt::Windows::System::VirtualKey::Enter);
        }
    }));
    return sl;
}

// ============================================================================
// Hotkeys and the one-flyout rule, on a message-only window of the taskbar thread
// ============================================================================

// Every Bloom add-on's flyout window carries this title; its class is the add-on's own.
constexpr PCWSTR kFlyoutTitle = L"Bloom.Addon.Flyout";
constexpr PCWSTR kFlyoutClass = L"Bloom.Addon.brightness.Flyout";
constexpr int kKeyUp = 1, kKeyDown = 2;

HWND g_flyoutWnd;  // taskbar thread
bool g_keyBusy[2];  // registering failed: another program holds the combination
int g_recording;    // 0, or kKeyUp / kKeyDown while that field waits for a combination

UINT CloseFlyoutMsg() {
    static UINT msg = RegisterWindowMessageW(L"Bloom.Addon.CloseFlyout");
    return msg;
}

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

LRESULT CALLBACK FlyoutWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == CloseFlyoutMsg()) {
        if (!g_unloading) ClosePanel();
        return 0;
    }
    if (msg == WM_HOTKEY) {
        if (!g_unloading && (wParam == kKeyUp || wParam == kKeyDown))
            StepAll(wParam == kKeyUp ? g_prefs.keyStep : -g_prefs.keyStep);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void CreateFlyoutWindow() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = FlyoutWndProc;
    wc.hInstance = ModuleInstance();
    wc.lpszClassName = kFlyoutClass;
    RegisterClassExW(&wc);
    g_flyoutWnd = CreateWindowExW(0, kFlyoutClass, kFlyoutTitle, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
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

// Before this add-on's window opens, every other add-on's closes.
void CloseOtherFlyouts() {
    for (HWND w = nullptr; (w = FindWindowExW(HWND_MESSAGE, w, nullptr, kFlyoutTitle));)
        if (w != g_flyoutWnd) PostMessageW(w, CloseFlyoutMsg(), 0, 0);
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
        g_dimFrom[std::wstring(entry.Key())] = std::clamp(int(entry.Value().GetNumber()), 0, 100);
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
void BackFromDim(uint64_t readAt) {
    g_backRead = false;
    if (g_dimmed || g_dimFrom.empty()) return;
    bool back = false;
    for (auto& m : g_mons) {
        auto it = g_dimFrom.find(m.id);
        if (it == g_dimFrom.end() || !m.ok || m.changedAt > readAt) continue;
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

// ---- the window's shadows ----------------------------------------------------------------
// 이슬's two shadows are drawn in a window of their own that lies around the flyout's: layered,
// so only the shadows show, and passed through by the mouse, so a press on a shadow reaches
// what is under it, the taskbar's buttons among them. Room for them inside the flyout would
// take those presses and could not reach over the taskbar at all. The window stands over the
// flyout's and is clear where the glass is, so the glass does not blur its own shadows into
// itself.

// This thread's XAML popup windows: flyouts and tooltips.
template <class F>
void EachPopupWindow(F&& each) {
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND window, LPARAM param) -> BOOL {
            wchar_t name[32];
            if (GetClassNameW(window, name, ARRAYSIZE(name)) && wcscmp(name, L"Xaml_WindowedPopupClass") == 0)
                (*static_cast<std::remove_reference_t<F>*>(reinterpret_cast<void*>(param)))(window);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(static_cast<void*>(&each)));
}

// The flyout's own window: the smallest of this thread's popup windows that can hold its
// content. XAML can make the window larger than what it holds: explorer's leaves room for a
// shadow, a little above the content, more beside it and most below.
HWND PopupWindowOf(const wux::FrameworkElement& content) {
    double scale = 1;
    try {
        if (auto root = content.XamlRoot()) scale = root.RasterizationScale();
    } catch (...) {
    }
    LONG width = std::lround(content.ActualWidth() * scale), height = std::lround(content.ActualHeight() * scale);
    HWND found = nullptr;
    LONG least = 0;
    EachPopupWindow([&](HWND window) {
        RECT r;
        if (!IsWindowVisible(window) || !GetWindowRect(window, &r) || r.right - r.left < width - 2 ||
            r.bottom - r.top < height - 2)
            return;
        LONG area = (r.right - r.left) * (r.bottom - r.top);
        if (found && area >= least) return;
        found = window;
        least = area;
    });
    return found;
}

// Whether `content` lies in the window at `r` on the screen, give or take a pixel of rounding,
// and then how far in from the window's edges (`inset`). Its place on the screen is its place
// in the taskbar's XAML root, which begins at the taskbar window's corner.
bool LiesIn(const wux::FrameworkElement& content, HWND taskbar, const RECT& r, RECT& inset) {
    RECT bar;
    try {
        auto root = content.XamlRoot();
        if (!root || !GetWindowRect(taskbar, &bar)) return false;
        double scale = root.RasterizationScale();
        auto box = content.TransformToVisual(nullptr).TransformBounds(
            {0, 0, float(content.ActualWidth()), float(content.ActualHeight())});
        RECT b{bar.left + std::lround(box.X * scale), bar.top + std::lround(box.Y * scale),
               bar.left + std::lround((box.X + box.Width) * scale),
               bar.top + std::lround((box.Y + box.Height) * scale)};
        if (b.left < r.left - 1 || b.top < r.top - 1 || b.right > r.right + 1 || b.bottom > r.bottom + 1) return false;
        inset = {std::max(b.left - r.left, 0L), std::max(b.top - r.top, 0L), std::max(r.right - b.right, 0L),
                 std::max(r.bottom - b.bottom, 0L)};
        return true;
    } catch (...) {
        return false;
    }
}

void CALLBACK ShadeMoved(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);

struct DewShade {
    HWND window = nullptr, popup = nullptr;  // the shadows' window, and the flyout's, which it follows
    HWND taskbar = nullptr;                  // the flyout's, whose XAML root holds the bubble
    wux::FrameworkElement bubble{nullptr};   // the bubble, until it is found in the flyout's window
    RECT inset{};                            // then how far in from that window's edges it lies
    const DewInk* ink = nullptr;
    RECT drawn{};      // the flyout's window as the shadows were last laid around it
    double scale = 1;  // the flyout's pixels to a DIP
    HWINEVENTHOOK moves = nullptr;
    // They come in over kFadeMs once the window, which fades in itself, has begun to show:
    // before that they would stand around nothing.
    static constexpr double kFadeAfterMs = 110, kFadeMs = 170;
    BYTE alpha = 0;
    ULONGLONG shownAt = 0;
    winrt::Windows::System::DispatcherQueueTimer fade{nullptr};
    winrt::Windows::System::DispatcherQueueTimer::Tick_revoker fadeTick;

    DewShade() = default;
    DewShade(const DewShade&) = delete;
    DewShade& operator=(const DewShade&) = delete;
    ~DewShade() { Drop(); }

    // Once the flyout holding `content` has opened from `bar`.
    void Show(const wux::FrameworkElement& content, HWND bar, const DewInk& of) {
        Drop();
        popup = PopupWindowOf(content);
        if (!popup) {
            Wh_Log(L"no flyout window to lay the shadows around");
            return;
        }
        window =
            CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                            L"STATIC", nullptr, WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
        if (!window) {
            Wh_Log(L"no shadow window: %u", GetLastError());
            return;
        }
        ink = &of;
        bubble = content;
        taskbar = bar;
        try {
            if (auto root = content.XamlRoot()) scale = root.RasterizationScale();
        } catch (...) {
        }
        moves = SetWinEventHook(EVENT_OBJECT_HIDE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, ShadeMoved,
                                GetCurrentProcessId(), GetCurrentThreadId(), WINEVENT_OUTOFCONTEXT);
        shownAt = GetTickCount64();
        if (auto queue = g_queue) {
            fade = queue.CreateTimer();
            fade.Interval(std::chrono::milliseconds(16));
            fadeTick = fade.Tick(winrt::auto_revoke, [this](auto&&, auto&&) { Fade(); });
            fade.Start();
        } else {
            alpha = 255;
        }
        Follow();
    }

    // The flyout's window moved, changed size or went.
    void Follow() {
        if (!window) return;
        RECT r;
        if (!IsWindowVisible(popup) || !GetWindowRect(popup, &r)) {
            ShowWindow(window, SW_HIDE);
            drawn = {};
            return;
        }
        if (EqualRect(&r, &drawn)) return;
        // As it opens the window can stand apart from the bubble until XAML moves it there.
        if (bubble) {
            if (!LiesIn(bubble, taskbar, r, inset)) return;
            bubble = nullptr;
        }
        Draw({r.left + inset.left, r.top + inset.top, r.right - inset.right, r.bottom - inset.bottom});
        drawn = r;
    }

    void Drop() {
        if (fade) fade.Stop();
        fadeTick.revoke();
        fade = nullptr;
        if (moves) UnhookWinEvent(moves);
        if (window) DestroyWindow(window);
        moves = nullptr;
        window = popup = taskbar = nullptr;
        bubble = nullptr;
        inset = drawn = {};
        alpha = 0;
    }

private:
    void Fade() {
        double done = std::clamp((double(GetTickCount64() - shownAt) - kFadeAfterMs) / kFadeMs, 0.0, 1.0);
        alpha = BYTE(255 * done * done * (3 - 2 * done) + 0.5);
        if (window) {
            BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
            UpdateLayeredWindow(window, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &blend, ULW_ALPHA);
        }
        if (done >= 1 && fade) fade.Stop();
    }

    // Both shadows of the bubble at `r` on the screen, whose glass lies a DIP inside its
    // dark line. A shadow is the glass's shape blurred: the wide one's corners are lost in its
    // blur, so it is the box's two blurred edges multiplied; the short one keeps the corners,
    // as the blur of the distance to the rounded box.
    void Draw(const RECT& r) {
        LONG width = r.right - r.left, height = r.bottom - r.top;
        // Their reach on each side: kDewReach of the wide one's blur, and no further than the
        // monitor's edge, so they do not lie on the next monitor.
        double reach = kDewWide.blur * kDewReach;
        RECT room{std::lround(reach * scale), std::lround((reach - kDewWide.down) * scale), std::lround(reach * scale),
                  std::lround((reach + kDewWide.down) * scale)};
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) {
            room.left = std::clamp(r.left - mi.rcMonitor.left, 0L, room.left);
            room.top = std::clamp(r.top - mi.rcMonitor.top, 0L, room.top);
            room.right = std::clamp(mi.rcMonitor.right - r.right, 0L, room.right);
            room.bottom = std::clamp(mi.rcMonitor.bottom - r.bottom, 0L, room.bottom);
        }
        SIZE size{width + room.left + room.right, height + room.top + room.bottom};
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), size.cx, -size.cy, 1, 32, BI_RGB};
        void* memory = nullptr;
        HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &memory, nullptr, 0);
        if (!bitmap) return;
        auto* bits = static_cast<uint32_t*>(memory);

        // The glass in the bitmap, as its middle, its half size less the corner, and the corner.
        double cx = room.left + width / 2.0, cy = room.top + height / 2.0, corner = kDewWindow * scale;
        double hx = width / 2.0 - scale - corner, hy = height / 2.0 - scale - corner;
        // How far a point is outside the glass moved `down`; negative inside it.
        auto outside = [&](double x, double y, double down) {
            double qx = std::abs(x - cx) - hx, qy = std::abs(y - cy - down) - hy;
            return std::hypot(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - corner;
        };
        // What a blur that fades over `blur` leaves of a shape `beyond` its edge.
        auto left = [](double beyond, double blur) {
            return 0.5 * std::erfc(beyond / (blur / 2 * 1.4142135623730951));
        };
        double wideBlur = kDewWide.blur * scale, footBlur = kDewFoot.blur * scale;
        std::vector<double> across(size.cx), along(size.cy);
        for (LONG x = 0; x < size.cx; x++)
            across[x] = left(std::abs(x + 0.5 - cx) - hx - corner, wideBlur) -
                        left(std::abs(x + 0.5 - cx) + hx + corner, wideBlur);
        for (LONG y = 0; y < size.cy; y++) {
            double from = y + 0.5 - cy - kDewWide.down * scale;
            along[y] = left(std::abs(from) - hy - corner, wideBlur) - left(std::abs(from) + hy + corner, wideBlur);
        }
        double wideAlpha = (ink->castWide >> 24) / 255.0, footAlpha = (ink->castFoot >> 24) / 255.0;
        double red = (ink->castWide >> 16 & 0xFF), green = (ink->castWide >> 8 & 0xFF), blue = (ink->castWide & 0xFF);
        for (LONG y = 0; y < size.cy; y++) {
            for (LONG x = 0; x < size.cx; x++) {
                double clear = std::clamp(outside(x + 0.5, y + 0.5, 0) + 0.5, 0.0, 1.0);  // 0 on the glass
                uint32_t pixel = 0;
                if (clear > 0) {
                    double wide = wideAlpha * across[x] * along[y];
                    double foot = footAlpha * left(outside(x + 0.5, y + 0.5, kDewFoot.down * scale), footBlur);
                    double a = (1 - (1 - wide) * (1 - foot)) * clear;
                    pixel = uint32_t(a * 255 + 0.5) << 24 | uint32_t(a * red + 0.5) << 16 |
                            uint32_t(a * green + 0.5) << 8 | uint32_t(a * blue + 0.5);
                }
                bits[y * size.cx + x] = pixel;
            }
        }

        HDC dc = CreateCompatibleDC(nullptr);
        HGDIOBJ old = SelectObject(dc, bitmap);
        POINT at{r.left - room.left, r.top - room.top}, source{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, &at, &size, dc, &source, 0, &blend, ULW_ALPHA);
        SelectObject(dc, old);
        DeleteDC(dc);
        DeleteObject(bitmap);
        if (!IsWindowVisible(window))
            SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
};

enum class Page { kMain, kSettings, kConfirmOff };

struct PanelState {
    HWND taskbar = nullptr;
    const Palette* c = &kDark;
    wuxc::Flyout flyout{nullptr};
    wuxc::Border bubble{nullptr}, headHost{nullptr}, pageHost{nullptr};
    Page page = Page::kMain;
    std::set<std::wstring> open;  // monitors whose contrast and power are shown
    std::map<std::wstring, Slider> sliders, contrasts;
    std::vector<std::wstring> listed;  // ids on the page, to tell when to rebuild it
    std::wstring offId;                // the monitor the confirm page turns off; empty = every screen
    // Revoked before Hide: Closed comes after it, by when an unload may have freed the handler.
    wuxc::Primitives::FlyoutBase::Opened_revoker opened;
    wuxc::Primitives::FlyoutBase::Closing_revoker closing;
    wuxc::Primitives::FlyoutBase::Closed_revoker closed;
    DewShade shade;  // 이슬's shadows, while the flyout is open
};
std::unique_ptr<PanelState> g_panel;

void CALLBACK ShadeMoved(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG, DWORD, DWORD) {
    if (object == OBJID_WINDOW && g_panel && window == g_panel->shade.popup) g_panel->shade.Follow();
}
uint64_t g_panelClosedAt = 0;

void ShowPage(Page page);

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

wux::FrameworkElement BuildMonitorRow(const Mon& m) {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    std::wstring id = m.id;
    auto row = VStack(0);
    bool open = p.open.contains(id);
    row.Padding(c.dew ? wux::Thickness{12, 4, 12, open ? 8.0 : 4.0} : wux::Thickness{12, 10, 12, 12});
    wux::FrameworkElement chevron{nullptr};
    if (!m.internal) {
        auto more = MakeButton(Kind::kGhost, open ? kGlyphUp : kGlyphDown, L"", true,
                               [id] {
                                   if (!g_panel) return;
                                   if (!g_panel->open.erase(id)) g_panel->open.insert(id);
                                   ShowPage(Page::kMain);
                               },
                               c.dew ? 20 : 24);
        if (!c.dew) more.root.Margin({0, 0, -4, 0});
        if (open) more.root.Background(Brush(c.dew ? c.dew->wash : Ink(c, 8)));
        SetTip(more.root, T(L"대비와 전원", L"Contrast & power"));
        chevron = more.root;
    }
    auto slider = MakeSlider(m.internal ? kGlyphLaptop : kGlyphMonitor, m.name, m.value, true, false, chevron,
                             [id](int v) { ChangeOne(id, v); });
    row.Children().Append(slider.root);
    p.sliders[id] = slider;
    if (open) {
        auto more = VStack(10);
        more.Margin({0, c.dew ? 10.0 : 12.0, 0, 0});
        if (m.contrastOk) {
            auto contrast = MakeSlider(kGlyphContrast, T(L"대비", L"Contrast"), m.contrast, false, true, nullptr,
                                       [id](int v) { ChangeContrast(id, v); });
            more.Children().Append(contrast.root);
            p.contrasts[id] = contrast;
        }
        auto act = HStack(10);
        auto off = MakeButton(Kind::kSolid, kGlyphPower, T(L"이 모니터 끄기", L"Turn off this monitor"), true,
                              [id] { ConfirmOff(id); });
        act.Children().Append(off.root);
        act.Children().Append(Text(T(L"전원 버튼으로 다시 켭니다", L"Use the monitor's power button to turn it back on"), 12, c.faint));
        more.Children().Append(act);
        row.Children().Append(more);
    }
    return row;
}

std::wstring IdleFoot() {
    return g_prefs.idleOn ? Format(T(L"%d분 뒤 %d %%", L"%d %% after %d min"), g_korean ? g_prefs.idleMinutes : g_prefs.idleLevel,
                                   g_korean ? g_prefs.idleLevel : g_prefs.idleMinutes)
                          : std::wstring(T(L"유휴 시 어둡게 꺼짐", L"Idle dimming off"));
}

wux::UIElement BuildMain() {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto page = VStack(0);
    p.sliders.clear();
    p.contrasts.clear();
    p.listed = ListedIds();

    std::vector<wux::FrameworkElement> rows;
    std::vector<std::wstring> off;
    for (auto& m : g_mons) {
        if (!m.ok) off.push_back(m.name);
        else if (Shown(m)) rows.push_back(BuildMonitorRow(m));
    }
    if (rows.empty()) {
        auto empty = OptionRow(Glyph(kGlyphMonitor, 14, c.muted), L"",
                               !g_scanned ? T(L"모니터를 찾는 중…", L"Searching for monitors…")
                               : off.empty() ? T(L"보이게 둔 모니터가 없습니다. 설정에서 고릅니다.",
                                                 L"No monitors are set to visible. Choose monitors in Settings.")
                                             : T(L"밝기를 바꿀 수 있는 모니터가 없습니다.",
                                                 L"No monitors with adjustable brightness found."),
                               {});
        rows.push_back(empty);
    }
    // 이슬: one module right under the head, the monitors 10 apart in it with no line between
    // and 12 from its edge to the first name and from the last groove.
    auto list = PanelOf(rows, !c.dew);
    if (c.dew) list.Padding({0, 6, 0, 8});
    else list.Margin({0, 8, 0, 0});
    page.Children().Append(list);

    // Monitors that do not answer: say why, with a way to look again.
    if (!off.empty()) {
        std::wstring names;
        for (auto& n : off) names += (names.empty() ? L"" : L", ") + n;
        auto notice = Box(c.dew ? kDewModule : 12, c.dew ? c.dew->mod : Ink(c, 5));
        notice.Margin({0, c.dew ? kDewGap : 8, 0, 0});
        notice.Padding({12, 10, 10, 10});
        auto line = Columns({0, -1, 0}, 10);
        line.Children().Append(Glyph(kGlyphMonitor, 14, c.muted));
        line.Children().Append(InColumn(
            Wrapped(g_korean ? Format(L"%s%s DDC/CI가 꺼져 있어 밝기를 바꿀 수 없습니다. 모니터 메뉴에서 켜십시오.",
                                      names.c_str(), Topic(names))
                             : Format(L"%s: DDC/CI is off, so its brightness cannot be set. Turn it on in the "
                                      L"monitor's menu.",
                                      names.c_str()),
                    12, c.muted),
            1));
        auto again = MakeButton(Kind::kSolid, nullptr, T(L"다시 찾기", L"Rescan"), true, [] { RequestScan(); });
        again.root.VerticalAlignment(wux::VerticalAlignment::Center);
        line.Children().Append(InColumn(again.root, 2));
        notice.Child(line);
        if (c.dew) TopLine(notice, c.dew->lit);
        page.Children().Append(notice);
    }

    wuxc::Border foot;
    if (c.dew) {
        // On the glass under the module, with no line: its words under the module's.
        foot.Padding({12, 8, 8, 6});
    } else {
        foot.BorderThickness({0, 1, 0, 0});
        foot.BorderBrush(Brush(Ink(c, 8)));
        foot.Padding({4, 8, 4, 0});
        foot.Margin({0, 8, 0, 0});
    }
    auto footRow = Columns({0, -1, 0}, 8);
    footRow.Children().Append(Glyph(kGlyphIdle, 12, c.faint));
    footRow.Children().Append(InColumn(Text(IdleFoot(), 12, c.faint), 1));
    auto keys = HStack(4);
    auto& up = g_prefs.up;
    auto& down = g_prefs.down;
    if (up.vk && down.vk && up.mods == down.mods) {
        auto parts = KeyParts(up);
        parts.push_back(KeyName(down.vk));
        for (auto& k : parts) keys.Children().Append(KeyCap(k));
    } else {
        for (auto* k : {&up, &down})
            if (k->vk)
                for (auto& part : KeyParts(*k)) keys.Children().Append(KeyCap(part));
    }
    footRow.Children().Append(InColumn(keys, 2));
    foot.Child(footRow);
    page.Children().Append(foot);
    return page;
}

// New numbers into the open main page; a changed list rebuilds it.
void RefreshMain() {
    if (!g_panel || g_panel->page != Page::kMain) return;
    auto& p = *g_panel;
    if (p.listed != ListedIds()) {
        ShowPage(Page::kMain);
        return;
    }
    for (auto& m : g_mons) {
        if (auto it = p.sliders.find(m.id); it != p.sliders.end()) it->second.Set(m.value);
        if (auto it = p.contrasts.find(m.id); it != p.contrasts.end()) it->second.Set(m.contrast);
    }
}

// ---- settings page --------------------------------------------------------------------

// A hotkey field: its key caps; pressed, it waits for the next combination.
wuxc::UserControl HotKeyField(int which) {
    const Palette& c = *g_c;
    HotKey key = which == kKeyUp ? g_prefs.up : g_prefs.down;
    bool recording = g_recording == which;
    wuxc::UserControl field;
    field.IsTabStop(true);
    field.UseSystemFocusVisuals(false);
    auto box = Box(Corner(c, 8, 28), c.dew ? c.dew->field : Ink(c, 8));
    box.Height(28);
    box.Padding({recording ? 8.0 : 6.0, 0, recording ? 10.0 : 6.0, 0});
    box.BorderThickness({1, 1, 1, 1});
    box.BorderBrush(Brush(recording ? Ink(c, 25) : 0));
    auto row = HStack(4);
    row.VerticalAlignment(wux::VerticalAlignment::Center);
    if (recording) {
        auto caret = Box(0, c.accent);
        caret.Width(1.5);
        caret.Height(14);
        row.Children().Append(caret);
        row.Children().Append(Text(T(L"키를 누르십시오", L"Press keys"), 12, c.faint));
    } else if (key.vk) {
        for (auto& part : KeyParts(key)) row.Children().Append(KeyCap(part));
    } else {
        row.Children().Append(Text(T(L"없음", L"None"), 12, c.faint));
    }
    box.Child(row);
    field.Content(box);
    if (!recording)
        OnHover(
            box, [box, cp = &c] { box.BorderBrush(Brush(Ink(*cp, 25))); }, [box] { box.BorderBrush(Brush(0)); });
    OnClick(box, [which] {
        g_recording = g_recording == which ? 0 : which;
        RegisterKeys();
        ShowPage(Page::kSettings);
    });
    if (recording) {
        Keep(field.Loaded(winrt::auto_revoke, [field](auto&&, auto&&) { field.Focus(wux::FocusState::Programmatic); }));
        Keep(field.LostFocus(winrt::auto_revoke, [](auto&&, auto&&) {
            if (!g_recording) return;
            g_recording = 0;
            RegisterKeys();
            Post([] {
                if (g_panel && g_panel->page == Page::kSettings) ShowPage(Page::kSettings);
            });
        }));
        Keep(field.PreviewKeyDown(winrt::auto_revoke, [which](auto&&, wux::Input::KeyRoutedEventArgs const& args) {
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
            Post([] {
                if (g_panel && g_panel->page == Page::kSettings) ShowPage(Page::kSettings);
            });
        }));
    }
    return field;
}

wux::UIElement Scrolled(const wux::UIElement& content, double maxHeight) {
    wuxc::ScrollViewer scroll;
    scroll.MaxHeight(maxHeight);
    scroll.HorizontalScrollBarVisibility(wuxc::ScrollBarVisibility::Disabled);
    scroll.VerticalScrollBarVisibility(wuxc::ScrollBarVisibility::Auto);
    scroll.Content(content);
    return scroll;
}

void PrefsChanged() {
    SavePrefs();
    for (auto& m : g_mons) m.value = FromHw(m, m.hw);
    PaintWidgets(true);
}

wux::UIElement BuildSettings() {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto page = VStack(0);

    page.Children().Append(SectionHead(T(L"작업표시줄", L"Taskbar")));
    auto number = MakeSegment({T(L"첫 모니터", L"First monitor"), T(L"평균", L"Average")}, g_prefs.pillNumber, [](int i) {
        g_prefs.pillNumber = i;
        PrefsChanged();
    });
    auto wheel = NumberBox(g_prefs.wheelStep, 1, 25, L"%", [](int v) {
        g_prefs.wheelStep = v;
        SavePrefs();
    });
    page.Children().Append(PanelOf({OptionRow(nullptr, T(L"알약 숫자", L"Pill number"), L"", {number.root}),
                                     OptionRow(nullptr, T(L"휠 한 칸", L"Wheel step"), L"", {wheel})}));

    if (!g_mons.empty()) {
        page.Children().Append(SectionHead(T(L"범위 맞추기", L"Brightness range")));
        std::vector<wux::FrameworkElement> rows;
        for (auto& m : g_mons) {
            std::wstring id = m.id;
            MonPref mp = PrefOf(id);
            auto range = HStack(4);
            range.VerticalAlignment(wux::VerticalAlignment::Center);
            range.Children().Append(NumberBox(mp.lo, 0, 99, L"", [id](int v) {
                auto& e = EditPref(id);
                e.lo = v;
                e.hi = std::max(e.hi, v + 1);
                PrefsChanged();
            }, 46));
            range.Children().Append(Text(L"–", 12, c.faint));
            range.Children().Append(NumberBox(mp.hi, 1, 100, L"", [id](int v) {
                auto& e = EditPref(id);
                e.hi = v;
                e.lo = std::min(e.lo, v - 1);
                PrefsChanged();
            }, 46));
            auto eye = MakeButton(Kind::kGhost, mp.hidden ? kGlyphHide : kGlyphView, L"", true, [id] {
                auto& e = EditPref(id);
                e.hidden = !e.hidden;
                PrefsChanged();
                ShowPage(Page::kSettings);
            });
            SetTip(eye.root, mp.hidden ? T(L"창에 보이기", L"Show in window") : T(L"창에서 숨기기", L"Hide from window"));
            auto lead = Glyph(m.internal ? kGlyphLaptop : kGlyphMonitor, 14, c.muted);
            auto row = OptionRow(lead, m.name, m.ok ? L"" : T(L"DDC/CI 꺼짐", L"DDC/CI off"), {range, eye.root});
            if (mp.hidden) row.Opacity(0.6);
            rows.push_back(row);
        }
        page.Children().Append(PanelOf(rows));
    }

    page.Children().Append(SectionHead(T(L"단축키", L"Shortcuts")));
    auto keyRow = [&](int which, PCWSTR title) {
        bool busy = g_keyBusy[which - 1];
        return OptionRow(nullptr, title, busy ? T(L"다른 프로그램이 사용 중", L"Used by another app") : L"",
                         {HotKeyField(which)});
    };
    auto step = NumberBox(g_prefs.keyStep, 1, 50, L"%", [](int v) {
        g_prefs.keyStep = v;
        SavePrefs();
    });
    page.Children().Append(PanelOf({keyRow(kKeyUp, T(L"밝게", L"Brighter")), keyRow(kKeyDown, T(L"어둡게", L"Dimmer")),
                                     OptionRow(nullptr, T(L"한 번에", L"Step size"), L"", {step})}));

    page.Children().Append(SectionHead(T(L"유휴 시 어둡게", L"Dim when idle")));
    auto idleSwitch = MakeSwitch(g_prefs.idleOn, [](bool on) {
        g_prefs.idleOn = on;
        SavePrefs();
        SetIdleInterval();
    });
    auto minutes = NumberBox(g_prefs.idleMinutes, 1, 120, T(L"분", L"min"), [](int v) {
        g_prefs.idleMinutes = v;
        SavePrefs();
    });
    auto level = NumberBox(g_prefs.idleLevel, 0, 100, L"%", [](int v) {
        g_prefs.idleLevel = v;
        SavePrefs();
    });
    page.Children().Append(PanelOf({
        OptionRow(nullptr, T(L"쓰기", L"Enable"), T(L"입력이 오면 원래 밝기로 돌아갑니다", L"Restores original brightness on input"),
                  {idleSwitch}),
        OptionRow(nullptr, T(L"기다리는 시간", L"Wait time"), L"", {minutes}),
        OptionRow(nullptr, T(L"어둡게 할 밝기", L"Dimmed brightness"), L"", {level}),
        OptionRow(nullptr, L"",
                  T(L"동영상처럼 화면을 켜 두는 프로그램이 있으면 어둡게 하지 않습니다.",
                    L"Does not dim while an app like a video player is keeping the screen awake."),
                  {}),
    }));
    return Scrolled(page, 520);
}

// ---- the frame ---------------------------------------------------------------------

// The top line (32): the title and three icon buttons, or a way back and the page's name.
// 이슬: 40, the title over the modules' words and the buttons 6 in from the glass's edge.
wux::UIElement BuildHead(Page page) {
    const Palette& c = *g_panel->c;
    if (page == Page::kMain) {
        auto row = Columns({-1, 0, 0, 0}, 4);
        row.Height(c.dew ? 40 : 32);
        if (c.dew) row.Padding({0, 0, 6, 0});
        auto title = Text(T(L"밝기", L"Brightness"), 13, c.fg, 600);
        title.Margin({c.dew ? 12.0 : 6.0, 0, 0, 0});
        row.Children().Append(title);
        auto link = MakeIconToggle(kGlyphLink, g_prefs.link, T(L"모두 함께", L"Link all"), [](bool on) {
            g_prefs.link = on;
            SavePrefs();
        });
        row.Children().Append(InColumn(link, 1));
        auto screenOff = MakeButton(Kind::kGhost, kGlyphPower, L"", false, [] { ConfirmOff(L""); });
        SetTip(screenOff.root, T(L"화면 끄기", L"Turn Off Display"));
        row.Children().Append(InColumn(screenOff.root, 2));
        auto gear = MakeButton(Kind::kGhost, kGlyphSettings, L"", false, [] { ShowPage(Page::kSettings); });
        SetTip(gear.root, T(L"설정", L"Settings"));
        row.Children().Append(InColumn(gear.root, 3));
        for (uint32_t i = 1; i < row.Children().Size(); i++)
            row.Children().GetAt(i).as<wux::FrameworkElement>().VerticalAlignment(wux::VerticalAlignment::Center);
        return row;
    }
    auto row = Columns({0, -1}, 4);
    row.Height(c.dew ? 40 : 32);
    if (c.dew) row.Padding({6, 0, 0, 0});
    auto back = MakeButton(Kind::kGhost, kGlyphBack, L"", false, [] {
        if (g_recording) {
            g_recording = 0;
            RegisterKeys();
        }
        ShowPage(Page::kMain);
    });
    back.root.VerticalAlignment(wux::VerticalAlignment::Center);
    row.Children().Append(back.root);
    row.Children().Append(InColumn(Text(page == Page::kSettings ? T(L"밝기 설정", L"Brightness Settings")
                                                                : g_panel->offId.empty() ? T(L"화면 끄기", L"Turn Off Display")
                                                                 : T(L"이 모니터 끄기", L"Turn off this monitor"),
                                        13, c.fg, 600),
                                   1));
    return row;
}

// Screens go dark at once, so both power buttons ask first.
wux::UIElement BuildConfirmOff() {
    const Palette& c = *g_panel->c;
    std::wstring id = g_panel->offId, name;
    for (auto& m : g_mons)
        if (m.id == id) name = m.name;
    auto page = VStack(0);
    auto ask = PanelOf({OptionRow(
        Glyph(kGlyphPower, 14, c.muted), T(L"정말 끄시겠어요?", L"Turn off now?"),
        id.empty() ? T(L"모든 모니터 화면을 끕니다. 마우스나 키보드를 쓰면 다시 켜집니다.",
                       L"Turns off all monitor screens. Move the mouse or press a key to wake them.")
        : g_korean ? Format(L"%s 화면을 끕니다. 모니터의 전원 버튼으로 다시 켭니다.", name.c_str())
                   : Format(L"Turns off %s. Use the monitor's power button to turn it back on.", name.c_str()),
        {})});
    if (!c.dew) ask.Margin({0, 8, 0, 0});
    page.Children().Append(ask);
    auto buttons = HStack(8);
    buttons.HorizontalAlignment(wux::HorizontalAlignment::Right);
    buttons.Margin(c.dew ? wux::Thickness{0, 8, 6, 6} : wux::Thickness{0, 12, 0, 0});
    buttons.Children().Append(MakeButton(Kind::kGhost, nullptr, T(L"취소", L"Cancel"), false, [] {
                                  ShowPage(Page::kMain);
                              }).root);
    buttons.Children().Append(MakeButton(Kind::kSolid, kGlyphPower, T(L"끄기", L"Turn off"), false, [id] {
                                  if (!id.empty()) {
                                      QueueWrite(id, What::kPower, 0);
                                      ShowPage(Page::kMain);
                                      return;
                                  }
                                  ClosePanel();
                                  if (HWND w = g_workerWnd) PostMessageW(w, kMsgScreenOff, 0, 0);
                              }).root);
    page.Children().Append(buttons);
    return page;
}

void ShowPage(Page page) {
    if (!g_panel) return;
    auto& p = *g_panel;
    g_c = p.c;
    p.page = page;
    ReleaseHandlers();
    wux::UIElement content = page == Page::kMain       ? BuildMain()
                             : page == Page::kSettings ? BuildSettings()
                                                       : BuildConfirmOff();
    p.headHost.Child(BuildHead(page));
    p.pageHost.Child(content);
}

// A popup window draws the desktop behind it only once DWM lets it.
void AllowHostBackdrop() {
    EachPopupWindow([](HWND window) {
        BOOL allow = TRUE;
        DwmSetWindowAttribute(window, 17 /* DWMWA_USE_HOSTBACKDROPBRUSH */, &allow, sizeof(allow));
    });
}

// The flyout's own presenter shows nothing: the bubble inside draws the glass. Its shadow
// stays off in both styles: the flyout's own is far shallower than Bloom's 이슬 windows cast,
// and every showing of a flyout that casts one leaves handles of the compositor behind in the
// process. 이슬's shadows are DewShade's.
wux::Style BarePresenter(const Palette& c) {
    double corner = c.dew ? kDewWindow + 1 : 0;
    wux::Style style{winrt::xaml_typename<wuxc::FlyoutPresenter>()};
    auto setters = style.Setters();
    auto set = [&](const wux::DependencyProperty& property, const wf::IInspectable& value) {
        setters.Append(wux::Setter(property, value));
    };
    set(wuxc::Control::PaddingProperty(), XamlBox(wux::Thickness{}));
    set(wuxc::Control::BackgroundProperty(), Brush(0));
    set(wuxc::Control::BorderThicknessProperty(), XamlBox(wux::Thickness{}));
    set(wuxc::Control::CornerRadiusProperty(), XamlBox(wux::CornerRadius{corner, corner, corner, corner}));
    set(wuxc::FlyoutPresenter::IsDefaultShadowEnabledProperty(), box_value(false));
    set(wux::FrameworkElement::MinWidthProperty(), box_value(0.0));
    set(wux::FrameworkElement::MinHeightProperty(), box_value(0.0));
    set(wux::FrameworkElement::MaxWidthProperty(), box_value(10000.0));
    set(wux::FrameworkElement::MaxHeightProperty(), box_value(10000.0));
    return style;
}

// 이슬's window: a dark line round it, then the frost with a light just inside its edge,
// bright along the top; what it holds sits kDewGap in from that edge.
wuxc::Border DewBubble(const Palette& c, const wux::UIElement& content) {
    const DewInk& d = *c.dew;
    auto glass = Box(kDewWindow, 0);
    glass.Background(GlassBrush(c));
    glass.BackgroundSizing(wuxc::BackgroundSizing::OuterBorderEdge);
    glass.BorderThickness({1, 1, 1, 1});
    glass.BorderBrush(Downward({{0, d.rimTop}, {0.35, d.rimMid}, {1, d.rimEnd}}));
    glass.Padding({kDewGap - 1, kDewGap - 1, kDewGap - 1, kDewGap - 1});
    glass.Child(content);
    auto edge = Box(kDewWindow + 1, 0);
    edge.Width(kWidth);
    edge.BorderThickness({1, 1, 1, 1});
    edge.BorderBrush(Brush(d.edge));
    edge.Child(glass);
    return edge;
}

// The window's frame in the open window's palette: the glass, and in it the places of the
// head and of the page. It is the flyout's content.
void BuildBubble() {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto frame = VStack(0);
    p.headHost = wuxc::Border();
    p.pageHost = wuxc::Border();
    frame.Children().Append(p.headHost);
    frame.Children().Append(p.pageHost);
    if (c.dew) {
        p.bubble = DewBubble(c, frame);
    } else {
        // Width 348, padding 10, radius 12, a w8 edge.
        p.bubble = wuxc::Border();
        p.bubble.Width(kWidth);
        p.bubble.Padding({10, 10, 10, 10});
        p.bubble.CornerRadius({12, 12, 12, 12});
        p.bubble.Background(GlassBrush(c));
        p.bubble.BorderThickness({1, 1, 1, 1});
        p.bubble.BorderBrush(Brush(Ink(c, 8)));
        p.bubble.Child(frame);
    }
    p.bubble.RequestedTheme(IsLight(c) ? wux::ElementTheme::Light : wux::ElementTheme::Dark);
}

// The flyout has opened: its popup window may draw the desktop behind it, and 이슬's shadows
// are laid around that window.
void PanelOpened() {
    AllowHostBackdrop();
    if (g_panel && g_panel->c->dew) g_panel->shade.Show(g_panel->bubble, g_panel->taskbar, *g_panel->c->dew);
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

// Bloom's accent may have changed: the widgets and an open window are drawn again with it
// (the window's brushes are made when its page is built, so the page is built again).
void RefreshAccentLook() {
    if (!RefreshAccent()) return;
    PaintWidgets(true);
    if (g_panel && !g_recording) ShowPage(g_panel->page);
}

void TogglePanel(Widget& w) {
    if (g_panel) {
        ClosePanel();
        return;
    }
    if (GetTickCount64() - g_panelClosedAt < 300) return;  // the press that just closed it
    RefreshAccentLook();
    CloseOtherFlyouts();
    HoldTaskbar(w.taskbar);
    g_panel = std::make_unique<PanelState>();
    auto& p = *g_panel;
    p.taskbar = w.taskbar;
    p.c = &PaletteFor(w.root);
    g_c = p.c;
    BuildBubble();

    p.flyout = wuxc::Flyout();
    p.flyout.FlyoutPresenterStyle(BarePresenter(*p.c));
    p.flyout.Content(p.bubble);
    p.flyout.ShouldConstrainToRootBounds(false);
    p.flyout.ShowMode(wuxc::Primitives::FlyoutShowMode::Standard);
    p.opened = p.flyout.Opened(winrt::auto_revoke, [](auto&&, auto&&) { PanelOpened(); });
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
    ShowPage(Page::kMain);
    ShowFlyout(w, p.flyout);
    RequestScan();  // the list and the numbers as the monitors have them now
}

// ============================================================================
// Monitors arriving from the worker; the tick that keeps the widget in place
// ============================================================================

void OnMonitors(std::vector<MonView> list, uint64_t readAt) {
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
        // A change made here after the read started is newer than what was read.
        if (old != g_mons.end() && old->changedAt > readAt) {
            m.hw = old->hw;
            m.contrast = old->contrast;
            m.changedAt = old->changedAt;
        }
        m.value = FromHw(m, m.hw);
        next.push_back(std::move(m));
    }
    g_mons = std::move(next);
    g_scanned = true;
    // Bloom's page lists the ranges by name: record every present monitor once.
    bool named = false;
    for (auto& m : g_mons) {
        auto it = g_prefs.monitors.find(m.id);
        if (it != g_prefs.monitors.end() && it->second.name == m.name) continue;
        EditPref(m.id).name = m.name;
        named = true;
    }
    if (named) SavePrefs();
    Wh_Log(L"%d monitors", int(g_mons.size()));
    BackFromDim(readAt);
    if (g_noDim && AnythingToDim()) g_noDim = false;  // a monitor came, or was turned up
    DimAfterRead();
    PaintWidgets(true);
    RefreshMain();
}

winrt::Windows::System::DispatcherQueueTimer g_timer{nullptr}, g_prefsTimer{nullptr};
winrt::Windows::System::DispatcherQueueTimer::Tick_revoker g_timerTick, g_idleTick, g_prefsTick;

// The accent is looked at here, on the tick that already runs, and when the window opens;
// a look at an unchanged settings.json is one file-time read.
void Tick() {
    if (g_unloading) return;
    RefreshAccentLook();
    PlaceWidgets();
    if (g_panel) g_panel->shade.Follow();
}

// prefs.json changed under us (Bloom's settings page): load it and redo what depends on it.
void PollPrefs() {
    FILETIME stamp;
    if (g_unloading || !PrefsStamp(stamp) || CompareFileTime(&stamp, &g_prefsStamp) == 0) return;
    Wh_Log(L"prefs.json changed; read again");
    LoadPrefs();
    for (auto& m : g_mons) m.value = FromHw(m, m.hw);
    g_noDim = false;  // the level, the ranges or what is shown may differ now
    if (!g_recording) RegisterKeys();
    SetIdleInterval();
    PaintWidgets(true);
    if (g_panel && !g_recording) ShowPage(g_panel->page);
}

// ---- watching prefs.json --------------------------------------------------------
// prefs.json is looked at when the data folder tells of a change in it, not each second: a
// thread of its own waits on the folder and posts PollPrefs to the taskbar thread, which
// goes by the file's time as before. g_prefsTimer stays as a slow second look, for a folder
// that cannot be watched and a change the watch did not tell of.

HANDLE g_watchThread, g_watchStop;  // the thread, and the event that ends it
std::atomic<bool> g_prefsPosted;    // a PollPrefs is on its way to the taskbar thread

// A write comes as several changes (a temporary file, then its rename): the file is read
// once the folder has been quiet this long, or has not been for kWatchBusyMs. Without the
// folder there is nothing to wait on, so it is looked for again every kWatchRetryMs, which
// finds a new one as soon as the look each second did.
constexpr DWORD kWatchSettleMs = 250, kWatchBusyMs = 2000, kWatchRetryMs = 1000;
constexpr auto kPrefsFallback = std::chrono::seconds(60);

void PostPollPrefs() {
    if (g_prefsPosted.exchange(true)) return;
    bool posted = Post([] {
        g_prefsPosted = false;
        PollPrefs();
    });
    if (!posted) g_prefsPosted = false;
}

DWORD WINAPI WatchMain(void*) {
    const std::wstring dir = DataDir();
    HANDLE change = INVALID_HANDLE_VALUE;
    for (;;) {
        if (change == INVALID_HANDLE_VALUE) {
            change = FindFirstChangeNotificationW(
                dir.c_str(), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
            // What was written before the watch began.
            if (change != INVALID_HANDLE_VALUE) PostPollPrefs();
        }
        bool watching = change != INVALID_HANDLE_VALUE;
        HANDLE handles[] = {g_watchStop, change};
        DWORD got = WaitForMultipleObjects(watching ? 2 : 1, handles, FALSE, watching ? INFINITE : kWatchRetryMs);
        if (got == WAIT_TIMEOUT) continue;  // no folder yet
        if (got != WAIT_OBJECT_0 + 1) break;  // asked to stop, or the wait failed
        // The watch is set again before the file is read, so a change made while it is read
        // tells of itself.
        bool stop = false;
        for (uint64_t since = GetTickCount64();;) {
            if (!FindNextChangeNotification(change)) {
                FindCloseChangeNotification(change);  // the folder went: look for it again
                change = INVALID_HANDLE_VALUE;
                break;
            }
            if (GetTickCount64() - since >= kWatchBusyMs) break;
            if (WaitForSingleObject(g_watchStop, kWatchSettleMs) != WAIT_TIMEOUT) {
                stop = true;
                break;
            }
            if (WaitForSingleObject(change, 0) != WAIT_OBJECT_0) break;  // quiet since
        }
        if (stop) break;
        PostPollPrefs();
    }
    if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
    return 0;
}

// On the taskbar thread, once it can be posted to. False when nothing watches: the file is
// then looked at each second, as it was before there was a watch.
bool StartWatch() {
    if (g_watchThread) return true;
    g_watchStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_watchStop) g_watchThread = CreateThread(nullptr, 0, WatchMain, nullptr, 0, nullptr);
    if (!g_watchThread) Wh_Log(L"prefs.json not watched: %u", GetLastError());
    return g_watchThread != nullptr;
}

// Before the mod's code goes: the thread only ever waits, so it ends at once.
void StopWatch() {
    if (g_watchThread) {
        SetEvent(g_watchStop);
        if (WaitForSingleObject(g_watchThread, 5000) == WAIT_TIMEOUT) Wh_Log(L"prefs watch still busy");
        CloseHandle(g_watchThread);
        g_watchThread = nullptr;
    }
    if (g_watchStop) {
        CloseHandle(g_watchStop);
        g_watchStop = nullptr;
    }
}

void Start() {
    g_queue = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
    if (!g_queue) {
        Wh_Log(L"no dispatcher queue on the taskbar thread");
        return;
    }
    LoadPrefs();
    LoadDim();
    g_look = ReadLook();
    RefreshAccent();
    CreateFlyoutWindow();
    PlaceWidgets();
    g_timer = g_queue.CreateTimer();
    g_timer.Interval(std::chrono::seconds(5));
    g_timerTick = g_timer.Tick(winrt::auto_revoke, [](auto&&, auto&&) { Tick(); });
    g_timer.Start();
    g_idleTimer = g_queue.CreateTimer();
    g_idleTick = g_idleTimer.Tick(winrt::auto_revoke, [](auto&&, auto&&) {
        if (!g_unloading) IdleTick();
    });
    SetIdleInterval();
    g_prefsTimer = g_queue.CreateTimer();
    g_prefsTimer.Interval(StartWatch() ? kPrefsFallback : std::chrono::seconds(1));
    g_prefsTick = g_prefsTimer.Tick(winrt::auto_revoke, [](auto&&, auto&&) { PollPrefs(); });
    g_prefsTimer.Start();
}

void Stop() {
    for (auto* tick : {&g_timerTick, &g_idleTick, &g_prefsTick}) tick->revoke();
    for (auto* timer : {&g_timer, &g_idleTimer, &g_prefsTimer}) {
        if (*timer) {
            timer->Stop();
            *timer = nullptr;
        }
    }
    ClosePanel();
    for (auto& w : g_widgets) DropWidget(*w);
    g_widgets.clear();
    DestroyFlyoutWindow();
    g_queue = nullptr;
}

}  // namespace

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
    RunOn(PrimaryTaskbar(), Start);
    StartWorker();
}

void Wh_ModBeforeUninit() {
    Wh_Log(L">");
    // Monitors dimmed while idle go back to their levels before anything stops: no load may
    // follow, and one that does only finishes from dim.json what did not get through here. The
    // writes run before g_unloading is set, which makes the worker skip them; a monitor slow on
    // DDC/CI gets a bounded wait.
    bool wasDimmed = false;
    RunOn(PrimaryTaskbar(), [&wasDimmed] {
        wasDimmed = g_dimmed;
        Undim();
    });
    if (wasDimmed) {
        HWND worker = g_workerWnd;
        DWORD_PTR result = 0;
        if (!worker || !SendMessageTimeoutW(worker, kMsgWrite, 0, 0, SMTO_NORMAL | SMTO_ABORTIFHUNG, 2500, &result))
            Wh_Log(L"dimmed monitors not restored before unloading");
    }
    g_unloading = true;
    StopWatch();  // before Stop lets the queue it posts to go
    RunOn(PrimaryTaskbar(), Stop);
    if (g_subclassed) {
        WindhawkUtils::RemoveWindowSubclassFromAnyThread(g_subclassed, TaskbarSubclass);
        g_subclassed = nullptr;
    }
}

void Wh_ModUninit() {
    Wh_Log(L">");
    StopWorker();
    for (int i = 0; g_pending > 0 && i < 100; i++) Sleep(10);
}

BOOL Wh_ModSettingsChanged(BOOL* bReload) {
    *bReload = FALSE;
    Look look = ReadLook();
    RunOn(PrimaryTaskbar(), [look] {
        g_look = look;
        PaintWidgets(true);
        ClosePanel();  // the window opens again in the new look
    });
    return TRUE;
}
