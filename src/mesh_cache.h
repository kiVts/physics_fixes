#pragma once
// Scene mesh draws without repeated GL state (render part, mesh_cache.cpp): pure parts, separate for mesh_cache_test.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mesh_cache {

inline constexpr const char* loop_pattern =
    "48 8D 4D 80 E8 ?? ?? ?? ?? 48 8B F8 80 B8 C0 00 00 00 00 0F 84 5D 01 00 00 80 B8 DD 00 00 00 00 74 1A B2 01 48 8B CE "
    "E8 ?? ?? ?? ?? 41 0F 28 D5 41 0F 28 CD 48 8B CE E8 ?? ?? ?? ?? 80 BF DC 00 00 00 00 74 0A 33 D2 48 8B CE E8 ?? ?? ?? "
    "?? 48 8D 8D ?? ?? 00 00 E8 ?? ?? ?? ?? F3 41 0F 10 97 9C 08 00 00 4C 8D 67 10 49 8B D4 48 8D 4F 50 4C 8D 8D ?? ?? 00 "
    "00 E8 ?? ?? ?? ?? 48 8B 07 48 83 78 08 00 0F 84 BD 00 00 00 49 8B 0E 0F 57 D2 0F B6 9F E4 00 00 00 0F 57 C9 8B 41 30 "
    "F3 48 0F 2A D0 8B 41 2C 48 8D 4D A0 F3 48 0F 2A C8 E8 ?? ?? ?? ?? 8B 8F D0 00 00 00 44 8B 87 CC 00 00 00 44 8B 8F C8 "
    "00 00 00 F3 0F 10 87 C4 00 00 00 48 8B 17 88 5C 24 78 48 89 44 24 70 0F B6 87 D6 00 00 00 48 8B 52 08 88 44 24 68 0F "
    "B6 87 D5 00 00 00 88 44 24 60 0F B6 87 D4 00 00 00 88 44 24 58 48 8D 47 50 89 4C 24 50 44 89 44 24 48 44 8B 47 08 44 "
    "89 4C 24 40 44 8B 4F 0C F3 0F 11 44 24 38 4C 89 64 24 30 4D 8D A5 20 09 00 00 48 89 44 24 28 49 8B CC 48 8D 85 ?? ?? "
    "00 00 48 89 44 24 20 E8 ?? ?? ?? ?? EB 07 4D 8D A5 20 09 00 00 80 BF DD 00 00 00 00 74 0A 33 D2 48 8B CE E8 ?? ?? ?? "
    "?? 80 BF DC 00 00 00 00 74 0D BA 01 00 00 00 48 8B CE E8 ?? ?? ?? ?? 48 8D 4D 80 E8 ?? ?? ?? ?? 48 8D 55 B0 48 8D 4D "
    "80 E8 ?? ?? ?? ?? 84 C0 0F 85 6C FE FF FF";
inline constexpr int loop_mesh_call = 319;  // the mesh draw call in the pattern
inline constexpr int loop_setup_call = -0x43; // the shader set-up call before the loop
inline constexpr int loop_offset_load = -0x11;
inline constexpr int loop_teardown_call = 407;
inline constexpr const char* teardown_lead = "49 8B CC";

inline constexpr const char* setup_pattern =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 48 8B 79 08 48 8B F1 49 8B E9 4D 8B F0 4C 8B FA "
    "8B 4F 50 FF 15 ?? ?? ?? ?? 33 DB 39 9F E0 04 00 00 76 21 0F 1F 44 00 00 8B C3 48 03 C0 8B 8C C7 68 04 00 00 FF 15 ?? ?? "
    "?? ?? FF C3 3B 9F E0 04 00 00 72 E4 48 8B 46 28 4D 8D 8F 08 01 00 00 45 33 C0 8B 48 08 41 8D 50 01 FF 15 ?? ?? ?? ?? 48 "
    "8B 46 30 45 33 C0 4D 8B CE 8B 48 08 41 8D 50 01 FF 15 ?? ?? ?? ?? 48 8B 46 38 45 33 C0 4C 8B CD 8B 48 08 41 8D 50 01 48 "
    "8B 5C 24 40 48 8B 6C 24 48 48 8B 74 24 50 48 83 C4 20 41 5F 41 5E 5F 48 FF 25 ?? ?? ?? ??";
inline constexpr size_t setup_size = 190;
inline constexpr int setup_camera_matrix = 0x108;

