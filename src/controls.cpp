#include "controls.h"
#include "brightness.h"

#include <endpointvolume.h>
#include <lowlevelmonitorconfigurationapi.h>
#include <mmdeviceapi.h>
#include <physicalmonitorenumerationapi.h>
#include <wbemidl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace {

const wchar_t* kSettingsKey = L"Software\\TaskbarQuickControls";
const wchar_t* kDimClass = L"QuickControlsDimOverlay";

struct MonitorEntry {
    HMONITOR hMon = nullptr;
    RECT rc{};
    bool isPrimary = false;
    std::wstring deviceName;
    std::wstring id;        // stable identity: \\.\DISPLAYn and the list position can move to another monitor
    bool internal = false;  // laptop panel
    int brightness = 80;
    HWND dimWnd = nullptr;
};

int g_values[3] = { 50, 80, 0 };  // Unified Volume, Brightness (-90..100), Warmth
bool g_muted = false;
bool g_perMonitor = false;
bool g_reorderMode = false;
std::vector<MonitorEntry> g_monitors;
std::vector<std::wstring> g_savedOrder;
HWND g_notifyWnd = nullptr;
UINT g_displayMsg = 0;

bool ReadRegDword(const wchar_t* name, int& out) {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS) {
        out = static_cast<int>(v);
        return true;
    }
    return false;
}

void WriteRegDword(const wchar_t* name, int val) {
    DWORD v = static_cast<DWORD>(val);
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_DWORD, &v, sizeof(v));
}

std::wstring ReadRegString(const wchar_t* name) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || size < sizeof(wchar_t))
        return {};
    std::wstring out(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_SZ, nullptr, out.data(), &size) != ERROR_SUCCESS)
        return {};
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

void WriteRegString(const wchar_t* name, const std::wstring& val) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_SZ, val.c_str(),
                    static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
}

std::wstring SlotKey(const SlotDef& s) {
    if (s.kind == ControlKind::Volume) return L"vol";
    if (s.kind == ControlKind::Warmth) return L"warm";
    if (s.monIdx >= 0) return L"bri_" + std::to_wstring(s.monIdx);
    return L"bri";
}

void LoadSavedOrder() {
    g_savedOrder.clear();
    std::wstring raw = ReadRegString(L"IconOrder");
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t comma = raw.find(L',', pos);
        if (comma == std::wstring::npos) comma = raw.size();
        std::wstring tok = raw.substr(pos, comma - pos);
        if (!tok.empty()) g_savedOrder.push_back(tok);
        pos = comma + 1;
    }
}

void SaveSlotOrder(const std::vector<SlotDef>& slots) {
    g_savedOrder.clear();
    std::wstring joined;
    for (size_t i = 0; i < slots.size(); i++) {
        std::wstring k = SlotKey(slots[i]);
        g_savedOrder.push_back(k);
        if (i > 0) joined.push_back(L',');
        joined += k;
    }
    WriteRegString(L"IconOrder", joined);
}

const wchar_t* RegName(ControlKind kind) {
    switch (kind) {
        case ControlKind::Volume:     return L"SavedVolume";
        case ControlKind::Brightness: return L"SavedBrightness";
        case ControlKind::Warmth:     return L"SavedWarmth";
        default:                      return L"";
    }
}

std::wstring MonitorBrightnessRegName(int idx) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"SavedBrightness_%d", idx);
    return buf;
}

std::wstring MonitorBrightnessRegName(const std::wstring& id) { return L"SavedBrightness_" + id; }

// ---- Volume (Core Audio) ----------------------------------------------------------------------

IAudioEndpointVolume* GetAudioEndpoint() {
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))) || !en) {
        return nullptr;
    }
    IMMDevice* dev = nullptr;
    IAudioEndpointVolume* ep = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev) {
        dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ep));
        dev->Release();
    }
    en->Release();
    return ep;
}

