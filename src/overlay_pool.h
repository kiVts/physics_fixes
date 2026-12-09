#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace overlay_pool {

struct Ring {
    void* data;
    uint32_t cap, first, count;
    uint32_t pad;
};
static_assert(sizeof(Ring) == 0x18, "ring size");
static_assert(offsetof(Ring, cap) == 8 && offsetof(Ring, first) == 0xc && offsetof(Ring, count) == 0x10, "ring fields");

constexpr int kRingSlots = 6;  // per chunk: vertex rings 0-2, index rings 3-5
constexpr int kChunkClass = 6; // the scratch's own ring of chunks
constexpr int kClasses = 7;
constexpr uint32_t kElem[kClasses] = {0x1c, 0x1c, 0x1c, 2, 2, 2, 0x90};

struct Chunk {
    Ring ring[kRingSlots];
};
static_assert(sizeof(Chunk) == 0x90, "chunk size");
static_assert(offsetof(Chunk, ring[3]) == 0x48 && offsetof(Chunk, ring[5]) == 0x78, "chunk rings");

inline Chunk* chunk_at(const Ring& r, uint32_t i)
{
    return reinterpret_cast<Chunk*>(static_cast<uint8_t*>(r.data) + size_t((r.first + i) % r.cap) * sizeof(Chunk));
}
inline bool is_empty(const Ring& r) { return !r.data && !r.cap && !r.first && !r.count; }
inline uint64_t bytes_of(int cls, uint32_t cap) { return uint64_t(cap) * kElem[cls]; }

// --- the pool (one per thread, plain data: zero-initialized thread_local) -----------------------------------------
struct Entry {
    void* data;
    uint32_t cap;
};

struct Counts {
    uint32_t lent = 0;  // buffers put into a new chunk (or the empty scratch) from the pool
    uint32_t kept = 0;  // buffers taken into the pool at a reset (the game would have freed them)
    uint32_t left = 0;  // buffers left for the game's reset to free (pool full)
    uint32_t fresh = 0; // buffers at a reset the pool hadn't lent: the game allocated them during this rebuild
};

struct Pool {
    static constexpr int kMax = 32;   // per class
    static constexpr int kLentMax = 64;
    Entry e[kClasses][kMax];
    int n[kClasses];
    uint64_t held; // bytes in e[][]
    void* lent[kLentMax]; // lent since the last reset of a non-empty scratch (statistics only)
    int nlent;
};

// The largest buffer of the class.
inline bool take(Pool& p, int cls, Entry& out)
{
    int best = -1;
    for (int i = 0; i < p.n[cls]; i++)
        if (best < 0 || p.e[cls][i].cap > p.e[cls][best].cap) best = i;
    if (best < 0) return false;
    out = p.e[cls][best];
    p.e[cls][best] = p.e[cls][--p.n[cls]];
    p.held -= bytes_of(cls, out.cap);
    return true;
}

// false: no room (class full or over the byte limit); the caller leaves the buffer to the game.
inline bool give(Pool& p, int cls, void* data, uint32_t cap, uint64_t limit)
{
    if (!data || !cap || p.n[cls] >= Pool::kMax || p.held + bytes_of(cls, cap) > limit) return false;
    p.e[cls][p.n[cls]++] = Entry{data, cap};
    p.held += bytes_of(cls, cap);
    return true;
}

// Up to `per_class` buffers of each class (the largest first) from one pool to another, as far as `to` takes them
// (overlay_pool_deposit / _withdraw: the shared depot the parallel cell builds lend from, overlay_cells.cpp).
inline void move(Pool& from, Pool& to, int per_class, uint64_t limit)
{
    for (int cls = 0; cls < kClasses; cls++)
        for (int k = 0; k < per_class; k++) {
            Entry e;
            if (!take(from, cls, e)) break;
            if (!give(to, cls, e.data, e.cap, limit)) {
                give(from, cls, e.data, e.cap, ~0ull); // back where it was (its slot was just freed)
                break;
            }
        }
}

