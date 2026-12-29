#include "widget.h"
#include "monitors.h"
#include "controls.h"
#include "taskbar_order.h"

#include <commctrl.h>
#include <uiautomation.h>
#include <windowsx.h>
#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

struct BarInstance {
    HWND taskbar = nullptr;
    HWND wnd = nullptr;
    HWND tip = nullptr;
    HWND rebar = nullptr;
    bool isPrimary = false;
    int hoverIdx = -1;
    int dragIdx = -1;
    bool movingWidget = false;
    int wheelAccum = 0;
    std::vector<RECT> slotRects;
    std::wstring tipText;
    int lastW = -1;
    int lastDpi = 0;
    int lastLeft = -1;
    SIZE size{};
    RECT lastTray{};
    RECT lastBar{};
    RECT lastWidgets{};
    RECT lastBattery{};
    RECT lastAdhan{};
};

HINSTANCE g_inst = nullptr;
HWND g_notify = nullptr;
UINT g_clickMsg = 0;
HWND g_lastClickedWnd = nullptr;
bool g_light = false;       // what the widget is drawn for
bool g_systemLight = false; // the Windows taskbar's theme
unsigned g_lookRevision = 0;
bool g_background = false;
bool g_moveMode = false;
bool g_updateDot = false;
std::wstring g_updateVer;
AppLang g_lang = AppLang::English;
std::vector<std::unique_ptr<BarInstance>> g_bars;

const wchar_t* kClass = L"QuickControlsTaskbarWidget";

int DpiFor(HWND taskbar) {
    UINT d = taskbar ? GetDpiForWindow(taskbar) : 0;
    return d ? static_cast<int>(d) : 96;
}
int Px(HWND taskbar, int v) { return MulDiv(v, DpiFor(taskbar), 96); }

// Background UI Automation lookup for Windows 11 Widgets button and XAML system tray icons.
SRWLOCK g_wbLock = SRWLOCK_INIT;
RECT g_wbRect{};
RECT g_xamlTrayRect{};
HWND g_wbRectBar = nullptr;
HWND g_wbTaskbar = nullptr;
HANDLE g_wbWake = nullptr;

bool IsWindows11() {
    static const bool is11 = [] {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        auto fn = nt ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(nt, "RtlGetVersion")) : nullptr;
        OSVERSIONINFOW v{ sizeof(v) };
        return !fn || fn(&v) != 0 || v.dwBuildNumber >= 22000;
    }();
    return is11;
}

// Finds the Widgets button and the bounds of the tray icons (Update icon, Chevron ^, Clock, Quick Settings, etc.).
// Walking the taskbar's elements is expensive, both here and in Explorer, so everything is found in one walk.
void ScanXamlTaskbar(IUIAutomation* uia, HWND bar, RECT& button, RECT& tray) {
    struct Target { PROPERTYID prop; const wchar_t* value; };
    static const Target kTargets[] = {
        { UIA_AutomationIdPropertyId, L"WidgetsButton" },
        { UIA_AutomationIdPropertyId, L"SystemTrayIcon" },
        { UIA_ClassNamePropertyId, L"SystemTray.NotifyIconView" },
        { UIA_ClassNamePropertyId, L"SystemTray.ChevronIconView" },
    };
    RECT br{};
    if (!GetWindowRect(bar, &br) || br.right <= br.left) return;

    IUIAutomationCondition* any = nullptr;
    for (const Target& t : kTargets) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(t.value);
        IUIAutomationCondition* one = nullptr;
        uia->CreatePropertyCondition(t.prop, v, &one);
        VariantClear(&v);
        if (!one) continue;
        if (!any) { any = one; continue; }
        IUIAutomationCondition* both = nullptr;
        uia->CreateOrCondition(any, one, &both);
        one->Release();
        if (both) { any->Release(); any = both; }
    }

    IUIAutomationElement* root = nullptr;
    IUIAutomationCacheRequest* req = nullptr;
    IUIAutomationElementArray* all = nullptr;
    int n = 0;
    if (any && SUCCEEDED(uia->ElementFromHandle(bar, &root)) && root &&
        SUCCEEDED(uia->CreateCacheRequest(&req)) && req &&
        SUCCEEDED(req->AddProperty(UIA_BoundingRectanglePropertyId)) &&
        SUCCEEDED(req->AddProperty(UIA_AutomationIdPropertyId)) &&
        SUCCEEDED(root->FindAllBuildCache(TreeScope_Descendants, any, req, &all)) && all &&
        SUCCEEDED(all->get_Length(&n))) {
        bool haveButton = false;
        for (int i = 0; i < n; i++) {
            IUIAutomationElement* el = nullptr;
            if (FAILED(all->GetElement(i, &el)) || !el) continue;
            RECT er{};
            BSTR id = nullptr;
            const bool hasRect = SUCCEEDED(el->get_CachedBoundingRectangle(&er));
            el->get_CachedAutomationId(&id);
            const bool isButton = id && wcscmp(id, L"WidgetsButton") == 0;
            SysFreeString(id);
            el->Release();
            if (!hasRect) continue;
            if (isButton) {
                if (!haveButton) button = er;
                haveButton = true;
            } else if (er.right > er.left && er.bottom > er.top && er.left >= br.left && er.right <= br.right &&
                       er.top >= br.top - 4 && er.bottom <= br.bottom + 4) {
                if (tray.right <= tray.left) {
                    tray = er;
                } else {
                    tray.left = std::min(tray.left, er.left);
                    tray.top = std::min(tray.top, er.top);
                    tray.right = std::max(tray.right, er.right);
                    tray.bottom = std::max(tray.bottom, er.bottom);
                }
            }
        }
    }
    if (all) all->Release();
    if (req) req->Release();
    if (root) root->Release();
    if (any) any->Release();
}