// Masked pattern ("48 ?? 05") against code: every match's offset into out (up to max), the number of matches.
inline int pattern_all(const uint8_t* code, size_t size, const char* pattern, size_t* out, int max)
{
    uint8_t want[512];
    bool any[512];
    size_t n = 0;
    for (const char* p = pattern; *p && n < sizeof want;) {
        while (*p == ' ') ++p;
        if (!*p) break;
        if (p[0] == '?') { any[n] = true; want[n++] = 0; p += 2; continue; }
        auto hex = [](char c) { return c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'; };
        any[n] = false;
        want[n++] = uint8_t(hex(p[0]) << 4 | hex(p[1]));
        p += 2;
    }
    int count = 0;
    for (size_t i = 0; n && i + n <= size; ++i) {
        if (!any[0] && code[i] != want[0]) continue;
        size_t k = 1;
        while (k < n && (any[k] || code[i + k] == want[k])) ++k;
        if (k == n) {
            if (count < max && out) out[count] = i;
            ++count;
        }
    }
    return count;
}
inline uint64_t call_target(const uint8_t* code, uint64_t va)
{
    if (code[0] != 0xE8) return 0;
    int32_t rel;
    std::memcpy(&rel, code + 1, 4);
    return va + 5 + int64_t(rel);
}
inline uint64_t rip_slot(const uint8_t* code, uint64_t va, int prefix)
{
    int32_t rel;
    std::memcpy(&rel, code + prefix, 4);
    return va + prefix + 4 + int64_t(rel);
}

struct Bytes { int at; const char* hex; };
inline bool bytes_at(const uint8_t* code, size_t size, const Bytes& b)
{
    size_t first = 0;
    const size_t len = (std::strlen(b.hex) + 1) / 3;
    return b.at >= 0 && size_t(b.at) + len <= size && pattern_all(code + b.at, len, b.hex, &first, 1) == 1 && first == 0;
}

inline constexpr Bytes mesh_checks[] = {
    {0x14, "48 8B 41 40"}, {0x31, "8B 48 08 41 8D 50 01 FF 15"},
    {0x3e, "48 8B 46 48 45 33 C0 4C 8B 4C 24 78"}, {0x57, "48 8B 46 50 45 33 C0 4C 8B 8C 24 80 00 00 00"},
    {0x1b, "4C 8B 4C 24 70"},                                                     // matrix 1 = argument 5
    {0x73, "F3 0F 10 35"},
    {0x7b, "0F B6 84 24 90 00 00 00"}, {0xb4, "48 8B 46 58"}, {0xd4, "FF 15"},
    {0xda, "0F B6 84 24 98 00 00 00"}, {0x113, "48 8B 46 60"},
    {0x139, "0F B6 84 24 A0 00 00 00"}, {0x172, "48 8B 46 68"},
    {0x198, "48 8B 46 70 0F B6 94 24 A8 00 00 00 8B 48 08 FF 15"},
    {0x1ad, "48 8B 46 78 0F B6 94 24 B0 00 00 00"}, {0x1c2, "48 8B 86 80 00 00 00 0F B6 94 24 B8 00 00 00"},
    {0x1da, "48 8B 86 88 00 00 00 F3 0F 10 8C 24 88 00 00 00 8B 48 08 FF 15"},
    {0x1f3, "8B 55 60 B9 92 88 00 00 FF 15"}, {0x201, "8B 55 64 B9 93 88 00 00 FF 15"},
    {0x20f, "48 8B 46 10 45 33 C9 48 C7 44 24 28 00 00 00 00 41 B8 06 14 00 00 C7 44 24 20 1C 00 00 00 8B 48 08 41 8D 51 03 FF 15"},
    {0x23a, "48 8B 46 18 41 B1 01 48 C7 44 24 28 0C 00 00 00 BA 04 00 00 00 41 B8 01 14 00 00 C7 44 24 20 1C 00 00 00 8B 48 08 FF 15"},
    {0x266, "48 8B 46 20 45 33 C9 48 C7 44 24 28 10 00 00 00 41 B8 06 14 00 00 C7 44 24 20 1C 00 00 00 8B 48 08 41 8D 51 03 FF 15"},
    {0x291, "8B D7 85 FF 75 03 8B 55 5C 48 03 DB B9 04 00 00 00 4C 8B CB 41 B8 03 14 00 00 FF 15"}, // the draw
    {0x2b1, "80 BC 24 C8 00 00 00 00"},                                           // wireframe flag = argument 16
    {0x32e, "33 D2 B9 92 88 00 00 FF 15"}, {0x33b, "33 D2 B9 93 88 00 00"},       // both buffers unbound at the end
};
inline constexpr int mesh_matrix = 0x38, mesh_colour = 0xd4, mesh_int = 0x1a7, mesh_float = 0x1ed, mesh_bind = 0x1fb;
inline constexpr int mesh_pointer = 0x234, mesh_draw = 0x2ab, mesh_255 = 0x73;

inline bool all_bytes(const uint8_t* code, size_t size, const Bytes* checks, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        if (!bytes_at(code, size, checks[i])) return false;
    return true;
}

// The uniforms a draw sets besides its matrices: three colours (RGBA bytes), three flags, one float. Within a run (one
// set-up of the shader, then only this loop's draws) a value already set is skipped. valid: bit k = slot k known.
struct Uniforms {
    uint32_t value[7] = {};
    uint32_t valid = 0;
    // true = slot k must be set (and is recorded as set)
    bool need(int k, uint32_t v)
    {
        if ((valid >> k & 1) && value[k] == v) return false;
        value[k] = v;
        valid |= 1u << k;
        return true;
    }
    void forget() { valid = 0; }
};

inline bool on_half(int mode, uint64_t ms_since_start, int period_s)
{
    if (mode == 1) return true;
    if (mode != 2 || period_s <= 0) return false;
    return (ms_since_start / (uint64_t(period_s) * 1000)) % 2 == 0;
}

} // namespace mesh_cache
