#pragma once
// A setting that is on (1), off (0) or on and off in turns (2: for measuring). Every change in turns is logged at once
// ("turn: <name> on"), so that a reader can split a run's 5 s lines by it.
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <atomic>

struct AbTurn {
    const char* name;
    int mode = 0;
    ULONGLONG period_ms = 30000;
    std::atomic<int> last{-1};

    // `period_key`: seconds, the setting that goes with mode 2
    void read(const wchar_t* section, const wchar_t* key, const wchar_t* period_key, int fallback)
    {
        mode = std::clamp(int(GetPrivateProfileIntW(section, key, fallback, settings_ini())), 0, 2);
        period_ms = 1000ull * std::clamp(int(GetPrivateProfileIntW(section, period_key, 30, settings_ini())), 5, 3600);
    }
    bool on(ULONGLONG now = GetTickCount64())
    {
        if (mode != 2) return mode == 1;
        const int v = (now / period_ms) % 2 == 0;
        if (last.load(std::memory_order_relaxed) != v && last.exchange(v) != v) swlog("turn: %s %s", name, v ? "on" : "off");
        return v != 0;
    }
    const char* state() const { return mode == 2 ? "on and off in turns" : mode ? "on" : "off"; }
};
