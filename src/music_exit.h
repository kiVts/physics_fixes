
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace music_exit {

constexpr char kInit[] = "48 89 5C 24 08 57 48 83 EC 30 48 8D 3D ?? ?? ?? ?? 48 89 7C 24 48 C7 05 ?? ?? ?? ?? 3C 00 00 00";
constexpr char kThunk[] =
    "48 83 EC 28 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 90 4C 8D 0D ?? ?? ?? ?? BA 10 00 00 00 44 8D 42 F4 48 8D 0D ?? ?? ?? "
    "?? 48 83 C4 28 E9";
constexpr size_t kInitGlobalLea = 10;
constexpr size_t kThunkRingLea = 4;
constexpr size_t kThunkStringsLea = 33;
constexpr size_t kRing = 0x50, kStrings = 0x08;
constexpr size_t kCount = 0x60; // the ring's entry count (sound_fixes' kMusicCount)
constexpr size_t kInitScan = 0x200, kThunkSize = 48;
constexpr char kMusicPrefix[] = "audio/music/";

inline uint64_t lea_target(const uint8_t* code, uint64_t va, size_t at)
{
    int32_t disp;
    memcpy(&disp, code + at + 3, 4);
    return va + at + 7 + int64_t(disp);
}

// The music player's address when the initializer and the exit callback agree on it and the initializer names at
// least two music files; 0 otherwise. init must hold kInitScan bytes and thunk kThunkSize. read(va, out, n) reads
// image memory (false when it can't).
template <class Read>
uint64_t music_global(const uint8_t* init, uint64_t init_va, const uint8_t* thunk, uint64_t thunk_va, Read read)
{
    const uint64_t music = lea_target(init, init_va, kInitGlobalLea);
    if (lea_target(thunk, thunk_va, kThunkRingLea) != music + kRing) return 0;
    if (lea_target(thunk, thunk_va, kThunkStringsLea) != music + kStrings) return 0;
    int names = 0;
    for (size_t i = 0; i + 7 <= kInitScan; i++) {
        if (init[i] != 0x48 || init[i + 1] != 0x8D || init[i + 2] != 0x15) continue;
        char text[sizeof kMusicPrefix - 1];
        if (read(lea_target(init, init_va, i), text, sizeof text) && memcmp(text, kMusicPrefix, sizeof text) == 0) names++;
    }
    return names >= 2 ? music : 0;
}

} // namespace music_exit
