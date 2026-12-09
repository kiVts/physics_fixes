#pragma once
// Values render prep parts read from the game's own code instead of keeping per-build constants (no game calls; the
// test feeds it the EXEs' bytes).

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace render_code {

inline bool frame_locals(const uint8_t* p, size_t rbp_from_rsp, uint32_t* locals)
{
    constexpr uint8_t kPushes[13] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57};
    constexpr uint8_t kLeaRbp[4] = {0x48, 0x8D, 0xAC, 0x24};
    constexpr uint8_t kSubRsp[3] = {0x48, 0x2B, 0xE0};
    if (memcmp(p, kPushes, sizeof kPushes) || memcmp(p + 13, kLeaRbp, sizeof kLeaRbp) || p[21] != 0xB8 || p[26] != 0xE8 ||
        memcmp(p + 31, kSubRsp, sizeof kSubRsp))
        return false;
    int32_t rbp_disp;
    uint32_t n;
    memcpy(&rbp_disp, p + 17, 4);
    memcpy(&n, p + 22, 4);
    if (rbp_disp >= 0 || n < 0x1000 || n > 0x20000 || int64_t(n) + rbp_disp != int64_t(rbp_from_rsp)) return false;
    *locals = n;
    return true;
}

struct BodyBufferOffsets {
    size_t compound, hidden, quads, particles;
};

inline bool disp_after(const uint8_t* p, size_t at, const uint8_t* op, size_t n, size_t* out)
{
    if (memcmp(p + at, op, n)) return false;
    int32_t d;
    memcpy(&d, p + at + n, 4);
    if (d <= 0 || d > 0x4000) return false;
    *out = size_t(d);
    return true;
}

inline bool body_buffer_offsets(const uint8_t* p, BodyBufferOffsets* out)
{
    static constexpr uint8_t kCmpQ[3] = {0x48, 0x83, 0xB9}, kCmpB[2] = {0x80, 0xB9}, kAdd[3] = {0x48, 0x81, 0xC1},
                             kLea[3] = {0x48, 0x8D, 0x8F};
    BodyBufferOffsets o{};
    if (!disp_after(p, 0x15, kCmpQ, 3, &o.compound) || p[0x1c] != 0 || !disp_after(p, 0x2f, kCmpB, 2, &o.hidden) ||
        p[0x35] != 0 || !disp_after(p, 0x48, kAdd, 3, &o.quads) || !disp_after(p, 0x75, kLea, 3, &o.particles))
        return false;
    *out = o;
    return true;
}

} // namespace render_code
