#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace far_body {

// --- the audited code, one row per build ------------------------------------------------------------------------------
struct Code {
    uint32_t rva, size;   // the function's extent: its first unwind fragment and the adjacent fragments chained to it
    uint64_t hash;        // FNV-1a of those bytes
    uint64_t after_jump;  // FNV-1a from +5 (a detour's jump in front: accepted only where detour_ok() says so)
};
struct Row {
    uint32_t build;       // the audited build
    Code body_pass;       // the zone 0x33 body pass
    Code per_body;        // the per-body pass holding the walk
};
constexpr Row kRows[] = {
    {0x6a9a9e20, {0x4baf80, 0x557, 0x7e65aae574cb6944ull, 0xa8dddf69c370e0feull}, {0x4995b0, 0x637, 0x78fa8521198e907full, 0x4efe8475dff002b1ull}},
    {0x6b1d3ac3, {0x51e580, 0x557, 0x367a4715e1456328ull, 0xf379cfc0a6c81f5eull}, {0x4fcb80, 0x637, 0xaed8fcd11ee94bf3ull, 0xe00dce86ce2870c9ull}},
};

constexpr uint32_t kDamageSlot = 0x10;
constexpr uint32_t kSetStateSlot = 4;

inline uint64_t fnv(const uint8_t* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

template <class DetourOk> bool code_holds(const Code& c, const uint8_t* image, size_t image_size, DetourOk&& detour_ok)
{
    if (c.rva > image_size || c.size > image_size - c.rva || c.size <= 5) return false;
    const uint8_t* p = image + c.rva;
    if (fnv(p, c.size) == c.hash) return true;
    return p[0] == 0xe9 && fnv(p + 5, c.size - 5) == c.after_jump && detour_ok(c.rva);
}

// The row holding for the body pass at image + body_pass_rva (nullptr: none): both functions at the row's place. The
// running build's own rows first; a row of another build also needs closure_ok(build) (reads the image: callers guard
// faults).
template <class ClosureOk, class DetourOk>
const Row* row_for(const Row* rows, size_t n, const uint8_t* image, size_t image_size, size_t body_pass_rva, uint32_t running,
                   ClosureOk&& closure_ok, DetourOk&& detour_ok)
{
    for (int pass = 0; pass < 2; ++pass)
        for (size_t i = 0; i < n; ++i) {
            const Row& r = rows[i];
            if ((r.build == running) != (pass == 0) || r.body_pass.rva != body_pass_rva) continue;
            if (!code_holds(r.body_pass, image, image_size, detour_ok) || !code_holds(r.per_body, image, image_size, detour_ok)) continue;
            if (r.build == running || closure_ok(r.build)) return &r;
        }
    return nullptr;
}

constexpr int kAny = -1, kD = -2; // pattern bytes: any byte; the first byte of a 4-byte displacement
inline constexpr int kWalk[] = {
    0x44, 0x8b, 0xb7, kD, kAny, kAny, kAny,
    0x33, 0xf6, 0x0f, 0x1f, 0x00,
    0x41, 0x3b, 0xf6, 0x74, kAny,
    0x8b, 0x87, kD, kAny, kAny, kAny,
    0x33, 0xd2, 0x03, 0xc6,
    0xf7, 0xb7, kD, kAny, kAny, kAny,
    0x48, 0x8b, 0x87, kD, kAny, kAny, kAny,
    0x48, 0x8b, 0x1c, 0xd0, 0x48, 0x8b, 0xcb, 0x48, 0x8b, 0x03,
    0xff, 0x90, kD, kAny, kAny, kAny,
    0x80, 0xbb, kD, kAny, kAny, kAny, 0x00,
    0x74, kAny, 0x4c, 0x8b, 0xc3,
    0xc6, 0x83, kD, kAny, kAny, kAny, 0x00,
    0x48, 0x8b, 0xd5, 0x48, 0x8b, 0xcf,
    0xe8, kAny, kAny, kAny, kAny,            // call (overlay rebuild)
    0xff, 0xc6, 0xeb, kAny,
};
constexpr size_t kWalkLen = std::size(kWalk);

struct Walk {
    uint32_t ring = 0;
    uint32_t slot = 0;
    uint32_t flag = 0; // part offset of the overlay flag byte
};

inline uint32_t u32_at(const uint8_t* p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// The walk at c (n bytes available)? Its displacements must agree with each other (one ring, one flag).
inline bool walk_at(const uint8_t* c, size_t n, Walk& w)
{
    if (n < kWalkLen) return false;
    uint32_t d[7];
    int k = 0;
    for (size_t i = 0; i < kWalkLen; i++) {
        if (kWalk[i] == kAny) continue;
        if (kWalk[i] == kD) {
            d[k++] = u32_at(c + i);
            i += 3;
            continue;
        }
        if (c[i] != uint8_t(kWalk[i])) return false;
    }
    const uint32_t count = d[0], head = d[1], cap = d[2], data = d[3], slot = d[4], flag = d[5], flag2 = d[6];
    if (count != data + 0x10 || head != data + 0xc || cap != data + 8 || flag != flag2) return false;
    if (data < 0x40 || data >= 0x4000 || (data & 7) || (slot & 7) || slot >= 0x1000 || flag < 0x20 || flag >= 0x1000) return false;
    w.ring = data, w.slot = slot, w.flag = flag;
    return true;
}

// How often the walk occurs in [c, c+n); w = the last one found.
inline int find_walk(const uint8_t* c, size_t n, Walk& w)
{
    int found = 0;
    for (size_t i = 0; i + kWalkLen <= n; i++) {
        Walk x;
        if (walk_at(c + i, n - i, x)) w = x, found++;
    }
    return found;
}

// How often the 4 bytes of v occur in [c, c+n) (any alignment: a displacement, an immediate, anything).
inline int count_u32(const uint8_t* c, size_t n, uint32_t v)
{
    int k = 0;
    for (size_t i = 0; i + 4 <= n; i++)
        if (u32_at(c + i) == v) k++;
    return k;
}

// --- what a part's walk call does, read from the slot's code -----------------------------------------------------------
enum class Fn : uint8_t { kNoop, kCountdown, kUnknown };

inline constexpr int kCountdown[] = {
    0x45, 0x33, 0xc0, 0x44, 0x39, 0x81, kD, kAny, kAny, kAny, 0x76, 0x38, 0x0f, 0x1f, 0x40, 0x00, 0x8b, 0x81, kD, kAny,
    kAny, kAny, 0x33, 0xd2, 0x41, 0x03, 0xc0, 0xf7, 0xb1, kD, kAny, kAny, kAny, 0x48, 0x8b, 0x81, kD, kAny, kAny, kAny,
    0x48, 0x8b, 0x14, 0xd0, 0x8b, 0x42, kAny, 0x85, 0xc0, 0x74, 0x05, 0xff, 0xc8, 0x89, 0x42, kAny, 0x41, 0xff, 0xc0,
    0x44, 0x3b, 0x81, kD, kAny, kAny, kAny, 0x72, 0xcc, 0xc3,
};
constexpr size_t kCountdownLen = std::size(kCountdown);

inline Fn walk_fn(const uint8_t* c, uint32_t& count)
{
    count = 0;
    if (c[0] == 0xc3 || (c[0] == 0xc2 && c[1] == 0 && c[2] == 0)) return Fn::kNoop; // ret / ret 0
    uint32_t d[5];
    int k = 0;
    for (size_t i = 0; i < kCountdownLen; i++) {
        if (kCountdown[i] == kAny) continue;
        if (kCountdown[i] == kD) {
            d[k++] = u32_at(c + i);
            i += 3;
            continue;
        }
        if (c[i] != uint8_t(kCountdown[i])) return Fn::kUnknown;
    }
    if (d[0] != d[4] || d[0] == 0 || d[0] >= 0x1000) return Fn::kUnknown; // the loop's two count reads disagree
    count = d[0];
    return Fn::kCountdown;
}

constexpr int8_t kRip = 16;
struct Insn {
    uint8_t len = 0;
    bool mem = false;
    int8_t base = -1, index = -1; // its registers (-1: none)
    int64_t disp = 0;
    uint8_t wsize = 0;          // bytes it writes to that memory operand (0: doesn't write memory)
    bool mov_imm = false;       // mov r/m, imm (c6 / c7)
    int64_t imm = 0;
    uint32_t writes = 0;        // general registers it writes (bit per register)
    enum Flow : uint8_t { kNext, kJcc, kJmp, kRet, kCall, kStop } flow = kNext; // kStop: int3 or an indirect jump
    int64_t target = 0;         // kJcc / kJmp / kCall with a relative target: its offset from this instruction's start
};

inline bool decode_insn(const uint8_t* c, size_t avail, Insn& d)
{
    d = Insn{};
    size_t i = 0;
    bool p66 = false, pf2 = false, pf3 = false;
    for (;; i++) {
        if (i >= avail || i > 3) return false;
        if (c[i] == 0x66) p66 = true;
        else if (c[i] == 0xf2) pf2 = true;
        else if (c[i] == 0xf3) pf3 = true;
        else break;
    }
    uint8_t rex = 0;
    if ((c[i] & 0xf0) == 0x40) {
        rex = c[i++];
        if (i >= avail) return false;
    }
    const bool W = rex & 8;
    const int R = rex & 4 ? 8 : 0, X = rex & 2 ? 8 : 0, B = rex & 1 ? 8 : 0;
    uint8_t op = c[i++];
    const bool two = op == 0x0f;
    if (two) {
        if (i >= avail) return false;
        op = c[i++];
    }
    int reg = 0, rm = 0, mod = 3;
    const auto modrm = [&]() -> bool {
        if (i >= avail) return false;
        const uint8_t m = c[i++];
        mod = m >> 6, reg = ((m >> 3) & 7) | R, rm = m & 7;
        if (mod == 3) {
            rm |= B;
            return true;
        }
        d.mem = true;
        int dsz = mod == 1 ? 1 : mod == 2 ? 4 : 0;
        if (rm == 4) {
            if (i >= avail) return false;
            const uint8_t sib = c[i++];
            const int idx = ((sib >> 3) & 7) | X;
            d.index = idx == 4 ? -1 : int8_t(idx);
            if ((sib & 7) == 5 && mod == 0) d.base = -1, dsz = 4;
            else d.base = int8_t((sib & 7) | B);
        } else if (rm == 5 && mod == 0) {
            d.base = kRip, dsz = 4;
        } else {
            d.base = int8_t(rm | B);
        }
        if (i + dsz > avail) return false;
        if (dsz == 1) d.disp = int8_t(c[i]);
        if (dsz == 4) d.disp = int32_t(u32_at(c + i));
        i += dsz;
        return true;
    };
    const auto imm = [&](int n) -> bool {
        if (i + n > avail) return false;
        d.imm = n == 1 ? int8_t(c[i]) : n == 2 ? int16_t(c[i] | c[i + 1] << 8) : n == 4 ? int64_t(int32_t(u32_at(c + i))) : 0;
        if (n == 8) std::memcpy(&d.imm, c + i, 8);
        i += n;
        return true;
    };
    const int iz = p66 ? 2 : 4;                               // an operand-size immediate
    const uint8_t osz = W ? 8 : p66 ? 2 : 4;                  // an operand-size memory write
    const auto wr = [&](int r) { d.writes |= 1u << r; };
    const auto write_rm = [&](uint8_t size) { d.mem ? void(d.wsize = size) : wr(rm); };
    if (!two) {
        if (op < 0x40 && (op & 7) < 4 && op != 0x26 && op != 0x2e && op != 0x36 && op != 0x3e) { // add/or/adc/sbb/and/sub/xor/cmp
            if (!modrm()) return false;
            if (((op >> 3) & 7) != 7) (op & 2) ? wr(reg) : write_rm((op & 1) ? osz : 1);
        } else if (op < 0x40 && ((op & 7) == 4 || (op & 7) == 5) && op != 0x26 && op != 0x2e && op != 0x36 && op != 0x3e) {
            if (!imm((op & 7) == 4 ? 1 : iz)) return false;
            if (((op >> 3) & 7) != 7) wr(0);
        } else if (op >= 0x50 && op <= 0x57) {               // push
        } else if (op >= 0x58 && op <= 0x5f) {
            wr((op & 7) | B);                                // pop
        } else if (op == 0x63) {
            if (!modrm()) return false;
            wr(reg);
        } else if (op == 0x68 || op == 0x6a) {
            if (!imm(op == 0x68 ? 4 : 1)) return false;
        } else if (op == 0x69 || op == 0x6b) {
            if (!modrm() || !imm(op == 0x69 ? iz : 1)) return false;
            wr(reg);
        } else if (op >= 0x70 && op <= 0x7f) {
            if (!imm(1)) return false;
            d.flow = Insn::kJcc, d.target = int64_t(i) + d.imm;
        } else if (op == 0x80 || op == 0x81 || op == 0x83) {
            if (!modrm() || !imm(op == 0x81 ? iz : 1)) return false;
            if ((reg & 7) != 7) write_rm(op == 0x80 ? 1 : osz);
        } else if (op == 0x84 || op == 0x85) {
            if (!modrm()) return false;
        } else if (op == 0x86 || op == 0x87) {
            if (!modrm()) return false;
            wr(reg), write_rm(op == 0x86 ? 1 : osz);
        } else if (op >= 0x88 && op <= 0x8b) {
            if (!modrm()) return false;
            (op & 2) ? wr(reg) : write_rm(op == 0x88 ? 1 : osz);
        } else if (op == 0x8d) {
            if (!modrm() || !d.mem) return false;
            wr(reg);
        } else if (op == 0x90 && !B) {                       // nop
        } else if (op >= 0x90 && op <= 0x97) {
            wr(0), wr((op & 7) | B);
        } else if (op == 0x98) {
            wr(0);
        } else if (op == 0x99) {
            wr(2);
        } else if (op == 0xa8 || op == 0xa9) {
            if (!imm(op == 0xa8 ? 1 : iz)) return false;
        } else if (op >= 0xb0 && op <= 0xb7) {
            if (!imm(1)) return false;
            wr((op & 7) | B);
        } else if (op >= 0xb8 && op <= 0xbf) {
            if (!imm(W ? 8 : iz)) return false;
            wr((op & 7) | B);
        } else if (op == 0xc0 || op == 0xc1 || (op >= 0xd0 && op <= 0xd3)) {
            if (!modrm() || (reg & 7) == 6 || ((op == 0xc0 || op == 0xc1) && !imm(1))) return false;
            write_rm((op & 1) ? osz : 1);
        } else if (op == 0xc2 || op == 0xc3) {
            if (op == 0xc2 && !imm(2)) return false;
            d.flow = Insn::kRet;
        } else if (op == 0xc6 || op == 0xc7) {
            if (!modrm() || (reg & 7) != 0 || !imm(op == 0xc6 ? 1 : iz)) return false;
            d.mov_imm = true;
            write_rm(op == 0xc6 ? 1 : osz);
        } else if (op == 0xcc) {
            d.flow = Insn::kStop;
        } else if (op == 0xe8 || op == 0xe9 || op == 0xeb) {
            if (!imm(op == 0xeb ? 1 : 4)) return false;
            d.flow = op == 0xe8 ? Insn::kCall : Insn::kJmp, d.target = int64_t(i) + d.imm;
        } else if (op == 0xf6 || op == 0xf7) {
            if (!modrm()) return false;
            if ((reg & 7) < 2 && !imm(op == 0xf6 ? 1 : iz)) return false;
            if ((reg & 7) == 2 || (reg & 7) == 3) write_rm(op == 0xf6 ? 1 : osz);
            if ((reg & 7) >= 4) wr(0), wr(2);
        } else if (op == 0xfe || op == 0xff) {
            if (!modrm()) return false;
            const int r = reg & 7;
            if (r == 0 || r == 1) write_rm(op == 0xfe ? 1 : osz);
            else if (op == 0xff && r == 2) d.flow = Insn::kCall; // indirect call: no target
            else if (op == 0xff && r == 4) d.flow = Insn::kStop; // indirect jump
            else if (!(op == 0xff && r == 6)) return false;      // push r/m
        } else {
            return false;
        }
    } else {
        if (op == 0x1f || op == 0x10 || op == 0x14 || op == 0x15 || op == 0x16 || op == 0x28 || op == 0x2a || op == 0x2e || op == 0x2f ||
            op == 0x6e || op == 0x6f || (op >= 0x51 && op <= 0x5f) || (op == 0x7e && pf3)) {
            if (!modrm()) return false;                      // nop / SSE loads, compares and arithmetic: an XMM destination
        } else if (op == 0x11 || op == 0x17 || op == 0x29 || op == 0x7f || op == 0xd6) {
            if (!modrm()) return false;                      // SSE stores
            if (d.mem) d.wsize = op == 0x11 ? (pf3 ? 4 : pf2 ? 8 : 16) : op == 0x17 || op == 0xd6 ? 8 : 16;
        } else if (op == 0x7e) {
            if (!modrm()) return false;                      // movd / movq r/m, xmm
            write_rm(W ? 8 : 4);
        } else if (op == 0x2c || op == 0x2d || op == 0x50 || (op >= 0x40 && op <= 0x4f) || op == 0xaf || op == 0xb6 || op == 0xb7 ||
                   op == 0xbe || op == 0xbf) {
            if (!modrm()) return false;
            wr(reg);
        } else if (op == 0xc6) {
            if (!modrm() || !imm(1)) return false;           // shufps
        } else if (op >= 0x80 && op <= 0x8f) {
            if (!imm(4)) return false;
            d.flow = Insn::kJcc, d.target = int64_t(i) + d.imm;
        } else if (op >= 0x90 && op <= 0x9f) {
            if (!modrm()) return false;                      // setcc
            write_rm(1);
        } else {
            return false;
        }
    }
    d.len = uint8_t(i);
    return true;
}

// Every instruction reachable from c[0] within max bytes, following jumps and conditional jumps; f(offset, insn) once
// per instruction start. A leaf only: false on a call, an indirect jump, int3, an instruction the decoder doesn't know
// or a branch out of [c, c + max). extent = the end of the furthest instruction decoded.
template <class F> bool leaf_walk(const uint8_t* c, size_t max, size_t& extent, F&& f)
{
    std::vector<uint8_t> seen(max, 0);
    size_t todo[64];
    int nt = 0;
    todo[nt++] = 0;
    extent = 0;
    while (nt) {
        size_t at = todo[--nt];
        for (;;) {
            if (at >= max) return false;
            if (seen[at]) break;
            seen[at] = 1;
            Insn d;
            if (!decode_insn(c + at, max - at, d)) return false;
            if (at + d.len > extent) extent = at + d.len;
            f(at, d);
            if (d.flow == Insn::kCall || d.flow == Insn::kStop) return false;
            if (d.flow == Insn::kRet) break;
            if (d.flow == Insn::kJcc || d.flow == Insn::kJmp) {
                const int64_t t = int64_t(at) + d.target;
                if (t < 0 || t >= int64_t(max)) return false;
                if (d.flow == Insn::kJmp) {
                    at = size_t(t);
                    continue;
                }
                if (nt == 64) return false;
                todo[nt++] = size_t(t);
            }
            at += d.len;
        }
    }
    return true;
}

enum class FlagRule : uint8_t { kNever, kRaises, kUnknown };
inline FlagRule set_state_flag(const uint8_t* c, size_t max, uint32_t flag, size_t* extent = nullptr)
{
    bool ok = true, raises = false;
    uint32_t writes = 0;
    size_t ext = 0;
    const bool leaf = leaf_walk(c, max, ext, [&](size_t, const Insn& d) {
        writes |= d.writes;
        if (!d.wsize) return;
        if (d.base == 4 && d.index < 0) return; // the stack
        if (d.base != 1 || d.index >= 0) {
            ok = false; // through another pointer: could be the part
            return;
        }
        if (d.disp <= int64_t(flag) && int64_t(flag) < d.disp + d.wsize) {
            if (d.mov_imm && d.wsize == 1 && d.disp == int64_t(flag) && d.imm == 1) raises = true;
            else ok = false;
        }
    });
    if (extent) *extent = ext;
    if (!leaf || !ok || (writes & 2u)) return FlagRule::kUnknown;
    return raises ? FlagRule::kRaises : FlagRule::kNever;
}

inline bool body_ring(const uint8_t* c, size_t n, uint32_t& data)
{
    int fetches = 0, ends = 0, entries = 0, r12 = 0;
    int dat = -1, end_count = -1, entry_count = -1;
    const auto at = [&](size_t i, std::initializer_list<uint8_t> b) {
        if (i + b.size() > n) return false;
        size_t k = 0;
        for (uint8_t x : b)
            if (c[i + k++] != x) return false;
        return true;
    };
    for (size_t i = 0; i < n; i++) {
        if (at(i, {0x41, 0x03, 0xc5, 0x41, 0xf7, 0x74, 0x24}) && i + 8 < n) {
            const int cap = c[i + 7];
            size_t j = i + 8;
            int dd;
            if (at(j, {0x49, 0x8b, 0x04, 0x24})) dd = 0, j += 4;
            else if (at(j, {0x49, 0x8b, 0x44, 0x24}) && j + 4 < n) dd = c[j + 4], j += 5;
            else continue;
            if (!at(j, {0x4c, 0x8b, 0x3c, 0xd0})) continue;
            bool head = false;
            for (size_t k = i >= 24 ? i - 24 : 0; k + 5 <= i; k++)
                head |= at(k, {0x41, 0x8b, 0x44, 0x24}) && c[k + 4] == dd + 0xc;
            if (!head || cap != dd + 8) return false;
            fetches++, dat = dd;
        }
        if (at(i, {0x45, 0x3b, 0x6c, 0x24}) && i + 4 < n) {
            bool inc = false;
            for (size_t k = i >= 16 ? i - 16 : 0; k + 3 <= i; k++) inc |= at(k, {0x41, 0xff, 0xc5});
            if (inc) ends++, end_count = c[i + 4];
        }
        if (at(i, {0x39, 0x79}) && i + 2 < n) entries++, entry_count = c[i + 2];
        if (at(i, {0x4c, 0x8b, 0xe1})) r12++;
    }
    if (fetches != 1 || ends != 1 || entries != 1 || r12 != 1 || end_count != dat + 0x10 || entry_count != dat + 0x10) return false;
    data = uint32_t(dat);
    return true;
}

// --- which parts stay in the walk -----------------------------------------------------------------------------------
// own_set_state: the part's class overrides set_state (it may raise the flag); fn: its walk call's code; nodes: its node
// count (countdown classes). A part leaves the walk only when its call and the flag test can't do anything.
inline bool keep(bool own_set_state, Fn fn, uint32_t nodes)
{
    if (own_set_state) return true;
    if (fn == Fn::kUnknown) return true;
    return fn == Fn::kCountdown && nodes != 0;
}

// --- a function's extent from its unwind data -------------------------------------------------------------------------
// Pd: bool unit(uint32_t rva, uint32_t& begin, uint32_t& end, uint32_t& unwind) the .pdata entry holding rva;
//     const uint8_t* at(uint32_t rva, size_t n) the image's bytes.
// The unit a .pdata unit's unwind info chains back to (itself when it isn't chained), 0 when unreadable.
template <class Pd> uint32_t unit_root(Pd& pd, uint32_t begin, uint32_t unwind)
{
    for (int k = 0; k < 32; k++) {
        if (unwind & 1) return 0;
        const uint8_t* ui = pd.at(unwind, 4);
        if (!ui) return 0;
        if (!((ui[0] >> 3) & 4)) return begin; // no UNW_FLAG_CHAININFO
        const uint8_t* parent = pd.at(unwind + 4 + ((ui[2] + 1) & ~1u) * 2, 12); // the parent's entry, copied
        if (!parent) return 0;
        begin = u32_at(parent), unwind = u32_at(parent + 8);
    }
    return 0;
}
template <class Pd> uint32_t function_extent(Pd& pd, uint32_t rva)
{
    uint32_t b, e, uw;
    if (!pd.unit(rva, b, e, uw) || b != rva || unit_root(pd, b, uw) != b) return 0;
    for (int k = 0; k < 64; k++) {
        uint32_t b2, e2, uw2;
        if (!pd.unit(e, b2, e2, uw2) || b2 != e || unit_root(pd, b2, uw2) != rva) break;
        e = e2;
    }
    return e - rva;
}


template <class Img> uintptr_t thunk(Img& img, uintptr_t f)
{
    const uint8_t* c = img.code(f, 5);
    return c && c[0] == 0xe9 ? f + 5 + static_cast<intptr_t>(static_cast<int32_t>(u32_at(c + 1))) : f;
}

struct Cls {
    Fn fn = Fn::kUnknown;
    uint32_t count = 0; // kCountdown: the node count displacement
    bool own = true;
};
template <class Img> Cls classify(Img& img, uintptr_t vt, uint32_t walk_slot, uintptr_t base_set_state)
{
    Cls c;
    const uintptr_t f = thunk(img, img.q(vt + walk_slot));
    const uint8_t* code = img.audited(f) ? img.code(f, kCountdownLen) : nullptr;
    c.fn = code ? walk_fn(code, c.count) : Fn::kUnknown;
    const uintptr_t set_state = img.q(vt + kSetStateSlot * 8);
    c.own = set_state != base_set_state || !img.audited(set_state);
    return c;
}

inline constexpr const char* kSetters[] = {
    "c_scene_vehicle_component_engine",   "c_scene_vehicle_component_jet_engine", "c_scene_vehicle_component_rope_hook",
    "c_scene_vehicle_component_electric", "c_scene_vehicle_component_steam",      "c_scene_vehicle_component_nuclear",
    "c_scene_vehicle_component_modular_engine"};
constexpr size_t kLeafMax = 0x200; // bytes a set_state leaf may span

struct Decoded {
    Walk walk;
    uint32_t bodies = 0;
    uintptr_t per_body = 0;         // the per-body pass (the body pass's one direct callee holding the walk)
    size_t body_pass_size = 0, per_body_size = 0;
    uintptr_t base_set_state = 0;
    uintptr_t damage = 0;
};

// Everything the cut relies on, read from the code at body_pass; nullptr, or why not.
template <class Img> const char* decode(Img& img, uintptr_t body_pass, Decoded& out)
{
    out = Decoded{};
    const size_t n = body_pass ? img.extent(body_pass) : 0;
    const uint8_t* c = n ? img.code(body_pass, n) : nullptr;
    if (!c || n < 0x100 || n > 0x4000) return "the zone 0x33 body pass's extent isn't known";
    out.body_pass_size = n;
    if (!body_ring(c, n, out.bodies)) return "the body pass doesn't read the vehicle's body ring as audited";
    // the per-body pass: the one direct callee holding the walk (exactly once)
    uintptr_t seen[64];
    int ns = 0;
    for (size_t i = 0; i + 5 <= n; i++) {
        if (c[i] != 0xe8) continue;
        const uintptr_t t = body_pass + i + 5 + static_cast<intptr_t>(static_cast<int32_t>(u32_at(c + i + 1)));
        bool dup = false;
        for (int k = 0; k < ns; k++) dup |= seen[k] == t;
        if (dup) continue;
        if (ns == 64) return "the body pass calls too many functions";
        seen[ns++] = t;
        const size_t tn = img.extent(t);
        const uint8_t* tc = tn && tn <= 0x8000 ? img.code(t, tn) : nullptr;
        if (!tc) continue;
        Walk w;
        const int k = find_walk(tc, tn, w);
        if (!k) continue;
        if (k != 1 || out.per_body) return "the walk was found more than once";
        out.per_body = t, out.per_body_size = tn, out.walk = w;
    }
    if (!out.per_body) return "the per-body pass with the audited walk wasn't found";
    // nothing else in either function names the part ring
    const uint8_t* pc = img.code(out.per_body, out.per_body_size);
    for (uint32_t d : {0u, 8u, 0xcu, 0x10u}) {
        if (count_u32(pc, out.per_body_size, out.walk.ring + d) != 1) return "the per-body pass names the part ring outside the walk";
        if (count_u32(c, n, out.walk.ring + d) != 0) return "the vehicle's body pass names the part ring";
    }
    // set_state: the base's never writes the overlay flag; each of the seven setters' does, as audited
    const uintptr_t bvt = img.vtable("c_scene_vehicle_component_base");
    if (!bvt) return "the component base class's vtable wasn't found";
    out.base_set_state = img.q(bvt + kSetStateSlot * 8);
    const uint8_t* bs = img.code(thunk(img, out.base_set_state), kLeafMax);
    if (!bs || set_state_flag(bs, kLeafMax, out.walk.flag) != FlagRule::kNever)
        return "the base set_state isn't a leaf that leaves the overlay flag alone";
    for (const char* name : kSetters) {
        const uintptr_t vt = img.vtable(name);
        if (!vt) return "a set_state class's vtable wasn't found";
        const uintptr_t sv = img.q(vt + kSetStateSlot * 8);
        const uint8_t* sc = img.code(thunk(img, sv), kLeafMax);
        if (sv == out.base_set_state || !sc || set_state_flag(sc, kLeafMax, out.walk.flag) != FlagRule::kRaises)
            return "a set_state override doesn't raise the overlay flag as audited";
    }
    // the walk's slot: the countdown on a class with nodes, `ret 0` on one without
    const uintptr_t water = img.vtable("c_scene_vehicle_component_water"), ladder = img.vtable("c_scene_vehicle_component_ladder");
    if (!water || !ladder) return "the water / ladder vtables weren't found";
    if (classify(img, water, out.walk.slot, out.base_set_state).fn != Fn::kCountdown ||
        classify(img, ladder, out.walk.slot, out.base_set_state).fn != Fn::kNoop)
        return "the walk's slot isn't the audited countdown";
    // the damage callback the per-body pass calls on its argument 19 (the game's c_script_operators)
    const uintptr_t ops = img.vtable("c_script_operators");
    if (!ops) return "the damage callback's class (c_script_operators) wasn't found";
    out.damage = img.q(ops + kDamageSlot);
    if (!img.audited(out.damage)) return "the damage callback isn't in the audited closure";
    return nullptr;
}

// --- the narrowed ring -------------------------------------------------------------------------------------------------
struct Ring {
    uintptr_t data = 0;
    uint32_t cap = 0, head = 0, count = 0;
};

inline Ring read_ring(uintptr_t at)
{
    Ring r;
    std::memcpy(&r.data, reinterpret_cast<const void*>(at), 8);
    std::memcpy(&r.cap, reinterpret_cast<const void*>(at + 8), 4);
    std::memcpy(&r.head, reinterpret_cast<const void*>(at + 0xc), 4);
    std::memcpy(&r.count, reinterpret_cast<const void*>(at + 0x10), 4);
    return r;
}

inline void write_ring(uintptr_t at, const Ring& r)
{
    std::memcpy(reinterpret_cast<void*>(at), &r.data, 8);
    std::memcpy(reinterpret_cast<void*>(at + 8), &r.cap, 4);
    std::memcpy(reinterpret_cast<void*>(at + 0xc), &r.head, 4);
    std::memcpy(reinterpret_cast<void*>(at + 0x10), &r.count, 4);
}

inline bool ring_ok(const Ring& r) { return r.count && r.data && r.cap && r.count <= r.cap && r.head < r.cap; }

inline uintptr_t ring_at(const Ring& r, uint32_t i)
{
    uintptr_t p;
    std::memcpy(&p, reinterpret_cast<const void*>(r.data + 8ull * ((static_cast<uint64_t>(r.head) + i) % r.cap)), 8);
    return p;
}

constexpr uint64_t kRefresh = 240; // passes (ticks) before a list is rebuilt from its parts again
constexpr uint32_t kSpare = 8;     // free slots a narrowed ring has past its parts (see Narrowing)

struct Entry {
    std::vector<uintptr_t> seen; // the ring's parts in ring order when the list was built
    std::vector<uint8_t> kept;   // per seen part: stays in the walk
    std::vector<uintptr_t> list; // the parts that stay, ring order (what the narrowed ring points at)
    uint64_t built = 0, used = 0;
    bool valid = false;
};

// The ring still holds exactly e's parts, in order (the pointer array only).
inline bool same(const Ring& r, const Entry& e)
{
    if (!e.valid || r.count != e.seen.size()) return false;
    for (uint32_t i = 0; i < r.count; i++)
        if (ring_at(r, i) != e.seen[i]) return false;
    return true;
}

template <class Keep> void rebuild(const Ring& r, Entry& e, uint64_t pass, Keep&& keep_part)
{
    e.seen.clear(), e.kept.clear(), e.list.clear();
    for (uint32_t i = 0; i < r.count; i++) {
        const uintptr_t p = ring_at(r, i);
        const bool k = keep_part(p);
        e.seen.push_back(p);
        e.kept.push_back(k ? 1 : 0);
        if (k) e.list.push_back(p);
    }
    e.list.reserve(e.list.size() + kSpare);
    e.built = pass;
    e.valid = true;
}

struct Stats {
    uint64_t bodies = 0, narrowed = 0, rebuilds = 0, parts = 0, kept = 0;
};

// Per-body lists, shared by the threads that run zone 0x33 (a body is in one vehicle: one thread uses its entry at a
// time; the shard lock covers the map).
class Cache {
public:
    // This pass's list for the ring at ring_field (rebuilt when the ring changed, the list wasn't used in the previous
    // pass or is kRefresh passes old), or nullptr (empty / unreadable ring). Passes count every zone 0x33 tick.
    template <class Keep> Entry* entry(uintptr_t ring_field, uint64_t pass, Keep&& keep_part, Stats& st)
    {
        const Ring r = read_ring(ring_field);
        st.bodies++;
        if (!ring_ok(r)) return nullptr;
        Shard& s = shard(ring_field);
        Entry* e;
        {
            std::lock_guard<std::mutex> lock(s.mu);
            e = &s.map[ring_field];
        }
        if (!same(r, *e) || e->used + 1 != pass || pass - e->built >= kRefresh) {
            rebuild(r, *e, pass, keep_part);
            st.rebuilds++;
        }
        e->used = pass;
        st.parts += r.count;
        st.kept += e->list.size();
        return e;
    }

    // entry() and Narrowing::add() in one (tests).
    template <class Keep, class N> bool narrow(uintptr_t ring_field, uint64_t pass, Keep&& keep_part, N& nw, Stats& st)
    {
        Entry* e = entry(ring_field, pass, keep_part, st);
        return e && nw.add(ring_field, *e, st);
    }

    // Entries not used since pass `before` (their bodies are gone or not fed any more): dropped. Between passes only.
    size_t sweep(uint64_t before)
    {
        size_t left = 0;
        for (Shard& s : shards_) {
            std::lock_guard<std::mutex> lock(s.mu);
            for (auto it = s.map.begin(); it != s.map.end();)
                it = it->second.used < before ? s.map.erase(it) : std::next(it);
            left += s.map.size();
        }
        return left;
    }

private:
    struct Shard {
        std::mutex mu;
        std::unordered_map<uintptr_t, Entry> map;
    };
    Shard& shard(uintptr_t key) { return shards_[(key >> 4) * 0x9E3779B97F4A7C15ull >> 58]; }
    Shard shards_[64];
};

// A list's parts in order, hashed: a part replaced behind an unchanged count shows when the ring goes back.
inline uint64_t list_sum(const uintptr_t* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// A narrowed ring found changed when it went back: the game may hold its list's storage, or have freed it (a resize):
// the storage is never freed by us (leaked on purpose) and the entry is rebuilt at its next use.
inline void abandon(Entry& e)
{
    (void)new std::vector<uintptr_t>(std::move(e.list));
    e.list = std::vector<uintptr_t>();
    e.seen.clear(), e.kept.clear();
    e.valid = false;
}

// The rings narrowed for one call. Each ring is pointed at its list {data, capacity, head 0, count}: the same parts the
// walk keeps, in ring order, with kSpare free slots past them (a push during the call, which the audited code never
// makes, lands there instead of in the game's resize, which would free the list with the game's allocator).
class Narrowing {
public:
    static constexpr int kMax = 64;

    // Points the ring at e's list (e: this pass's entry for it). false: left as it is (nothing to drop, or no room).
    bool add(uintptr_t field, Entry& e, Stats& st)
    {
        if (n_ == kMax || e.list.size() == e.seen.size()) return false;
        Item& it = items_[n_];
        it.field = field, it.e = &e;
        it.set.data = reinterpret_cast<uintptr_t>(e.list.data());
        it.set.count = static_cast<uint32_t>(e.list.size());
        it.set.cap = static_cast<uint32_t>(e.list.capacity() < 0xffffffffu ? e.list.capacity() : 0xffffffffu);
        it.set.head = 0;
        if (!it.set.data || it.set.cap < it.set.count + kSpare) return false; // rebuild() reserves the room
        it.saved = read_ring(field);
        it.sum = list_sum(e.list.data(), e.list.size());
        write_ring(field, it.set);
        n_++;
        st.narrowed++;
        return true;
    }

    // Every ring back as it was before add(). Returns how many weren't as add() left them (something wrote the ring
    // during the call: a push, a removal, a resize, a part replaced): those go back too, their lists abandoned.
    int restore()
    {
        int changed = 0;
        while (n_) {
            Item& it = items_[--n_];
            const Ring now = read_ring(it.field);
            const bool same = now.data == it.set.data && now.cap == it.set.cap && now.head == it.set.head && now.count == it.set.count &&
                              list_sum(it.e->list.data(), it.e->list.size()) == it.sum;
            write_ring(it.field, it.saved);
            if (!same) {
                changed++;
                abandon(*it.e);
            }
        }
        return changed;
    }

    int size() const { return n_; }

private:
    struct Item {
        uintptr_t field;
        Entry* e;
        Ring saved, set;
        uint64_t sum;
    };
    Item items_[kMax];
    int n_ = 0;
};

// Self-check / check mode: every part a list leaves out would still do nothing in the walk now. idle(part) = its call
// and its flag test do nothing (the caller reads the part). Returns the number that would do something.
template <class Idle> size_t dropped_busy(const Entry& e, Idle&& idle)
{
    size_t busy = 0;
    for (size_t i = 0; i < e.seen.size(); i++)
        if (!e.kept[i] && !idle(e.seen[i])) busy++;
    return busy;
}

// --- one fed vehicle's call -------------------------------------------------------------------------------------------
struct Plan {
    bool narrow = false; // narrow the rings for the game's call
    bool check = false;  // check every part the lists leave out before the call (a busy one: nothing narrowed)
    bool after = false;  // ... and again after the game's call (check mode)
};
struct Outcome {
    uint64_t busy_before = 0, busy_after = 0; // left-out parts found with work before / after the game's call
    int narrowed = 0;                         // rings narrowed for the game's call
    int changed = 0;                          // rings found changed when they went back (Narrowing::restore)
    bool faulted = false;                     // reading the bodies faulted: nothing narrowed for the call
    bool aborted = false;                     // a left-out part had work: nothing narrowed for the call
};

template <class Env> Outcome vehicle_call(Env& env, Cache& cache, uint64_t pass, const Plan& plan, Stats& st)
{
    Outcome o;
    Narrowing nw;
    Entry* chk[Narrowing::kMax];
    int nc = 0;
    const auto keep = [&](uintptr_t p) { return env.keep(p); };
    const auto idle = [&](uintptr_t p) { return env.idle(p); };
    o.faulted = !env.guarded([&] {
        env.rings([&](uintptr_t field) {
            Entry* e = cache.entry(field, pass, keep, st);
            if (!e) return;
            if (plan.check) {
                o.busy_before += dropped_busy(*e, idle);
                if (nc < Narrowing::kMax) chk[nc++] = e;
            }
            if (plan.narrow && !o.busy_before) nw.add(field, *e, st);
        });
    });
    if (o.faulted || (plan.narrow && o.busy_before)) {
        o.aborted = !o.faulted;
        o.changed += nw.restore();
    }
    o.narrowed = nw.size();
    env.finally([&] { env.call(); }, [&] { o.changed += nw.restore(); });
    if (plan.after && !o.faulted && nc) {
        uint64_t after = 0;
        if (env.guarded([&] {
                for (int k = 0; k < nc; k++) after += dropped_busy(*chk[k], idle);
            }))
            o.busy_after = after;
    }
    return o;
}

} // namespace far_body
