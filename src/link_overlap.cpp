#include "game.h"
#include "hooks.h"
#include "log.h"
#include "patch_stub.h"
#include "resolve.h"
#include "sdk.h"
#include "standalone_fast_spawn.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace split_links {
uint32_t root_offset(const uint8_t* lookup);
}

namespace link_overlap {

using Lookup = uintptr_t(__fastcall*)(const void* body, const int32_t* voxel);
int g_mode = 1;
uint32_t g_root = 0;
uint32_t g_trans = 0; // the body's translation (x, y, z floats), read from the block (read_layout)
LARGE_INTEGER g_freq{};
// Continuations (set by patch()).
const uint8_t* g_native_to = nullptr; // the replaced addss, then the game's loop over X
const uint8_t* g_none_to = nullptr;   // no body touches the component: the loop's "none found" exit
const uint8_t* g_skip_to = nullptr;   // next X
const uint8_t* g_cont_to = nullptr;   // the game's check of this X
const uint8_t* g_hit_to = nullptr;    // verify: the replaced 8 bytes, then the overlap path

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kMargin = 2.0, kFar = 1e6;

struct Box {
    double lo[3], hi[3];
};

struct Pass {
    uint64_t gen = 0;
    bool off = false, logged = false;
    const uint8_t* owner = nullptr;
    std::vector<const uint8_t*> bodies;
    std::vector<Box> boxes;
    std::vector<uint8_t> candidate; // per body index, for the current component
    bool distant = false;           // current component: no skipping
    // verify
    const uint8_t* claim_body = nullptr;
    bool claim_skip = false, claim_none = false;
    // stats
    uint64_t comps = 0, comps_none = 0, pairs = 0, pairs_game = 0, hits = 0, mismatches = 0;
    LONGLONG ticks = 0, build_ticks = 0;
};
thread_local uint64_t t_gen = 0;
thread_local Pass t_pass;

LONGLONG now()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}
double ms(LONGLONG t) { return double(t) * 1000.0 / double(g_freq.QuadPart); }

struct Ring {
    const uint8_t* at;
    const uint8_t* data() const { return *reinterpret_cast<const uint8_t* const*>(at); }
    uint32_t cap() const { return *reinterpret_cast<const uint32_t*>(at + 8); }
    uint32_t head() const { return *reinterpret_cast<const uint32_t*>(at + 0xc); }
    uint32_t count() const { return *reinterpret_cast<const uint32_t*>(at + 0x10); }
    const uint8_t* slot(uint32_t i, size_t size) const { return data() + size_t(uint32_t(head() + i) % cap()) * size; }
};

// Leaves (voxels whose entry is set) of an octree: min / max of each coordinate (0..511 = -256..255).
void extent(const uintptr_t* slots, uint32_t depth, uint32_t px, uint32_t py, uint32_t pz, uint32_t lo[3], uint32_t hi[3])
{
    for (uint32_t k = 0; k < 8; ++k) {
        const auto* child = reinterpret_cast<const uintptr_t*>(slots[k]);
        if (!child) continue;
        const uint32_t c[3] = {px << 1 | (k & 1), py << 1 | (k >> 1 & 1), pz << 1 | (k >> 2 & 1)};
        if (depth == 8) {
            if (!child[0]) continue;
            for (int a = 0; a < 3; ++a) lo[a] = std::min(lo[a], c[a]), hi[a] = std::max(hi[a], c[a]);
        } else {
            extent(child, depth + 1, c[0], c[1], c[2], lo, hi);
        }
    }
}

