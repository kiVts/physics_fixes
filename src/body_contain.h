#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace body_contain {

struct Body {
    const void* p;
    uint32_t id;
    double point[3];
    double centre[3]; // b's sphere centre, as test() computes it
    double reach;     // 2 * b's radius, plus a margin
};

constexpr double kCell = 8.0;  // m
constexpr int kMaxSpan = 4;    // cells per axis; bigger spheres go on the list every query checks

inline int64_t cell_of(double v) { return static_cast<int64_t>(std::floor(v / kCell)); }
inline uint64_t cell_key(int64_t x, int64_t y, int64_t z)
{
    return (static_cast<uint64_t>(x & 0x1fffff) << 42) | (static_cast<uint64_t>(y & 0x1fffff) << 21) | static_cast<uint64_t>(z & 0x1fffff);
}

struct Grid {
    std::unordered_map<uint64_t, std::vector<uint32_t>> cells; // body indices, ascending
    std::vector<uint32_t> big;                                  // ascending
    std::vector<uint32_t> scratch;

    void build(const std::vector<Body>& bodies)
    {
        cells.clear(); // keeps its buckets; cells bodies left would otherwise pile up (and be walked) for the session
        big.clear();
        for (uint32_t i = 0; i < bodies.size(); i++) {
            const Body& b = bodies[i];
            if (!(b.reach >= 0) || !std::isfinite(b.reach) || !std::isfinite(b.centre[0]) || !std::isfinite(b.centre[1]) ||
                !std::isfinite(b.centre[2])) {
                big.push_back(i); // can't place it: always a candidate
                continue;
            }
            int64_t lo[3], hi[3];
            bool too_big = false;
            for (int k = 0; k < 3; k++) {
                lo[k] = cell_of(b.centre[k] - b.reach);
                hi[k] = cell_of(b.centre[k] + b.reach);
                if (hi[k] - lo[k] + 1 > kMaxSpan) too_big = true;
            }
            if (too_big) {
                big.push_back(i);
                continue;
            }
            for (int64_t x = lo[0]; x <= hi[0]; x++)
                for (int64_t y = lo[1]; y <= hi[1]; y++)
                    for (int64_t z = lo[2]; z <= hi[2]; z++) cells[cell_key(x, y, z)].push_back(i);
        }
    }

    // Candidates for a point, ascending (= list order).
    const std::vector<uint32_t>& query(const double p[3])
    {
        scratch.clear();
        const std::vector<uint32_t>* c = nullptr;
        if (std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2])) {
            auto it = cells.find(cell_key(cell_of(p[0]), cell_of(p[1]), cell_of(p[2])));
            if (it != cells.end()) c = &it->second;
        } else {
            // a point the grid can't place: every body is a candidate (as in the full walk)
            return scratch;
        }
        if (!c || c->empty()) {
            scratch = big;
            return scratch;
        }
        scratch.resize(c->size() + big.size());
        std::merge(c->begin(), c->end(), big.begin(), big.end(), scratch.begin());
        return scratch;
    }
};

// One pass. test(b, a, &value, &cell) -> hit; take(a, b, value, cell) records a hit (the last call per a is its
// result); clear(a) runs first for every a. Returns the number of test() calls.
template <typename Test, typename Take, typename Clear>
uint64_t run(const std::vector<Body>& bodies, Grid& grid, Test&& test, Take&& take, Clear&& clear)
{
    grid.build(bodies);
    uint64_t tests = 0;
    const uint32_t n = static_cast<uint32_t>(bodies.size());
    for (uint32_t ai = 0; ai < n; ai++) {
        const Body& a = bodies[ai];
        clear(ai);
        uint32_t best = 0xffffffffu;
        const bool placeable = std::isfinite(a.point[0]) && std::isfinite(a.point[1]) && std::isfinite(a.point[2]);
        auto try_b = [&](uint32_t bi) {
            if (bi == ai) return;
            const Body& b = bodies[bi];
            if (b.id <= a.id || b.id >= best) return;
            float value = 0;
            uint32_t cell = 0;
            tests++;
            if (test(bi, ai, &value, &cell)) {
                take(ai, bi, value, cell);
                best = b.id;
            }
        };
        if (!placeable) {
            for (uint32_t bi = 0; bi < n; bi++) try_b(bi);
            continue;
        }
        for (uint32_t bi : grid.query(a.point)) try_b(bi);
    }
    return tests;
}