inline void note_lent(Pool& p, void* data)
{
    if (p.nlent < Pool::kLentMax) p.lent[p.nlent++] = data;
}

inline bool was_lent(Pool& p, const void* data)
{
    for (int i = 0; i < p.nlent; i++)
        if (p.lent[i] == data) {
            p.lent[i] = p.lent[--p.nlent];
            return true;
        }
    return false;
}

inline void reclaim(Pool& p, Ring& scratch, uint64_t limit, Counts& c)
{
    if (scratch.count > scratch.cap || (scratch.cap && !scratch.data)) return; // not a state the game makes: as is
    const bool used = scratch.count || scratch.cap;
    bool all = true;
    for (uint32_t i = 0; i < scratch.count; i++) {
        Chunk* ch = chunk_at(scratch, i);
        for (int s = 0; s < kRingSlots; s++) {
            Ring& r = ch->ring[s];
            if (!r.cap) continue;
            if (!was_lent(p, r.data)) c.fresh++;
            if (give(p, s, r.data, r.cap, limit)) {
                r.data = nullptr;
                r.cap = 0;
                c.kept++;
            } else {
                all = false;
                c.left++;
            }
        }
    }
    if (scratch.cap) {
        if (!was_lent(p, scratch.data)) c.fresh++;
        if (all && give(p, kChunkClass, scratch.data, scratch.cap, limit)) {
            scratch.data = nullptr;
            scratch.cap = 0;
            scratch.first = 0;
            scratch.count = 0;
            c.kept++;
        } else c.left++;
    }
    if (used) p.nlent = 0;
}

inline bool prime(Pool& p, Ring& scratch, Counts& c)
{
    if (!is_empty(scratch)) return false;
    Entry e;
    if (!take(p, kChunkClass, e)) return false;
    scratch.data = e.data;
    scratch.cap = e.cap;
    scratch.first = 0;
    scratch.count = 0;
    note_lent(p, e.data);
    c.lent++;
    return true;
}

// After it: the new chunk (zeroed by the append) gets a pooled buffer in each ring, of that ring's own slot (so the
// element type matches), count 0, first 0, the buffer's own capacity.
inline void lend(Pool& p, Chunk& ch, Counts& c)
{
    for (int s = 0; s < kRingSlots; s++) {
        Ring& r = ch.ring[s];
        if (!is_empty(r)) continue;
        Entry e;
        if (!take(p, s, e)) continue;
        r.data = e.data;
        r.cap = e.cap;
        r.first = 0;
        r.count = 0;
        note_lent(p, e.data);
        c.lent++;
    }
}

// --- the game's code ----------------------------------------------------------------------------------------------
// Return addresses (site + 5) of the direct calls (E8 rel32) to `target` in code[0, len), code being at `at`. Returns
// how many there are (all of them, also past max).
inline int call_returns(const uint8_t* code, size_t len, uintptr_t at, uintptr_t target, uintptr_t* out, int max)
{
    int n = 0;
    for (size_t i = 0; i + 5 <= len; i++) {
        if (code[i] != 0xE8) continue;
        int32_t rel;
        memcpy(&rel, code + i + 1, 4);
        if (at + i + 5 + static_cast<intptr_t>(rel) != target) continue;
        if (n < max) out[n] = at + i + 5;
        n++;
    }
    return n;
}

inline uintptr_t call_target(const uint8_t* p, uintptr_t at, size_t off)
{
    int32_t rel;
    memcpy(&rel, p + off + 1, 4);
    return at + off + 5 + static_cast<intptr_t>(rel);
}

inline bool match(const uint8_t* p, const char* pattern, size_t len)
{
    const char* s = pattern;
    for (size_t i = 0; i < len; i++) {
        while (*s == ' ') s++;
        if (!s[0] || !s[1]) return false;
        if (s[0] != '?') {
            char hex[3] = {s[0], s[1], 0};
            if (static_cast<uint8_t>(strtoul(hex, nullptr, 16)) != p[i]) return false;
        }
        s += 2;
    }
    while (*s == ' ') s++;
    return *s == 0;
}