bool build(Pass& s, const uint8_t* owner)
{
    const LONGLONG start = now();
    s.owner = owner;
    const Ring r{owner};
    const uint32_t n = r.count();
    if (!n || !r.cap()) return false;
    s.bodies.resize(n);
    s.boxes.resize(n);
    s.candidate.assign(n, 1);
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t* body = *reinterpret_cast<const uint8_t* const*>(r.slot(i, 8));
        if (!body) return false;
        s.bodies[i] = body;
        uint32_t lo[3] = {512, 512, 512}, hi[3] = {0, 0, 0};
        extent(reinterpret_cast<const uintptr_t*>(body + g_root), 0, 0, 0, 0, lo, hi);
        Box& b = s.boxes[i];
        if (lo[0] > hi[0]) { // no voxels: nothing to hit
            for (int a = 0; a < 3; ++a) b.lo[a] = kInf, b.hi[a] = -kInf;
            continue;
        }
        const float* t = reinterpret_cast<const float*>(body + g_trans);
        for (int a = 0; a < 3; ++a) {
            if (!(std::fabs(t[a]) < kFar)) { // far or NaN: always the game's check
                b.lo[a] = -kInf, b.hi[a] = kInf;
                continue;
            }
            b.lo[a] = lo[a] == 0 ? -kInf : 4.0 * double(t[a]) + (double(lo[a]) - 256.0);
            b.hi[a] = hi[a] == 511 ? kInf : 4.0 * double(t[a]) + (double(hi[a]) - 256.0);
        }
    }
    s.build_ticks += now() - start;
    return true;
}

void finish(Pass& s)
{
    if (s.logged || !s.owner) return;
    s.logged = true;
    if (s.bodies.size() < 64 && !s.mismatches) return; // a heavy spawn loads dozens of small vehicles: no line each
    swlog("editor overlap check%s: %zu bodies, %llu multi-voxel components: %llu with no other body near (loop skipped), "
          "%llu of %llu body pairs left to the game's check, %llu overlaps%s; %.1f ms of ours (boxes %.1f)%s",
          g_mode == 2 ? " (verify)" : "", s.bodies.size(), static_cast<unsigned long long>(s.comps),
          static_cast<unsigned long long>(s.comps_none), static_cast<unsigned long long>(s.pairs_game),
          static_cast<unsigned long long>(s.pairs), static_cast<unsigned long long>(s.hits),
          g_mode == 2 ? (s.mismatches ? ", MISMATCHES (an overlap the boxes would have skipped)" : ", 0 mismatches") : "",
          ms(s.ticks), ms(s.build_ticks), s.off ? "; switched off for this pass (bodies not as expected)" : "");
}

