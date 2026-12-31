// SPDX-License-Identifier: GPL-3.0-only
//
// The pictures of the brightness window and of the monitor in the taskbar, for PillTaskbar's picture
// host (its tools/panel-host.h and tools/build-panel-host.sh). Compiled right after
// mod/brightness.wh.cpp, in the same unit. Nothing is started and no monitor is asked or set: the
// monitors are made up here, and without the worker a changed value goes nowhere.
// `--scene openings` opens the window two hundred times and counts what is left.

#include "panel-openings.h"

namespace {

Mon Made(int index, int value, const std::wstring& name = L"") {
    wchar_t id[] = {wchar_t(L'a' + index), 0};
    return {.id = id,
            .name = name.empty() ? Format(T(L"모니터 %d", L"Monitor %d"), index + 1) : name,
            .ok = true,
            .contrastOk = true,
            .hw = value,
            .value = value,
            .contrast = 75};
}

// One that does not speak DDC/CI.
Mon Silent(int index) {
    auto m = Made(index, -1, L"Example F24");
    m.ok = m.contrastOk = false;
    return m;
}

struct State {
    std::vector<Mon> monitors;
    Page page = Page::kMain;
    std::wstring more{};  // the monitor a page of one is about
    bool scanned = true, link = false, idle = false;
    double room = 10000;
};

panel::Shot Window(State state) {
    g_mons = std::move(state.monitors);
    g_scanned = state.scanned;
    g_prefs = {};
    g_prefs.link = state.link;
    g_prefs.idleOn = state.idle;
    g_panel = std::make_unique<PanelState>();
    g_panel->dark = DarkOn(nullptr);
    g_panel->room = state.room;
    g_panel->moreId = g_panel->offId = state.more;
    BuildPanel(state.page);
    const bloom::Look& look = LookOf(g_panel->dark);
    return {g_panel->bubble, ui::ShadowInk(look), ui::ShadowForm(look)};
}

std::vector<Mon> Two() {
    return {Made(0, 85), Made(1, 60)};
}

// The monitor on a strip of taskbar `height` tall, or on one `height` wide at the screen's side.
panel::Shot Tray(int value, double height = 48, bool column = false, bool hover = false) {
    static std::unique_ptr<Widget> widget;
    g_prefs = {};
    g_scanned = true;
    g_mons.clear();
    if (value >= 0) g_mons = {Made(0, value)};
    widget = BuildWidget(nullptr);
    widget->root.Height(column ? kColumnCell : height);
    widget->plate.Height(column ? kColumnCell : std::min(height, kPlateMost));
    widget->hover = hover;
    PaintWidget(*widget, true);
    wuxc::Border strip;
    strip.Width(column ? height : 100);
    strip.Height(column ? 100 : height);
    strip.Background(ui::Brush(LookOf(DarkOn(nullptr)).solid));
    widget->root.HorizontalAlignment(wux::HorizontalAlignment::Center);
    strip.Child(widget->root);
    return {strip};
}

// The window as it is opened, its pages gone through, and closed.
panel::Shot Opened() {
    panel::Front front;
    auto make = [] {
        Window({.monitors = Two(), .more = L"a", .idle = true});
        for (Page page : {Page::kMonitor, Page::kConfirmOff, Page::kSettings, Page::kMain}) ShowPage(page);
        g_panel->flyout = ui::BareFlyout(g_panel->bubble);
        return g_panel->flyout;
    };
    panel::Openings(front, "brightness", make, ClosePanel);
    return Tray(85);
}

}  // namespace

void panel::Restyle() {
    g_look = ReadLook();
    MixTones();
    RefreshAccent();
}

std::vector<panel::Scene> panel::Scenes() {
    std::vector<Scene> all{
        {L"two", [] { return Window({.monitors = Two()}); }},
        {L"one", [] { return Window({.monitors = {Made(0, 85)}}); }},
        {L"four", [] { return Window({.monitors = {Made(0, 5), Made(1, 50), Made(2, 95), Made(3, 100)}}); }},
        {L"six",
         [] {
             return Window({.monitors = {Made(0, 0), Made(1, 1), Made(2, 12), Made(3, 30), Made(4, 70), Made(5, 100)}});
         }},
        {L"contrast", [] { return Window({.monitors = Two(), .page = Page::kMonitor, .more = L"a"}); }},
        {L"no-contrast",
         [] {
             auto monitors = Two();
             monitors[0].contrastOk = false;
             return Window({.monitors = monitors, .page = Page::kMonitor, .more = L"a"});
         }},
        {L"link", [] { return Window({.monitors = {Made(0, 40), Made(1, 40), Made(2, 40)}, .link = true}); }},
        {L"idle", [] { return Window({.monitors = Two(), .idle = true}); }},
        {L"notice", [] { return Window({.monitors = {Made(0, 85), Silent(1)}}); }},
        {L"searching", [] { return Window({.monitors = {}, .scanned = false}); }},
        {L"none", [] { return Window({.monitors = {Silent(0)}}); }},
        {L"settings",
         [] { return Window({.monitors = {Made(0, 85), Silent(1)}, .page = Page::kSettings, .room = 720}); }},
        {L"settings-foot",
         [] {
             auto shot = Window({.monitors = Two(), .page = Page::kSettings, .idle = true});
             // The page's end, past what the window shows at once.
             auto page = g_panel->pageHost.Child();
             if (auto cut = page.try_as<wuxc::Border>()) page = cut.Child();
             if (auto scroll = page.try_as<wuxc::ScrollViewer>())
                 scroll.Loaded([scroll](auto&&, auto&&) { scroll.ChangeView(nullptr, 10000.0, nullptr, true); });
             return shot;
         }},
        {L"recording",
         [] {
             g_recording = kKeyUp;
             auto shot = Window({.monitors = Two(), .page = Page::kSettings});
             g_recording = 0;
             return shot;
         }},
        {L"confirm", [] { return Window({.monitors = Two(), .page = Page::kConfirmOff, .more = L"a"}); }},
        {L"confirm-all", [] { return Window({.monitors = Two(), .page = Page::kConfirmOff}); }},
        {L"names",
         [] {
             return Window({.monitors = {Made(0, 100, L"Example UltraWide 34 Curved"), Made(1, 37, L"Studio 27 4K")}});
         }},
        {L"laptop",
         [] {
             auto monitors = Two();
             monitors[0].internal = true;
             monitors[0].contrastOk = false;
             return Window({.monitors = monitors});
         }},
        {L"low", [] { return Window({.monitors = Two(), .idle = true, .room = 300}); }},
        {L"tray-0", [] { return Tray(0); }},
        {L"tray-5", [] { return Tray(5); }},
        {L"tray-compact", [] { return Tray(100, 20, false, true); }},
        {L"tray-50", [] { return Tray(50, 48, false, true); }},
        {L"tray-85", [] { return Tray(85); }},
        {L"tray-95", [] { return Tray(95, 40); }},
        {L"tray-100", [] { return Tray(100, 32); }},
        {L"tray-none", [] { return Tray(-1); }},
        {L"tray-column", [] { return Tray(85, 48, true); }},
        {L"tray-column-narrow", [] { return Tray(100, 32, true, true); }},
    };
    if (wcsstr(GetCommandLineW(), L"openings")) all.push_back({L"openings", Opened});
    return all;
}