struct Fields {
    size_t id = 0x400, rigid = 0x718, shape = 0x738, ring = 0xf80, res = 0x14b8;
};

// The one place in [b, e) where pat (0x100: any byte) matches, or nullptr; its 4-byte wildcard runs in order into out.
template <size_t N> const uint8_t* find_fields(const uint8_t* b, const uint8_t* e, const uint16_t (&pat)[N], uint32_t* out)
{
    const uint8_t* hit = nullptr;
    for (const uint8_t* q = b; q + N <= e; q++) {
        size_t i = 0;
        while (i < N && (pat[i] == 0x100 || q[i] == pat[i])) i++;
        if (i < N) continue;
        if (hit) return nullptr;
        hit = q;
    }
    if (!hit) return nullptr;
    for (size_t i = 0, k = 0; i < N; i++)
        if (pat[i] == 0x100 && (i == 0 || pat[i - 1] != 0x100)) memcpy(&out[k++], hit + i, 4);
    return hit;
}

// The body fields the game's loop in [b, e) (its run site up to the loop's end) reads and writes, each one seen in every
// place the loop uses it. False: not the known loop.
inline bool read_fields(const uint8_t* b, const uint8_t* e, Fields& f)
{
    constexpr uint16_t W = 0x100;
    const uint16_t clear[] = {0x48, 0xC7, 0x86, W, W, W, W, 0, 0, 0, 0};    // mov qword [rsi+RES], 0
    const uint16_t ids[] = {0x8B, 0x87, W, W, W, W, 0x3B, 0x86, W, W, W, W}; // mov eax,[rdi+ID]; cmp eax,[rsi+ID]
    const uint16_t test[] = {0x48, 0x8D, 0x8F, W, W, W, W, 0x48, 0x8B, 0x96, W, W, W, W, 0x48, 0x83, 0xC2, 0x78};
    const uint16_t cell[] = {0x8B, 0x87, W, W, W, W, 0x03, 0x45, 0x84, 0x33, 0xD2, 0xF7, 0xB7, W, W, W, W, 0x48, 0x8B, 0x87,
                             W, W, W, W, 0x48, 0x8B, 0x0C, 0xD0, 0x48, 0x89, 0x8E, W, W, W, W};
    const uint16_t value[] = {0xF3, 0x0F, 0x11, 0x86, W, W, W, W};                         // movss [rsi+RES+8], xmm0
    const uint16_t rigid2[] = {0x48, 0x8B, 0x8F, W, W, W, W, 0x48, 0x8B, 0x86, W, W, W, W}; // both bodies' rigids
    const uint16_t vel[] = {0xF3, 0x0F, 0x11, 0xBE, W, W, W, W, 0xF3, 0x0F, 0x11, 0xB6, W, W, W, W,
                            0xF3, 0x0F, 0x11, 0xA6, W, W, W, W}; // the velocity at RES+0xc..
    const uint16_t best[] = {0x44, 0x8B, 0xA7, W, W, W, W}; // best = b's id
    uint32_t c[1], i[2], t[2], l[4], v[1], r[2], w[3], s[1];
    if (!find_fields(b, e, clear, c) || !find_fields(b, e, ids, i) || !find_fields(b, e, test, t) || !find_fields(b, e, cell, l) ||
        !find_fields(b, e, value, v) || !find_fields(b, e, rigid2, r) || !find_fields(b, e, vel, w) || !find_fields(b, e, best, s))
        return false;
    const uint32_t res = c[0];
    // the shape is named once (the lea): it sits 0x20 after the rigid pointer on every build checked, so a shape that moved on
    // its own is refused rather than guessed
    if (i[0] != i[1] || s[0] != i[0] || r[0] != t[1] || r[1] != t[1] || t[0] != t[1] + 0x20 || l[0] != l[2] + 0xc || l[1] != l[2] + 8 || l[3] != res ||
        v[0] != res + 8 || w[0] != res + 0xc || w[1] != res + 0x10 || w[2] != res + 0x14)
        return false;
    for (uint32_t x : {res, i[0], t[0], t[1], l[2]})
        if (x < 0x100 || x > 0x4000) return false;
    f.res = res, f.id = i[0], f.shape = t[0], f.rigid = t[1], f.ring = l[2];
    return true;
}

} // namespace body_contain