bool ReadSystemVolume(int& outPct, bool& outMuted) {
    IAudioEndpointVolume* ep = GetAudioEndpoint();
    if (!ep) return false;
    float scalar = 0.0f;
    BOOL muted = FALSE;
    bool ok = SUCCEEDED(ep->GetMasterVolumeLevelScalar(&scalar));
    if (SUCCEEDED(ep->GetMute(&muted))) outMuted = (muted != FALSE);
    ep->Release();
    if (ok) outPct = std::clamp(static_cast<int>(std::llround(scalar * 100.0f)), 0, 100);
    return ok;
}

bool WriteSystemVolume(int pct) {
    IAudioEndpointVolume* ep = GetAudioEndpoint();
    if (!ep) return false;
    pct = std::clamp(pct, 0, 100);
    bool ok = SUCCEEDED(ep->SetMasterVolumeLevelScalar(static_cast<float>(pct) / 100.0f, nullptr));
    ep->SetMute(pct == 0 ? TRUE : FALSE, nullptr);
    g_muted = (pct == 0);
    ep->Release();
    return ok;
}

// ---- Brightness (HDR SDR White Level + DDC/CI per-HMONITOR + WMI fallback) --------------------

struct DisplayConfigSetSdrWhiteLevel {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    ULONG sdrWhiteLevel;
    BYTE finalValue;
};

constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kSetSdrWhiteLevelType =
    static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(0xFFFFFFEE);  // -18

bool FindDisplayTargetForDevice(const std::wstring& deviceName, DISPLAYCONFIG_PATH_TARGET_INFO& outTarget) {
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0)
        return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
        return false;

    for (UINT32 i = 0; i < pathCount; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS &&
            _wcsicmp(src.viewGdiDeviceName, deviceName.c_str()) == 0) {
            outTarget = paths[i].targetInfo;
            return true;
        }
    }
    return false;
}

void ReadMonitorIdentity(MonitorEntry& m) {
    m.id = m.deviceName;
    DISPLAYCONFIG_PATH_TARGET_INFO target{};
    if (!FindDisplayTargetForDevice(m.deviceName, target)) return;
    m.internal = target.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
                 target.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS ||
                 target.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
                 target.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED;

    DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = target.adapterId;
    name.header.id = target.id;
    if (DisplayConfigGetDeviceInfo(&name.header) == ERROR_SUCCESS && name.monitorDevicePath[0])
        m.id = name.monitorDevicePath;
}

brightness::HdrState ReadHdrState(const std::wstring& deviceName) {
    DISPLAYCONFIG_PATH_TARGET_INFO target{};
    if (!FindDisplayTargetForDevice(deviceName, target)) return brightness::HdrState::Unknown;

    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info{};
    info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    info.header.size = sizeof(info);
    info.header.adapterId = target.adapterId;
    info.header.id = target.id;
    if (DisplayConfigGetDeviceInfo(&info.header) != ERROR_SUCCESS) return brightness::HdrState::Unknown;
    // wideColorEnforced: Windows 11 automatic color management on an SDR display, which is not HDR.
    return (info.advancedColorEnabled && !info.wideColorEnforced) ? brightness::HdrState::On : brightness::HdrState::Off;
}

bool ReadHdrSdrBrightness(const std::wstring& deviceName, int& outPct) {
    DISPLAYCONFIG_PATH_TARGET_INFO target{};
    if (!FindDisplayTargetForDevice(deviceName, target)) return false;

    DISPLAYCONFIG_SDR_WHITE_LEVEL lvl{};
    lvl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
    lvl.header.size = sizeof(lvl);
    lvl.header.adapterId = target.adapterId;
    lvl.header.id = target.id;
    if (DisplayConfigGetDeviceInfo(&lvl.header) != ERROR_SUCCESS) return false;

    // Windows maps 0..100% SDR content brightness to 1000..6000 (80..480 nits).
    int pct = static_cast<int>(std::llround((static_cast<double>(lvl.SDRWhiteLevel) - 1000.0) / 50.0));
    outPct = std::clamp(pct, 0, 100);
    return true;
}