DWORD WINAPI WidgetsButtonThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IUIAutomation* uia = nullptr;
    HWND bar = nullptr;
    for (;;) {
        WaitForSingleObject(g_wbWake, bar ? 3000 : INFINITE);
        AcquireSRWLockShared(&g_wbLock);
        bar = g_wbTaskbar;
        ReleaseSRWLockShared(&g_wbLock);
        RECT r{};
        RECT xtr{};
        if (bar && IsWindow(bar)) {
            if (!uia)
                CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation), (void**)&uia);
            if (uia) ScanXamlTaskbar(uia, bar, r, xtr);
        }
        AcquireSRWLockExclusive(&g_wbLock);
        if (bar && g_wbTaskbar == bar) {
            g_wbRect = r;
            g_xamlTrayRect = xtr;
            g_wbRectBar = bar;
        }
        ReleaseSRWLockExclusive(&g_wbLock);
    }
}

void WatchWidgetsButton(HWND taskbar) {
    if (!IsWindows11()) return;  // the Windows 10 taskbar has none of these elements
    AcquireSRWLockExclusive(&g_wbLock);
    g_wbTaskbar = taskbar;
    ReleaseSRWLockExclusive(&g_wbLock);
    if (!g_wbWake) {
        g_wbWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE t = g_wbWake ? CreateThread(nullptr, 0, WidgetsButtonThread, nullptr, 0, nullptr) : nullptr;
        if (t) CloseHandle(t);
    }
    if (g_wbWake) SetEvent(g_wbWake);
}

RECT WidgetsButtonRect(HWND taskbar) {
    AcquireSRWLockShared(&g_wbLock);
    RECT r = (g_wbRectBar && g_wbRectBar == taskbar) ? g_wbRect : RECT{};
    ReleaseSRWLockShared(&g_wbLock);
    return r;
}

RECT XamlTrayRect(HWND taskbar) {
    AcquireSRWLockShared(&g_wbLock);
    RECT r = (g_wbRectBar && g_wbRectBar == taskbar) ? g_xamlTrayRect : RECT{};
    ReleaseSRWLockShared(&g_wbLock);
    return r;
}

void ApplyTipTheme(HWND tip) {
    if (!tip) return;
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    static HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto setTheme = ux ? (SetWindowThemeFn)GetProcAddress(ux, "SetWindowTheme") : nullptr;
    if (setTheme) {
        setTheme(tip, g_light ? L"Explorer" : L"DarkMode_Explorer", nullptr);
        SendMessageW(tip, WM_THEMECHANGED, 0, 0);
    }
}

HFONT MakeFont(int px, int weight, const wchar_t* face, const wchar_t* fallback) {
    for (const wchar_t* f : { face, fallback }) {
        HFONT h = CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH, f);
        HDC dc = CreateCompatibleDC(nullptr);
        HGDIOBJ o = SelectObject(dc, h);
        wchar_t got[LF_FACESIZE] = {};
        GetTextFaceW(dc, LF_FACESIZE, got);
        SelectObject(dc, o);
        DeleteDC(dc);
        if (!_wcsicmp(got, f) || f == fallback) return h;
        DeleteObject(h);
    }
    return nullptr;
}

struct Mask {
    int w = 0, h = 0;
    std::vector<BYTE> a;
};

Mask RenderMask(const std::wstring& s, HFONT font, bool darkOnLight) {
    Mask m;
    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ of = SelectObject(dc, font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &sz);
    int W = sz.cx + 8, H = sz.cy + 8;
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ ob = SelectObject(dc, bmp);
    memset(bits, darkOnLight ? 0xFF : 0x00, static_cast<size_t>(W) * H * 4);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, darkOnLight ? RGB(0, 0, 0) : RGB(255, 255, 255));
    TextOutW(dc, 4, 4, s.c_str(), static_cast<int>(s.size()));
    GdiFlush();
    auto* p = static_cast<DWORD*>(bits);
    auto cover = [&](DWORD v) -> BYTE {
        int c = static_cast<int>((v & 0xFF) + ((v >> 8) & 0xFF) + ((v >> 16) & 0xFF)) / 3;
        return static_cast<BYTE>(darkOnLight ? 255 - c : c);
    };
    int x0 = W, y0 = H, x1 = -1, y1 = -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (cover(p[y * W + x])) { x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y); }
    if (x1 >= 0) {
        m.w = x1 - x0 + 1;
        m.h = y1 - y0 + 1;
        m.a.resize(static_cast<size_t>(m.w) * m.h);
        for (int y = 0; y < m.h; y++)
            for (int x = 0; x < m.w; x++) m.a[y * m.w + x] = cover(p[(y0 + y) * W + x0 + x]);
    }
    SelectObject(dc, ob);
    SelectObject(dc, of);
    DeleteObject(bmp);
    DeleteDC(dc);
    return m;
}

struct Rgb { int r, g, b; };

