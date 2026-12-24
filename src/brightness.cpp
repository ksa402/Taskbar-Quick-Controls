#include "brightness.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <utility>

namespace brightness {
namespace {

constexpr int kMaxAttempts = 8;
constexpr int kMaxVerify = 10;
constexpr int kStuckReads = 4;        // the same wrong value after this many accepted commands: the display ignores them
constexpr int kStuckDifference = 10;  // smaller differences are displays with coarse steps
constexpr int kMaxProbes = 3;
constexpr ULONGLONG kFirstProbeMs = 10000;  // then 6 times longer each time
constexpr ULONGLONG kVerifyDelayMs = 300;
constexpr ULONGLONG kHdrPollMs = 2000;
constexpr ULONGLONG kModeSettleMs = 1200;  // a display does not answer reliably right after an HDR switch
constexpr ULONGLONG kStopWaitMs = 2000;

struct Shared {
    Backend backend;
    std::function<void()> onChange;
};

struct Worker {
    std::shared_ptr<Shared> shared;
    std::mutex mu;
    std::condition_variable cv;
    Display d;
    bool finish = false;   // apply what is pending, then end
    bool abandon = false;  // the display is gone: end now

    unsigned gen = 0;  // changes with every request, so results of an outdated one are ignored
    bool dirty = false;
    ULONGLONG notBefore = 0;
    int attempts = 0;

    int verifyLeft = 0;
    ULONGLONG verifyAt = 0;
    int lastWrong = -1;
    int sameWrong = 0;

    int backlight = -1;  // what the backlight was last asked to be
    HdrState hdr = HdrState::Unknown;
    bool backlightHeld = false;  // HDR: backlight already at 100%