bool WriteHdrSdrBrightness(const std::wstring& deviceName, int pct) {
    DISPLAYCONFIG_PATH_TARGET_INFO target{};
    if (!FindDisplayTargetForDevice(deviceName, target)) return false;

    pct = std::clamp(pct, 0, 100);
    DisplayConfigSetSdrWhiteLevel req{};
    req.header.type = kSetSdrWhiteLevelType;
    req.header.size = sizeof(req);
    req.header.adapterId = target.adapterId;
    req.header.id = target.id;
    req.sdrWhiteLevel = static_cast<ULONG>(1000 + pct * 50);
    req.finalValue = 1;
    return DisplayConfigSetDeviceInfo(&req.header) == ERROR_SUCCESS;
}

// Brightness is code 0x10 in the MCCS standard. Some monitors only have the older backlight codes.
struct DdcControl {
    BYTE code = 0;
    DWORD maxB = 0;
};

// Calls fn(handle, index) for each physical monitor behind hMon; true if any call returned true.
template <typename Fn>
bool ForEachPhysicalMonitor(HMONITOR hMon, Fn fn) {
    DWORD count = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(hMon, &count) || count == 0) return false;
    std::vector<PHYSICAL_MONITOR> mons(count);
    if (!GetPhysicalMonitorsFromHMONITOR(hMon, count, mons.data())) return false;
    bool any = false;
    for (DWORD i = 0; i < count; i++) any = fn(mons[i].hPhysicalMonitor, i) || any;
    DestroyPhysicalMonitors(count, mons.data());
    return any;
}

// Some monitors garble many of their replies, so one failed read says nothing.
bool ReadDdc(HANDLE mon, DdcControl& control, int& outPct) {
    for (BYTE code : { BYTE(0x10), BYTE(0x13), BYTE(0x6B) }) {
        bool unsupported = false;
        for (int i = 0; i < 3 && !unsupported; i++) {
            DWORD cur = 0, maxB = 0;
            if (GetVCPFeatureAndVCPFeatureReply(mon, code, nullptr, &cur, &maxB)) {
                if (maxB == 0) { unsupported = true; break; }
                control = { code, maxB };
                outPct = static_cast<int>(std::llround(100.0 * std::min(cur, maxB) / maxB));
                return true;
            }
            unsupported = GetLastError() == static_cast<DWORD>(ERROR_GRAPHICS_DDCCI_VCP_NOT_SUPPORTED);
            if (!unsupported) Sleep(40);
        }
        if (!unsupported) return false;  // no clear answer: do not guess another code
    }
    return false;
}

bool ReadDdcMonitorBrightness(HMONITOR hMon, int& outPct) {
    bool done = false;
    return ForEachPhysicalMonitor(hMon, [&](HANDLE mon, DWORD) {
        DdcControl control;
        if (!done) done = ReadDdc(mon, control, outPct);
        return done;
    });
}

// The code and maximum never change, so they are read once: a write is then a single command that does not
// depend on a reply.
bool WriteDdcMonitorBrightness(const brightness::Display& d, int pct) {
    static std::mutex mu;
    static std::map<std::pair<std::wstring, DWORD>, DdcControl> known;
    return ForEachPhysicalMonitor(d.mon, [&](HANDLE mon, DWORD i) {
        const std::pair<std::wstring, DWORD> key{ d.id, i };
        DdcControl c;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto it = known.find(key);
            if (it != known.end()) c = it->second;
        }
        if (!c.code) {
            int cur = 0;
            if (!ReadDdc(mon, c, cur)) return false;
            std::lock_guard<std::mutex> lk(mu);
            known[key] = c;
        }
        return SetVCPFeature(mon, c.code, static_cast<DWORD>(std::llround(c.maxB * (pct / 100.0)))) != FALSE;
    });
}

IWbemServices* ConnectWmi() {
    IWbemLocator* loc = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
                                reinterpret_cast<void**>(&loc))) || !loc) {
        return nullptr;
    }
    IWbemServices* svc = nullptr;
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    if (ns) {
        if (SUCCEEDED(loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc)) && svc) {
            CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                              RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
        }
        SysFreeString(ns);
    }
    loc->Release();
    return svc;
}

