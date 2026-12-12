#pragma once
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

// Shared docking logic for the taskbar widgets (Adhan, Quick Controls, Audio Switcher).
// Keep this file identical in all three repositories.
//
// - Our widgets share one order (HKCU\Software\TaskbarWidgets\Order) and each one
//   computes the whole layout from the widths of its siblings, so every process
//   arrives at the same positions no matter when its timer runs.
// - WirelessBatteryWidget positions itself, so it is never part of the order: it is
//   an obstacle that our widgets step past.
// - Edit mode reorders by the cursor position against the computed layout and only
//   writes the registry when the order really changes; siblings are told to reflow
//   at once through a registered window message.

namespace taskbar_dock {

constexpr const wchar_t* kSharedRegKey = L"Software\\TaskbarWidgets";
constexpr const wchar_t* kOrderValue = L"Order";
constexpr const wchar_t* kReflowMessage = L"TaskbarWidgets.Reflow";
constexpr UINT kMoveModeIdleMs = 60 * 1000;

// Widgets that follow the shared order.
constexpr const wchar_t* kKnownClasses[] = {
    L"AdhanTaskbarWidget",
    L"QuickControlsTaskbarWidget",
    L"AudioSwitcherTaskbarWidget"
};

// Widgets that place themselves: never moved by us, only avoided.
constexpr const wchar_t* kObstacleClasses[] = {
    L"WirelessBatteryWidget"
};

enum class Side : int {
    Right = 0,
    FarLeft = 1
};

inline bool IsKnownClass(const std::wstring& cls) {
    for (const wchar_t* k : kKnownClasses)
        if (_wcsicmp(k, cls.c_str()) == 0) return true;
    return false;
}

inline UINT ReflowMsg() {
    static UINT msg = RegisterWindowMessageW(kReflowMessage);
    return msg;
}

inline std::vector<std::wstring> LoadOrder() {
    std::vector<std::wstring> out;
    wchar_t buf[1024]{};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kSharedRegKey, kOrderValue, RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) {
        std::wstring s(buf);
        size_t start = 0;
        while (start < s.size()) {
            size_t pos = s.find(L'|', start);
            if (pos == std::wstring::npos) pos = s.size();
            std::wstring item = s.substr(start, pos - start);
            bool dup = false;
            for (const auto& o : out)
                if (_wcsicmp(o.c_str(), item.c_str()) == 0) { dup = true; break; }
            if (!item.empty() && !dup && IsKnownClass(item)) out.push_back(std::move(item));
            start = pos + 1;
        }
    }
    for (const wchar_t* cls : kKnownClasses) {
        bool found = false;
        for (const auto& s : out) {
            if (_wcsicmp(s.c_str(), cls) == 0) { found = true; break; }
        }
        if (!found) out.push_back(cls);
    }
    return out;
}

inline void SaveOrder(const std::vector<std::wstring>& order) {
    std::wstring joined;
    for (size_t i = 0; i < order.size(); i++) {
        if (i > 0) joined += L'|';
        joined += order[i];
    }
    DWORD bytes = static_cast<DWORD>((joined.size() + 1) * sizeof(wchar_t));
    RegSetKeyValueW(HKEY_CURRENT_USER, kSharedRegKey, kOrderValue, REG_SZ, joined.c_str(), bytes);
}

inline int OrderIndex(const std::vector<std::wstring>& order, const wchar_t* cls) {
    for (int i = 0; i < static_cast<int>(order.size()); i++) {
        if (_wcsicmp(order[i].c_str(), cls) == 0) return i;
    }
    return static_cast<int>(order.size());
}

inline std::wstring SharedSideValue(const wchar_t* cls) { return std::wstring(L"Side.") + cls; }

// Side of a sibling as it published it; -1 when unknown (older version).
inline int LoadSharedSide(const wchar_t* cls) {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kSharedRegKey, SharedSideValue(cls).c_str(), RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS)
        return v == 1 ? 1 : 0;
    return -1;
}

inline void PublishSide(const wchar_t* selfClass, Side side) {
    DWORD v = (side == Side::FarLeft) ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, kSharedRegKey, SharedSideValue(selfClass).c_str(), REG_DWORD, &v, sizeof(v));
}

inline Side LoadSide(const wchar_t* appRegKey) {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, appRegKey, L"DockSide", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS) {
        return (v == 1) ? Side::FarLeft : Side::Right;
    }
    return Side::Right;
}

inline void SaveSide(const wchar_t* appRegKey, Side side) {
    DWORD v = (side == Side::FarLeft) ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, appRegKey, L"DockSide", REG_DWORD, &v, sizeof(v));
}

