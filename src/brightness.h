#pragma once
// Applies brightness to the displays in the background, one thread per display.
//
// DDC/CI is slow (about 60 ms per command) and unreliable (monitors drop or garble replies), and some drivers
// hang for seconds. So it never runs on the UI thread, one display cannot hold up another, only the newest
// value is kept, failures are retried, and the value is read back once the user stops.
// A display whose brightness cannot be controlled is reported by NeedsSoftwareDimming().
#include <windows.h>
#include <functional>
#include <string>
#include <vector>

namespace brightness {

enum class HdrState { Unknown, Off, On };

struct Display {
    std::wstring id;      // stable identity of the monitor
    std::wstring device;  // \\.\DISPLAYn
    HMONITOR mon = nullptr;
    bool internal = false;  // laptop panel
    int pct = 80;           // 0..100
};

// Hardware access. Called on the display threads, so it must be thread-safe.
struct Backend {
    std::function<HdrState(const Display&)> hdr;
    std::function<bool(const Display&, int pct)> writeSdrWhite;
    std::function<bool(const Display&, int pct)> writeBacklight;
    std::function<bool(const Display&, int& pct)> readBacklight;
};

// Start, Stop, Sync, Set and NeedsSoftwareDimming are for the UI thread. onChange runs on a display thread when
// HDR was switched on or off, or when NeedsSoftwareDimming() changed.
void Start(Backend backend, std::function<void()> onChange);

// Finishes pending changes (for a short time at most).
void Stop();

// Replaces the list of displays. New displays and changed values are applied; with force, every display is
// applied again. delayMs gives displays that are waking up time to answer.
void Sync(const std::vector<Display>& displays, bool force, DWORD delayMs = 0);

// The user picked a new value for one display.
void Set(const std::wstring& id, int pct);

// True when the display has no working brightness control (many TVs, adapters, docks and virtual displays).
bool NeedsSoftwareDimming(const std::wstring& id);

}  // namespace brightness
