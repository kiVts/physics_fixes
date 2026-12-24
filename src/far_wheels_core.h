#pragma once
#include <cstdint>
#include <cstring>
#include <xmmintrin.h>

namespace far_wheels {

constexpr float kPi = 3.1415927f, kTwoPi = 6.2831855f;

inline float advance(float angle, float spin)
{
    __m128 x = _mm_div_ss(_mm_set_ss(spin), _mm_set_ss(60.0f));
    x = _mm_mul_ss(x, _mm_set_ss(kPi));
    x = _mm_add_ss(x, x);
    x = _mm_add_ss(x, _mm_set_ss(angle));
    float a = _mm_cvtss_f32(x);
    if (kPi < a) a = _mm_cvtss_f32(_mm_sub_ss(x, _mm_set_ss(kTwoPi)));
    if (a < -kPi) a = _mm_cvtss_f32(_mm_add_ss(_mm_set_ss(a), _mm_set_ss(kTwoPi)));
    return a;
}

struct Offsets {
    uint32_t angle = 0, spin = 0;
};

// code: the tick's bytes as mapped at address `at`; read_float(address, out): reads a float of the image (false when
// it can't). Looks for the angle update described above.
template <class ReadFloat>
bool find_offsets(const uint8_t* code, size_t n, uint64_t at, ReadFloat read_float, Offsets& out)
{
    for (size_t i = 0; i + 16 <= n; i++) {
        if (code[i] != 0xF3 || code[i + 1] != 0x0F || code[i + 2] != 0x58) continue;
        const uint8_t m = code[i + 3];
        if ((m & 0xC0) != 0x80 || (m & 7) == 4) continue;
        if (code[i + 8] != 0xF3 || code[i + 9] != 0x0F || code[i + 10] != 0x11 || code[i + 11] != m) continue;
        uint32_t d, d2;
        std::memcpy(&d, code + i + 4, 4), std::memcpy(&d2, code + i + 12, 4);
        if (d != d2 || d > 0x10000 || (d & 3)) continue;
        bool load = false, div60 = false;
        const size_t lo = i >= 32 ? i - 32 : 0;
        for (size_t j = lo; j + 8 <= i; j++) {
            if (code[j] != 0xF3 || code[j + 1] != 0x0F) continue;
            const uint8_t op = code[j + 2], mm = code[j + 3];
            if (op == 0x10 && (mm & 0xC0) == 0x80 && (mm & 7) == (m & 7)) {
                uint32_t s;
                std::memcpy(&s, code + j + 4, 4);
                if (s == d + 4) load = true;
            }
            if (op == 0x5E && (mm & 0xC7) == 0x05) {
                int32_t rel;
                std::memcpy(&rel, code + j + 4, 4);
                float c = 0;
                if (read_float(at + j + 8 + int64_t(rel), c) && c == 60.0f) div60 = true;
            }
        }
        if (load && div60) {
            out.angle = d, out.spin = d + 4;
            return true;
        }
    }
    return false;
}

// Which of a far vehicle's wheels skip this tick: half of them each tick, alternating.
inline bool skip_now(uint64_t tick, uint32_t part_index) { return ((tick + part_index) & 1) != 0; }

} // namespace far_wheels