// A WMI instance name is the monitor's device path in another form:
//   \\?\DISPLAY#ABC1234#5&1&0&UID256#{guid}  ->  DISPLAY\ABC1234\5&1&0&UID256_0
bool IsWmiInstanceOf(IWbemClassObject* obj, const std::wstring& monitorId) {
    if (monitorId.rfind(L"\\\\?\\", 0) != 0) return false;
    std::wstring want = monitorId.substr(4, monitorId.rfind(L'#') - 4);
    std::replace(want.begin(), want.end(), L'#', L'\\');
    want += L'_';
    VARIANT v;
    VariantInit(&v);
    bool same = SUCCEEDED(obj->Get(L"InstanceName", 0, &v, nullptr, nullptr)) && v.vt == VT_BSTR &&
                _wcsnicmp(v.bstrVal, want.c_str(), want.size()) == 0;
    VariantClear(&v);
    return same;
}

bool ReadWmiBrightness(const std::wstring& monitorId, int& outPct) {
    IWbemServices* svc = ConnectWmi();
    if (!svc) return false;
    bool ok = false;
    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT * FROM WmiMonitorBrightness");
    IEnumWbemClassObject* en = nullptr;
    if (lang && query && SUCCEEDED(svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en)) && en) {
        IWbemClassObject* obj = nullptr;
        ULONG ret = 0;
        while (!ok && SUCCEEDED(en->Next(WBEM_INFINITE, 1, &obj, &ret)) && ret == 1 && obj) {
            if (!IsWmiInstanceOf(obj, monitorId)) { obj->Release(); continue; }
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &v, nullptr, nullptr))) {
                if (v.vt == VT_UI1) { outPct = std::clamp(static_cast<int>(v.bVal), 0, 100); ok = true; }
                else if (v.vt == VT_I4) { outPct = std::clamp(static_cast<int>(v.lVal), 0, 100); ok = true; }
            }
            VariantClear(&v);
            obj->Release();
        }
        en->Release();
    }
    if (lang) SysFreeString(lang);
    if (query) SysFreeString(query);
    svc->Release();
    return ok;
}

bool WriteWmiBrightness(const std::wstring& monitorId, int pct) {
    IWbemServices* svc = ConnectWmi();
    if (!svc) return false;
    bool ok = false;
    BSTR clsName = SysAllocString(L"WmiMonitorBrightnessMethods");
    BSTR methName = SysAllocString(L"WmiSetBrightness");
    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT * FROM WmiMonitorBrightnessMethods");
    IWbemClassObject* cls = nullptr;
    IEnumWbemClassObject* en = nullptr;
    if (clsName && methName && lang && query &&
        SUCCEEDED(svc->GetObject(clsName, 0, nullptr, &cls, nullptr)) && cls &&
        SUCCEEDED(svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en)) && en) {
        IWbemClassObject* inSig = nullptr;
        if (SUCCEEDED(cls->GetMethod(methName, 0, &inSig, nullptr)) && inSig) {
            IWbemClassObject* inst = nullptr;
            ULONG ret = 0;
            while (SUCCEEDED(en->Next(WBEM_INFINITE, 1, &inst, &ret)) && ret == 1 && inst) {
                if (!IsWmiInstanceOf(inst, monitorId)) { inst->Release(); continue; }
                VARIANT path;
                VariantInit(&path);
                if (SUCCEEDED(inst->Get(L"__PATH", 0, &path, nullptr, nullptr)) && path.vt == VT_BSTR) {
                    IWbemClassObject* inParams = nullptr;
                    if (SUCCEEDED(inSig->SpawnInstance(0, &inParams)) && inParams) {
                        VARIANT vTimeout, vBright;
                        VariantInit(&vTimeout);
                        VariantInit(&vBright);
                        vTimeout.vt = VT_I4;
                        vTimeout.lVal = 1;
                        vBright.vt = VT_UI1;
                        vBright.bVal = static_cast<BYTE>(std::clamp(pct, 0, 100));
                        inParams->Put(L"Timeout", 0, &vTimeout, 0);
                        inParams->Put(L"Brightness", 0, &vBright, 0);
                        if (SUCCEEDED(svc->ExecMethod(path.bstrVal, methName, 0, nullptr, inParams, nullptr, nullptr))) {
                            ok = true;
                        }
                        inParams->Release();
                    }
                }
                VariantClear(&path);
                inst->Release();
            }
            inSig->Release();
        }
    }
    if (en) en->Release();
    if (cls) cls->Release();
    if (clsName) SysFreeString(clsName);
    if (methName) SysFreeString(methName);
    if (lang) SysFreeString(lang);
    if (query) SysFreeString(query);
    svc->Release();
    return ok;
}