constexpr size_t kResetLen = 0x82;
constexpr const char* kResetPattern =
    "48 89 5c 24 10 48 89 74 24 18 57 48 83 ec 20 48 8b d9 33 f6 8b fe 39 71 10 76 2b 0f 1f 44 00 00 "
    "8b 43 0c 03 c7 33 d2 f7 73 08 48 8d 0c d2 48 c1 e1 04 48 03 0b 48 89 4c 24 30 e8 ?? ?? ?? ?? ff "
    "c7 3b 7b 10 72 da 83 7b 08 00 74 22 48 8b 0b e8 ?? ?? ?? ?? 48 89 33 48 89 73 08 89 73 10 48 8b "
    "5c 24 38 48 8b 74 24 40 48 83 c4 20 5f c3 48 89 73 0c 48 8b 5c 24 38 48 8b 74 24 40 48 83 c4 20 "
    "5f c3";
constexpr size_t kResetChunkCall = 0x3a, kResetFreeCall = 0x4f;

constexpr size_t kAppendLen = 0xa7;
constexpr const char* kAppendPattern =
    "40 53 48 83 ec 20 48 8b d9 8b 49 10 44 8b 43 08 41 3b c8 75 1d 43 8d 14 00 b8 20 00 00 00 3b d0 "
    "0f 42 d0 48 8b cb e8 ?? ?? ?? ?? 8b 4b 10 44 8b 43 08 ff c1 89 4b 10 8b 43 0c ff c8 03 c1 33 d2 "
    "41 f7 f0 48 8d 04 d2 48 c1 e0 04 48 03 03 48 89 44 24 30 48 89 44 24 38 33 c9 48 89 08 48 89 48 "
    "08 89 48 10 48 89 48 18 48 89 48 20 89 48 28 48 89 48 30 48 89 48 38 89 48 40 48 89 48 48 48 89 "
    "48 50 89 48 58 48 89 48 60 48 89 48 68 89 48 70 48 89 48 78 48 89 88 80 00 00 00 89 88 88 00 00 "
    "00 48 83 c4 20 5b c3";

constexpr size_t kChunkFreeLen = 0xd0;
constexpr const char* kChunkFreePattern =
    "48 89 5c 24 10 48 89 4c 24 08 57 48 83 ec 20 48 8b d9 33 ff 39 b9 80 00 00 00 74 13 48 8b 49 78 "
    "e8 ?? ?? ?? ?? 48 89 7b 78 89 bb 80 00 00 00 48 89 bb 84 00 00 00 83 7b 68 00 74 10 48 8b 4b 60 "
    "e8 ?? ?? ?? ?? 48 89 7b 60 89 7b 68 48 89 7b 6c 83 7b 50 00 74 10 48 8b 4b 48 e8 ?? ?? ?? ?? 48 "
    "89 7b 48 89 7b 50 48 89 7b 54 83 7b 38 00 74 10 48 8b 4b 30 e8 ?? ?? ?? ?? 48 89 7b 30 89 7b 38 "
    "48 89 7b 3c 83 7b 20 00 74 10 48 8b 4b 18 e8 ?? ?? ?? ?? 48 89 7b 18 89 7b 20 48 89 7b 24 83 7b "
    "08 00 74 1d 48 8b 0b e8 ?? ?? ?? ?? 48 89 3b 48 89 7b 08 89 7b 10 48 8b 5c 24 38 48 83 c4 20 5f "
    "c3 48 89 7b 0c 48 8b 5c 24 38 48 83 c4 20 5f c3";
constexpr size_t kChunkFreeCalls[kRingSlots] = {0x20, 0x40, 0x5a, 0x74, 0x8e, 0xa7};

constexpr int kBuildResets = 1, kBuildAppends = 4, kCellResets = 2, kCellAppends = 0;

} // namespace overlay_pool
