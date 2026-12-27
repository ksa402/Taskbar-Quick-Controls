#pragma once
// What the app needs to be a RustyFiles add-on (docs/addons.md in https://github.com/gelenmedya/rustyfiles).
// RustyFiles unpacks an add-on into <add-ons folder>\<id>\<version>\ and keeps installed.json in <id>.
// Keep this file identical in all the widget projects.
#include <windows.h>
#include <string>

namespace addon {

// True when this copy was installed by RustyFiles. An add-on starts with Windows only when the user turns that on.
inline bool Installed(const std::wstring& exe) {
    size_t p = exe.find_last_of(L'\\');
    if (p == std::wstring::npos || p == 0) return false;
    p = exe.find_last_of(L'\\', p - 1);
    if (p == std::wstring::npos) return false;
    return GetFileAttributesW((exe.substr(0, p) + L"\\installed.json").c_str()) != INVALID_FILE_ATTRIBUTES;
}

// The add-on's own "start with Windows" choice. It is off until the user turns it on, and kept apart from the choice
// of a copy from the installer, whose start entry the add-on must neither take over nor remove.
inline const wchar_t* AutostartValue(const std::wstring& exe) {
    return Installed(exe) ? L"AddonAutostartWanted" : L"AutostartWanted";
}

// Ends the running copy of this very file and waits for it; a copy installed elsewhere is left alone.
inline void QuitRunning(HWND h, const std::wstring& exe) {
    DWORD pid = 0;
    if (!h || !GetWindowThreadProcessId(h, &pid)) return;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!p) return;
    wchar_t path[1024]{};
    DWORD n = 1024;
    if (QueryFullProcessImageNameW(p, 0, path, &n) && _wcsicmp(path, exe.c_str()) == 0) {
        PostMessageW(h, WM_CLOSE, 0, 0);
        WaitForSingleObject(p, 5000);
    }
    CloseHandle(p);
}

}  // namespace addon