// Laptop panels use WMI and most monitors use DDC/CI, but each can be the other way round.
bool WriteBacklight(const brightness::Display& d, int pct) {
    if (d.internal) return WriteWmiBrightness(d.id, pct) || WriteDdcMonitorBrightness(d, pct);
    return WriteDdcMonitorBrightness(d, pct) || WriteWmiBrightness(d.id, pct);
}

bool ReadBacklight(const brightness::Display& d, int& outPct) {
    if (d.internal) return ReadWmiBrightness(d.id, outPct) || ReadDdcMonitorBrightness(d.mon, outPct);
    return ReadDdcMonitorBrightness(d.mon, outPct) || ReadWmiBrightness(d.id, outPct);
}

// ---- Warmth / Eye// ---- Warmth / Eye Protection (Gamma Ramp) -----------------------------------------------------

struct GammaCtx {
    WORD ramp[3][256];
};

BOOL CALLBACK EnumGammaProc(HMONITOR hMon, HDC, LPRECT, LPARAM lp) {
    auto* ctx = reinterpret_cast<GammaCtx*>(lp);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        HDC dc = CreateDCW(L"DISPLAY", mi.szDevice, nullptr, nullptr);
        if (dc) {
            SetDeviceGammaRamp(dc, ctx->ramp);
            DeleteDC(dc);
        }
    }
    return TRUE;
}

void ApplyWarmthGamma(int pct) {
    double t = std::clamp(pct, 0, 100) / 100.0;
    double rScale = 1.0;
    double gScale = 1.0 - 0.24 * t;
    double bScale = 1.0 - 0.62 * t;

    GammaCtx ctx{};
    for (int i = 0; i < 256; i++) {
        double base = i * 257.0;
        ctx.ramp[0][i] = static_cast<WORD>(std::clamp(static_cast<int>(std::llround(base * rScale)), 0, 65535));
        ctx.ramp[1][i] = static_cast<WORD>(std::clamp(static_cast<int>(std::llround(base * gScale)), 0, 65535));
        ctx.ramp[2][i] = static_cast<WORD>(std::clamp(static_cast<int>(std::llround(base * bScale)), 0, 65535));
    }
    EnumDisplayMonitors(nullptr, nullptr, EnumGammaProc, reinterpret_cast<LPARAM>(&ctx));
}

// ---- Dimming Overlay (one per monitor) -------------------------------------------------

LRESULT CALLBACK DimOverlayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, msg, wp, lp);
}

void EnsureDimClass() {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = DimOverlayProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kDimClass;
        reg = RegisterClassExW(&wc) != 0;
    }
}

