#pragma once
// Logic view rebuild cache (logic_view_cache.cpp): the code it checks and the offsets it reads from it, pure, separate
// for logic_view_cache_test.
#include "mesh_instancing.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace logic_view_cache {

inline constexpr const char* append_pattern =
    "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 54 41 55 41 56 41 57 48 8D 6C 24 F9 48 81 EC F0 00 00 00 48 8B 05 "
    "?? ?? ?? ?? 48 33 C4 48 89 45 F7 4C 8B 75 67 48 8D B9 ?? ?? ?? ?? 44 8B 57 08 48 8B F1 8B 4F 10 45 8B F9 45 8B E0 4C 8B "
    "EA 41 3B CA 75 1D 43 8D 14 12 B8 20 00 00 00 3B D0 48 8B CF 0F 42 D0 E8 ?? ?? ?? ?? 8B 4F 10 44 8B 57 08 8B 47 0C FF C1 "
    "FF C8 89 4F 10 03 C1 33 D2 41 F7 F2 8B CA 48 69 D9 E8 00 00 00 48 03 1F 48 8B CB E8";
inline constexpr int append_ring_disp = 0x39;
inline constexpr int append_grow_call = 0x66;  // call grow(ring, capacity)

inline constexpr const char* rebuild_pattern =
    "48 8B C4 48 89 58 20 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 18 FD FF FF 48 81 EC C0 03 00 00 0F 29 70 B8 0F 29 78 A8 "
    "44 0F 29 40 98 44 0F 29 48 88 44 0F 29 90 78 FF FF FF 44 0F 29 98 68 FF FF FF 48 8B 05 ?? ?? ?? 00 48 33 C4 48 89 85 40 "
    "02 00 00 44 0F 28 CB 4C 89 45 D8 48 89 55 D0 4C 8B E9 48 89 4D C8 C7 45 88 00 00 00 00 48 8D 55 88 E8 ?? ?? 02 00 45 33 "
    "F6 4C 89 75 C0 33 F6 48 89 75 B8 49 39 B5 ?? ?? ?? ?? 74 34 F2 41 0F 10 85 ?? ?? ?? ?? F2 0F 11 45 A0 41 8B 85 ?? ?? ?? "
    "?? 89 45 A8 48 8D 55 A0 49 8B 8D ?? ?? ?? ?? E8 ?? ?? ?? FF 48 85 C0 74 03 4C 8B 30 4C 89 75 C0 49 39 B5 ?? ?? ?? ?? 74 "
    "34 F2 41 0F 10 85 ?? 0B 00 00 F2 0F 11 45 A0 41 8B 85 ?? 0B 00 00 89 45 A8 48 8D 55 A0 49 8B 8D ?? 0B 00 00 E8 ?? ?? ?? "
    "FF 48 85 C0 74 03 48 8B 30 48 89 75 B8 0F 28 05 ?? ?? ?? 00 0F 29 85 F0 00 00 00 0F 57 C9 0F 29 8D 00 01 00 00 0F 28 05 "
    "?? ?? ?? 00 0F 29 85 10 01 00 00 0F 29 8D 20 01 00 00 0F 57 C0 0F 29 85 30 01 00 00 0F 28 0D ?? ?? ?? 00 0F 29 8D 40 01 "
    "00 00 0F 29 85 50 01 00 00 0F 28 0D ?? ?? ?? 00 0F 29 8D 60 01 00 00 4D 8B 85 ?? ?? ?? ?? 4C 89 45 A0 45 33 C9 41 8B 40 "
    "10 89 45 B4 8B 7D 88 F3 44 0F 10 15 ?? ?? ?? 00 F3 44 0F 10 1D ?? ?? ?? 00 44 89 4D 90 44 3B C8 0F 84 34 08 00 00 41 8B "
    "40 0C 41 03 C1 33 D2 41 F7 70 08 49 8B 00 4C 8B 04 D0 4C 89 45 E0 33 C9 41 8B 80 ?? ?? ?? ?? 89 45 B0 89 4D 8C 3B C8 0F "
    "84 F2 07 00 00 41 8B 80 ?? ?? ?? ?? 03 C1 33 D2 41 F7 B0 ?? ?? ?? ?? 49 8B 80 ?? ?? ?? ?? 4C 8B 3C D0 49 8B 07 49 8B CF "
    "FF 90 20 01 00 00 48 8B D8 4D 3B FE 74 2D 49 8B 17 49 8B CF FF 52 60 48 85 C0 74 1A 49 8B 17 49 8B CF FF 52 60 48 8B 10 "
    "48 8B C8 FF 92 ?? ?? 00 00 49 3B C6 74 05 45 32 F6 EB 03 41 B6 01 4C 3B FE 74 2D 49 8B 07 49 8B CF FF 50 60 48 85 C0 74 "
    "1A 49 8B 07 49 8B CF FF 50 60 48 8B 10 48 8B C8 FF 92 ?? ?? 00 00 48 3B C6 74 05 40 32 F6 EB 03 40 B6 01 49 8B 47 58";
inline constexpr size_t rebuild_size = 0x257;
inline constexpr int rb_filter_call = 0x71;
inline constexpr int rb_hover = 0x86, rb_hover8 = 0x91, rb_hover10 = 0x9d, rb_hover18 = 0xab;
inline constexpr int rb_select = 0xc3;
inline constexpr int rb_vehicle = 0x15a;
inline constexpr int rb_ring = 0x1d2, rb_cap = 0x1cb, rb_start = 0x1c0, rb_count = 0x1ab;
inline constexpr int rb_def = 0x256;

