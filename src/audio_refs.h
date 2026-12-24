
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace audio_refs {

constexpr char kFunction[] =
    "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 20 48 8B FA 48 8B F1 48 8B 01 48 3B C2 0F 84 AB 00 00 00 48 85 "
    "C0 0F 84 97 00 00 00 FF 48 08 4C 8B 31 33 ED 41 39 6E 08 0F 85 82 00 00 00 4D 85 F6 74 7D 49 8B 1E 48 89 5C 24 40 "
    "48 85 DB 74 63 40 38 6B 09 74 0E 48 39 2B 74 09 48 8B CB E8 ?? ?? ?? ?? 90 48 8B 4B 10 48 85 C9 74 09 E8 ?? ?? ?? "
    "?? 48 89 6B 18 48 89 5C 24 40 48 8B 03 48 85 C0 74 23 F0 FF 48 08 48 8B 03 8B 40 08 85 C0 75 12 48 8B 0B 48 85 C9 "
    "74 0A 48 8B 01 BA 01 00 00 00 FF 10 48 89 2B BA 78 00 00 00 48 8B CB E8 ?? ?? ?? ?? BA 10 00 00 00 49 8B CE E8 ?? "
    "?? ?? ?? 48 89 2E 48 85 FF 74 06 48 89 3E FF 47 08 48 8B 5C 24 48 48 8B 6C 24 50 48 83 C4 20 41 5E 5F 5E C3";
constexpr size_t kFunctionSize = 0xe2;

constexpr size_t kDecAt = 0x2d, kDecSize = 18;
constexpr size_t kFreePath = 0x3f;
constexpr size_t kKeepPath = 0xc1;
constexpr size_t kIncAt = 0xc9, kIncSize = 6;
constexpr size_t kAfterInc = 0xcf;

constexpr uint8_t kDecOriginal[kDecSize] = {0xFF, 0x48, 0x08, 0x4C, 0x8B, 0x31, 0x33, 0xED, 0x41,
                                            0x39, 0x6E, 0x08, 0x0F, 0x85, 0x82, 0x00, 0x00, 0x00};
constexpr uint8_t kIncOriginal[kIncSize] = {0x48, 0x89, 0x3E, 0xFF, 0x47, 0x08};

inline void put_rel32(uint8_t* at, uintptr_t next, uintptr_t target)
{
    const int32_t rel = int32_t(intptr_t(target) - intptr_t(next));
    memcpy(at, &rel, 4);
}
inline bool rel32_ok(uintptr_t next, uintptr_t target)
{
    const intptr_t d = intptr_t(target) - intptr_t(next);
    return d >= INT32_MIN && d <= INT32_MAX;
}

// Where each cave's final jump starts (the unwind data covers what comes before it).
constexpr size_t kDecCaveJump = 25, kIncCaveJump = 7;

// The decrement cave at `cave` (its own address `cave_va`); returns its size (32), 0 when a target is out of reach.
inline size_t build_dec_cave(uint8_t* cave, uintptr_t cave_va, uintptr_t free_path, uintptr_t keep_path)
{
    static const uint8_t body[] = {
        0x4C, 0x8B, 0x31,
        0xBA, 0xFF, 0xFF, 0xFF, 0xFF,
        0xF0, 0x41, 0x0F, 0xC1, 0x56, 0x08,
        0x33, 0xED,
        0x83, 0xFA, 0x01,
        0x0F, 0x85, 0, 0, 0, 0,             // jne keep
        0xE9, 0, 0, 0, 0,                   // jmp free
    };
    static_assert(sizeof body == 30);
    memcpy(cave, body, sizeof body);
    if (!rel32_ok(cave_va + 25, keep_path) || !rel32_ok(cave_va + 30, free_path)) return 0;
    put_rel32(cave + 21, cave_va + 25, keep_path);
    put_rel32(cave + 26, cave_va + 30, free_path);
    return sizeof body;
}

// The increment cave; returns its size (12), 0 when out of reach.
inline size_t build_inc_cave(uint8_t* cave, uintptr_t cave_va, uintptr_t resume)
{
    static const uint8_t body[] = {
        0x48, 0x89, 0x3E,
        0xF0, 0xFF, 0x47, 0x08,
        0xE9, 0, 0, 0, 0,       // jmp resume
    };
    memcpy(cave, body, sizeof body);
    if (!rel32_ok(cave_va + 12, resume)) return 0;
    put_rel32(cave + 8, cave_va + 12, resume);
    return sizeof body;
}

// The bytes written at a patch site: jmp cave, the rest int3 (never reached: the caves resume past them).
inline void build_site(uint8_t* out, size_t size, uintptr_t site_va, uintptr_t cave_va)
{
    memset(out, 0xCC, size);
    out[0] = 0xE9;
    put_rel32(out + 1, site_va + 5, cave_va);
}

} // namespace audio_refs