// Before the loop over X for component comp of body. xyz: world x before b's translation, world y, world z.
extern "C" const uint8_t* __cdecl link_overlap_begin(const uint8_t* owner, const uint8_t* comp, const uint8_t* body,
                                                      const float* xyz)
{
    Pass& s = t_pass;
    if (s.gen != t_gen || !t_gen) {
        finish(s);
        s = Pass{};
        s.gen = t_gen;
        if (!t_gen) s.off = true;
        else {
            try {
                s.off = !build(s, owner);
            } catch (...) {
                s.off = true;
            }
        }
    }
    if (s.off) return g_native_to;
    if (owner != s.owner) {
        s.off = true;
        return g_native_to;
    }
    const LONGLONG start = now();
    const float w[3] = {xyz[0] + *reinterpret_cast<const float*>(body + g_trans), xyz[1], xyz[2]};
    // The definition's voxels turned by the component's rotation (as the game: 32-bit products and sums).
    const uint8_t* def = *reinterpret_cast<const uint8_t* const*>(comp + 0x58);
    const Ring vox{def + 0xa8};
    const uint32_t nv = vox.count();
    const int32_t* m = reinterpret_cast<const int32_t*>(comp + 0x30);
    int64_t omin[3] = {INT64_MAX, INT64_MAX, INT64_MAX}, omax[3] = {INT64_MIN, INT64_MIN, INT64_MIN};
    for (uint32_t k = 0; k < nv && vox.cap(); ++k) {
        const int32_t* v = reinterpret_cast<const int32_t*>(vox.slot(k, 0x3c));
        const uint32_t vx = uint32_t(v[0]), vy = uint32_t(v[1]), vz = uint32_t(v[2]);
        const int32_t o[3] = {
            int32_t(vx * uint32_t(m[0]) + vy * uint32_t(m[3]) + vz * uint32_t(m[6])),
            int32_t(vx * uint32_t(m[1]) + vy * uint32_t(m[4]) + vz * uint32_t(m[7])),
            int32_t(vx * uint32_t(m[2]) + vy * uint32_t(m[5]) + vz * uint32_t(m[8])),
        };
        for (int a = 0; a < 3; ++a) omin[a] = std::min<int64_t>(omin[a], o[a]), omax[a] = std::max<int64_t>(omax[a], o[a]);
    }
    s.comps++;
    s.distant = !nv || !(std::fabs(w[0]) < kFar && std::fabs(w[1]) < kFar && std::fabs(w[2]) < kFar);
    double qlo[3], qhi[3];
    for (int a = 0; a < 3 && !s.distant; ++a) {
        qlo[a] = 4.0 * double(w[a]) + double(omin[a]) - kMargin;
        qhi[a] = 4.0 * double(w[a]) + double(omax[a]) + kMargin;
    }
    bool any = false;
    const size_t n = s.bodies.size();
    for (size_t i = 0; i < n; ++i) {
        bool c = s.bodies[i] != body;
        if (c && !s.distant) {
            const Box& b = s.boxes[i];
            c = b.lo[0] <= qhi[0] && b.hi[0] >= qlo[0] && b.lo[1] <= qhi[1] && b.hi[1] >= qlo[1] && b.lo[2] <= qhi[2] &&
                b.hi[2] >= qlo[2];
        }
        s.candidate[i] = c;
        any = any || c;
    }
    s.pairs += n ? n - 1 : 0;
    s.claim_none = !any;
    s.ticks += now() - start;
    if (!any) {
        s.comps_none++;
        if (g_mode != 2) return g_none_to;
    }
    return g_native_to;
}

// The game's loop is at body X (ring index i) for the current component.
extern "C" const uint8_t* __cdecl link_overlap_body(const uint8_t* x, const uint8_t* body, uint32_t i)
{
    if (x == body) return g_skip_to;
    Pass& s = t_pass;
    if (s.off || s.gen != t_gen || i >= s.bodies.size() || s.bodies[i] != x) return g_cont_to;
    const bool skip = !s.candidate[i];
    if (g_mode == 2) {
        s.claim_body = x;
        s.claim_skip = skip || s.claim_none;
        s.pairs_game++;
        return g_cont_to;
    }
    if (skip) return g_skip_to;
    s.pairs_game++;
    return g_cont_to;
}

// Verify mode: the game found an overlap with X.
extern "C" const uint8_t* __cdecl link_overlap_hit(const uint8_t* x, const uint8_t* comp)
{
    Pass& s = t_pass;
    s.hits++;
    if (!s.off && s.gen == t_gen && s.claim_body == x && s.claim_skip && s.mismatches++ < 8)
        swlog("editor overlap check (verify): MISMATCH: component %p overlaps body %p, which the boxes would have skipped",
              comp, x);
    return g_hit_to;
}

// The pass's entry: new boxes per call.
using Link_t = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t);
Link_t g_link = nullptr;
uint64_t __fastcall link_detour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    const uint64_t mine = ++t_gen;
    const uint64_t r = g_link(a1, a2, a3, a4);
    if (t_pass.gen == mine) {
        finish(t_pass);
        t_pass = Pass{};
    }
    return r;
}