// Tell the other widget processes to reposition now instead of on their next timer tick.
inline void BroadcastReflow() {
    DWORD selfPid = GetCurrentProcessId();
    std::vector<HWND> bars;
    if (HWND p = FindWindowW(L"Shell_TrayWnd", nullptr)) bars.push_back(p);
    for (HWND s = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); s;
         s = FindWindowExW(nullptr, s, L"Shell_SecondaryTrayWnd", nullptr))
        bars.push_back(s);
    for (HWND bar : bars) {
        for (const wchar_t* cls : kKnownClasses) {
            for (HWND h = FindWindowExW(bar, nullptr, cls, nullptr); h; h = FindWindowExW(bar, h, cls, nullptr)) {
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (pid != selfPid) PostMessageW(h, ReflowMsg(), 0, 0);
            }
        }
    }
}

struct Placed {
    std::wstring cls;
    int left;   // screen
    int width;
    bool self;
};

struct DockInput {
    HWND taskbar;
    HWND selfWnd;
    const wchar_t* selfClass;
    int selfWidth;
    int gapPx;
    bool rtl;
    RECT bar;
    int trayEdgeScreen;
    RECT widgetsBtn;
    Side side;
};

inline bool OnBar(const RECT& r, const RECT& bar) {
    return r.right > r.left && r.top < bar.bottom && r.bottom > bar.top;
}

// Lays out every widget of the shared order that sits on `in.side` of this taskbar.
// `selfAnchor` receives the edge this widget was placed against (screen X), used to keep
// the client-coordinate conversion identical to earlier releases.
inline std::vector<Placed> ComputeLayout(const DockInput& in, int* selfAnchor = nullptr) {
    auto order = LoadOrder();
    int barMid = (in.bar.left + in.bar.right) / 2;

    std::vector<RECT> obstacles;
    for (const wchar_t* cls : kObstacleClasses) {
        for (HWND h = FindWindowExW(in.taskbar, nullptr, cls, nullptr); h; h = FindWindowExW(in.taskbar, h, cls, nullptr)) {
            RECT r{};
            if (IsWindowVisible(h) && GetWindowRect(h, &r) && OnBar(r, in.bar)) obstacles.push_back(r);
        }
    }
    if (OnBar(in.widgetsBtn, in.bar)) obstacles.push_back(in.widgetsBtn);

    struct Item { std::wstring cls; int width; bool self; };
    std::vector<Item> items;
    for (const auto& cls : order) {
        if (_wcsicmp(cls.c_str(), in.selfClass) == 0) {
            items.push_back({ cls, in.selfWidth, true });
            continue;
        }
        HWND h = FindWindowExW(in.taskbar, nullptr, cls.c_str(), nullptr);
        if (!h || h == in.selfWnd || !IsWindowVisible(h)) continue;
        RECT r{};
        if (!GetWindowRect(h, &r) || !OnBar(r, in.bar)) continue;
        int s = LoadSharedSide(cls.c_str());
        if (s < 0) {  // older sibling: guess from where it is now
            int mid = (r.left + r.right) / 2;
            bool left = in.rtl ? (mid > barMid) : (mid < barMid);
            s = left ? 1 : 0;
        }
        if (s != static_cast<int>(in.side)) continue;
        items.push_back({ cls, static_cast<int>(r.right - r.left), false });
    }

    std::vector<Placed> out;
    const int gap = in.gapPx;

    if (in.side == Side::Right) {
        // Fill from the tray towards the centre.
        int cur = in.trayEdgeScreen;
        for (const auto& it : items) {
            int x = in.rtl ? (cur + gap) : (cur - gap - it.width);
            for (int pass = 0; pass < 4; pass++) {
                bool moved = false;
                for (const auto& o : obstacles) {
                    if (o.left < x + it.width + gap && o.right + gap > x) {
                        int ncur = in.rtl ? static_cast<int>(o.right) : static_cast<int>(o.left);
                        if (in.rtl ? (ncur > cur) : (ncur < cur)) {
                            cur = ncur;
                            x = in.rtl ? (cur + gap) : (cur - gap - it.width);
                            moved = true;
                        }
                    }
                }
                if (!moved) break;
            }
            if (it.self && selfAnchor) *selfAnchor = cur;
            out.push_back({ it.cls, x, it.width, it.self });
            cur = in.rtl ? (x + it.width) : x;
        }
        return out;
    }

    // Side::FarLeft (far right on RTL): fill from the outer edge towards the centre.
    int cur = in.rtl ? (in.bar.right - gap) : (in.bar.left + gap);
    if (OnBar(in.widgetsBtn, in.bar)) {
        int wbMid = (in.widgetsBtn.left + in.widgetsBtn.right) / 2;
        bool wbOnFarLeft = in.rtl ? (wbMid > barMid) : (wbMid < barMid);
        if (wbOnFarLeft)
            cur = in.rtl ? std::min<int>(cur, static_cast<int>(in.widgetsBtn.left) - gap)
                         : std::max<int>(cur, static_cast<int>(in.widgetsBtn.right) + gap);
    }
    for (const auto& it : items) {
        int x = in.rtl ? (cur - it.width) : cur;
        for (int pass = 0; pass < 4; pass++) {
            bool moved = false;
            for (const auto& o : obstacles) {
                if (o.left < x + it.width + gap && o.right + gap > x) {
                    int ncur = in.rtl ? static_cast<int>(o.left) - gap : static_cast<int>(o.right) + gap;
                    if (in.rtl ? (ncur < cur) : (ncur > cur)) {
                        cur = ncur;
                        x = in.rtl ? (cur - it.width) : cur;
                        moved = true;
                    }
                }
            }
            if (!moved) break;
        }
        if (it.self && selfAnchor) *selfAnchor = cur;
        out.push_back({ it.cls, x, it.width, it.self });
        cur = in.rtl ? (x - gap) : (x + it.width + gap);
    }
    return out;
}

