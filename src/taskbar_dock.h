#pragma once
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

namespace taskbar_dock {

constexpr const wchar_t* kSharedRegKey = L"Software\\TaskbarWidgets";
constexpr const wchar_t* kOrderValue = L"Order";
constexpr const wchar_t* kKnownClasses[] = {
    L"WirelessBatteryWidget",
    L"AdhanTaskbarWidget",
    L"QuickControlsTaskbarWidget",
    L"AudioSwitcherTaskbarWidget"
};

enum class Side : int {
    Right = 0,
    FarLeft = 1
};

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
            if (!item.empty()) out.push_back(std::move(item));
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

inline bool SwapOrder(const wchar_t* clsA, const wchar_t* clsB) {
    auto order = LoadOrder();
    int ia = -1, ib = -1;
    for (int i = 0; i < static_cast<int>(order.size()); i++) {
        if (_wcsicmp(order[i].c_str(), clsA) == 0) ia = i;
        if (_wcsicmp(order[i].c_str(), clsB) == 0) ib = i;
    }
    if (ia < 0 || ib < 0 || ia == ib) return false;
    std::swap(order[ia], order[ib]);
    SaveOrder(order);
    return true;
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

// Compute the taskbar client-X `left` for this widget so it aligns cleanly with
// sibling widgets on the chosen side (Right near tray, or FarLeft).
inline int ComputeClientLeft(HWND taskbar, HWND selfWnd, const wchar_t* selfClass,
                             int selfWidth, int gapPx, bool rtl,
                             const RECT& bar, int trayEdgeScreen,
                             const RECT& widgetsBtn, Side side) {
    auto order = LoadOrder();
    int myIdx = OrderIndex(order, selfClass);
    int barMid = (bar.left + bar.right) / 2;

    struct Sib {
        std::wstring cls;
        int orderIdx;
        RECT r;
    };
    std::vector<Sib> sibs;
    for (const wchar_t* cls : kKnownClasses) {
        if (_wcsicmp(cls, selfClass) == 0) continue;
        HWND h = FindWindowExW(taskbar, nullptr, cls, nullptr);
        if (!h || h == selfWnd || !IsWindowVisible(h)) continue;
        RECT r{};
        if (!GetWindowRect(h, &r)) continue;
        if (r.right <= r.left || r.top >= bar.bottom || r.bottom <= bar.top) continue;
        sibs.push_back({ cls, OrderIndex(order, cls), r });
    }

    if (side == Side::FarLeft) {
        // Anchor on the far left (or far right on RTL)
        int edge = rtl ? (bar.right - gapPx) : (bar.left + gapPx);
        if (widgetsBtn.right > widgetsBtn.left && widgetsBtn.top < bar.bottom && widgetsBtn.bottom > bar.top) {
            int wbMid = (widgetsBtn.left + widgetsBtn.right) / 2;
            bool wbOnFarLeft = rtl ? (wbMid > barMid) : (wbMid < barMid);
            if (wbOnFarLeft) {
                edge = rtl ? std::min<int>(edge, static_cast<int>(widgetsBtn.left) - gapPx)
                           : std::max<int>(edge, static_cast<int>(widgetsBtn.right) + gapPx);
            }
        }
        // Step past siblings that are also on the FarLeft side and earlier in Order
        std::sort(sibs.begin(), sibs.end(), [](const Sib& a, const Sib& b) { return a.orderIdx < b.orderIdx; });
        for (const auto& s : sibs) {
            int sMid = (s.r.left + s.r.right) / 2;
            bool sOnFarLeft = rtl ? (sMid > barMid) : (sMid < barMid);
            if (!sOnFarLeft) continue;
            if (s.orderIdx < myIdx) {
                if (rtl) edge = std::min<int>(edge, static_cast<int>(s.r.left) - gapPx);
                else     edge = std::max<int>(edge, static_cast<int>(s.r.right) + gapPx);
            }
        }
        // Also avoid direct overlap with any sibling on that side
        for (int pass = 0; pass < 3; pass++) {
            for (const auto& s : sibs) {
                if (s.orderIdx >= myIdx) continue;
                bool overlaps = rtl ? (s.r.right > edge - selfWidth - gapPx && s.r.left < edge)
                                    : (s.r.left < edge + selfWidth + gapPx && s.r.right > edge);
                if (overlaps) {
                    edge = rtl ? (static_cast<int>(s.r.left) - gapPx) : (static_cast<int>(s.r.right) + gapPx);
                }
            }
        }
        int screenLeft = rtl ? (edge - selfWidth) : edge;
        POINT pt{ screenLeft, bar.top };
        ScreenToClient(taskbar, &pt);
        return pt.x;
    }

    // Default: Side::Right (near system tray)
    int edge = trayEdgeScreen;
    std::sort(sibs.begin(), sibs.end(), [](const Sib& a, const Sib& b) { return a.orderIdx < b.orderIdx; });
    for (const auto& s : sibs) {
        int sMid = (s.r.left + s.r.right) / 2;
        bool sOnRight = rtl ? (sMid <= barMid) : (sMid >= barMid);
        if (!sOnRight) continue;
        if (s.orderIdx < myIdx) {
            if (rtl) edge = std::max<int>(edge, static_cast<int>(s.r.right));
            else     edge = std::min<int>(edge, static_cast<int>(s.r.left));
        }
    }
    if (widgetsBtn.right > widgetsBtn.left && widgetsBtn.top < bar.bottom && widgetsBtn.bottom > bar.top &&
        (rtl ? (widgetsBtn.left < edge + selfWidth + gapPx && widgetsBtn.right > edge)
             : (widgetsBtn.right > edge - selfWidth - gapPx && widgetsBtn.left < edge))) {
        edge = rtl ? widgetsBtn.right : widgetsBtn.left;
    }

    POINT pt{ edge, bar.top };
    ScreenToClient(taskbar, &pt);
    return rtl ? (pt.x + gapPx) : (pt.x - selfWidth - gapPx);
}

// Called during mouse move while dragging in Edit Mode.
// Returns true if Side or Order changed (caller should refresh/reposition).
inline bool HandleDragMove(HWND taskbar, HWND selfWnd, const wchar_t* selfClass,
                           const wchar_t* appRegKey, POINT cursorScreen, Side& inOutSide) {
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
        changed = true;
    }

    // Check if cursor moved over a sibling widget on the same taskbar to swap order
    for (const wchar_t* cls : kKnownClasses) {
        if (_wcsicmp(cls, selfClass) == 0) continue;
        HWND h = FindWindowExW(taskbar, nullptr, cls, nullptr);
        if (!h || h == selfWnd || !IsWindowVisible(h)) continue;
        RECT r{};
        if (GetWindowRect(h, &r) && cursorScreen.x >= r.left && cursorScreen.x <= r.right &&
            cursorScreen.y >= bar.top - 16 && cursorScreen.y <= bar.bottom + 16) {
            if (SwapOrder(selfClass, cls)) changed = true;
            break;
        }
    }
    return changed;
}

}  // namespace taskbar_dock