// The whole masked pattern at code, any length: every unmasked byte equal and the pattern exactly `len` bytes long.
inline bool pattern_at(const uint8_t* code, const char* pattern, size_t len)
{
    size_t n = 0;
    auto hex = [](char c) { return c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'; };
    for (const char* p = pattern; *p;) {
        while (*p == ' ') ++p;
        if (!*p) break;
        if (p[0] != '?' && code[n] != uint8_t(hex(p[0]) << 4 | hex(p[1]))) return false;
        ++n;
        p += 2;
    }
    return n == len;
}
inline constexpr size_t append_size = 0x93;

// The offsets the rebuild reads, from its own instructions (rb: its first rebuild_size bytes, pattern checked). False
// when they aren't laid out as the supported version's.
struct Fields {
    int32_t hover = 0, select = 0, vehicle = 0, body_parts = 0, part_def = 0;
};
inline bool read_fields(const uint8_t* rb, Fields& f)
{
    auto disp = [&](int at) {
        int32_t v;
        std::memcpy(&v, rb + at, 4);
        return v;
    };
    f.hover = disp(rb_hover);
    f.select = disp(rb_select);
    f.vehicle = disp(rb_vehicle);
    f.body_parts = disp(rb_ring);
    f.part_def = rb[rb_def];
    for (int32_t v : {f.hover, f.vehicle, f.body_parts})
        if (v <= 0 || v > 0x100000) return false;
    return disp(rb_hover8) == f.hover + 8 && disp(rb_hover10) == f.hover + 0x10 && disp(rb_hover18) == f.hover + 0x18 &&
           f.select == f.hover + 0x20 && disp(rb_cap) == f.body_parts + 8 && disp(rb_start) == f.body_parts + 0xc &&
           disp(rb_count) == f.body_parts + 0x10;
}

inline bool same_item(const uint8_t* a, const uint8_t* b)
{
    return !std::memcmp(a, b, 0xc0) && !std::memcmp(a + 0xc4, b + 0xc4, 0x13) && a[0xdc] == b[0xdc] && a[0xdd] == b[0xdd] &&
           a[0xe4] == b[0xe4];
}

// Sliced checks: slice q of n covers components [lo, hi) of a body's component list of `count`.
inline void slice_range(uint32_t count, uint32_t q, uint32_t n, uint32_t& lo, uint32_t& hi)
{
    lo = uint32_t(uint64_t(count) * q / n);
    hi = uint32_t(uint64_t(count) * (q + 1) / n);
}

// A slice's items (the rebuild run on every body's components [lo, hi) only) are matched, in order, to the kept items no
// earlier slice of this cycle took: each body's items are contiguous and in component order, so a slice's items are a
// subsequence of the full output. false = an item isn't there (the slice changed, or slicing doesn't reproduce the full
// rebuild). `covered` has one byte per kept item; after the cycle's last slice every kept item must be covered once.
template <class Kept, class Item, class Same>
bool match_slice(uint32_t kept_n, Kept kept, uint32_t n, Item item, uint8_t* covered, Same same)
{
    uint32_t p = 0;
    for (uint32_t j = 0; j < n; ++j) {
        const uint8_t* it = item(j);
        while (p < kept_n && (covered[p] || !same(kept(p), it))) ++p;
        if (p == kept_n) return false;
        covered[p++] = 1;
    }
    return true;
}
inline bool all_covered(const uint8_t* covered, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        if (!covered[i]) return false;
    return true;
}

inline constexpr int kItemSize = 0xe8, kItemShown = 0xc0;
template <class Read>
bool record_meshes(const uint8_t* items, uint32_t n, Read&& read, mesh_instancing::MeshDeps& deps, std::vector<uint32_t>& dep_of,
                   uint32_t& drawn)
{
    deps.clear();
    dep_of.resize(n);
    drawn = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t* it = items + size_t(i) * kItemSize;
        uint64_t mesh;
        std::memcpy(&mesh, it, 8);
        const int32_t k = deps.add(mesh, read);
        if (k < 0) return false;
        dep_of[i] = uint32_t(k);
        if (it[kItemShown] && deps[size_t(k)].geometry) ++drawn;
    }
    return true;
}

// A replay: the kept output stands for this frame's rebuild only while the watched inputs are what they were when it was
// kept (key; 0 = can't tell) and every kept item's mesh still reads as it did then. The inputs don't see a mesh or its
// buffers freed, re-created or re-uploaded (a definition reload, a component's own mesh, the GL objects made again):
// then the game's rebuild runs this frame and its output is kept with what its meshes read now.
template <class Read>
bool may_replay(uint64_t key, uint64_t kept_key, uint32_t kept_n, const mesh_instancing::MeshDeps& deps, Read&& read)
{
    return key && key == kept_key && kept_n && deps.hold(read);
}

// Which of an item's written fields differ, as a mask of its 4-byte words (bit i = bytes +4i..+4i+3; 58 words), for the
// check mode's report of a change the inputs missed. Only the bytes same_item compares count.
inline uint64_t diff_words(const uint8_t* a, const uint8_t* b)
{
    uint64_t m = 0;
    auto at = [&](int o) { if (a[o] != b[o]) m |= 1ull << (o / 4); };
    for (int o = 0; o < 0xc0; ++o) at(o);
    for (int o = 0xc4; o < 0xc4 + 0x13; ++o) at(o);
    at(0xdc);
    at(0xdd);
    at(0xe4);
    return m;
}

} // namespace logic_view_cache
