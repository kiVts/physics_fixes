#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace wheel_settle {

constexpr uint32_t kRefresh = 30; // ticks between real ticks of a settled wheel at most
constexpr size_t kHullLo = 0x18, kHullBytes = 0x98, kWheelLo = 8;

struct Row {
    uint32_t build, rva, size; // the audited build and its wheel tick's .pdata unit
    uint64_t hash;             // FNV-1a of those bytes
    uint32_t hi;               // the wheel's byte range end (from kWheelLo)
    uint32_t sphere;
};
constexpr Row kRows[] = {
    {0x6a9a9e20, 0x3aa4a0, 0x2b58, 0x989049833a59b2d5ull, 0x830, 0x390},
    {0x6b1d3ac3, 0x40e240, 0x2b33, 0x680ee674b771b9bdull, 0x578, 0x170},
    {0x6b1d3b44, 0x30fca0, 0x2b20, 0x4fadb6b0e864b52bull, 0x578, 0x170},
                                                                          // the far wheels feed's host side reads it)
};

inline uint64_t fnv(const uint8_t* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// The row holding for the tick at image + tick_rva (nullptr: none). The running build's own rows first; a row of
// another build also needs closure_ok(build): everything its tick reaches unchanged (reads the image: callers guard
// faults).
template <class ClosureOk>
const Row* row_for(const Row* rows, size_t n, const uint8_t* image, size_t image_size, size_t tick_rva, uint32_t running,
                   ClosureOk closure_ok)
{
    for (int pass = 0; pass < 2; ++pass)
        for (size_t i = 0; i < n; ++i) {
            const Row& r = rows[i];
            if ((r.build == running) != (pass == 0) || r.rva != tick_rva) continue;
            if (r.rva > image_size || r.size > image_size - r.rva || fnv(image + r.rva, r.size) != r.hash) continue;
            if (r.build == running || closure_ok(r.build)) return &r;
        }
    return nullptr;
}

// One far wheel's state between its real ticks.
struct State {
    std::vector<uint8_t> wheel; // its bytes [kWheelLo, hi) after its last real tick
    uint8_t hull[kHullBytes] = {};
    float arg6[3] = {}, arg7 = 0;
    bool settled = false; // its last real tick changed none of its bytes
    uintptr_t scene = 0, sphere = 0;
    double origin[3] = {};
    uint32_t posts = 0;   // posts during the last real tick (exactly 1 for a replay)
    bool layout = false;
};
constexpr size_t kSphereMatrix = 0x18;

// The inputs of this tick: the wheel's bytes now, the hull bytes, the two arguments. due: a real tick is due.
inline bool may_skip(const State& s, const uint8_t* wheel, size_t n, const uint8_t* hull, const float* arg6, float arg7, bool due)
{
    return s.settled && !due && s.posts == 1 && s.layout && s.sphere && s.wheel.size() == n && memcmp(s.wheel.data(), wheel, n) == 0 &&
           memcmp(s.hull, hull, kHullBytes) == 0 && memcmp(s.arg6, arg6, sizeof s.arg6) == 0 &&
           memcmp(&s.arg7, &arg7, sizeof arg7) == 0;
}

// After a real tick: before = the wheel's bytes before it, after = after it; the inputs it ran with.
inline void record(State& s, const uint8_t* before, const uint8_t* after, size_t n, const uint8_t* hull, const float* arg6, float arg7)
{
    s.settled = memcmp(before, after, n) == 0;
    s.wheel.assign(after, after + n);
    memcpy(s.hull, hull, kHullBytes);
    memcpy(s.arg6, arg6, sizeof s.arg6);
    s.arg7 = arg7;
}

// Real ticks staggered per wheel: due when (tick + the wheel's spread) % kRefresh == 0.
inline bool refresh_due(uint64_t tick, uintptr_t wheel) { return (tick + (wheel >> 4)) % kRefresh == 0; }

} // namespace wheel_settle
