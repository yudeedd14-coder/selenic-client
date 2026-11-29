// ==WindhawkMod==
// @id              selenic-start-button
// @name            Selenic Start Button
// @description     Puts the Selenic Client icon on the Windows 11 Start button. It spins and glows Selenic blue when Start opens, and spins back into place when Start closes.
// @version         0.4
// @author          Selenic
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lole32 -loleaut32 -lruntimeobject -ldwmapi
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Selenic Start Button
Your Selenic Client icon on the real Windows 11 Start button (it runs inside the taskbar, so nothing covers it).

- Click Start or press the Windows key: the icon spins and glows Selenic blue, and stays blue while Start is open.
- Close Start: it spins back into place and the glow fades.
- Uses `%LOCALAPPDATA%\Selenic Client\taskbar-icon.png`, which Selenic Client keeps up to date with your icon and
  icon color. You can pick another picture in the settings.

After turning it on the first time, restart Windows Explorer (Task Manager → Windows Explorer → Restart).
Turn the mod off to get the normal Start button back.

© 2026 Selenic.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- iconPath: ""
  $name: Icon picture
  $description: Full path to a PNG. Leave empty to use Selenic Client's icon.
- iconSize: 24
  $name: Icon size
- glow: true
  $name: Blue glow while Start is open
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>

#include <dwmapi.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <string>
#include <unordered_set>
#include <vector>

#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Media.Animation.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>

using namespace winrt::Windows::UI::Xaml;
namespace Anim = winrt::Windows::UI::Xaml::Media::Animation;
using winrt::Windows::Foundation::TimeSpan;

// ------------------------------------------------------------------ settings
struct {
    std::wstring iconPath;
    int iconSize = 24;
    bool glow = true;
} g_settings;

void LoadSettings() {
    PCWSTR p = Wh_GetStringSetting(L"iconPath");
    g_settings.iconPath = p ? p : L"";
    Wh_FreeStringSetting(p);
    if (g_settings.iconPath.empty()) {
        WCHAR buf[MAX_PATH];
        if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Selenic Client\\taskbar-icon.png", buf, MAX_PATH))
            g_settings.iconPath = buf;
    }
    g_settings.iconSize = Wh_GetIntSetting(L"iconSize");
    if (g_settings.iconSize < 12 || g_settings.iconSize > 48) g_settings.iconSize = 24;
    g_settings.glow = Wh_GetIntSetting(L"glow") != 0;
}

// ------------------------------------------------------------------ state (taskbar UI thread only)
constexpr wchar_t kOurName[] = L"SelenicStartIcon";

// How it looks: the whole inside of Windows' Start button is made see-through (Windows never animates that
// part, so its logo animation can't show), and our icon is drawn in a layer (Popup) right on top of the button.
struct StartButton {
    winrt::weak_ref<FrameworkElement> button;
    winrt::weak_ref<UIElement> panel;          // Taskbar.TaskListButtonPanel: everything Windows draws in the button
    winrt::weak_ref<Controls::Primitives::Popup> popup;
    winrt::weak_ref<Controls::Grid> ours;
    Anim::Storyboard story{nullptr};
    double lastX = -1, lastY = -1;
};

std::vector<StartButton> g_buttons;
DispatcherTimer g_timer{nullptr};
winrt::Windows::UI::Core::CoreDispatcher g_dispatcher{nullptr};
bool g_startOpen = false;   // Start's window is showing
bool g_iconOpen = false;    // our icon is in its "open" look (spun + blue)
bool g_winDown = false;
ULONGLONG g_winDownAt = 0, g_expectUntil = 0;
ULONGLONG g_lastEnsure = 0, g_busyUntil = 0;
std::atomic<bool> g_unloading{false};

// ------------------------------------------------------------------ helpers
FrameworkElement FindByName(DependencyObject const& root, std::wstring_view name, int depth = 0) {
    if (!root || depth > 12) return nullptr;
    int n = Media::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++) {
        auto child = Media::VisualTreeHelper::GetChild(root, i);
        if (auto fe = child.try_as<FrameworkElement>()) {
            if (fe.Name() == name) return fe;
        }
        if (auto found = FindByName(child, name, depth + 1)) return found;
    }
    return nullptr;
}

TimeSpan Ms(int ms) { return std::chrono::duration_cast<TimeSpan>(std::chrono::milliseconds(ms)); }