constexpr const char* kBlock =
    "4C 8B 73 58 41 83 BE B8 00 00 00 02 0F 82 ?? ?? ?? ?? 0F 57 DB F3 0F 2A 5B 20 0F 57 D2 F3 0F 2A 53 1C F3 41 0F 59 "
    "DE F3 41 0F 59 D6 F3 41 0F 5C DF F3 41 0F 5C D7 45 0F 57 C0 F3 44 0F 2A 43 18 F3 45 0F 59 C6 F3 45 0F 5C C7 44 0F "
    "28 CA F3 45 0F 59 88 ?? ?? 00 00 41 0F 28 C0 F3 41 0F 59 80 ?? ?? 00 00 F3 44 0F 58 C8 0F 28 CB F3 41 0F 59 88 ?? "
    "?? 00 00 F3 44 0F 58 C9 F3 45 0F 58 88 ?? ?? 00 00 44 0F 28 D2 F3 45 0F 59 90 ?? ?? 00 00 41 0F 28 C0 F3 41 0F 59 "
    "80 ?? ?? 00 00 F3 44 0F 58 D0 0F 28 CB F3 41 0F 59 88 ?? ?? 00 00 F3 44 0F 58 D1 F3 45 0F 58 90 ?? ?? 00 00 F3 45 "
    "0F 59 80 ?? ?? 00 00 F3 41 0F 59 90 ?? ?? 00 00 F3 44 0F 58 C2 F3 41 0F 59 98 ?? ?? 00 00 F3 44 0F 58 C3 F3 45 0F "
    "58 80 ?? ?? 00 00 45 33 ED 44 3B 6E 10 0F 84 ?? ?? ?? ?? 8B 46 0C 41 03 C5 33 D2 F7 76 08 48 8B 06 4C 8B 3C D0 4D "
    "3B F8 0F 84 ?? ?? ?? ?? 41 0F 28 C9 F3 41 0F 5C 8F ?? ?? 00 00 41 0F 28 C2 F3 41 0F 5C 87 ?? ?? 00 00 0F 57 FF F3 "
    "0F 5A F9 0F 57 F6 F3 0F 5A F0 41 0F 28 C0 F3 41 0F 5C 87 ?? ?? 00 00 F3 0F 5A C0 F2 41 0F 59 C3 F2 41 0F 58 C4 E8 "
    "?? ?? ?? ?? F2 41 0F 59 C5 F2 41 0F 59 C3 F2 41 0F 58 C4 E8 ?? ?? ?? ?? F2 0F 2C C0 89 44 24 30 F2 41 0F 59 F3 F2 "
    "41 0F 58 F4 0F 28 C6 E8 ?? ?? ?? ?? F2 41 0F 59 C5 F2 41 0F 59 C3 F2 41 0F 58 C4 E8 ?? ?? ?? ?? F2 0F 2C C0 89 44 "
    "24 2C F2 41 0F 59 FB F2 41 0F 58 FC 0F 28 C7 E8 ?? ?? ?? ?? F2 41 0F 59 C5 F2 41 0F 59 C3 F2 41 0F 58 C4 E8 ?? ?? "
    "?? ?? F2 44 0F 2C D8 44 89 5C 24 34 33 FF 45 8B A6 B8 00 00 00 41 3B FC 0F 84 ?? ?? ?? ?? 41 8B 86 B4 00 00 00 03 "
    "C7 33 D2 41 F7 B6 B0 00 00 00 8B C2 48 6B C8 3C 49 03 8E A8 00 00 00 44 8B 51 08 44 8B 41 04 44 8B 09 41 8B D1 0F "
    "AF 53 38 41 8B C0 0F AF 43 44 03 D0 41 8B C2 0F AF 43 50 03 D0 41 8B C9 0F AF 4B 34 41 8B C0 0F AF 43 40 03 C8 41 "
    "8B C2 0F AF 43 4C 03 C8 41 03 D3 8B 44 24 2C 03 C1 44 0F AF 43 3C 44 0F AF 53 48 44 03 54 24 30 44 0F AF 4B 30 45 "
    "03 D0 45 03 CA 44 89 4C 24 50 89 44 24 54 89 54 24 58 48 8D 54 24 50 49 8B CF E8 ?? ?? ?? ?? 48 85 C0 74 06 48 83 "
    "38 00 75 19 FF C7 44 8B 5C 24 34 E9 ?? ?? ?? ?? 4C 8B 44 24 40 41 FF C5 E9 ?? ?? ?? ?? 48 8D 45 B8 48 89 45 B0 48 "
    "8D 55 B8 49 8B CE E8 ?? ?? ?? ?? 90 41 B8 01 00 00 00 48 8B D0 48 8B 4C 24 78 E8 ?? ?? ?? ?? 40 32 FF 48 8B D3 48 "
    "8B 4C 24 40 E8 ?? ?? ?? ?? 4C 8B 44 24 40 EB 05 0F B6 7C 24 24 8B 4C 24 20 8D";