    bool confirmed = false;  // the brightness control has worked
    bool software = false;
    int probes = 0;
    ULONGLONG probeAt = 0;
};

using Lock = std::unique_lock<std::mutex>;

std::shared_ptr<Shared> g_shared;
std::vector<std::pair<std::shared_ptr<Worker>, HANDLE>> g_workers;

void Request(Worker& w, ULONGLONG delayMs) {
    w.gen++;
    w.dirty = true;
    w.attempts = 0;
    w.verifyLeft = 0;
    w.lastWrong = -1;
    w.sameWrong = 0;
    w.notBefore = delayMs ? GetTickCount64() + delayMs : 0;
}

void Notify(Worker& w, Lock& lk) {
    lk.unlock();
    if (w.shared->onChange) w.shared->onChange();
    lk.lock();
}

void SetSoftware(Worker& w, Lock& lk, bool on) {
    if (on) {
        // The display may only have been asleep or on another input: try again a few times.
        ULONGLONG wait = kFirstProbeMs;
        for (int i = 0; i < w.probes; i++) wait *= 6;
        w.probeAt = w.probes < kMaxProbes ? GetTickCount64() + wait : 0;
        w.probes++;
    } else {
        w.probes = 0;
        w.probeAt = 0;
    }
    if (w.software == on) return;
    w.software = on;
    Notify(w, lk);
}

void Apply(Worker& w, Lock& lk) {
    const Display d = w.d;
    const unsigned gen = w.gen;
    const HdrState before = w.hdr;
    const bool held = w.backlightHeld;
    const Backend& hw = w.shared->backend;
    lk.unlock();

    HdrState hdr = hw.hdr(d);
    if (hdr == HdrState::Unknown) hdr = before;

    // One control per mode. On an HDR monitor the backlight stays at 100% and only the SDR white level follows
    // the slider: moving both makes the picture change twice, at different moments. Windows itself keeps using
    // the backlight on a laptop panel in HDR, so that one is treated like SDR.
    const bool useWhite = hdr == HdrState::On && !d.internal;
    const bool writeBack = !useWhite || !held;
    const int backlight = useWhite ? 100 : d.pct;
    const bool whiteOk = useWhite && hw.writeSdrWhite(d, d.pct);
    const bool backOk = writeBack && hw.writeBacklight(d, backlight);
    lk.lock();

    w.hdr = hdr;
    w.backlightHeld = useWhite && (held || backOk);
    if (writeBack) w.backlight = backlight;
    if (w.gen != gen) return;  // a newer value is waiting
    if (backOk && !d.internal) {  // a laptop panel is dependable, and brightness keys or sensors may move it
        w.verifyLeft = kMaxVerify;
        w.verifyAt = GetTickCount64() + kVerifyDelayMs;
    }

    const bool controlled = useWhite ? whiteOk : backOk;
    if (!(controlled && (backOk || !writeBack)) && ++w.attempts < kMaxAttempts) {
        w.notBefore = GetTickCount64() + 100ull * w.attempts;
        return;
    }
    w.dirty = false;
    if (useWhite) w.backlightHeld = true;  // some displays lock or do not have a backlight control in HDR
    if (useWhite || d.internal) {
        SetSoftware(w, lk, !controlled);
    } else if (!backOk && (!w.confirmed || w.software)) {
        SetSoftware(w, lk, true);
    }
}

// The display can accept a command and still ignore it, so read the value back and write it again if needed.
void Verify(Worker& w, Lock& lk) {
    const Display d = w.d;
    const unsigned gen = w.gen;
    const int want = w.backlight;
    const Backend& hw = w.shared->backend;
    lk.unlock();
    int actual = -1;
    const bool read = hw.readBacklight(d, actual);
    lk.lock();
    if (w.gen != gen) return;

    const bool sdr = w.hdr != HdrState::On;
    if (read && std::abs(actual - want) <= 1) {
        w.verifyLeft = 0;
        w.confirmed = true;
        if (sdr) SetSoftware(w, lk, false);
        return;
    }
    if (read) {
        w.sameWrong = actual == w.lastWrong ? w.sameWrong + 1 : 1;
        w.lastWrong = actual;
        if (w.sameWrong >= kStuckReads) {
            w.verifyLeft = 0;
            if (sdr) SetSoftware(w, lk, std::abs(actual - want) > kStuckDifference);
            return;
        }
    }
    w.verifyLeft--;
    lk.unlock();
    const bool written = hw.writeBacklight(d, want);
    lk.lock();
    if (w.gen != gen) return;
    if (!written) w.lastWrong = -1;  // the display never got the command, so this says nothing about it
    w.verifyAt = GetTickCount64() + kVerifyDelayMs;
}

void PollHdr(Worker& w, Lock& lk) {
    const Display d = w.d;
    lk.unlock();
    const HdrState hdr = w.shared->backend.hdr(d);
    lk.lock();
    if (hdr == HdrState::Unknown || hdr == w.hdr) return;
    const bool changed = (w.hdr == HdrState::On) != (hdr == HdrState::On);  // unknown was treated as SDR
    w.hdr = hdr;
    if (!changed) return;
    w.backlightHeld = false;
    Request(w, kModeSettleMs);
    Notify(w, lk);
}

DWORD WINAPI Run(LPVOID param) {
    std::unique_ptr<std::shared_ptr<Worker>> own(static_cast<std::shared_ptr<Worker>*>(param));
    Worker& w = **own;
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // the backend uses WMI
    {
        Lock lk(w.mu);
        ULONGLONG nextPoll = GetTickCount64() + kHdrPollMs;
        while (!w.abandon) {
            const ULONGLONG now = GetTickCount64();
            ULONGLONG wake = nextPoll;
            if (w.finish && !w.dirty) break;
            if (w.dirty) {
                if (w.finish || now >= w.notBefore) { Apply(w, lk); continue; }
                wake = std::min(wake, w.notBefore);
            } else if (w.verifyLeft > 0) {
                if (now >= w.verifyAt) { Verify(w, lk); continue; }
                wake = std::min(wake, w.verifyAt);
            } else if (w.software && w.probeAt) {
                if (now >= w.probeAt) {
                    Request(w, 0);
                    w.probeAt = 0;
                    w.attempts = kMaxAttempts - 1;  // a single try
                    continue;
                }
                wake = std::min(wake, w.probeAt);
            }
            if (now >= nextPoll) {
                PollHdr(w, lk);
                nextPoll = GetTickCount64() + kHdrPollMs;
                continue;
            }
            w.cv.wait_for(lk, std::chrono::milliseconds(wake - now));
        }
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return 0;
}

Worker* FindWorker(const std::wstring& id) {
    for (auto& w : g_workers)
        if (w.first->d.id == id) return w.first.get();  // the id never changes after creation
    return nullptr;
}

}  // namespace

void Start(Backend backend, std::function<void()> onChange) {
    if (g_shared) return;
    g_shared = std::make_shared<Shared>(Shared{ std::move(backend), std::move(onChange) });
}

void Stop() {
    for (auto& w : g_workers) {
        std::lock_guard<std::mutex> lk(w.first->mu);
        w.first->finish = true;
        w.first->cv.notify_all();
    }
    const ULONGLONG end = GetTickCount64() + kStopWaitMs;
    for (auto& w : g_workers) {
        const ULONGLONG now = GetTickCount64();
        WaitForSingleObject(w.second, now < end ? static_cast<DWORD>(end - now) : 0);
        CloseHandle(w.second);
    }
    g_workers.clear();
    g_shared.reset();
}

void Sync(const std::vector<Display>& displays, bool force, DWORD delayMs) {
    if (!g_shared) return;
    for (auto it = g_workers.begin(); it != g_workers.end();) {
        Worker& w = *it->first;
        bool keep = std::any_of(displays.begin(), displays.end(), [&](const Display& d) { return d.id == w.d.id; });
        if (keep) { ++it; continue; }
        {
            std::lock_guard<std::mutex> lk(w.mu);
            w.abandon = true;
            w.cv.notify_all();
        }
        CloseHandle(it->second);
        it = g_workers.erase(it);
    }

    for (const auto& d : displays) {
        if (Worker* w = FindWorker(d.id)) {
            std::lock_guard<std::mutex> lk(w->mu);
            const bool changed = w->d.pct != d.pct;
            w->d.device = d.device;
            w->d.mon = d.mon;
            w->d.internal = d.internal;
            w->d.pct = d.pct;
            if (force) { w->backlightHeld = false; w->probes = 0; }
            // A display without a brightness control may have been reconnected in a way that has one.
            if (force || changed || w->software) Request(*w, delayMs);
            w->cv.notify_all();
            continue;
        }
        auto w = std::make_shared<Worker>();
        w->shared = g_shared;
        w->d = d;
        Request(*w, delayMs);
        auto* param = new std::shared_ptr<Worker>(w);
        HANDLE t = CreateThread(nullptr, 0, Run, param, 0, nullptr);
        if (t) g_workers.push_back({ std::move(w), t });
        else delete param;
    }
}

void Set(const std::wstring& id, int pct) {
    Worker* w = FindWorker(id);
    if (!w) return;
    std::lock_guard<std::mutex> lk(w->mu);
    w->d.pct = std::clamp(pct, 0, 100);
    // In software mode the overlay follows the slider; the display is only tried again now and then.
    if (w->software && w->hdr != HdrState::On) return;
    Request(*w, 0);
    w->cv.notify_all();
}

bool NeedsSoftwareDimming(const std::wstring& id) {
    Worker* w = FindWorker(id);
    if (!w) return false;
    std::lock_guard<std::mutex> lk(w->mu);
    return w->software;
}

}  // namespace brightness