Anim::DoubleAnimation MakeAnim(DependencyObject const& target, PCWSTR prop, double from, double to, int ms, int delayMs, bool ease) {
    Anim::DoubleAnimation a;
    a.From(from);
    a.To(to);
    a.Duration(DurationHelper::FromTimeSpan(Ms(ms)));
    if (delayMs) a.BeginTime(Ms(delayMs));
    if (ease) {
        Anim::QuinticEase e;  // fast, then slows into place
        e.EasingMode(Anim::EasingMode::EaseOut);
        a.EasingFunction(e);
    }
    Anim::Storyboard::SetTarget(a, target);
    Anim::Storyboard::SetTargetProperty(a, prop);
    return a;
}

// ------------------------------------------------------------------ putting the icon on the button
Controls::Grid BuildIcon() {
    Controls::Grid grid;
    grid.Name(kOurName);
    grid.IsHitTestVisible(false);
    grid.HorizontalAlignment(HorizontalAlignment::Center);
    grid.VerticalAlignment(VerticalAlignment::Center);

    double s = g_settings.iconSize;
    Shapes::Ellipse glow;
    glow.Width(s + 12);
    glow.Height(s + 12);
    glow.Fill(Media::SolidColorBrush(winrt::Windows::UI::Color{255, 0, 162, 255}));
    glow.Opacity(0);
    grid.Children().Append(glow);

    Controls::Image img;
    img.Width(s);
    img.Height(s);
    img.Stretch(Media::Stretch::Uniform);
    std::wstring uri = L"file:///" + g_settings.iconPath;
    for (auto& c : uri) if (c == L'\\') c = L'/';
    Media::Imaging::BitmapImage bmp;
    bmp.UriSource(winrt::Windows::Foundation::Uri(uri));
    img.Source(bmp);
    img.RenderTransformOrigin({0.5f, 0.5f});
    img.RenderTransform(Media::RotateTransform());
    grid.Children().Append(img);
    return grid;
}

/// Hides (or shows again) Windows' own Start logo. Windows animates the logo's opacity when Start opens,
/// which beats a plain Opacity=0, so it's also collapsed. Every "Icon" under the button is handled, because
/// Windows may swap the logo for a new one.
void SetWindowsIcons(DependencyObject const& root, bool hide, int depth = 0) {
    if (!root || depth > 12) return;
    int n = Media::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++) {
        auto child = Media::VisualTreeHelper::GetChild(root, i);
        auto fe = child.try_as<FrameworkElement>();
        if (fe && fe.Name() == kOurName) continue;  // our icon
        if (fe && fe.Name() == L"Icon") {
            auto vis = hide ? Visibility::Collapsed : Visibility::Visible;
            if (fe.Visibility() != vis) fe.Visibility(vis);
            if (fe.Opacity() != (hide ? 0 : 1)) fe.Opacity(hide ? 0 : 1);
            continue;
        }
        SetWindowsIcons(child, hide, depth + 1);
    }
}

/// Writes the Start button's insides to the mod's log once (helps when a Windows update changes them).
bool g_dumped = false;
void DumpTree(DependencyObject const& root, int depth = 0) {
    if (depth == 0) { if (g_dumped) return; g_dumped = true; Wh_Log(L"Start button contents:"); }
    if (!root || depth > 6) return;
    int n = Media::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++) {
        auto child = Media::VisualTreeHelper::GetChild(root, i);
        auto fe = child.try_as<FrameworkElement>();
        Wh_Log(L"%*s%s #%s", depth * 2, L"", winrt::get_class_name(child).c_str(), fe ? fe.Name().c_str() : L"");
        DumpTree(child, depth + 1);
    }
}

/// Keeps our layer centered on the Start button (it moves when a centered taskbar gets more apps).
void Position(StartButton& b) {
    auto el = b.button.get();
    auto popup = b.popup.get();
    if (!el || !popup) return;
    auto p = el.TransformToVisual(nullptr).TransformPoint({0, 0});
    double box = g_settings.iconSize + 12;
    double x = p.X + (el.ActualWidth() - box) / 2, y = p.Y + (el.ActualHeight() - box) / 2;
    if (x != b.lastX || y != b.lastY) {
        b.lastX = x; b.lastY = y;
        popup.HorizontalOffset(x);
        popup.VerticalOffset(y);
    }
    bool show = el.ActualWidth() > 0 && el.Visibility() == Visibility::Visible;
    if (popup.IsOpen() != show) popup.IsOpen(show);
}