struct Canvas {
    int w, h;
    std::vector<DWORD> px;
    Canvas(int w_, int h_) : w(w_), h(h_), px(static_cast<size_t>(w_) * h_, 0) {}
    void Blend(int x, int y, Rgb c, int a) {
        if (x < 0 || y < 0 || x >= w || y >= h || a <= 0) return;
        DWORD d = px[y * w + x];
        int inv = 255 - a;
        int da = d >> 24, dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
        int oa = a + da * inv / 255;
        int orr = c.r * a / 255 + dr * inv / 255;
        int og = c.g * a / 255 + dg * inv / 255;
        int ob = c.b * a / 255 + db * inv / 255;
        px[y * w + x] = (static_cast<DWORD>(oa) << 24) | (static_cast<DWORD>(orr) << 16) |
                        (static_cast<DWORD>(og) << 8) | static_cast<DWORD>(ob);
    }
    void Draw(const Mask& m, int x, int y, Rgb c, int alpha) {
        for (int j = 0; j < m.h; j++)
            for (int i = 0; i < m.w; i++) Blend(x + i, y + j, c, m.a[j * m.w + i] * alpha / 255);
    }
    void FillRoundRect(int x0, int y0, int x1, int y1, int r, Rgb c, int a) {
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                int dx = x < x0 + r ? (x0 + r) - x : (x >= x1 - r ? x - (x1 - r - 1) : 0);
                int dy = y < y0 + r ? (y0 + r) - y : (y >= y1 - r ? y - (y1 - r - 1) : 0);
                if (dx * dx + dy * dy <= r * r) Blend(x, y, c, a);
            }
    }
};

int SlotCount() {
    return static_cast<int>(controls::GetSlots().size());
}

void SlotToControl(int slotIdx, ControlKind& outKind, int& outMonIdx) {
    auto slots = controls::GetSlots();
    if (slotIdx < 0 || slotIdx >= static_cast<int>(slots.size())) {
        outKind = ControlKind::Volume;
        outMonIdx = -1;
        return;
    }
    outKind = slots[slotIdx].kind;
    outMonIdx = slots[slotIdx].monIdx;
}

wchar_t IconForKind(ControlKind kind) {
    switch (kind) {
        case ControlKind::Volume: {
            int vol = controls::GetValue(ControlKind::Volume);
            if (controls::IsMuted() || vol <= 0) return 0xE74F;
            if (vol <= 33) return 0xE993;
            if (vol <= 66) return 0xE994;
            return 0xE995;
        }
        case ControlKind::Brightness:
            return 0xE706;
        case ControlKind::Warmth:
            return 0xE708;
        default:
            return 0xE706;
    }
}

std::wstring BuildTooltipForIndex(int idx) {
    bool ar = (g_lang == AppLang::Arabic);
    int total = SlotCount();
    if (idx < 0 || idx >= total) {
        std::wstring out;
        wchar_t buf[128]{};
        swprintf_s(buf, ar ? L"الصوت: \u200E%d%%" : L"Volume: %d%%", controls::GetValue(ControlKind::Volume));
        out = buf;
        if (controls::IsPerMonitorBrightness()) {
            int mc = controls::MonitorCount();
            for (int m = 0; m < mc; m++) {
                std::wstring lbl = controls::MonitorLabel(m, g_lang);
                swprintf_s(buf, ar ? L"\nالسطوع (%s): \u200E%d%%" : L"\nBrightness (%s): %d%%",
                           lbl.c_str(), controls::GetValue(ControlKind::Brightness, m));
                out += buf;
            }
        } else {
            swprintf_s(buf, ar ? L"\nالسطوع: \u200E%d%%" : L"\nBrightness: %d%%",
                       controls::GetValue(ControlKind::Brightness));
            out += buf;
        }
        swprintf_s(buf, ar ? L"\nصفار الشاشة: \u200E%d%%" : L"\nEye Warmth: %d%%",
                   controls::GetValue(ControlKind::Warmth));
        out += buf;
        if (g_updateDot && !g_updateVer.empty()) {
            out += ar ? (L"\nيتوفر تحديث: " + g_updateVer) : (L"\nUpdate available: " + g_updateVer);
        }
        return out;
    }

    ControlKind k = ControlKind::Volume;
    int monIdx = -1;
    SlotToControl(idx, k, monIdx);
    int val = controls::GetValue(k, monIdx);

    std::wstring label;
    if (k == ControlKind::Volume) {
        label = ar ? L"الصوت" : L"Volume";
    } else if (k == ControlKind::Warmth) {
        label = ar ? L"صفار الشاشة" : L"Eye Warmth";
    } else {
        label = ar ? L"السطوع" : L"Brightness";
        if (controls::IsPerMonitorBrightness() && monIdx >= 0) {
            label += L" (" + controls::MonitorLabel(monIdx, g_lang) + L")";
        }
    }

    wchar_t buf[96]{};
    swprintf_s(buf, ar ? L"%s: \u200E%d%%" : L"%s: %d%%", label.c_str(), val);
    std::wstring out = buf;
    if (g_updateDot && !g_updateVer.empty()) {
        out += ar ? (L"\nيتوفر تحديث: " + g_updateVer) : (L"\nUpdate available: " + g_updateVer);
    }
    return out;
}