constexpr size_t kBlockSize = 0x2ec, kBlockInPass = 0x168, kPassSize = 0x89c;
constexpr size_t kP1 = 0xe1, kP1Size = 9;
constexpr size_t kLoopX = 0xea;
constexpr size_t kP2 = 0x109, kP2Size = 9;
constexpr size_t kCheck = 0x112;           // the game's check of X
constexpr size_t kNext = 0x29b;            // next X
constexpr size_t kNone = 0x2e2;            // none found
constexpr size_t kP3 = 0x2a3, kP3Size = 8;
constexpr size_t kCallLookup = 0x27a, kCallFloor = 0x155;
constexpr struct { size_t at, len, to; } kBranches[] = {
    {0xc, 6, 0x2e7}, {0xf1, 6, kNone}, {0x10c, 6, kNext}, {0x1e0, 6, 0x296}, {0x291, 5, 0x1dd}, {0x29e, 5, 0xed},
};

const uint8_t* find_block(const uint8_t* lo, const uint8_t* hi)
{
    static const std::vector<int> pat = patch_stub::parse(kBlock);
    return patch_stub::find_unique(lo, hi, pat);
}
bool check_block(const uint8_t* block)
{
    for (const auto& b : kBranches)
        if (patch_stub::rel_target(block + b.at, b.len) != block + b.to) return false;
    return true;
}

constexpr struct { size_t at; uint32_t original; } kBodyDisp[] = {
    {0x53, 0x2e0}, {0x60, 0x2d0}, {0x71, 0x2f0}, {0x7f, 0x300}, {0x8c, 0x2dc}, {0x99, 0x2cc}, {0xaa, 0x2ec},
    {0xb8, 0x2fc}, {0xc1, 0x2c8}, {0xca, 0x2d8}, {0xd8, 0x2e8}, {0xe6, 0x2f8}, {0x11b, 0x300}, {0x128, 0x2fc},
    {0x143, 0x2f8},
};
constexpr uint32_t kTransOriginal = 0x2f8;
uint32_t disp_at(const uint8_t* block, size_t at)
{
    uint32_t d;
    memcpy(&d, block + at, 4);
    return d;
}
bool read_layout(const uint8_t* block)
{
    const uint32_t trans = disp_at(block, kP1 + 5);
    if (trans < 0x100 || trans >= 0x1000 || (trans & 3)) return false;
    for (const auto& d : kBodyDisp)
        if (disp_at(block, d.at) != d.original - kTransOriginal + trans) return false;
    g_trans = trans;
    return true;
}

