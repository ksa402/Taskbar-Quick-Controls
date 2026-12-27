#pragma once
#include <windows.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include "dock_glass.h"

// Support for the RustyFiles dock (https://github.com/gelenmedya/rustyfiles), which hides the Windows taskbar and
// shows floating "islands" (Start and search, apps, clock and tray) at the edge of each screen.
// Keep this file identical in all the widget projects.
//
// The dock has no place for other programs' windows, so on a screen whose taskbar is hidden the widget is a small
// topmost window of its own in the free room between the islands. The code calls the clock island "the taskbar" of
// that screen: IsDock() tells the two apart and BarRect() gives the strip to draw in, for both.

namespace dock_host {

struct Island {
    HWND wnd;
    RECT glass;   // what is seen, screen px
    RECT window;  // glass plus a transparent margin
    HMONITOR mon;
};

// The process that shows the dock, 0 when it is not running.
inline DWORD DockPid() {
    HWND h = FindWindowW(L"RustyfilesDockSystem", nullptr);
    DWORD pid = 0;
    if (h) GetWindowThreadProcessId(h, &pid);
    return pid;
}

inline bool IsDock(HWND bar) {
    wchar_t cls[32]{};
    return bar && GetClassNameW(bar, cls, 32) && wcscmp(cls, L"GPUI::Window") == 0;
}

// An island is a visible, topmost, never activated window of the dock whose region is a low strip at the top or
// bottom edge of its screen. The dock's panels and previews are taller or away from the edge.
inline bool ReadIsland(HWND h, Island& out) {
    if (!IsWindowVisible(h) || !IsDock(h)) return false;
    const LONG need = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    if ((GetWindowLongW(h, GWL_EXSTYLE) & need) != need) return false;
    RECT box{};
    if (!GetWindowRect(h, &out.window) || GetWindowRgnBox(h, &box) <= NULLREGION) return false;
    out.wnd = h;
    out.glass = box;
    OffsetRect(&out.glass, out.window.left, out.window.top);
    out.mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(out.mon, &mi)) return false;
    const UINT d = GetDpiForWindow(h);
    const int dpi = d ? static_cast<int>(d) : 96;
    const int height = out.glass.bottom - out.glass.top;
    const int near_ = MulDiv(24, dpi, 96);
    if (height < MulDiv(16, dpi, 96) || height > MulDiv(150, dpi, 96)) return false;
    if (out.glass.right - out.glass.left < height / 2) return false;
    const bool bottom = std::abs(mi.rcMonitor.bottom - out.glass.bottom) <= near_;
    const bool top = std::abs(out.glass.top - mi.rcMonitor.top) <= near_;
    return bottom || top;
}

// The apps island widens under the pointer without its window changing. The narrowest glass seen for a window size is
// its resting one: the widgets keep to that, or they would jump about whenever the pointer passes over the apps.
inline void ToRest(Island& i) {
    static std::vector<Island> seen;
    seen.erase(std::remove_if(seen.begin(), seen.end(), [](const Island& s) { return !IsWindow(s.wnd); }), seen.end());
    for (Island& s : seen) {
        if (s.wnd != i.wnd) continue;
        if (EqualRect(&s.window, &i.window)) {
            i.glass.left = std::max(i.glass.left, s.glass.left);
            i.glass.right = std::min(i.glass.right, s.glass.right);
        }
        s = i;
        return;
    }
    seen.push_back(i);
}

inline ULONGLONG& IslandsReadAt() {
    static ULONGLONG t = 0;
    return t;
}

// Every island on screen, the front one first. One reading serves the widgets of all screens; a change of the dock
// (see Watch) asks for a new one.
inline const std::vector<Island>& Islands() {
    static std::vector<Island> last;
    const ULONGLONG now = GetTickCount64();
    if (IslandsReadAt() && now - IslandsReadAt() < 300) return last;
    IslandsReadAt() = now;
    struct Ctx { DWORD pid; std::vector<Island> list; } ctx{ DockPid(), {} };
    if (!ctx.pid) { last.clear(); return last; }
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        Island i{};
        if (pid == c->pid && ReadIsland(h, i)) c->list.push_back(i);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    for (Island& i : ctx.list) ToRest(i);
    last = std::move(ctx.list);
    return last;
}