void UpdateTooltip(BarInstance& b, int idx) {
    if (!b.tip) return;
    std::wstring tip = BuildTooltipForIndex(idx);
    if (tip != b.tipText) {
        b.tipText = tip;
        TTTOOLINFOW ti{ sizeof(ti) };
        ti.hwnd = g_notify;
        ti.uId = reinterpret_cast<UINT_PTR>(b.wnd);
        ti.lpszText = const_cast<wchar_t*>(b.tipText.c_str());
        SendMessageW(b.tip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
}

int HitTestScreen(const BarInstance& b) {
    if (!b.wnd) return -1;
    POINT pt{};
    RECT w{};
    if (!GetCursorPos(&pt) || !GetWindowRect(b.wnd, &w)) return -1;
    int x = pt.x - w.left;
    for (int i = 0; i < static_cast<int>(b.slotRects.size()); i++) {
        if (x >= b.slotRects[i].left && x < b.slotRects[i].right) return i;
    }
    return -1;
}

void PaintBar(BarInstance& b) {
    if (!b.wnd || !b.taskbar) return;
    RECT bar{};
    dock_host::BarRect(b.taskbar, &bar);
    int H = bar.bottom - bar.top;
    if (H <= 0) return;

    auto px = [&](int v) { return Px(b.taskbar, v); };
    const int count = SlotCount();
    const bool dock = dock_host::IsDock(b.taskbar);
    const int padX = px(dock ? 8 : 4);
    const int slotW = px(28);
    const int gap = px(2);
    const int W = padX * 2 + slotW * count + gap * std::max(0, count - 1);

    Canvas cv(W, H);
    for (auto& p : cv.px) p = 0x01000000;
    if (g_moveMode) {
        int inset = px(4);
        Rgb bc{ 245, 191, 36 };
        int ba = b.movingWidget ? 230 : 150;
        for (int x = 1; x < W - 1; x++) {
            cv.Blend(x, inset, bc, ba);
            cv.Blend(x, H - inset - 1, bc, ba);
        }
        for (int y = inset; y < H - inset; y++) {
            cv.Blend(1, y, bc, ba);
            cv.Blend(W - 2, y, bc, ba);
        }
    }

    if (dock) {
        // over the desktop picture: a card of its own, like the dock's islands
        dock_host::DrawCard(W, H, px(dock_host::CardLook(g_systemLight).radius), dock_host::CardLook(g_systemLight), dock_glass::Get(b.wnd),
                            [&](int x, int y, COLORREF c, int a) { cv.Blend(x, y, { GetRValue(c), GetGValue(c), GetBValue(c) }, a); });
    } else if (g_background) {
        cv.FillRoundRect(0, px(4), W, H - px(4), px(6),
                         g_light ? Rgb{ 243, 243, 243 } : Rgb{ 32, 32, 32 }, 240);
    }

    if (controls::IsReorderMode()) {
        Rgb rc = g_light ? Rgb{ 0, 103, 192 } : Rgb{ 96, 205, 255 };
        int y0 = px(4), y1 = H - px(4) - 1;
        for (int x = 1; x < W - 1; x += 4) {
            cv.Blend(x, y0, rc, 200);
            cv.Blend(x + 1, y0, rc, 200);
            cv.Blend(x, y1, rc, 200);
            cv.Blend(x + 1, y1, rc, 200);
        }
        for (int y = y0; y <= y1; y += 4) {
            cv.Blend(1, y, rc, 200);
            cv.Blend(W - 2, y, rc, 200);
        }
    }

    HFONT icons = MakeFont(px(16), FW_NORMAL, L"Segoe Fluent Icons", L"Segoe MDL2 Assets");
    HFONT badgeFont = MakeFont(px(10), FW_BOLD, L"Segoe UI", L"Segoe UI");
    Rgb fg = g_light ? Rgb{ 0, 0, 0 } : Rgb{ 255, 255, 255 };
    Rgb warmColor = g_light ? Rgb{ 194, 102, 0 } : Rgb{ 255, 196, 86 };
    Rgb badgeCol = g_light ? Rgb{ 0, 103, 192 } : Rgb{ 96, 205, 255 };

    auto slots = controls::GetSlots();
    b.slotRects.resize(count);
    for (int i = 0; i < count; i++) {
        int sx0 = padX + i * (slotW + gap);
        int sx1 = sx0 + slotW;
        b.slotRects[i] = { sx0, 0, sx1, H };

        if (b.hoverIdx == i) {
            // round like the card on the dock, square like the buttons beside it on the taskbar
            const int hoverR = dock ? dock_host::ItemRadius(px(dock_host::CardLook(g_systemLight).radius), H, px(4), slotW, H - 2 * px(4)) : px(4);
            cv.FillRoundRect(sx0, px(4), sx1, H - px(4), hoverR,
                             g_light ? Rgb{ 0, 0, 0 } : Rgb{ 255, 255, 255 }, g_light ? 20 : 26);
        }

        ControlKind k = slots[i].kind;
        int monIdx = slots[i].monIdx;

        Mask m = RenderMask(std::wstring(1, IconForKind(k)), icons, g_light);
        Rgb c = (k == ControlKind::Warmth && controls::GetValue(ControlKind::Warmth) > 0) ? warmColor : fg;
        int alpha = (k == ControlKind::Brightness && controls::GetValue(ControlKind::Brightness, monIdx) < 0) ? 165 : 255;
        cv.Draw(m, sx0 + (slotW - m.w) / 2, (H - m.h) / 2, c, alpha);

        if (k == ControlKind::Brightness && controls::IsPerMonitorBrightness() && monIdx >= 0 && controls::MonitorCount() > 1) {
            std::wstring num = std::to_wstring(monIdx + 1);
            Mask bm = RenderMask(num, badgeFont, g_light);
            cv.Draw(bm, sx1 - bm.w - px(2), H - bm.h - px(6), badgeCol, 245);
        }
    }

    DeleteObject(icons);
    DeleteObject(badgeFont);

    if (g_updateDot) {
        int r = std::max(2, px(3));
        int cx = W - px(5);
        int cy = px(7);
        Rgb dotCol{ 34, 197, 94 };
        for (int dy = -r; dy <= r; dy++)
            for (int dx = -r; dx <= r; dx++)
                if (dx * dx + dy * dy <= r * r) cv.Blend(cx + dx, cy + dy, dotCol, 240);
    }

    if (dock) dock_host::ClipToCard(cv.px, W, H, px(dock_host::CardLook(g_systemLight).radius));

    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    memcpy(bits, cv.px.data(), static_cast<size_t>(W) * H * 4);
    HGDIOBJ ob = SelectObject(mem, bmp);
    b.size = { W, H };
    SIZE sz{ W, H };
    POINT src{ 0, 0 };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(b.wnd, screen, nullptr, &sz, mem, &src, 0, &bf, ULW_ALPHA);
    SelectObject(mem, ob);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    b.lastW = -1;
}

bool RepositionBar(BarInstance& b) {
    if (!b.wnd || !IsWindow(b.wnd) || !b.taskbar || !IsWindow(b.taskbar)) return false;
    if (dock_host::IsDock(b.taskbar)) {
        RECT strip{};
        if (!dock_host::BarRect(b.taskbar, &strip)) {  // the islands are hidden: so is the widget, until they are back
            if (IsWindowVisible(b.wnd)) ShowWindow(b.wnd, SW_HIDE);
            return true;
        }
        const int dockDpi = DpiFor(b.taskbar);
        if (dockDpi != b.lastDpi || b.size.cy != strip.bottom - strip.top) {
            b.lastDpi = dockDpi;
            PaintBar(b);
        }
        const dock_host::Look look = dock_host::CardLook(g_systemLight);
        taskbar_order::PlaceOnDock(b.taskbar, b.wnd, kClass, b.size);
        if (dock_glass::Refresh(b.wnd, look.glass, MulDiv(8, dockDpi, 96))) PaintBar(b);
        return true;
    }
    RECT bar{};
    GetWindowRect(b.taskbar, &bar);
    if (bar.bottom - bar.top > bar.right - bar.left) return false;

    int dpi = DpiFor(b.taskbar);
    if (dpi != b.lastDpi) {
        b.lastDpi = dpi;
        PaintBar(b);
    }

    auto px = [&](int v) { return Px(b.taskbar, v); };
    bool rtl = (GetWindowLongW(b.taskbar, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0;

    RECT tr{};
    int edge = rtl ? bar.left : bar.right;

    if (b.isPrimary) {
        HWND tray = FindWindowExW(b.taskbar, nullptr, L"TrayNotifyWnd", nullptr);
        if (!tray) return true;
        GetWindowRect(tray, &tr);
        edge = rtl ? tr.right : tr.left;
        RECT xtr = XamlTrayRect(b.taskbar);
        if (xtr.right > xtr.left && xtr.top < bar.bottom && xtr.bottom > bar.top) {
            int barMid = (bar.left + bar.right) / 2;
            if (rtl) { if (xtr.right > edge && xtr.right < barMid) edge = xtr.right; }
            else     { if (xtr.left < edge && xtr.left > barMid) edge = xtr.left; }
        }
    } else {
        bool foundClock = false;
        for (const wchar_t* cls : { L"TrayNotifyWnd", L"ClockButton", L"TrayClockWClass" }) {
            HWND clk = FindWindowExW(b.taskbar, nullptr, cls, nullptr);
            if (clk && IsWindowVisible(clk)) {
                GetWindowRect(clk, &tr);
                if (tr.right > tr.left) {
                    edge = rtl ? tr.right : tr.left;
                    foundClock = true;
                    break;
                }
            }
        }
        if (!foundClock) {
            bool isWin11 = FindWindowExW(b.taskbar, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr) != nullptr;
            int reserve = isWin11 ? px(80) : px(8);
            edge = rtl ? (bar.left + reserve) : (bar.right - reserve);
        }
    }

    if (b.isPrimary && !rtl) {
        for (const wchar_t* cls : { L"ShellFeedsTaskbarViewWindow", L"DynamicContent2" }) {
            HWND feeds = FindWindowExW(b.taskbar, nullptr, cls, nullptr);
            if (!feeds || !IsWindowVisible(feeds)) continue;
            RECT fr{};
            GetWindowRect(feeds, &fr);
            if (fr.left < edge && fr.right > fr.left) edge = fr.left;
        }
    }

    RECT wb = b.isPrimary ? WidgetsButtonRect(b.taskbar) : RECT{};
    RECT br{}, ar{};
    // Sit right after the widget before this one in the shared order (or by the tray when it is the first).
    int dockEdge = taskbar_order::EdgeAfterPredecessors(b.taskbar, b.wnd, kClass, edge, bar, rtl);
    if (wb.right > wb.left && wb.top < bar.bottom && wb.bottom > bar.top &&
        (rtl ? (wb.left < dockEdge + b.size.cx + px(4) && wb.right > dockEdge)
             : (wb.right > dockEdge - b.size.cx - px(4) && wb.left < dockEdge)))
        dockEdge = rtl ? wb.right : wb.left;
    // On a right-to-left taskbar the client x of a window is its screen right edge, so this works for both.
    POINT dp{ dockEdge, bar.top };
    ScreenToClient(b.taskbar, &dp);
    int left = dp.x - b.size.cx - px(4);

    if (b.rebar && IsWindow(b.rebar)) {
        RECT rr{};
        GetWindowRect(b.rebar, &rr);
        POINT tl{ rtl ? rr.right : rr.left, rr.top };
        ScreenToClient(b.taskbar, &tl);
        if (tl.x + (rr.right - rr.left) > left && left > tl.x)
            MoveWindow(b.rebar, tl.x, tl.y, left - tl.x, rr.bottom - rr.top, TRUE);
    }

    bool covered = GetWindow(b.wnd, GW_HWNDPREV) != nullptr;
    if (!covered && EqualRect(&tr, &b.lastTray) && EqualRect(&bar, &b.lastBar) && EqualRect(&wb, &b.lastWidgets) &&
        EqualRect(&br, &b.lastBattery) && EqualRect(&ar, &b.lastAdhan) && b.lastW == b.size.cx && b.lastLeft == left)
        return true;

    b.lastTray = tr;
    b.lastWidgets = wb;
    b.lastBattery = br;
    b.lastAdhan = ar;
    b.lastBar = bar;
    b.lastW = b.size.cx;
    b.lastLeft = left;
    RECT before{}, after{};
    GetWindowRect(b.wnd, &before);
    SetWindowPos(b.wnd, HWND_TOP, left, 0, b.size.cx, b.size.cy, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    GetWindowRect(b.wnd, &after);
    if (!EqualRect(&before, &after)) taskbar_order::BroadcastReflow();  // the widgets after this one follow at once
    return true;
}

// On the dock the widget follows RustyFiles' theme and colours, on a taskbar the Windows theme.
void FollowLook(bool repaint) {
    bool onDock = false;
    for (auto& bar : g_bars) onDock = onDock || dock_host::IsDock(bar->taskbar);
    bool light = g_systemLight;
    if (onDock) {
        const dock_host::Look look = dock_host::CardLook(g_systemLight);
        light = look.light;
        if (look.revision != g_lookRevision) repaint = true;
        g_lookRevision = look.revision;
    }
    if (light == g_light && !repaint) return;
    g_light = light;
    for (auto& bar : g_bars) {
        ApplyTipTheme(bar->tip);
        PaintBar(*bar);
    }
}

UINT_PTR g_moveIdleTimer = 0;

void CALLBACK MoveIdleTimerProc(HWND, UINT, UINT_PTR, DWORD);

// Edit mode locks itself after a minute without moving the widget.
void TouchMoveMode() {
    if (g_moveIdleTimer) { KillTimer(nullptr, g_moveIdleTimer); g_moveIdleTimer = 0; }
    if (g_moveMode) g_moveIdleTimer = SetTimer(nullptr, 0, taskbar_order::kEditIdleMs, MoveIdleTimerProc);
}

void CALLBACK MoveIdleTimerProc(HWND, UINT, UINT_PTR, DWORD) {
    for (auto& bar : g_bars) {
        if (bar->movingWidget) { TouchMoveMode(); return; }  // still dragging
    }
    widget::SetMoveMode(false);
}

void RepositionAll() {
    for (auto& bar : g_bars) {
        bar->lastLeft = -1;
        RepositionBar(*bar);
    }
}

// The tooltip opens by the cursor, which puts it partly over the taskbar. Other apps' widgets that make room for
// small windows on the bar then take it for a widget and step aside, so the whole row jumps while it shows. It is
// kept clear of the bar instead: above it, or below it when the bar is at the top of the screen.
LRESULT CALLBACK TipSubclassProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
    if (msg == WM_WINDOWPOSCHANGING) {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        auto* b = reinterpret_cast<BarInstance*>(ref);
        RECT bar{};
        if (b && b->taskbar && !(pos->flags & SWP_NOMOVE) && dock_host::BarRect(b->taskbar, &bar)) {
            RECT now{};
            GetWindowRect(h, &now);
            const int height = (pos->flags & SWP_NOSIZE) ? now.bottom - now.top : pos->cy;
            if (pos->y < bar.bottom && pos->y + height > bar.top) {
                MONITORINFO mi{ sizeof(mi) };
                GetMonitorInfoW(MonitorFromRect(&bar, MONITOR_DEFAULTTONEAREST), &mi);
                const int gap = MulDiv(4, DpiFor(b->taskbar), 96);
                const bool roomAbove = bar.top - mi.rcMonitor.top >= height + gap;
                pos->y = roomAbove ? bar.top - height - gap : bar.bottom + gap;
            }
        }
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(h, TipSubclassProc, 1);
    }
    return DefSubclassProc(h, msg, wp, lp);
}

LRESULT CALLBACK WidgetProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* b = reinterpret_cast<BarInstance*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (msg == taskbar_order::ReflowMsg()) {
        RepositionAll();
        return 0;
    }
    switch (msg) {
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, (g_moveMode || controls::IsReorderMode()) ? IDC_SIZEALL : IDC_HAND));
                return TRUE;
            }
            return DefWindowProcW(h, msg, wp, lp);
        case WM_MOUSEMOVE:
            if (b) {
                if (b->movingWidget && g_moveMode) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    TouchMoveMode();
                    if (taskbar_order::ReorderAt(b->taskbar, b->wnd, kClass, pt)) {
                        RepositionAll();
                    }
                    return 0;
                }
                int idx = HitTestScreen(*b);
                if (b->dragIdx >= 0 && controls::IsReorderMode()) {
                    PostMessageW(g_notify, g_clickMsg, 2, 0);
                    if (idx >= 0 && idx != b->dragIdx) {
                        controls::MoveSlot(b->dragIdx, idx);
                        b->dragIdx = idx;
                        b->hoverIdx = idx;
                        UpdateTooltip(*b, idx);
                        for (auto& bar : g_bars) PaintBar(*bar);
                    }
                    return 0;
                }
                if (b->hoverIdx != idx) {
                    b->hoverIdx = idx;
                    TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, h, 0 };
                    TrackMouseEvent(&t);
                    UpdateTooltip(*b, idx);
                    PaintBar(*b);
                    RepositionBar(*b);
                }
            }
            return 0;
        case WM_MOUSELEAVE:
            if (b) {
                b->hoverIdx = -1;
                b->wheelAccum = 0;
                UpdateTooltip(*b, -1);
                PaintBar(*b);
                RepositionBar(*b);
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (b) {
                int idx = HitTestScreen(*b);
                if (idx < 0) idx = b->hoverIdx;
                if (idx >= 0 && idx < SlotCount()) {
                    b->wheelAccum += GET_WHEEL_DELTA_WPARAM(wp);
                    int steps = b->wheelAccum / WHEEL_DELTA;
                    if (steps != 0) {
                        b->wheelAccum -= steps * WHEEL_DELTA;
                        ControlKind k = ControlKind::Volume;
                        int monIdx = -1;
                        SlotToControl(idx, k, monIdx);
                        controls::Adjust(k, steps * 5, monIdx);
                        b->hoverIdx = idx;
                        UpdateTooltip(*b, idx);
                        for (auto& bar : g_bars) PaintBar(*bar);
                    }
                }
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (b && g_moveMode) {
                b->movingWidget = true;
                SetCapture(h);
                TouchMoveMode();
                PaintBar(*b);
                return 0;
            }
            if (b && controls::IsReorderMode()) {
                PostMessageW(g_notify, g_clickMsg, 2, 0);
                int idx = HitTestScreen(*b);
                if (idx >= 0) {
                    b->dragIdx = idx;
                    SetCapture(h);
                }
                return 0;
            }
            break;
        case WM_LBUTTONUP:
            if (b) {
                if (b->movingWidget) {
                    b->movingWidget = false;
                    ReleaseCapture();
                    PaintBar(*b);
                    return 0;
                }
                if (b->dragIdx >= 0) {
                    ReleaseCapture();
                    b->dragIdx = -1;
                    return 0;
                }
                if (b->tip) SendMessageW(b->tip, TTM_POP, 0, 0);
                int idx = HitTestScreen(*b);
                if (!g_moveMode && idx >= 0 && idx < SlotCount()) {
                    g_lastClickedWnd = h;
                    PostMessageW(g_notify, g_clickMsg, 0, static_cast<LPARAM>(idx));
                }
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (b && b->movingWidget) {
                b->movingWidget = false;
                PaintBar(*b);
            }
            return 0;
        case WM_RBUTTONUP:
            if (b && b->tip) SendMessageW(b->tip, TTM_POP, 0, 0);
            g_lastClickedWnd = h;
            PostMessageW(g_notify, g_clickMsg, 1, 0);
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void DestroyBar(BarInstance& b) {
    if (b.rebar && IsWindow(b.rebar) && b.taskbar && IsWindow(b.taskbar)) {
        RECT r{};
        GetClientRect(b.taskbar, &r);
        PostMessageW(b.taskbar, WM_SIZE, SIZE_RESTORED, MAKELPARAM(r.right, r.bottom));
    }
    b.rebar = nullptr;
    if (b.tip) { DestroyWindow(b.tip); b.tip = nullptr; }
    if (b.wnd) { DestroyWindow(b.wnd); b.wnd = nullptr; }
}

std::unique_ptr<BarInstance> CreateBar(HWND taskbar, bool isPrimary) {
    if (!taskbar || !IsWindow(taskbar) || !IsWindowVisible(taskbar)) return nullptr;
    const bool dock = dock_host::IsDock(taskbar);
    RECT tb{};
    dock_host::BarRect(taskbar, &tb);
    if (tb.bottom - tb.top > tb.right - tb.left) return nullptr;
    if (isPrimary && !dock && !FindWindowExW(taskbar, nullptr, L"TrayNotifyWnd", nullptr)) return nullptr;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = WidgetProc;
        wc.hInstance = g_inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        registered = RegisterClassExW(&wc) != 0;
    }

    auto b = std::make_unique<BarInstance>();
    b->taskbar = taskbar;
    b->isPrimary = isPrimary;
    b->rebar = (isPrimary && !dock && !FindWindowExW(taskbar, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr))
                   ? FindWindowExW(taskbar, nullptr, L"ReBarWindow32", nullptr)
                   : nullptr;

    b->wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_NOINHERITLAYOUT |
                                 (dock ? WS_EX_TOPMOST | WS_EX_TOOLWINDOW : 0), kClass, L"",
                             dock ? WS_POPUP : WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 1, 1, dock ? nullptr : taskbar,
                             nullptr, g_inst, nullptr);
    if (!b->wnd) return nullptr;
    LONG_PTR ex = GetWindowLongPtrW(b->wnd, GWL_EXSTYLE);
    if (ex & WS_EX_LAYOUTRTL) SetWindowLongPtrW(b->wnd, GWL_EXSTYLE, ex & ~WS_EX_LAYOUTRTL);
    SetWindowLongPtrW(b->wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(b.get()));

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    b->tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                             0, 0, 0, 0, g_notify, nullptr, g_inst, nullptr);
    if (b->tip) {
        ApplyTipTheme(b->tip);
        SetWindowSubclass(b->tip, TipSubclassProc, 1, reinterpret_cast<DWORD_PTR>(b.get()));
        b->tipText = BuildTooltipForIndex(-1);
        TTTOOLINFOW ti{ sizeof(ti) };
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = g_notify;
        ti.uId = reinterpret_cast<UINT_PTR>(b->wnd);
        ti.lpszText = const_cast<wchar_t*>(b->tipText.c_str());
        SendMessageW(b->tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        SendMessageW(b->tip, TTM_SETMAXTIPWIDTH, 0, 600);
        SendMessageW(b->tip, TTM_SETDELAYTIME, TTDT_INITIAL, 150);
    }

    if (isPrimary && !dock) WatchWidgetsButton(taskbar);
    b->lastDpi = DpiFor(taskbar);
    PaintBar(*b);
    b->lastW = -1;
    RepositionBar(*b);
    if (!dock) ShowWindow(b->wnd, SW_SHOWNOACTIVATE);
    return b;
}

struct EnumTaskbarsCtx {
    std::vector<std::pair<HWND, bool>> list;
};

BOOL CALLBACK EnumSecondaryProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumTaskbarsCtx*>(lp);
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) && wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 && IsWindowVisible(hwnd)) {
        ctx->list.push_back({ hwnd, false });
    }
    return TRUE;
}

