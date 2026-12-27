#pragma once
#include <windows.h>
#include <commctrl.h>
#include <DispatcherQueue.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <algorithm>
#include <map>
#pragma comment(lib, "runtimeobject.lib")

// Blurred glass behind a widget on the RustyFiles dock. The widget is a layered window, which cannot blur what is behind
// it with round corners, so a second window right under it shows the blur and follows it wherever it goes.
// Needs Windows 10 1809; without it Available() is false and the widget draws a denser card instead.
// Keep this file identical in all the widget projects.

namespace dock_glass {

constexpr const wchar_t* kClass = L"TaskbarWidgetGlass";

namespace wuc = winrt::Windows::UI::Composition;

struct Glass {
    HWND wnd = nullptr;
    wuc::Desktop::DesktopWindowTarget target{ nullptr };
    wuc::ContainerVisual root{ nullptr };
    wuc::CompositionRoundedRectangleGeometry shape{ nullptr };
    float radius = 0;
};

inline std::map<HWND, Glass>& All() {
    static auto* all = new std::map<HWND, Glass>;  // never freed: the compositor may be gone before static objects are
    return *all;
}

// The compositor of the thread that owns the widgets, null when this Windows has none.
inline wuc::Compositor& Engine() {
    struct Kept {  // never freed, see All()
        winrt::Windows::System::DispatcherQueueController queue{ nullptr };
        wuc::Compositor compositor{ nullptr };
    };
    static Kept* kept = [] {
        auto* k = new Kept;
        try {
            HMODULE dll = LoadLibraryExW(L"CoreMessaging.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            auto create = dll ? reinterpret_cast<decltype(&CreateDispatcherQueueController)>(
                                    reinterpret_cast<void*>(GetProcAddress(dll, "CreateDispatcherQueueController")))
                              : nullptr;
            if (!create) return k;
            const DispatcherQueueOptions o{ sizeof(o), DQTYPE_THREAD_CURRENT, DQTAT_COM_NONE };
            winrt::check_hresult(create(o, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(winrt::put_abi(k->queue))));
            wuc::Compositor made;
            made.CreateGeometricClip(made.CreateRoundedRectangleGeometry());  // throws before Windows 10 1809
            k->compositor = made;
        } catch (...) {
        }
        return k;
    }();
    return kept->compositor;
}

inline bool Available() { return Engine() != nullptr; }

inline void Remove(HWND widget) {
    auto it = All().find(widget);
    if (it == All().end()) return;
    const HWND wnd = it->second.wnd;
    All().erase(it);
    DestroyWindow(wnd);
}

inline void Follow(HWND widget) {
    auto it = All().find(widget);
    if (it == All().end()) return;
    const Glass& g = it->second;
    if (!IsWindowVisible(widget)) {
        ShowWindow(g.wnd, SW_HIDE);
        return;
    }
    RECT r{};
    GetWindowRect(widget, &r);
    const float w = static_cast<float>(r.right - r.left), h = static_cast<float>(r.bottom - r.top);
    try {
        const float round = std::min(g.radius, std::min(w, h) / 2);
        g.root.Size({ w, h });
        g.shape.Size({ w, h });
        g.shape.CornerRadius({ round, round });
    } catch (...) {
    }
    SetWindowPos(g.wnd, widget, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

inline LRESULT CALLBACK WidgetProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    if (m == WM_NCDESTROY) {
        RemoveWindowSubclass(h, WidgetProc, id);
        Remove(h);
    }
    const LRESULT r = DefSubclassProc(h, m, w, l);
    if (m == WM_WINDOWPOSCHANGED) Follow(h);
    return r;
}

// Puts glass with this corner radius (screen px) under the widget, or takes it away. Call it as often as you like.
inline void Set(HWND widget, bool on, int radius) {
    auto it = All().find(widget);
    if (!on || !Available()) {
        Remove(widget);
        return;
    }
    if (it != All().end()) {
        if (it->second.radius != static_cast<float>(radius)) {
            it->second.radius = static_cast<float>(radius);
            Follow(widget);
        }
        return;
    }
    static const ATOM cls = [] {
        WNDCLASSW c{};
        c.lpfnWndProc = DefWindowProcW;
        c.hInstance = GetModuleHandleW(nullptr);
        c.lpszClassName = kClass;
        return RegisterClassW(&c);
    }();
    if (!cls) return;
    Glass g;
    g.radius = static_cast<float>(radius);
    g.wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP,
                            kClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g.wnd) return;
    // lets the window use the picture behind it (ACCENT_ENABLE_HOSTBACKDROP)
    struct Accent { int state, flags; DWORD color; int animation; } accent{ 5, 0, 0, 0 };
    struct Data { int kind; void* data; SIZE_T size; } data{ 19, &accent, sizeof(accent) };
    if (auto set = reinterpret_cast<BOOL(WINAPI*)(HWND, Data*)>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute")))) set(g.wnd, &data);
    try {
        wuc::Compositor& c = Engine();
        winrt::check_hresult(c.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>()->CreateDesktopWindowTarget(
            g.wnd, FALSE, reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(winrt::put_abi(g.target))));
        g.root = c.CreateContainerVisual();
        g.shape = c.CreateRoundedRectangleGeometry();
        g.root.Clip(c.CreateGeometricClip(g.shape));
        auto blur = c.CreateSpriteVisual();
        blur.RelativeSizeAdjustment({ 1, 1 });
        blur.Brush(c.CreateHostBackdropBrush());
        g.root.Children().InsertAtTop(blur);
        g.target.Root(g.root);
    } catch (...) {
        DestroyWindow(g.wnd);
        return;
    }
    All()[widget] = g;
    SetWindowSubclass(widget, WidgetProc, 1, 0);
    Follow(widget);
}

}  // namespace dock_glass
