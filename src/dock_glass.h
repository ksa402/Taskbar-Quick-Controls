#pragma once
#include <windows.h>
#include <algorithm>
#include <iterator>
#include <map>
#include <vector>

// The blurred desktop picture under a widget on the RustyFiles dock, which makes its card look like the dock's glass.
// It is a still picture: read from the desktop's own window when the widget moves or the wallpaper changes, and the same
// until then. The live blur of Windows is not used, because it takes on the colours of whatever passes behind it and
// leaves bits of them on screen. Keep this file identical in all the widget projects.

namespace dock_glass {

struct Picture {
    int w = 0, h = 0;
    std::vector<DWORD> px;   // blurred, 0x00RRGGBB; empty when the desktop cannot be read
    std::vector<DWORD> raw;  // what it was made from
    RECT at{};
    ULONGLONG checked = 0;

    // The pixel at x, y; just after the widget grew, the nearest one there is.
    DWORD At(int x, int y) const { return px[static_cast<size_t>(std::clamp(y, 0, h - 1)) * w + std::clamp(x, 0, w - 1)]; }
};

inline std::map<HWND, Picture>& All() {
    static std::map<HWND, Picture> all;
    return all;
}

inline const Picture* Get(HWND widget) {
    auto it = All().find(widget);
    return it == All().end() || it->second.px.empty() ? nullptr : &it->second;
}

// The window the wallpaper is drawn in: the one without the desktop icons when Windows (or a live wallpaper) split them.
inline HWND DesktopWindow() {
    for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, L"WorkerW", nullptr)) != nullptr;) {
        RECT r{};
        if (IsWindowVisible(h) && !FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr) && GetWindowRect(h, &r) &&
            r.right - r.left >= GetSystemMetrics(SM_CXVIRTUALSCREEN) && r.bottom - r.top >= GetSystemMetrics(SM_CYVIRTUALSCREEN))
            return h;
    }
    return FindWindowW(L"Progman", nullptr);
}

inline std::vector<DWORD> ReadDesktop(const RECT& r) {
    const HWND desk = DesktopWindow();
    RECT o{};
    if (!desk || !GetWindowRect(desk, &o)) return {};
    const int w = r.right - r.left, h = r.bottom - r.top;
    std::vector<DWORD> out;
    HDC from = GetDCEx(desk, nullptr, DCX_WINDOW | DCX_CACHE);
    if (!from) return out;
    HDC mem = CreateCompatibleDC(from);
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB };
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        if (BitBlt(mem, 0, 0, w, h, from, r.left - o.left, r.top - o.top, SRCCOPY)) {
            GdiFlush();
            const DWORD* p = static_cast<const DWORD*>(bits);
            out.assign(p, p + static_cast<size_t>(w) * h);
            for (DWORD& c : out) c &= 0xFFFFFF;
            // nothing but black is what a window that cannot be read gives; over a black wallpaper no picture looks the same
            if (std::all_of(out.begin(), out.end(), [](DWORD c) { return c == 0; })) out.clear();
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    DeleteDC(mem);
    ReleaseDC(desk, from);
    return out;
}

// One pass of a box blur along lines of n pixels that are `step` apart; the ends are continued.
inline void BlurLines(std::vector<DWORD>& px, int lines, int lineStep, int n, int step, int r) {
    std::vector<DWORD> in(n);
    const int size = 2 * r + 1;
    for (int k = 0; k < lines; k++) {
        DWORD* p = px.data() + static_cast<size_t>(k) * lineStep;
        for (int i = 0; i < n; i++) in[i] = p[static_cast<size_t>(i) * step];
        int sr = 0, sg = 0, sb = 0;
        auto add = [&](int i, int sign) {
            const DWORD c = in[std::clamp(i, 0, n - 1)];
            sr += sign * static_cast<int>(c >> 16 & 255);
            sg += sign * static_cast<int>(c >> 8 & 255);
            sb += sign * static_cast<int>(c & 255);
        };
        for (int i = -r; i <= r; i++) add(i, 1);
        for (int i = 0; i < n; i++) {
            p[static_cast<size_t>(i) * step] = static_cast<DWORD>((sr + r) / size) << 16 |
                                               static_cast<DWORD>((sg + r) / size) << 8 | static_cast<DWORD>((sb + r) / size);
            add(i + r + 1, 1);
            add(i - r, -1);
        }
    }
}

// Looks at the desktop under the widget again where that is due; `radius` is the strength of the blur in pixels.
// True when the picture is another one now and the widget has to be drawn. Call it whenever the widget was placed.
inline bool Refresh(HWND widget, bool on, int radius) {
    for (auto it = All().begin(); it != All().end();) it = IsWindow(it->first) ? std::next(it) : All().erase(it);
    if (!on) return All().erase(widget) > 0;
    RECT at{};
    if (!IsWindowVisible(widget) || !GetWindowRect(widget, &at) || IsRectEmpty(&at)) return false;
    Picture& pic = All()[widget];
    const ULONGLONG now = GetTickCount64();
    const bool moved = !EqualRect(&at, &pic.at);
    if (!moved && now - pic.checked < 2000) return false;
    pic.checked = now;

    // the blur takes in what lies around the widget, on its own screen
    MONITORINFO mi{ sizeof(mi) };
    RECT r = at;
    InflateRect(&r, radius * 3, radius * 3);
    if (GetMonitorInfoW(MonitorFromWindow(widget, MONITOR_DEFAULTTONEAREST), &mi)) IntersectRect(&r, &r, &mi.rcMonitor);
    UnionRect(&r, &r, &at);
    std::vector<DWORD> raw = ReadDesktop(r);
    if (!moved && raw == pic.raw) return false;
    const bool had = !pic.px.empty();
    pic.at = at;
    pic.raw = raw;
    pic.w = at.right - at.left;
    pic.h = at.bottom - at.top;
    pic.px.clear();
    if (raw.empty()) return had;
    const int w = r.right - r.left, h = r.bottom - r.top;
    for (int pass = 0; pass < 3; pass++) {
        BlurLines(raw, h, w, w, 1, radius);
        BlurLines(raw, w, 1, h, w, radius);
    }
    pic.px.reserve(static_cast<size_t>(pic.w) * pic.h);
    for (int y = 0; y < pic.h; y++) {
        const auto row = raw.begin() + static_cast<ptrdiff_t>(y + at.top - r.top) * w + (at.left - r.left);
        pic.px.insert(pic.px.end(), row, row + pic.w);
    }
    return true;
}

}  // namespace dock_glass