/// Makes sure the button is see-through and our icon is drawn on it (Windows sometimes rebuilds the button).
void Ensure(StartButton& b) {
    auto el = b.button.get();
    if (!el) return;
    if (!el.XamlRoot() || Media::VisualTreeHelper::GetChildrenCount(el) == 0) return;  // not built yet, try later

    if (!b.popup.get()) {
        if (GetFileAttributesW(g_settings.iconPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            Wh_Log(L"Icon picture not found: %s", g_settings.iconPath.c_str());
            return;  // keep Windows' icon rather than showing an empty button
        }
        auto grid = BuildIcon();
        double box = g_settings.iconSize + 12;
        grid.Width(box);
        grid.Height(box);
        Controls::Primitives::Popup popup;
        popup.IsHitTestVisible(false);
        popup.IsLightDismissEnabled(false);
        popup.Child(grid);
        popup.XamlRoot(el.XamlRoot());
        b.popup = popup;
        b.ours = grid;
        b.lastX = b.lastY = -1;
        DumpTree(el);
    }

    // The button's insides (Windows' logo, its animation, the hover background): see-through.
    auto panel = b.panel.get();
    if (!panel) {
        panel = Media::VisualTreeHelper::GetChild(el, 0).try_as<UIElement>();
        if (panel) b.panel = panel;
    }
    if (panel && panel.Opacity() != 0) panel.Opacity(0);
    Position(b);
}

void Remove(StartButton& b) {
    try {
        if (b.story) { b.story.Stop(); b.story = nullptr; }
        if (auto popup = b.popup.get()) { popup.IsOpen(false); popup.Child(nullptr); }
        b.popup = nullptr;
        b.ours = nullptr;
        if (auto panel = b.panel.get()) panel.Opacity(1);
        if (auto el = b.button.get()) SetWindowsIcons(el, false);  // undo what v0.2 did
    } catch (...) {}
}

// ------------------------------------------------------------------ the spin
void Animate(StartButton& b, bool open) {
    auto grid = b.ours.get();
    if (!grid || grid.Children().Size() < 2) return;
    auto glow = grid.Children().GetAt(0);
    auto img = grid.Children().GetAt(1).as<Controls::Image>();
    auto rot = img.RenderTransform().try_as<Media::RotateTransform>();
    if (!rot) return;

    if (b.story) b.story.Stop();
    Anim::Storyboard sb;
    if (open) {
        // One quick turn, then glow blue (stays blue while Start is open).
        sb.Children().Append(MakeAnim(rot, L"Angle", 0, 360, 650, 0, true));
        if (g_settings.glow) sb.Children().Append(MakeAnim(glow, L"Opacity", 0, 0.5, 150, 0, false));
    } else {
        // Two turns back into place, fast then slowing, then the glow fades.
        sb.Children().Append(MakeAnim(rot, L"Angle", 720, 0, 1200, 100, true));
        if (g_settings.glow) sb.Children().Append(MakeAnim(glow, L"Opacity", 0.5, 0, 700, 1200, false));
    }
    b.story = sb;
    sb.Begin();
}

// ------------------------------------------------------------------ is Start open?
std::vector<HWND> g_startWindows;
std::unordered_set<DWORD> g_hostPids;
ULONGLONG g_lastScan = 0;

BOOL CALLBACK EnumCb(HWND h, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!g_hostPids.count(pid)) return TRUE;
    WCHAR cls[64];
    if (GetClassNameW(h, cls, 64) && wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0) g_startWindows.push_back(h);
    return TRUE;
}

bool StartOpen() {
    ULONGLONG now = GetTickCount64();
    if (now - g_lastScan > (g_startWindows.empty() ? 3000u : 10000u)) {
        g_lastScan = now;
        g_hostPids.clear();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
                if (!_wcsicmp(pe.szExeFile, L"StartMenuExperienceHost.exe") || !_wcsicmp(pe.szExeFile, L"SearchHost.exe"))
                    g_hostPids.insert(pe.th32ProcessID);
            }
            CloseHandle(snap);
        }
        g_startWindows.clear();
        EnumWindows(EnumCb, 0);
    }
    for (HWND h : g_startWindows) {
        if (!IsWindowVisible(h)) continue;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;
        return true;
    }
    return false;
}

void Tick() {
    if (g_unloading) return;
    try {
        ULONGLONG now = GetTickCount64();
        bool open = StartOpen();
        if (open != g_startOpen) { g_startOpen = open; Wh_Log(L"%s", open ? L"Start opened" : L"Start closed"); }

        // The Windows key spins it right away (a quick tap), without waiting to see Start's window.
        bool winDown = ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
        if (winDown && !g_winDown) g_winDownAt = now;
        bool winTap = !winDown && g_winDown && now - g_winDownAt < 600;
        g_winDown = winDown;

        bool want = open || (g_iconOpen && now < g_expectUntil);
        if (winTap && !g_iconOpen) { want = true; g_expectUntil = now + 1500; Wh_Log(L"Windows key"); }
        if (want != g_iconOpen) {
            g_iconOpen = want;
            g_busyUntil = now + 3000;
            for (auto& b : g_buttons) { try { Ensure(b); Animate(b, want); } catch (...) {} }
        }
        // While Start opens/closes Windows may bring its logo back: keep it hidden every frame then.
        if (now < g_busyUntil || now - g_lastEnsure > 1000) {
            g_lastEnsure = now;
            for (auto& b : g_buttons) { try { Ensure(b); } catch (...) {} }
        } else {
            for (auto& b : g_buttons) { try { Position(b); } catch (...) {} }
        }
    } catch (...) {}
}