// The dock's panels (Start, control centre, calendar) open over the row, above the widgets. An open panel is the active
// window and is put away as soon as it is not, but one can be left behind: nothing is seen of it, and it takes every
// click meant for the widget under it. Returns the front one of those that cover `r`, null when there is none.
inline HWND LeftoverPanelOver(HWND widget, const RECT& r) {
    static std::map<HWND, ULONGLONG> since;  // per widget: covered by a panel that is not in use
    struct Ctx { DWORD pid; RECT r; HWND found; } ctx{ DockPid(), r, nullptr };
    const HWND active = GetForegroundWindow();
    DWORD activePid = 0;
    if (active) GetWindowThreadProcessId(active, &activePid);
    const bool inUse = ctx.pid && activePid == ctx.pid && (GetWindowLongW(active, GWL_EXSTYLE) & WS_EX_TOPMOST);
    if (ctx.pid && !inUse)
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid != c->pid || !IsWindowVisible(h) || !IsDock(h)) return TRUE;
            const LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
            Island island{};
            if (!(ex & WS_EX_TOPMOST) || (ex & WS_EX_TRANSPARENT) || ReadIsland(h, island)) return TRUE;
            RECT w{}, box{}, both{};
            GetWindowRect(h, &w);
            if (GetWindowRgnBox(h, &box) > NULLREGION) {
                OffsetRect(&box, w.left, w.top);
                w = box;
            }
            if (!IntersectRect(&both, &w, &c->r)) return TRUE;
            c->found = h;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.found) {
        since.erase(widget);
        return nullptr;
    }
    // a panel that is just opening or closing is given its time
    const ULONGLONG now = GetTickCount64();
    return now - since.emplace(widget, now).first->second >= 700 ? ctx.found : nullptr;
}

// Whether the front program window of a screen fills all of it (a video, a call, a game). The dock leaves its islands
// over some of them; the widgets go away like a taskbar does.
inline bool FullScreenOn(HMONITOR mon) {
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi)) return false;
    const RECT& m = mi.rcMonitor;
    for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h) || IsIconic(h) || GetWindow(h, GW_OWNER)) continue;
        if (GetWindowLongW(h, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) continue;
        RECT r{}, seen{};
        if (!GetWindowRect(h, &r) || !IntersectRect(&seen, &r, &m) || seen.right - seen.left <= 16 ||
            seen.bottom - seen.top <= 16) continue;
        DWORD cloaked = 0;  // on another virtual desktop, or a suspended app
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (cloaked) continue;
        wchar_t cls[32]{};
        GetClassNameW(h, cls, 32);
        if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) return false;
        if (!wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd")) continue;
        // a maximised window reaches past the screen's edges with its frame
        return EqualRect(&r, &m) != FALSE;
    }
    return false;
}

// The strip a widget lives in: the taskbar's rectangle, or the clock island's row across its whole screen.
inline bool BarRect(HWND bar, RECT* out) {
    if (!IsDock(bar)) return GetWindowRect(bar, out) != FALSE;
    Island i{};
    MONITORINFO mi{ sizeof(mi) };
    if (!ReadIsland(bar, i) || !GetMonitorInfoW(i.mon, &mi)) { *out = {}; return false; }
    *out = { mi.rcMonitor.left, i.glass.top, mi.rcMonitor.right, i.glass.bottom };
    return true;
}

// The Windows taskbar of the main screen. The dock can put a hidden window of the same class in front of it, to
// receive the notification icons: a visible one is preferred.
inline HWND PrimaryTaskbar() {
    HWND first = nullptr;
    for (HWND h = FindWindowExW(nullptr, nullptr, L"Shell_TrayWnd", nullptr); h;
         h = FindWindowExW(nullptr, h, L"Shell_TrayWnd", nullptr)) {
        if (IsWindowVisible(h)) return h;
        if (!first) first = h;
    }
    return first;
}