std::vector<std::pair<HWND, bool>> FindAllTaskbars() {
    EnumTaskbarsCtx ctx;
    HWND primary = dock_host::PrimaryTaskbar();
    if (primary && IsWindowVisible(primary)) {
        ctx.list.push_back({ primary, true });
    }
    EnumWindows(EnumSecondaryProc, reinterpret_cast<LPARAM>(&ctx));
    dock_host::AddDocks(ctx.list);
    monitors::Filter(ctx.list);  // only the screen the user picked, if any
    return ctx.list;
}

}  // namespace

namespace widget {

bool Create(HINSTANCE inst, HWND notifyWnd, UINT clickMsg, bool lightTheme) {
    Destroy();
    g_inst = inst;
    g_notify = notifyWnd;
    g_clickMsg = clickMsg;
    g_systemLight = g_light = lightTheme;
    return Reposition();
}

void Destroy() {
    if (g_wbWake) WatchWidgetsButton(nullptr);
    for (auto& b : g_bars) DestroyBar(*b);
    g_bars.clear();
}

bool Alive() {
    if (g_bars.empty()) return false;
    for (const auto& b : g_bars) {
        if (b->wnd && IsWindow(b->wnd) && b->taskbar && IsWindow(b->taskbar)) return true;
    }
    return false;
}

void Refresh() {
    for (auto& b : g_bars) {
        if (b->wnd && IsWindow(b->wnd)) {
            UpdateTooltip(*b, b->hoverIdx);
            PaintBar(*b);
            RepositionBar(*b);
        }
    }
}

void ResolveSlot(int slotIdx, ControlKind& outKind, int& outMonIdx) {
    SlotToControl(slotIdx, outKind, outMonIdx);
}

void SetLanguage(AppLang lang) {
    g_lang = lang;
    for (auto& b : g_bars) UpdateTooltip(*b, b->hoverIdx);
}

HWND LastClickedWnd() { return g_lastClickedWnd; }

RECT SlotScreenRect(HWND widgetWnd, int slotIdx) {
    RECT r{};
    BarInstance* target = nullptr;
    for (const auto& b : g_bars) {
        if (b->wnd == widgetWnd) { target = b.get(); break; }
    }
    if (!target && !g_bars.empty()) target = g_bars[0].get();
    if (!target || !target->wnd || !IsWindow(target->wnd)) return r;
    if (slotIdx < 0 || slotIdx >= static_cast<int>(target->slotRects.size())) return r;

    RECT w{};
    GetWindowRect(target->wnd, &w);
    r.left = w.left + target->slotRects[slotIdx].left;
    r.right = w.left + target->slotRects[slotIdx].right;
    r.top = w.top;
    r.bottom = w.bottom;
    return r;
}

void SetLightTheme(bool light) {
    g_systemLight = light;
    FollowLook(true);
}

void SetUpdateAvailable(const std::wstring& version) {
    g_updateDot = !version.empty();
    g_updateVer = version;
    for (auto& b : g_bars) {
        UpdateTooltip(*b, b->hoverIdx);
        PaintBar(*b);
    }
}

void SetBackground(bool on) {
    g_background = on;
    for (auto& b : g_bars) PaintBar(*b);
}

void SetMoveMode(bool on) {
    g_moveMode = on;
    for (auto& b : g_bars) {
        if (b->movingWidget && GetCapture() == b->wnd) ReleaseCapture();
        b->movingWidget = false;
        PaintBar(*b);
    }
    TouchMoveMode();
}

bool IsMoveMode() { return g_moveMode; }

bool Reposition() {
    dock_host::Watch([] { Reposition(); });
    auto found = FindAllTaskbars();

    for (auto it = g_bars.begin(); it != g_bars.end();) {
        bool keep = false;
        for (const auto& f : found) {
            if (f.first == (*it)->taskbar && f.second == (*it)->isPrimary) {
                keep = true;
                break;
            }
        }
        if (!keep || !(*it)->wnd || !IsWindow((*it)->wnd)) {
            DestroyBar(**it);
            it = g_bars.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto& f : found) {
        bool exists = false;
        for (const auto& b : g_bars) {
            if (b->taskbar == f.first) { exists = true; break; }
        }
        if (!exists) {
            auto nb = CreateBar(f.first, f.second);
            if (nb) g_bars.push_back(std::move(nb));
        }
    }

    for (auto it = g_bars.begin(); it != g_bars.end();) {
        if (!RepositionBar(**it)) {
            DestroyBar(**it);
            it = g_bars.erase(it);
        } else {
            ++it;
        }
    }

    FollowLook(false);
    return !g_bars.empty();
}

}  // namespace widget
