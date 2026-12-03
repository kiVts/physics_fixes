#pragma once

#include <cstdint>
#include <cstring>

namespace format_route {

constexpr size_t kSize = 0x58;
constexpr size_t kOrigSlot = 0x4a + 6; // the imm64 of the last jmp

inline void put_jmp_abs(uint8_t* p, const void* target)
{
    p[0] = 0xFF;
    p[1] = 0x25;
    memset(p + 2, 0, 4);
    uint64_t t = reinterpret_cast<uint64_t>(target);
    memcpy(p + 6, &t, 8);
}

// Writes the stub at `at` (kSize bytes, executable memory). `original` may be null and set later.
inline void make(uint8_t* at, const void* fast_f, const void* fast_lld, const void* original)
{
    const uint8_t code[] = {
        0x0F, 0xB6, 0x02,
        0x83, 0xF8, 0x25,             // 03 cmp eax, '%'
        0x75, 0x00,                   // 06 jne orig (patched)
        0x0F, 0xB6, 0x42, 0x01,
        0x83, 0xF8, 0x66,             // 0c cmp eax, 'f'
        0x75, 0x00,                   // 0f jne try_l (patched)
        0x80, 0x7A, 0x02, 0x00,
        0x75, 0x00,                   // 15 jne orig (patched)
    };
    static_assert(sizeof code == 0x17, "stub layout");
    memcpy(at, code, sizeof code);
    put_jmp_abs(at + 0x17, fast_f); // 0x17..0x25
    const uint8_t code_l[] = {
        0x83, 0xF8, 0x6C,             // 25 cmp eax, 'l'
        0x75, 0x00,                   // 28 jne orig
        0x80, 0x7A, 0x02, 0x6C,
        0x75, 0x00,                   // 2e jne orig
        0x80, 0x7A, 0x03, 0x64,
        0x75, 0x00,                   // 34 jne orig
        0x80, 0x7A, 0x04, 0x00,
        0x75, 0x00,                   // 3a jne orig
    };
    static_assert(sizeof code_l == 0x3c - 0x25, "stub layout");
    memcpy(at + 0x25, code_l, sizeof code_l);
    put_jmp_abs(at + 0x3c, fast_lld); // 0x3c..0x4a
    put_jmp_abs(at + 0x4a, original); // 0x4a..0x58
    auto rel = [&](size_t jcc, size_t target) { at[jcc + 1] = static_cast<uint8_t>(target - (jcc + 2)); };
    rel(0x06, 0x4a);
    rel(0x0f, 0x25);
    rel(0x15, 0x4a);
    rel(0x28, 0x4a);
    rel(0x2e, 0x4a);
    rel(0x34, 0x4a);
    rel(0x3a, 0x4a);
}

inline void set_original(uint8_t* at, const void* original)
{
    uint64_t t = reinterpret_cast<uint64_t>(original);
    memcpy(at + kOrigSlot, &t, 8);
}

} // namespace format_route