// Replaces the taskbar of every screen that has a dock by that dock in `bars`, a list of (window, is on the main screen).
//
// While the dock runs, Explorer's taskbar hides itself and slides in now and then, most of all when the dock starts. A
// widget that went there and back every time kept the taskbar moving with its own coming and going. So a screen that had
// a dock keeps it, also while the islands are hidden, until the taskbar has really been on screen for a while without it.
inline void AddDocks(std::vector<std::pair<HWND, bool>>& bars) {
    struct Screen {
        HMONITOR mon;
        HWND clock;             // the rightmost island, null as long as none was seen
        ULONGLONG since;        // when the screen was first looked at
        ULONGLONG barSince;     // since when its taskbar is on screen, 0: it is not
        bool docked;            // islands on it now
    };
    static std::vector<Screen> screens;
    static DWORD dock = 0;
    const DWORD pid = DockPid();
    if (pid != dock) screens.clear();
    dock = pid;
    if (!pid) return;
    const ULONGLONG now = GetTickCount64();

    std::vector<Island> clocks;  // the rightmost island of each screen
    for (const Island& i : Islands()) {
        auto it = std::find_if(clocks.begin(), clocks.end(), [&](const Island& k) { return k.mon == i.mon; });
        if (it == clocks.end()) clocks.push_back(i);
        else if (i.glass.left > it->glass.left) *it = i;
    }
    auto screenOf = [&](HMONITOR mon) -> Screen& {
        for (Screen& s : screens)
            if (s.mon == mon) return s;
        screens.push_back({ mon, nullptr, now, 0, false });
        return screens.back();
    };
    for (Screen& s : screens) {
        s.docked = false;
        if (s.clock && MonitorFromWindow(s.clock, MONITOR_DEFAULTTONULL) != s.mon) s.clock = nullptr;  // gone, or on another screen
    }
    for (const Island& k : clocks) {
        Screen& s = screenOf(k.mon);
        s.clock = k.wnd;
        s.docked = true;
    }

    for (auto it = bars.begin(); it != bars.end();) {
        Screen& s = screenOf(MonitorFromWindow(it->first, MONITOR_DEFAULTTONEAREST));
        MONITORINFO mi{ sizeof(mi) };
        RECT r{}, seen{};
        GetWindowRect(it->first, &r);
        if (GetMonitorInfoW(s.mon, &mi)) IntersectRect(&seen, &r, &mi.rcMonitor);
        // a taskbar that is slid away leaves a line of a few pixels
        const bool shown = IsWindowVisible(it->first) && std::min(seen.right - seen.left, seen.bottom - seen.top) > 8;
        if (!shown) s.barSince = 0;
        else if (!s.barSince) s.barSince = now;
        const bool stays = shown && now - s.barSince >= 3000;
        if (!s.docked && stays) s.clock = nullptr;  // the dock was turned off here
        // no island yet: the dock may be starting
        const bool keep = !s.docked && !s.clock && (stays || now - s.since >= 15000);
        it = keep ? std::next(it) : bars.erase(it);
    }
    for (const Screen& s : screens) {
        MONITORINFO mi{ sizeof(mi) };
        if (s.clock && GetMonitorInfoW(s.mon, &mi)) bars.push_back({ s.clock, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0 });
    }
}

// --- The look: the islands are glass over the desktop picture, whatever theme RustyFiles' own windows have, so the
// widgets follow the settings of the dock itself (settings.toml; look.json tells only the theme of the windows) ---

struct Look {
    bool light = false;
    bool glass = true;    // blurred glass; false: the dock's "Solid background"
    COLORREF card = RGB(28, 28, 30);
    int cardAlpha = 71;
    COLORREF border = RGB(255, 255, 255);
    int borderAlpha = 36;
    int radius = 24;      // at 96 dpi, at most half the height
    unsigned revision = 0;  // changes with every new file
};

struct DockSettings {
    bool solid = false;
    int opacity = -1;  // 0 to 100, -1: not set
    int radius = 24;
    unsigned revision = 0;
};