void ApplyOverlayToRect(HWND& wnd, const RECT& rc, int dimPct) {
    if (dimPct <= 0) {
        if (wnd && IsWindow(wnd)) ShowWindow(wnd, SW_HIDE);
        return;
    }
    dimPct = std::min(dimPct, 90);
    BYTE alpha = static_cast<BYTE>(MulDiv(dimPct, 255, 100));
    EnsureDimClass();

    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    if (!wnd || !IsWindow(wnd)) {
        wnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kDimClass, L"", WS_POPUP,
            rc.left, rc.top, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    } else {
        SetWindowPos(wnd, HWND_TOPMOST, rc.left, rc.top, w, h, SWP_NOACTIVATE);
    }

    if (wnd) {
        SetLayeredWindowAttributes(wnd, 0, alpha, LWA_ALPHA);
        // The dimming is for this screen only: screen sharing, recording and screenshots see the screen without it.
        // A layered window takes this only once its attributes are set. Needs Windows 10 2004 or later; on older
        // versions the call fails and the overlay can still be captured.
        DWORD affinity = 0;
        if (GetWindowDisplayAffinity(wnd, &affinity) && affinity != 0x00000011)
            SetWindowDisplayAffinity(wnd, 0x00000011 /* WDA_EXCLUDEFROMCAPTURE */);
        ShowWindow(wnd, SW_SHOWNA);
    }
}

// ---- Monitor Enumeration ----------------------------------------------------------------------

BOOL CALLBACK EnumMonitorsProc(HMONITOR hMon, HDC, LPRECT, LPARAM lp) {
    auto* out = reinterpret_cast<std::vector<MonitorEntry>*>(lp);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        MonitorEntry e;
        e.hMon = hMon;
        e.rc = mi.rcMonitor;
        e.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        e.deviceName = mi.szDevice;
        ReadMonitorIdentity(e);
        out->push_back(std::move(e));
    }
    return TRUE;
}

brightness::Display ToDisplay(const MonitorEntry& m, int pct) {
    brightness::Display d;
    d.id = m.id;
    d.device = m.deviceName;
    d.mon = m.hMon;
    d.internal = m.internal;
    d.pct = std::max(0, pct);
    return d;
}

// The level the display is at now, in the same terms the slider uses.
bool ReadCurrentBrightness(const MonitorEntry& m, int& outPct) {
    if (!m.internal && ReadHdrState(m.deviceName) == brightness::HdrState::On)
        return ReadHdrSdrBrightness(m.deviceName, outPct);
    return ReadBacklight(ToDisplay(m, 0), outPct);
}

void RefreshMonitors() {
    std::vector<MonitorEntry> next;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorsProc, reinterpret_cast<LPARAM>(&next));
    std::sort(next.begin(), next.end(), [](const MonitorEntry& a, const MonitorEntry& b) {
        if (a.isPrimary != b.isPrimary) return a.isPrimary > b.isPrimary;
        if (a.rc.left != b.rc.left) return a.rc.left < b.rc.left;
        return a.rc.top < b.rc.top;
    });

    for (size_t i = 0; i < next.size(); i++) {
        // Preserve existing dimWnd & brightness if same monitor, else load from Registry.
        bool matched = false;
        for (auto& old : g_monitors) {
            if (old.id == next[i].id) {
                next[i].dimWnd = old.dimWnd;
                next[i].brightness = old.brightness;
                old.dimWnd = nullptr;
                matched = true;
                break;
            }
        }
        if (!matched) {
            int saved = g_values[1];
            // The value saved by position is from versions before 1.3.13.
            if (ReadRegDword(MonitorBrightnessRegName(next[i].id).c_str(), saved)) {
                next[i].brightness = std::clamp(saved, -90, 100);
            } else if (ReadRegDword(MonitorBrightnessRegName(static_cast<int>(i)).c_str(), saved)) {
                WriteRegDword(MonitorBrightnessRegName(next[i].id).c_str(), saved);
                next[i].brightness = std::clamp(saved, -90, 100);
            } else {
                next[i].brightness = g_values[1];
                ReadCurrentBrightness(next[i], next[i].brightness);
            }
        }
    }

    for (auto& old : g_monitors) {
        if (old.dimWnd && IsWindow(old.dimWnd)) DestroyWindow(old.dimWnd);
    }
    g_monitors = std::move(next);
}

void ApplyOverlays() {
    for (auto& m : g_monitors) {
        int pct = g_perMonitor ? m.brightness : g_values[1];
        // Below 0 the overlay dims further than the hardware can. Without a working brightness control it does
        // all of the dimming, spread over the whole slider.
        int dim = brightness::NeedsSoftwareDimming(m.id) ? MulDiv(100 - pct, 90, 190) : -pct;
        ApplyOverlayToRect(m.dimWnd, m.rc, dim);
    }
}

