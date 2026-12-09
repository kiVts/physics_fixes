#pragma once
#include <cstddef>
#include <cstdint>

namespace seat_pin_record {

struct Layout {
    size_t a = 0, b = 0, frame_a = 0, frame_b = 0;
};

// One ModRM memory operand without SIB (mod 00 / 01 / 10, rm != 100): base register (with REX.B), displacement and
// length of ModRM + displacement; false for anything else (rip-relative included).
inline bool mem_operand(const uint8_t* p, uint8_t rex, int* reg, int* base, int32_t* disp, int* len)
{
    const uint8_t modrm = p[0], mod = modrm >> 6, rm = modrm & 7;
    if (mod == 3 || rm == 4 || (mod == 0 && rm == 5)) return false;
    *reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0);
    *base = rm | ((rex & 1) ? 8 : 0);
    if (mod == 0) *disp = 0, *len = 1;
    else if (mod == 1) *disp = static_cast<int8_t>(p[1]), *len = 2;
    else {
        int32_t d;
        const uint8_t* q = p + 1;
        d = int32_t(uint32_t(q[0]) | uint32_t(q[1]) << 8 | uint32_t(q[2]) << 16 | uint32_t(q[3]) << 24);
        *disp = d, *len = 5;
    }
    return true;
}

inline bool read_layout(const uint8_t* f, size_t n, Layout* out)
{
    constexpr int kRcx = 1, kRbx = 3, kRsp = 4, kRbp = 5, kRdi = 7;
    bool keeps_a = false, keeps_b = false;
    for (size_t i = 0; i + 3 <= n && i < 0x30; i++) {
        if (f[i] == 0x48 && f[i + 1] == 0x8B && f[i + 2] == 0xDA) keeps_a = true;
        if (f[i] == 0x49 && f[i + 1] == 0x8B && f[i + 2] == 0xF8) keeps_b = true;
    }
    if (!keeps_a || !keeps_b) return false;
    int base = -1;
    long a = -1, b = -1, fa = -1, fb = -1;
    for (size_t i = 0; i + 8 <= n; i++) {
        const uint8_t rex = f[i];
        if ((rex & 0xF8) != 0x48) continue; // REX.W
        const uint8_t op = f[i + 1];
        if (op != 0x89 && op != 0x8D) continue;
        int reg, b_reg, len;
        int32_t disp;
        if (!mem_operand(f + i + 2, rex, &reg, &b_reg, &disp, &len)) continue;
        if (b_reg == kRsp || b_reg == kRbp || disp < 0 || disp > 0x200) continue;
        if (op == 0x89 && (reg == kRbx || reg == kRdi)) {
            if (base >= 0 && b_reg != base) continue;
            long& slot = reg == kRbx ? a : b;
            if (slot >= 0) continue; // the first store of each
            slot = disp;
            base = b_reg;
        } else if (op == 0x8D && reg == kRcx && a >= 0 && b >= 0) {
            // the record's register may change between the stores and the copies (rax, then r14)
            if (fa < 0) fa = disp;
            else if (fb < 0) {
                fb = disp;
                break;
            }
        } else {
            continue;
        }
        i += 1 + len;
    }
    // A and B side by side, the frames 4x4 doubles after a flag and a pointer, the second right after the first
    if (a < 0 || b != a + 8 || fa != b + 0x18 || fb != fa + 0x80) return false;
    out->a = size_t(a);
    out->b = size_t(b);
    out->frame_a = size_t(fa);
    out->frame_b = size_t(fb);
    return true;
}

} // namespace seat_pin_record