// The value of a key at the start of a line, "" when it is not there.
inline std::string SettingValue(const std::string& toml, const char* key) {
    const std::string head = std::string("\n") + key;
    size_t p = toml.find(head);
    while (p != std::string::npos) {
        size_t v = toml.find_first_not_of(" \t", p + head.size());
        if (v != std::string::npos && toml[v] == '=') {
            v = toml.find_first_not_of(" \t", v + 1);
            if (v == std::string::npos) return "";
            return toml.substr(v, toml.find_first_of(" \t\r\n#", v) - v);
        }
        p = toml.find(head, p + 1);
    }
    return "";
}

inline int SettingNumber(const std::string& v, int lo, int hi, int def) {
    if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos) return def;
    return static_cast<int>(std::clamp<long>(strtol(v.c_str(), nullptr, 10), lo, hi));
}

inline std::wstring SettingsPath() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"RUSTYFILES_CONFIG_DIR", buf, MAX_PATH);
    if (n && n < MAX_PATH) return std::wstring(buf) + L"\\settings.toml";
    n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(buf) + L"\\rustyfiles\\settings.toml" : L"";
}

// The dock's settings now. The file is looked at once a second at most, and read again only when it has changed.
inline const DockSettings& CurrentSettings() {
    static DockSettings set;
    static FILETIME seen{};
    static ULONGLONG checked = 0;
    const ULONGLONG now = GetTickCount64();
    if (checked && now - checked < 900) return set;  // asked with every drawing
    checked = now;
    const std::wstring path = SettingsPath();
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) ||
        CompareFileTime(&fa.ftLastWriteTime, &seen) == 0) return set;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return set;
    std::string toml(1 << 20, '\0');
    DWORD got = 0;
    const BOOL ok = ReadFile(f, &toml[0], static_cast<DWORD>(toml.size()), &got, nullptr);
    CloseHandle(f);
    if (!ok || !got) return set;
    toml.resize(got);
    toml.insert(0, 1, '\n');
    seen = fa.ftLastWriteTime;
    DockSettings next;
    next.solid = SettingValue(toml, "dock_opaque") == "true" || SettingValue(toml, "dock_performance") == "true";
    next.opacity = SettingNumber(SettingValue(toml, "dock_opacity"), 0, 100, -1);
    next.radius = SettingNumber(SettingValue(toml, "dock_corner_radius"), 0, 32, 24);
    next.revision = set.revision;
    if (next.solid != set.solid || next.opacity != set.opacity || next.radius != set.radius) next.revision++;
    set = next;
    return set;
}

// The card a widget is drawn on over the desktop, like the islands beside it. The numbers are those of the dock's glass:
// how much of the picture behind it is left at each opacity, 50 being its own default.
inline Look CardLook(bool systemLight) {
    const DockSettings& s = CurrentSettings();
    Look l;
    l.light = systemLight;
    l.radius = s.radius;
    l.revision = s.revision;
    l.glass = !s.solid;
    if (l.light) {
        l.card = RGB(245, 245, 247);
        l.border = RGB(0, 0, 0);
        l.borderAlpha = 28;
    }
    double a;
    const double t = s.opacity / 100.0;
    if (s.solid) a = s.opacity < 0 ? 1.0 : t;
    else if (s.opacity < 0) a = l.light ? 0.70 : 0.28;
    else if (l.light) a = t <= 0.5 ? t * 1.40 : 0.70 + (t - 0.5) * 0.44;
    else a = t <= 0.5 ? 1.0 - (1.0 - t * 0.40) * (1.0 - t * 0.20)
                      : 1.0 - (0.80 - (t - 0.5) * 0.50) * (0.90 - (t - 0.5) * 0.90);
    l.cardAlpha = static_cast<int>(a * 255.0 + 0.5);
    return l;
}

// The colour of the card at a pixel with the desktop picture showing through it.
inline COLORREF Through(const dock_glass::Picture& behind, int x, int y, const Look& l) {
    const DWORD p = behind.At(x, y);
    auto mix = [&](int under, int over) { return (under * (255 - l.cardAlpha) + over * l.cardAlpha + 127) / 255; };
    return RGB(mix(p >> 16 & 255, GetRValue(l.card)), mix(p >> 8 & 255, GetGValue(l.card)), mix(p & 255, GetBValue(l.card)));
}

