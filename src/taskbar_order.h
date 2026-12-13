#pragma once
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

// One shared order for the four taskbar widgets (Wireless Battery, Adhan, Quick Controls, Audio Switcher).
// Keep this file identical in all four projects.
//
// Layout: the first widget of the order sits next to the notification area, every other one sits right
// after the nearest widget before it in the order. A widget only ever looks at the widgets before it, so
// the positions always settle and never chase each other.
//
// Edit mode: while a widget is dragged, the cursor position against the other widgets decides where it goes
// in the order. The order is saved only when it changes, and the other widgets are told to move at once.

namespace taskbar_order {

constexpr const wchar_t* kSharedRegKey = L"Software\\TaskbarWidgets";
constexpr const wchar_t* kOrderValue = L"Order";
constexpr const wchar_t* kReflowMessage = L"TaskbarWidgets.Reflow";
constexpr UINT kEditIdleMs = 60 * 1000;  // edit mode locks itself after a minute without a drag

constexpr const wchar_t* kClasses[] = {
    L"WirelessBatteryWidget",
    L"AdhanTaskbarWidget",
    L"QuickControlsTaskbarWidget",
    L"AudioSwitcherTaskbarWidget"
};

inline bool IsKnownClass(const wchar_t* cls) {
    for (const wchar_t* k : kClasses)
        if (_wcsicmp(k, cls) == 0) return true;
    return false;
}

inline bool IsKnownWindow(HWND h) {
    wchar_t cls[64]{};
    return h && GetClassNameW(h, cls, 64) && IsKnownClass(cls);
}

inline UINT ReflowMsg() {
    static const UINT msg = RegisterWindowMessageW(kReflowMessage);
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
                if (_wcsicmp(o.c_str(), item.c_str()) == 0) dup = true;
            if (!item.empty() && !dup && IsKnownClass(item.c_str())) out.push_back(item);
            start = pos + 1;
        }
    }
    for (const wchar_t* cls : kClasses) {
        bool found = false;
        for (const auto& s : out)
            if (_wcsicmp(s.c_str(), cls) == 0) found = true;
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
    RegSetKeyValueW(HKEY_CURRENT_USER, kSharedRegKey, kOrderValue, REG_SZ, joined.c_str(),
                    static_cast<DWORD>((joined.size() + 1) * sizeof(wchar_t)));
}

inline int IndexOf(const std::vector<std::wstring>& order, const wchar_t* cls) {
    for (int i = 0; i < static_cast<int>(order.size()); i++)
        if (_wcsicmp(order[i].c_str(), cls) == 0) return i;
    return static_cast<int>(order.size());
}

// Tells the other widgets to re-position now instead of on their next timer tick.
inline void BroadcastReflow() {
    const DWORD self = GetCurrentProcessId();
    std::vector<HWND> bars;
    if (HWND p = FindWindowW(L"Shell_TrayWnd", nullptr)) bars.push_back(p);
    for (HWND s = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); s;
         s = FindWindowExW(nullptr, s, L"Shell_SecondaryTrayWnd", nullptr))
        bars.push_back(s);
    for (HWND bar : bars)
        for (const wchar_t* cls : kClasses)
            for (HWND h = FindWindowExW(bar, nullptr, cls, nullptr); h; h = FindWindowExW(bar, h, cls, nullptr)) {
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (pid != self) PostMessageW(h, ReflowMsg(), 0, 0);
            }
}

// A sibling that is docked by the notification area of a horizontal taskbar `bar` (screen rect).
struct Docked {
    std::wstring cls;
    int orderIdx;
    RECT r;
};

inline std::vector<Docked> DockedSiblings(HWND taskbar, HWND selfWnd, const wchar_t* selfClass, const RECT& bar,
                                          bool rtl, const std::vector<std::wstring>& order) {
    std::vector<Docked> out;
    const int barMid = (bar.left + bar.right) / 2;
    for (const wchar_t* cls : kClasses) {
        if (_wcsicmp(cls, selfClass) == 0) continue;
        for (HWND h = FindWindowExW(taskbar, nullptr, cls, nullptr); h; h = FindWindowExW(taskbar, h, cls, nullptr)) {
            RECT r{};
            if (h == selfWnd || !IsWindowVisible(h) || !GetWindowRect(h, &r)) continue;
            if (r.right <= r.left || r.top >= bar.bottom || r.bottom <= bar.top) continue;
            const int mid = (r.left + r.right) / 2;
            if (rtl ? mid > barMid : mid < barMid) continue;  // placed at the far end: not in the row
            out.push_back({ cls, IndexOf(order, cls), r });
        }
    }
    std::sort(out.begin(), out.end(), [](const Docked& a, const Docked& b) { return a.orderIdx < b.orderIdx; });
    return out;
}

// Screen x this widget sits against: the outer side of the nearest docked widget before it in the order,
// or `trayEdge` when none is before it.
inline int EdgeAfterPredecessors(HWND taskbar, HWND selfWnd, const wchar_t* selfClass, int trayEdge, const RECT& bar,
                                 bool rtl) {
    auto order = LoadOrder();
    const int me = IndexOf(order, selfClass);
    int edge = trayEdge;
    const Docked* pred = nullptr;
    auto docked = DockedSiblings(taskbar, selfWnd, selfClass, bar, rtl, order);
    for (const auto& d : docked)
        if (d.orderIdx < me) pred = &d;  // sorted: the last one before us is the nearest
    if (pred) edge = rtl ? std::max<int>(edge, pred->r.right) : std::min<int>(edge, pred->r.left);
    return edge;
}

// Edit mode: the dragged widget's place in the order follows the cursor. Every docked sibling whose centre lies
// between the notification area and the cursor stays before it. Returns true when the order changed (it is then
// saved and the other widgets are told).
inline bool ReorderAt(HWND taskbar, HWND selfWnd, const wchar_t* selfClass, POINT cursor) {
    RECT bar{};
    if (!taskbar || !GetWindowRect(taskbar, &bar) || bar.right - bar.left <= bar.bottom - bar.top) return false;
    const bool rtl = (GetWindowLongW(taskbar, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0;
    auto order = LoadOrder();
    auto docked = DockedSiblings(taskbar, selfWnd, selfClass, bar, rtl, order);
    if (docked.empty()) return false;

    size_t before = 0;  // how many docked siblings stay before us
    for (const auto& d : docked) {
        const int mid = (d.r.left + d.r.right) / 2;
        if (rtl ? mid < cursor.x : mid > cursor.x) before++;
    }

    std::vector<std::wstring> next;
    for (const auto& c : order)
        if (_wcsicmp(c.c_str(), selfClass) != 0) next.push_back(c);
    size_t at = (before < docked.size()) ? static_cast<size_t>(IndexOf(next, docked[before].cls.c_str()))
                                         : static_cast<size_t>(IndexOf(next, docked.back().cls.c_str())) + 1;
    next.insert(next.begin() + static_cast<std::ptrdiff_t>(std::min(at, next.size())), selfClass);

    bool changed = false;
    for (size_t i = 0; i < next.size() && !changed; i++)
        if (_wcsicmp(next[i].c_str(), order[i].c_str()) != 0) changed = true;
    if (!changed) return false;
    SaveOrder(next);
    BroadcastReflow();
    return true;
}

}  // namespace taskbar_order