bool patch(uint8_t* block, uint8_t* mem, bool verify)
{
    if (!g_trans) return false;
    patch_stub::Emit e{mem};
    patch_stub::stub(e,
                     "F3 44 0F 11 84 24 80 00 00 00 F3 44 0F 11 94 24 84 00 00 00 F3 44 0F 11 8C 24 88 00 00 00 "
                     "4C 8D 8C 24 80 00 00 00 48 89 F1 48 89 DA",
                     reinterpret_cast<const void*>(&link_overlap_begin));
    const size_t s1 = e.n;
    e.align();
    const size_t a2 = e.n;
    patch_stub::stub(e, "4C 89 F9 4C 89 C2 45 89 E8", reinterpret_cast<const void*>(&link_overlap_body));
    const size_t s2 = e.n;
    size_t a3 = 0, s3 = 0;
    if (verify) {
        e.align();
        a3 = e.n;
        patch_stub::stub(e, "4C 89 F9 48 89 DA", reinterpret_cast<const void*>(&link_overlap_hit));
        s3 = e.n;
    }
    e.align();
    g_native_to = mem + e.n;
    e.hex("F3 45 0F 58 80");
    std::memcpy(mem + e.n, &g_trans, 4);
    e.n += 4;
    e.hex("E9");
    e.rel32(block + kLoopX);
    if (verify) {
        e.align();
        g_hit_to = mem + e.n;
        e.hex("48 8D 45 B8 48 89 45 B0 E9");
        e.rel32(block + kP3 + kP3Size);
    }
    g_none_to = block + kNone;
    g_skip_to = block + kNext;
    g_cont_to = block + kCheck;
    if (!e.range) return false;
    const bool ok = verify ? patch_stub::finish(mem, e.n, {{0, s1}, {a2, s2}, {a3, s3}})
                           : patch_stub::finish(mem, e.n, {{0, s1}, {a2, s2}});
    if (!ok) return false;
    if (verify && !patch_stub::write_call(block + kP3, kP3Size, mem + a3)) return false;
    return patch_stub::write_call(block + kP2, kP2Size, mem + a2) && patch_stub::write_call(block + kP1, kP1Size, mem);
}

bool install()
{
    if (standalone_fast_spawn("editor overlap check")) return true;
    g_mode = static_cast<int>(GetPrivateProfileIntW(L"load", L"link_overlap", 1, settings_ini()));
    if (g_mode <= 0) {
        swlog("editor overlap check: off in settings.ini");
        return true;
    }
    if (g_mode > 2) g_mode = 1;
    QueryPerformanceFrequency(&g_freq);
    const uintptr_t hit = native_find_pattern(kBlock);
    uintptr_t pass = 0, pass_end = 0;
    auto* block = reinterpret_cast<uint8_t*>(hit);
    if (!hit || !native_function_bounds(hit, &pass, &pass_end) || hit - pass != kBlockInPass ||
        pass_end - pass != kPassSize || !check_block(block)) {
        swlog("editor overlap check: the link pass's overlap block wasn't found as expected (game update?), left as it is");
        return true;
    }
    if (!read_layout(block)) {
        swlog("editor overlap check: the bodies' matrix in the link pass isn't laid out as expected (game update?), left "
              "as it is");
        return true;
    }
    const uint8_t* lookup = patch_stub::rel_target(block + kCallLookup, 5);
    uintptr_t lb = 0, le = 0;
    if (!native_function_bounds(reinterpret_cast<uintptr_t>(lookup), &lb, &le) ||
        lb != reinterpret_cast<uintptr_t>(lookup) || !(g_root = split_links::root_offset(lookup))) {
        swlog("editor overlap check: the voxel lookup it calls differs, left as it is");
        return true;
    }
    uint8_t* mem = patch_stub::alloc_near(reinterpret_cast<uintptr_t>(block), 0x1000);
    if (!mem) {
        swlog("editor overlap check: no memory near the game's code, left as it is");
        return true;
    }
    if (!hook_address(pass, reinterpret_cast<void*>(&link_detour), reinterpret_cast<void**>(&g_link))) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return false;
    }
    if (!patch(block, mem, g_mode == 2)) {
        swlog("editor overlap check: couldn't write the calls into the link pass, left as it is");
        return true;
    }
    swlog("editor overlap check: %s (components checked only against bodies whose voxels they can reach; game+%#llx, "
          "body translation +%#x, octree +%#x)",
          g_mode == 2 ? "VERIFY mode, every pair still checked and the skips compared" : "on",
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(block) - game_base()), g_trans, g_root);
    return true;
}

HookRegistrar reg{{"editor overlap check", /*needs_known_build=*/false, &install}};

} // namespace link_overlap