void Register(FrameworkElement const& el) {
    if (Automation::AutomationProperties::GetAutomationId(el) != L"StartButton") return;
    for (auto& b : g_buttons) {
        if (b.button.get() == el) { Ensure(b); return; }
    }
    StartButton b;
    b.button = el;
    g_buttons.push_back(std::move(b));
    Ensure(g_buttons.back());

    if (!g_timer) {
        g_dispatcher = el.Dispatcher();
        g_timer = DispatcherTimer();
        g_timer.Interval(Ms(60));
        g_timer.Tick([](auto&&, auto&&) { Tick(); });
        g_timer.Start();
        Wh_Log(L"Selenic Start Button attached");
    }
}

// ------------------------------------------------------------------ hooks
using UpdateButtonPadding_t = void(WINAPI*)(void* pThis);
UpdateButtonPadding_t ExperienceToggleButton_UpdateButtonPadding_Original;

void WINAPI ExperienceToggleButton_UpdateButtonPadding_Hook(void* pThis) {
    ExperienceToggleButton_UpdateButtonPadding_Original(pThis);
    if (g_unloading) return;
    try {
        FrameworkElement el{nullptr};
        ((IUnknown**)pThis)[1]->QueryInterface(winrt::guid_of<FrameworkElement>(), winrt::put_abi(el));
        if (el) Register(el);
    } catch (...) {}
}

bool HookTaskbarView(HMODULE module) {
    WindhawkUtils::SYMBOL_HOOK hooks[] = {
        {
            {LR"(public: void __cdecl winrt::Taskbar::implementation::ExperienceToggleButton::UpdateButtonPadding(void))"},
            &ExperienceToggleButton_UpdateButtonPadding_Original,
            ExperienceToggleButton_UpdateButtonPadding_Hook,
        },
    };
    return WindhawkUtils::HookSymbols(module, hooks, ARRAYSIZE(hooks));
}

HMODULE GetTaskbarViewModule() {
    HMODULE m = GetModuleHandleW(L"Taskbar.View.dll");
    if (!m) m = GetModuleHandleW(L"ExplorerExtensions.dll");
    return m;
}

std::atomic<bool> g_hooked{false};

using LoadLibraryExW_t = decltype(&LoadLibraryExW);
LoadLibraryExW_t LoadLibraryExW_Original;

HMODULE WINAPI LoadLibraryExW_Hook(LPCWSTR name, HANDLE file, DWORD flags) {
    HMODULE m = LoadLibraryExW_Original(name, file, flags);
    if (m && !g_hooked && m == GetTaskbarViewModule() && !g_hooked.exchange(true)) {
        Wh_Log(L"Taskbar view loaded");
        if (HookTaskbarView(m)) Wh_ApplyHookOperations();
    }
    return m;
}

// ------------------------------------------------------------------ mod lifetime
BOOL Wh_ModInit() {
    LoadSettings();
    if (HMODULE m = GetTaskbarViewModule()) {
        g_hooked = true;
        if (!HookTaskbarView(m)) { Wh_Log(L"Couldn't find the Start button code in this Windows version"); return FALSE; }
    } else {
        auto kb = GetModuleHandleW(L"kernelbase.dll");
        auto p = kb ? (void*)GetProcAddress(kb, "LoadLibraryExW") : nullptr;
        if (!p) return FALSE;
        Wh_SetFunctionHook(p, (void*)LoadLibraryExW_Hook, (void**)&LoadLibraryExW_Original);
    }
    return TRUE;
}

/// Runs fn on the taskbar's UI thread and waits for it (up to 3 s).
void RunOnUi(void (*fn)()) {
    if (!g_dispatcher) return;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    try {
        g_dispatcher.RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [fn, done] {
            try { fn(); } catch (...) {}
            SetEvent(done);
        });
        WaitForSingleObject(done, 3000);
    } catch (...) {}
    CloseHandle(done);
}

void Wh_ModUninit() {
    g_unloading = true;
    RunOnUi([] {
        if (g_timer) { g_timer.Stop(); g_timer = nullptr; }
        for (auto& b : g_buttons) Remove(b);
        g_buttons.clear();
    });
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    RunOnUi([] {
        for (auto& b : g_buttons) { Remove(b); b.ours = nullptr; Ensure(b); }
    });
}