void SyncBrightness(bool force, DWORD delayMs = 0) {
    std::vector<brightness::Display> displays;
    for (const auto& m : g_monitors) displays.push_back(ToDisplay(m, g_perMonitor ? m.brightness : g_values[1]));
    brightness::Sync(displays, force, delayMs);
    ApplyOverlays();
}

void StartBrightness() {
    brightness::Backend hw;
    hw.hdr = [](const brightness::Display& d) { return ReadHdrState(d.device); };
    hw.writeSdrWhite = [](const brightness::Display& d, int pct) { return WriteHdrSdrBrightness(d.device, pct); };
    hw.writeBacklight = WriteBacklight;
    hw.readBacklight = ReadBacklight;
    brightness::Start(std::move(hw), [] {
        if (g_notifyWnd) PostMessageW(g_notifyWnd, g_displayMsg, 0, 0);
    });
}

}  // namespace

namespace controls {

AppLang LoadLanguage() {
    int v = 0;
    if (ReadRegDword(L"Language", v)) {
        return (v == static_cast<int>(AppLang::Arabic)) ? AppLang::Arabic : AppLang::English;
    }
    return (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_ARABIC) ? AppLang::Arabic : AppLang::English;
}

void SaveLanguage(AppLang lang) {
    WriteRegDword(L"Language", static_cast<int>(lang));
}

bool IsPerMonitorBrightness() { return g_perMonitor; }

void SetPerMonitorBrightness(bool on) {
    g_perMonitor = on;
    WriteRegDword(L"PerMonitorBrightness", on ? 1 : 0);
    RefreshMonitors();
    SyncBrightness(true);
}

int MonitorCount() {
    return g_monitors.empty() ? 1 : static_cast<int>(g_monitors.size());
}

std::wstring MonitorLabel(int monIdx, AppLang lang) {
    bool ar = (lang == AppLang::Arabic);
    wchar_t buf[64]{};
    swprintf_s(buf, ar ? L"الشاشة %d" : L"Display %d", monIdx + 1);
    return buf;
}

bool IsReorderMode() { return g_reorderMode; }
void SetReorderMode(bool on) { g_reorderMode = on; }

std::vector<SlotDef> GetSlots() {
    std::vector<SlotDef> active;
    active.push_back({ ControlKind::Volume, -1 });
    if (g_perMonitor) {
        int mc = MonitorCount();
        for (int i = 0; i < mc; i++) active.push_back({ ControlKind::Brightness, i });
    } else {
        active.push_back({ ControlKind::Brightness, -1 });
    }
    active.push_back({ ControlKind::Warmth, -1 });

    if (g_savedOrder.empty()) return active;

    std::vector<SlotDef> ordered;
    std::vector<bool> used(active.size(), false);
    for (const auto& key : g_savedOrder) {
        for (size_t i = 0; i < active.size(); i++) {
            if (!used[i] && SlotKey(active[i]) == key) {
                ordered.push_back(active[i]);
                used[i] = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < active.size(); i++) {
        if (!used[i]) ordered.push_back(active[i]);
    }
    return ordered;
}

void MoveSlot(int fromIdx, int toIdx) {
    auto slots = GetSlots();
    int n = static_cast<int>(slots.size());
    if (fromIdx < 0 || fromIdx >= n || toIdx < 0 || toIdx >= n || fromIdx == toIdx) return;
    SlotDef item = slots[fromIdx];
    slots.erase(slots.begin() + fromIdx);
    slots.insert(slots.begin() + toIdx, item);
    SaveSlotOrder(slots);
}

void Init(HWND notifyWnd, UINT displayMsg) {
    g_notifyWnd = notifyWnd;
    g_displayMsg = displayMsg;
    LoadSavedOrder();
    int pm = 0;
    if (ReadRegDword(L"PerMonitorBrightness", pm)) g_perMonitor = (pm != 0);

    int v = 0;
    if (ReadRegDword(RegName(ControlKind::Volume), v)) {
        g_values[0] = std::clamp(v, 0, 100);
        WriteSystemVolume(g_values[0]);
    } else if (ReadSystemVolume(v, g_muted)) {
        g_values[0] = v;
        WriteRegDword(RegName(ControlKind::Volume), v);
    }

    bool firstRun = false;
    if (ReadRegDword(RegName(ControlKind::Brightness), v)) {
        g_values[1] = std::clamp(v, -90, 100);
    } else {
        firstRun = true;
    }

    RefreshMonitors();
    if (firstRun) {  // start from the level the main display is at
        if (!g_monitors.empty()) ReadCurrentBrightness(g_monitors[0], g_values[1]);
        WriteRegDword(RegName(ControlKind::Brightness), g_values[1]);
    }
    StartBrightness();
    SyncBrightness(true);

    if (ReadRegDword(RegName(ControlKind::Warmth), v)) {
        g_values[2] = std::clamp(v, 0, 100);
    } else {
        g_values[2] = 0;
        WriteRegDword(RegName(ControlKind::Warmth), 0);
    }
    ApplyWarmthGamma(g_values[2]);
}

void Shutdown() {
    brightness::Stop();
    for (auto& m : g_monitors) {
        if (m.dimWnd && IsWindow(m.dimWnd)) {
            DestroyWindow(m.dimWnd);
            m.dimWnd = nullptr;
        }
    }
    ApplyWarmthGamma(0);
}

int GetValue(ControlKind kind, int monIdx) {
    if (kind == ControlKind::Brightness && g_perMonitor && monIdx >= 0 && monIdx < static_cast<int>(g_monitors.size())) {
        return g_monitors[monIdx].brightness;
    }
    int idx = static_cast<int>(kind);
    if (kind == ControlKind::Volume) {
        int sysV = g_values[0];
        bool muted = false;
        if (ReadSystemVolume(sysV, muted)) {
            g_muted = muted;
            if (sysV != g_values[0]) {
                g_values[0] = sysV;
                WriteRegDword(RegName(ControlKind::Volume), sysV);
            }
        }
    }
    return g_values[idx];
}

bool IsMuted() { return g_muted; }

void SetValue(ControlKind kind, int pct, int monIdx) {
    int minVal = (kind == ControlKind::Brightness) ? -90 : 0;
    pct = std::clamp(pct, minVal, 100);

    if (kind == ControlKind::Brightness && g_perMonitor && monIdx >= 0 && monIdx < static_cast<int>(g_monitors.size())) {
        g_monitors[monIdx].brightness = pct;
        WriteRegDword(MonitorBrightnessRegName(g_monitors[monIdx].id).c_str(), pct);
        brightness::Set(g_monitors[monIdx].id, pct);
        ApplyOverlays();
        return;
    }

    int idx = static_cast<int>(kind);
    g_values[idx] = pct;
    WriteRegDword(RegName(kind), pct);

    switch (kind) {
        case ControlKind::Volume:
            WriteSystemVolume(pct);
            break;
        case ControlKind::Brightness:
            for (const auto& m : g_monitors) brightness::Set(m.id, pct);
            ApplyOverlays();
            break;
        case ControlKind::Warmth:
            ApplyWarmthGamma(pct);
            break;
        default:
            break;
    }
}

void Adjust(ControlKind kind, int delta, int monIdx) {
    int cur = GetValue(kind, monIdx);
    SetValue(kind, cur + delta, monIdx);
}

void OnDisplayStateChanged() {
    ApplyWarmthGamma(g_values[static_cast<int>(ControlKind::Warmth)]);  // switching HDR resets the gamma ramp
    ApplyOverlays();
}

void ReapplyDisplaySettings(bool resumed) {
    RefreshMonitors();
    ApplyWarmthGamma(g_values[static_cast<int>(ControlKind::Warmth)]);
    // A resolution change must not touch the brightness; only new displays need it. After sleep, all do.
    SyncBrightness(resumed, 1500);
}

}  // namespace controls