// Compute the taskbar client-X `left` for this widget.
inline int ComputeClientLeft(HWND taskbar, HWND selfWnd, const wchar_t* selfClass,
                             int selfWidth, int gapPx, bool rtl,
                             const RECT& bar, int trayEdgeScreen,
                             const RECT& widgetsBtn, Side side) {
    DockInput in{ taskbar, selfWnd, selfClass, selfWidth, gapPx, rtl, bar, trayEdgeScreen, widgetsBtn, side };
    int anchor = (side == Side::Right) ? trayEdgeScreen : (rtl ? bar.right - gapPx : bar.left + gapPx);
    int screenLeft = 0;
    bool found = false;
    for (const auto& p : ComputeLayout(in, &anchor)) {
        if (p.self) { screenLeft = p.left; found = true; break; }
    }
    if (!found) screenLeft = rtl ? anchor + gapPx : anchor - gapPx - selfWidth;

    if (side == Side::FarLeft) {
        POINT pt{ screenLeft, bar.top };
        ScreenToClient(taskbar, &pt);
        return pt.x;
    }
    POINT pt{ anchor, bar.top };
    ScreenToClient(taskbar, &pt);
    return rtl ? (pt.x + gapPx) : (pt.x - selfWidth - gapPx);
}

// Called during mouse move while dragging in Edit Mode.
// Returns true if Side or Order changed (caller should reposition; siblings are notified here).
inline bool HandleDragMove(HWND taskbar, HWND selfWnd, const wchar_t* selfClass,
                           const wchar_t* appRegKey, POINT cursorScreen, Side& inOutSide,
                           int selfWidth, int gapPx, int trayEdgeScreen, const RECT& widgetsBtn) {
    RECT bar{};
    if (!GetWindowRect(taskbar, &bar) || bar.right <= bar.left) return false;
    bool rtl = (GetWindowLongW(taskbar, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0;
    int w = bar.right - bar.left;
    int relX = rtl ? (bar.right - cursorScreen.x) : (cursorScreen.x - bar.left);
    bool changed = false;

    Side desired = inOutSide;
    if (relX < w * 35 / 100) desired = Side::FarLeft;
    else if (relX > w * 55 / 100) desired = Side::Right;
    if (desired != inOutSide) {
        inOutSide = desired;
        SaveSide(appRegKey, inOutSide);
        PublishSide(selfClass, inOutSide);
        changed = true;
    }

    // Where in the row does the cursor sit? Count the siblings (from the computed layout,
    // not from their possibly stale windows) that are nearer to the anchor than the cursor.
    DockInput in{ taskbar, selfWnd, selfClass, selfWidth, gapPx, rtl, bar, trayEdgeScreen, widgetsBtn, inOutSide };
    auto layout = ComputeLayout(in);
    std::vector<std::wstring> sameSide;
    int nearer = 0;
    for (const auto& p : layout) {
        if (p.self) continue;
        sameSide.push_back(p.cls);
        int mid = p.left + p.width / 2;
        bool pastSibling =(inOutSide == Side::Right) ? (rtl ? cursorScreen.x > mid : cursorScreen.x < mid)
                                                         : (rtl ? cursorScreen.x < mid : cursorScreen.x > mid);
        // The sibling sits between the anchor and the cursor: it stays before us in the order.
        if (pastSibling) nearer++;
    }

    auto order = LoadOrder();
    std::vector<std::wstring> next;
    for (const auto& c : order)
        if (_wcsicmp(c.c_str(), selfClass) != 0) next.push_back(c);
    size_t insertAt = next.size();
    if (nearer < static_cast<int>(sameSide.size())) {
        insertAt = static_cast<size_t>(OrderIndex(next, sameSide[nearer].c_str()));
    } else if (!sameSide.empty()) {
        insertAt = static_cast<size_t>(OrderIndex(next, sameSide.back().c_str())) + 1;
    } else {
        insertAt = static_cast<size_t>(std::min(OrderIndex(order, selfClass), static_cast<int>(next.size())));
    }
    next.insert(next.begin() + static_cast<std::ptrdiff_t>(std::min(insertAt, next.size())), selfClass);

    bool orderChanged = next.size() != order.size();
    for (size_t i = 0; !orderChanged && i < next.size(); i++)
        if (_wcsicmp(next[i].c_str(), order[i].c_str()) != 0) orderChanged = true;
    if (orderChanged) {
        SaveOrder(next);
        changed = true;
    }
    if (changed) BroadcastReflow();
    return changed;
}

}  // namespace taskbar_dock
