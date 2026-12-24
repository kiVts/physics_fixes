#pragma once
#include <cstddef>
#include <cstdint>

namespace radio_phase {
inline constexpr size_t call_offset = 0xbf7, tail_offset = 0xbe0, tail_size = 214; // in the client's vehicle function
struct Audited {
    uint32_t build;
    uint64_t tail, mixer, antenna;
    int antenna_slot = 107;
    size_t mixer_bytes = 2344;
    size_t call_at = call_offset, tail_at = tail_offset, tail_bytes = tail_size; // from the vehicle function's start
};
inline constexpr Audited audited[] = {
    {0x6ae31989, 0x2fd988f4c08c59c5ull, 0x45308935ff4b933cull, 0x17d8186f9e08b425ull},
    {0x6afb81d6, 0xe4bff04baa460a0dull, 0x534c8351f95b68fbull, 0x4755f1bd43d993cdull},
    {0x6b0b0b98, 0xe4bff04baa460a0dull, 0x534c8351f95b68fbull, 0x4755f1bd43d993cdull},
    {0x6b17ced0, 0x50b27038f4399e8eull, 0xa7f7e98716f497a0ull, 0x48b27579b66af30cull, 105, 2408},
    {0x6b1d3ac3, 0x30d5f96f710984ebull, 0x197a555f0b939611ull, 0xeb748e34d23d9620ull, 105, 2408},
    {0x6b21ad68, 0xcf6aa4e38db22118ull, 0xf8579c41777f74d9ull, 0x9faa98b1e1e1c6ddull, 105, 2408},
    {0x6b21adec, 0x417221d046604541ull, 0xfb2a5e31b3ab877aull, 0xd27281e35849ab40ull, 105, 2408, 0xb2b, 0xb27, 180}, // server
};
inline constexpr uint32_t build = 0x6ae31989; // first audited build (kept for existing users)
inline const Audited* audited_for(uint32_t game_build) { // the row audited on that build (tests; the mod matches by content)
    for (const Audited& a : audited) if (a.build == game_build) return &a;
    return nullptr;
}
inline constexpr size_t mixer_size = 2344, antenna_size = 1900; // mixer_size: the rows before 1.15.28 (Audited::mixer_bytes)
inline uint64_t hash(const uint8_t* bytes, size_t size) {
    uint64_t value = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) value = (value ^ bytes[i]) * 1099511628211ull;
    return value;
}
inline bool matches(const Audited& a, const uint8_t* tail, const uint8_t* mixer, const uint8_t* antenna) {
    return hash(tail, a.tail_bytes) == a.tail && hash(mixer, a.mixer_bytes) == a.mixer && hash(antenna, antenna_size) == a.antenna;
}
inline bool matches(const uint8_t* tail, const uint8_t* mixer, const uint8_t* antenna) {
    for (const Audited& a : audited) if (matches(a, tail, mixer, antenna)) return true;
    return false;
}
}
