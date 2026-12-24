#pragma once
#include <windows.h>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <thread>

inline int usable_processors()
{
    const int pc = static_cast<int>(std::thread::hardware_concurrency());
    DWORD_PTR proc = 0, sys = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && proc) {
        const int n = std::popcount(static_cast<uint64_t>(proc));
        return pc > 0 ? std::min(n, pc) : n;
    }
    return pc > 0 ? pc : 1;
}

// A pool's automatic size: the usable processors less the update and render threads, between 1 and cap.
inline int auto_threads(int cap) { return std::clamp(usable_processors() - 2, 1, cap); }

// Keeping a physical core for the update thread alone (affinity.cpp) only pays when the rest still have enough: with
// fewer than 8 usable processors it leaves every pool 2-6 of them and the physics step starves.
inline bool isolate_update_worthwhile(int usable) { return usable >= 8; }
