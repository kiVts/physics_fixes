// Physics Fixes: radars of far vehicles the host feeds ([client] p1_radar, HOST_FED_FAR_SIM step 2). A radar's tick
// steps its dish (power ramp, angle by mode), counts a scan counter up to the scan interval and scans when it gets
// there, then rewrites its composite output from the target list every tick (with rand() noise: a client's copy never
// matched the host's values). On a far vehicle whose radar outputs come from the host, the scan is useless here: the
// counter is held below the interval so it never scans, and the host's values are written back after the tick. The
// dish keeps stepping in the game's own code.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace radar_feed {

struct Offsets {
    uint32_t counter = 0, interval = 0; // component offsets; 0 = not found
};

inline bool find(const uint8_t* p, size_t n, Offsets& o)
{
    o = Offsets{};
    for (size_t i = 0; i + 32 <= n; i++) {
        size_t k = i;
        uint8_t rex = 0;
        if ((p[k] & 0xF0) == 0x40) rex = p[k++];
        if (p[k] != 0xFF) continue;
        const uint8_t m = p[k + 1];
        if ((m & 0xC0) != 0x80 || (m & 0x38) != 0 || (m & 7) == 4 || (m & 7) == 5) continue;
        uint32_t c, c2, iv;
        memcpy(&c, p + k + 2, 4);
        k += 6;
        if (rex) {
            if (p[k] != rex) continue;
            k++;
        }
        if (p[k] != 0x8B || p[k + 1] != m) continue;
        memcpy(&c2, p + k + 2, 4);
        k += 6;
        if (rex) {
            if (p[k] != rex) continue;
            k++;
        }
        if (p[k] != 0x3B || p[k + 1] != m) continue;
        memcpy(&iv, p + k + 2, 4);
        k += 6;
        if (p[k] != 0x0F || p[k + 1] != 0x82) continue;
        if (c != c2 || iv != c + 4 || c >= 0x4000) continue;
        o.counter = c, o.interval = iv;
        return true;
    }
    return false;
}

// The counter to write before a radar's tick. suppress: its outputs come from the host this tick; was: they did last
// tick. Held: the tick's increment never reaches the interval. Released: the next tick scans at once (its target
// list is as old as the hold). An interval of 0 or 1 scans every tick: nothing to hold.
inline uint32_t before(uint32_t counter, uint32_t interval, bool suppress, bool was)
{
    if (interval <= 1) return counter;
    if (suppress) return counter + 1 >= interval ? 0 : counter;
    if (was) return interval - 1;
    return counter;
}

} // namespace radar_feed
