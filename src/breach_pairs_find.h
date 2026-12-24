#pragma once

#include "breach_pairs.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace breach_pairs {

struct Site {
    uint32_t at; // offset of the 4-byte field
    int32_t what;
};
struct Switch {
    uint32_t at, table; // the field that names the table, the table's offset
    uint16_t to[kFluids];
};
struct Code {
    uint32_t size;
    uint64_t hash; // FNV-1a over size bytes, the fields' zeroed
    const uint16_t* fields;
    uint32_t num_fields;
    const Site* calls; // what: a place in Row::fn, or -2: the C runtime's sqrtf (for numbers below 0: never)
    uint32_t num_calls;
    const Site* constants; // what: a place in K, -1 the sign bit, -2 all but the sign bit, -3 the image
    uint32_t num_constants;
    const Site* body; // fields of the body, what: the place in a ring of its
    uint32_t num_body;
    const Switch* switches;
    uint32_t num_switches;
};
constexpr uint32_t kFunctions = 11, kPollutionAdd = 10;
struct Row {
    const char* builds;
    uint32_t loop, pair_call; // in the flow: its loop over the groups, the call to the pair loop
    Code flow;                // from the loop on
    Code fn[kFunctions];      // fn[0]: the pair loop; the pollution add only has its bytes
};

struct Found {
    const Row* row = nullptr;
    uintptr_t fn[kFunctions] = {};
    uint32_t spill_call = 0;        // in the pair loop: its call to the pollution add
    uint32_t groups = 0, comps = 0; // the body's rings
    K k{};
};

inline uint32_t u32(const uint8_t* p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline bool same_code(const uint8_t* p, const Code& c)
{
    uint64_t h = 14695981039346656037ull;
    uint32_t f = 0;
    for (uint32_t i = 0; i < c.size; i++) {
        while (f < c.num_fields && c.fields[f] + 4u <= i) f++;
        const bool field = f < c.num_fields && i >= c.fields[f];
        h = (h ^ (field ? 0 : p[i])) * 1099511628211ull;
    }
    return h == c.hash;
}
// The ring of the body that these fields read, or 0 when they don't belong to one.
inline uint32_t ring_of(const uint8_t* p, const Code& c)
{
    uint32_t ring = 0;
    for (uint32_t i = 0; i < c.num_body; i++) {
        const uint32_t at = u32(p + c.body[i].at) - uint32_t(c.body[i].what);
        if (i && at != ring) return 0;
        ring = at;
    }
    return ring >= 0x20 && ring < 0x10000 ? ring : 0;
}

// flow: the breach flow's code (n bytes readable), base: the image; read(address, bytes) gives a pointer, or null outside the
// image. A call our own hooks took (the pair loop's to the pollution add) isn't looked for here: find before patching.
template <class Read> inline bool find(uintptr_t flow, size_t n, uintptr_t base, const Read& read, const Row& row, Found& out)
{
    out = Found{};
    const uint8_t* f = read(flow, n);
    if (!f || row.loop + size_t(row.flow.size) > n || !same_code(f + row.loop, row.flow)) return false;
    out.groups = ring_of(f + row.loop, row.flow);
    if (!out.groups || f[row.pair_call] != 0xE8) return false;
    auto target = [&](uintptr_t from, const uint8_t* code, uint32_t field) { return from + field + 4 + intptr_t(int32_t(u32(code + field))); };
    out.fn[0] = target(flow, f, row.pair_call + 1);
    uint32_t have = 0;
    float value[sizeof(K) / sizeof(float)] = {};
    for (uint32_t w = 0; w < kFunctions; w++) { // a function's place comes from a call in one before it
        const Code& c = row.fn[w];
        if (!out.fn[w]) return false;
        const uint8_t* p = read(out.fn[w], c.size + 0x40 + 4 * kFluids);
        if (!p || !same_code(p, c)) return false;
        for (uint32_t i = 0; i < c.num_calls; i++) {
            const uintptr_t t = target(out.fn[w], p, c.calls[i].at);
            if (c.calls[i].what == -2) continue;
            uintptr_t& to = out.fn[c.calls[i].what];
            if (to && to != t) return false;
            to = t;
            if (c.calls[i].what == int32_t(kPollutionAdd)) out.spill_call = c.calls[i].at - 1;
        }
        for (uint32_t i = 0; i < c.num_constants; i++) {
            const int32_t what = c.constants[i].what;
            const uintptr_t place = target(out.fn[w], p, c.constants[i].at);
            if (what == -3) {
                if (place != base) return false;
                continue;
            }
            const uint8_t* v = read(place, 4);
            if (!v) return false;
            if (what < 0) {
                if (u32(v) != (what == -1 ? 0x80000000u : 0x7fffffffu)) return false;
                continue;
            }
            if (have >> what & 1 && std::memcmp(&value[what], v, 4)) return false; // read at several places: one value
            std::memcpy(&value[what], v, 4), have |= 1u << what;
        }
        for (uint32_t i = 0; i < c.num_switches; i++) {
            const Switch& s = c.switches[i];
            if (u32(p + s.at) != out.fn[w] - base + s.table) return false;
            const uint8_t* t = read(out.fn[w] + s.table, 4 * kFluids);
            for (int j = 0; j < kFluids; j++)
                if (!t || u32(t + 4 * j) != out.fn[w] - base + s.to[j]) return false;
        }
        if (w == 0) out.comps = ring_of(p, c);
    }
    if (!out.comps || !out.spill_call || have != (1u << sizeof(K) / sizeof(float)) - 1) return false;
    for (float v : value)
        if (!(v > -1e6f && v < 1e6f)) return false;
    std::memcpy(&out.k, value, sizeof out.k);
    if (out.k.one != 1.0f || out.k.minus_one != -1.0f) return false; // taken as such
    out.row = &row;
    return true;
}

} // namespace breach_pairs
