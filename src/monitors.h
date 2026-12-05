#pragma once
// Which screen(s) the taskbar widget appears on: all screens, or one screen the user picks.
// The choice is the monitor's GDI device name (e.g. \\.\DISPLAY2); empty means all screens.
#include <windows.h>
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace monitors {

struct Entry {
    std::wstring device;  // \\.\DISPLAYn
    std::wstring label;   // "Screen 1: DELL U2720Q (main)"
    bool primary = false;
};

// The chosen screen, shared by the menu and the widget. Empty = all screens.
inline std::wstring& Chosen() {
    static std::wstring s;
    return s;
}

inline std::wstring LoadChoice(const wchar_t* settingsKey) {
    wchar_t buf[64]{};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, L"Monitor", RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS)
        return L"";
    return buf;
}

inline void SaveChoice(const wchar_t* settingsKey, const std::wstring& device) {
    DWORD bytes = static_cast<DWORD>((device.size() + 1) * sizeof(wchar_t));
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, L"Monitor", REG_SZ, device.c_str(), bytes);
}

// The model name Windows shows in Settings (e.g. "DELL U2720Q"), looked up by GDI device name.
inline std::wstring FriendlyName(const std::wstring& device) {
    UINT32 nPaths = 0, nModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS) return L"";
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nModes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPaths, paths.data(), &nModes, modes.data(), nullptr) != ERROR_SUCCESS)
        return L"";
    for (UINT32 i = 0; i < nPaths; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (_wcsicmp(src.viewGdiDeviceName, device.c_str()) != 0) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof(tgt);
        tgt.header.adapterId = paths[i].targetInfo.adapterId;
        tgt.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS && tgt.monitorFriendlyDeviceName[0])
            return tgt.monitorFriendlyDeviceName;
    }
    return L"";
}

// Connected screens: the main one first, then left to right.
inline std::vector<Entry> List(bool arabic) {
    struct Raw { std::wstring device; RECT rc; bool primary; };
    std::vector<Raw> raw;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            reinterpret_cast<std::vector<Raw>*>(lp)->push_back(
                { mi.szDevice, mi.rcMonitor, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0 });
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&raw));
    std::sort(raw.begin(), raw.end(), [](const Raw& a, const Raw& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.rc.left != b.rc.left) return a.rc.left < b.rc.left;
        return a.rc.top < b.rc.top;
    });

    std::vector<Entry> out;
    for (size_t i = 0; i < raw.size(); i++) {
        std::wstring name = FriendlyName(raw[i].device);
        std::wstring label = (arabic ? L"شاشة " : L"Screen ") + std::to_wstring(i + 1);
        if (!name.empty()) label += L": " + name;
        if (raw[i].primary) label += arabic ? L" (الرئيسية)" : L" (main)";
        out.push_back({ raw[i].device, label, raw[i].primary });
    }
    return out;
}

inline std::wstring DeviceOf(HWND wnd) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromWindow(wnd, MONITORINFOF_PRIMARY), &mi)) return L"";
    return mi.szDevice;
}

// Keeps only the taskbars on the chosen screen. Taskbars are (hwnd, isPrimary) pairs.
// If the chosen screen is not connected, the main taskbar is kept so the widget never vanishes.
inline void Filter(std::vector<std::pair<HWND, bool>>& bars) {
    const std::wstring& chosen = Chosen();
    if (chosen.empty()) return;
    std::vector<std::pair<HWND, bool>> keep;
    for (const auto& b : bars) {
        if (_wcsicmp(DeviceOf(b.first).c_str(), chosen.c_str()) == 0) keep.push_back(b);
    }
    if (keep.empty()) {
        for (const auto& b : bars) {
            if (b.second) keep.push_back(b);
        }
    }
    if (!keep.empty()) bars = std::move(keep);
}

// Adds a "Show on screen" submenu. Item ids are firstId (all screens), firstId+1.. (each screen).
inline std::vector<Entry> AddMenu(HMENU parent, UINT firstId, bool arabic) {
    std::vector<Entry> list = List(arabic);
    HMENU sub = CreatePopupMenu();
    const std::wstring& chosen = Chosen();
    bool chosenConnected = false;
    for (const auto& e : list) {
        if (_wcsicmp(e.device.c_str(), chosen.c_str()) == 0) chosenConnected = true;
    }
    AppendMenuW(sub, MF_STRING | (chosen.empty() ? MF_CHECKED : 0), firstId,
                arabic ? L"كل الشاشات" : L"All screens");
    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
    for (size_t i = 0; i < list.size(); i++) {
        bool checked = chosenConnected && _wcsicmp(list[i].device.c_str(), chosen.c_str()) == 0;
        AppendMenuW(sub, MF_STRING | (checked ? MF_CHECKED : 0), firstId + 1 + static_cast<UINT>(i),
                    list[i].label.c_str());
    }
    if (!chosen.empty() && !chosenConnected) {
        AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(sub, MF_STRING | MF_GRAYED, 0,
                    arabic ? L"الشاشة المختارة غير موصولة: يظهر على الرئيسية مؤقتاً"
                           : L"Chosen screen not connected: showing on the main screen for now");
    }
    AppendMenuW(parent, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), arabic ? L"الظهور على الشاشة" : L"Show on screen");
    return list;
}

// Handles a command from that submenu. Returns true if cmd belonged to it (and saves the choice).
inline bool HandleMenu(UINT cmd, UINT firstId, const std::vector<Entry>& list, const wchar_t* settingsKey) {
    if (cmd < firstId || cmd > firstId + list.size()) return false;
    Chosen() = (cmd == firstId) ? L"" : list[cmd - firstId - 1].device;
    SaveChoice(settingsKey, Chosen());
    return true;
}

}  // namespace monitors