// The corner radius of an item inside the card (all in screen px): it runs along the card's own corner.
inline int ItemRadius(int cardRadius, int cardHeight, int inset, int itemW, int itemH) {
    const int r = std::min(cardRadius, cardHeight / 2) - inset;
    return std::clamp(r, 0, std::min(itemW, itemH) / 2);
}

// Draws the card with smooth corners and a one pixel edge, see-through where there is no picture to put `behind` it.
// blend(x, y, colour, alpha) puts one pixel.
template <class Blend>
void DrawCard(int w, int h, int radius, const Look& l, const dock_glass::Picture* behind, Blend blend) {
    const double r = std::min(radius, std::min(w, h) / 2);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const double qx = std::abs(x + 0.5 - w / 2.0) - (w / 2.0 - r), qy = std::abs(y + 0.5 - h / 2.0) - (h / 2.0 - r);
            const double ox = std::max(qx, 0.0), oy = std::max(qy, 0.0);
            const double dist = std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0) - r;  // below 0: inside
            const double fill = std::clamp(0.5 - dist, 0.0, 1.0);
            const double edge = fill * std::clamp(dist + 1.5, 0.0, 1.0);
            if (behind) blend(x, y, Through(*behind, x, y, l), static_cast<int>(255 * fill));
            else blend(x, y, l.card, static_cast<int>(l.cardAlpha * fill));
            blend(x, y, l.border, static_cast<int>(l.borderAlpha * edge));
        }
}

// Cuts what was drawn on the card (premultiplied pixels) to the card's own shape.
inline void ClipToCard(std::vector<DWORD>& px, int w, int h, int radius) {
    Look solid;
    solid.cardAlpha = 255;
    solid.borderAlpha = 0;
    DrawCard(w, h, radius, solid, nullptr, [&](int x, int y, COLORREF c, int a) {
        if (c != solid.card || a >= 255) return;
        DWORD& p = px[static_cast<size_t>(y) * w + x];
        DWORD out = 0;
        for (int i = 0; i < 32; i += 8) out |= ((p >> i & 255) * a / 255) << i;
        p = out;
    });
}

// --- Following the dock: it hides for full-screen programs, slides away and changes width at any time ---

inline void (*&OnChange())() {
    static void (*fn)() = nullptr;
    return fn;
}

inline UINT_PTR& ChangeTimer() {
    static UINT_PTR t = 0;
    return t;
}

inline void CALLBACK ChangeProc(HWINEVENTHOOK, DWORD ev, HWND h, LONG obj, LONG child, DWORD, DWORD) {
    if (obj != OBJID_WINDOW || child != CHILDID_SELF || !h || ChangeTimer()) return;
    if (ev != EVENT_SYSTEM_FOREGROUND && ev != EVENT_OBJECT_SHOW && ev != EVENT_OBJECT_HIDE && ev != EVENT_OBJECT_LOCATIONCHANGE) return;
    if (GetAncestor(h, GA_ROOT) != h) return;
    // a burst of changes is answered once
    ChangeTimer() = SetTimer(nullptr, 0, 30, [](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        ChangeTimer() = 0;
        IslandsReadAt() = 0;
        if (OnChange()) OnChange()();
    });
}

// Call it regularly from the thread that owns the widget: it starts, moves or ends the watch as the dock comes and goes.
inline void Watch(void (*fn)()) {
    static HWINEVENTHOOK hook = nullptr;
    static HWINEVENTHOOK front = nullptr;  // another program comes to the front: it may fill the screen
    static DWORD watched = 0;
    OnChange() = fn;
    const DWORD pid = DockPid();
    if (pid == watched && (hook || !pid)) return;
    if (hook) UnhookWinEvent(hook);
    if (front) UnhookWinEvent(front);
    front = pid ? SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, ChangeProc, 0, 0,
                                  WINEVENT_OUTOFCONTEXT)
                : nullptr;
    hook = pid ? SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_LOCATIONCHANGE, nullptr, ChangeProc, pid, 0,
                                 WINEVENT_OUTOFCONTEXT)
               : nullptr;
    watched = pid;
}

}  // namespace dock_host
