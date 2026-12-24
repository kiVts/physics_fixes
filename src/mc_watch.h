#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>

namespace mc_watch {

struct Spot {
    uintptr_t at = 0;    // aligned to its size
    uint8_t size = 4;    // 1, 2, 4 or 8
    bool writes = false; // only writes count (an input: everybody may look at it)
    int kind = 0;        // what it is (kSpotNames)
};
inline constexpr const char* kSpotNames[] = {"bool output", "number output", "composite output", "video output", "sound output",
                                             "bool input", "number input", "composite input", "video input", "sound input",
                                             "damage state", "wire"};
constexpr int kState = 10, kWire = 11, kSpotKinds = 12;
struct Hit {
    uintptr_t code = 0; // the instruction after the one that did it
    int spot = -1;
};

inline thread_local int tl_inside = 0;
struct Inside { // around a microcontroller's tick
    Inside() { tl_inside++; }
    ~Inside() { tl_inside--; }
};

inline std::atomic<bool> g_on{false};
inline std::atomic<uint64_t> g_own{0}, g_foreign{0}; // accesses seen: by the microcontrollers themselves, by others
inline std::atomic<uintptr_t> g_code{0};             // the first other's
inline std::atomic<int> g_spot{-1};

inline LONG CALLBACK stopped(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(e->ContextRecord->Dr6 & 0xf)) return EXCEPTION_CONTINUE_SEARCH;
    if (g_on.load(std::memory_order_relaxed)) {
        if (tl_inside) {
            g_own.fetch_add(1, std::memory_order_relaxed);
        } else {
            uintptr_t none = 0;
            if (g_code.compare_exchange_strong(none, e->ContextRecord->Rip)) {
                DWORD spot = 0;
                _BitScanForward(&spot, DWORD(e->ContextRecord->Dr6 & 0xf));
                g_spot.store(int(spot));
            }
            g_foreign.fetch_add(1, std::memory_order_relaxed);
        }
    }
    e->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
inline bool start()
{
    static PVOID handler = AddVectoredExceptionHandler(1, &stopped);
    return handler != nullptr;
}

inline CONTEXT registers(const Spot* spots, int n)
{
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    DWORD64* const at[4] = {&c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3};
    for (int i = 0; i < n && i < 4; i++) {
        *at[i] = spots[i].at;
        const uint64_t length = spots[i].size == 8 ? 2 : spots[i].size - 1u;
        c.Dr7 |= 1ull << (i * 2) | (length << 2 | (spots[i].writes ? 1ull : 3ull)) << (16 + i * 4);
    }
    return c;
}
// A thread that is waiting (or the calling one). n = 0 takes the watch away.
inline bool arm(HANDLE thread, const Spot* spots, int n)
{
    const CONTEXT c = registers(spots, n);
    if (GetThreadId(thread) == GetCurrentThreadId()) return SetThreadContext(GetCurrentThread(), &c) != 0;
    if (SuspendThread(thread) == DWORD(-1)) return false;
    CONTEXT now{}; // (waits until it really stands still)
    now.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    const bool ok = GetThreadContext(thread, &now) && SetThreadContext(thread, &c);
    ResumeThread(thread);
    return ok;
}

// After the loop: what others did, and forget it.
inline uint64_t take(Hit& first)
{
    const uint64_t n = g_foreign.exchange(0);
    first = {g_code.exchange(0), g_spot.exchange(-1)};
    return n;
}

} // namespace mc_watch
