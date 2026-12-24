#pragma once

#include "area_damage_shapes.h"
#include "stub_frame.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace area_damage {

template <typename T> inline T load(const void* p)
{
    T v;
    memcpy(&v, p, sizeof v);
    return v;
}

// --- code shapes (area_damage_shapes.h) ---------------------------------------------------------------------------
using code_shape::Shape;
using code_shape::kAreaShapes;
using code_shape::kOctreeShapes;
using code_shape::kEntryShapes;

inline constexpr uint8_t kCellCtor[] = {0x33, 0xC0, 0x48, 0x89, 0x01, 0x48, 0x89, 0x41, 0x08, 0x48, 0x8B, 0xC1, 0xC3};

// --- sites --------------------------------------------------------------------------------------------------------
// "48 8D 9D ?? ?? ?? ??" style patterns; ?? matches anything.
struct Pattern {
    uint8_t byte[96];
    bool any[96];
    size_t len = 0;
};
inline Pattern pattern(const char* s)
{
    Pattern p;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        if (s[0] == '?') {
            p.any[p.len] = true, p.byte[p.len] = 0;
        } else {
            auto hex = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
            p.any[p.len] = false, p.byte[p.len] = static_cast<uint8_t>(hex(s[0]) << 4 | hex(s[1]));
        }
        p.len++, s += 2;
    }
    return p;
}
inline bool at(const uint8_t* p, size_t n, size_t off, const Pattern& pat)
{
    if (off + pat.len > n) return false;
    for (size_t i = 0; i < pat.len; i++)
        if (!pat.any[i] && p[off + i] != pat.byte[i]) return false;
    return true;
}
// Offsets of every match (at most max), the count of all matches returned.
inline size_t find_all(const uint8_t* p, size_t n, const Pattern& pat, size_t* out, size_t max)
{
    size_t c = 0;
    for (size_t i = 0; i + pat.len <= n; i++)
        if (at(p, n, i, pat)) {
            if (c < max) out[c] = i;
            c++;
        }
    return c;
}
inline size_t rel32_target(const uint8_t* p, size_t insn_end)
{
    return insn_end + static_cast<intptr_t>(load<int32_t>(p + insn_end - 4));
}

struct Sites {
    size_t init = 0, init_resume = 0, ctor_call = 0; // ctor_call: offset of the call's E8
    size_t parts = 0, parts_found = 0, parts_missing = 0;
    int8_t part_list = 0;
    size_t blocks[2] = {}, blocks_found[2] = {}, blocks_missing[2] = {};
    // the call instructions (E8) to the octree lookup and to the breach entry lookup, and their targets (offsets)
    size_t octree_calls[2] = {}, entry_calls[2] = {};
    intptr_t octree_target = 0, entry_target = 0;
};

inline bool find_sites(const uint8_t* p, size_t n, Sites* s)
{
    size_t o[4];
    static const Pattern lea = pattern("48 8D 9D ?? ?? ?? ?? BF 61 8C 00 00");
    static const Pattern loop = pattern("48 8B CB E8 ?? ?? ?? ?? 48 83 C3 10 48 83 EF 01 75 EE "
                                        "4C 89 65 ?? 4C 89 65 ?? 89 7D ?? 48 8B 5D ??");
    if (find_all(p, n, lea, o, 4) != 1) return false;
    const size_t init = o[0];
    if (find_all(p, n, loop, o, 4) != 1) return false;
    const size_t lp = o[0], gap = lp - (init + 12);
    if (lp < init + 12 || gap > 8) return false;
    static const Pattern nops[] = {pattern("0F 1F 80 00 00 00 00"), pattern("0F 1F 44 00 00"), pattern("66 0F 1F 44 00 00"),
                                   pattern("0F 1F 40 00"), pattern("0F 1F 00"), pattern("66 90"), pattern("90")};
    bool nop_ok = gap == 0;
    for (const Pattern& np : nops)
        if (np.len == gap && at(p, n, init + 12, np)) nop_ok = true;
    if (!nop_ok) return false;
    s->init = init, s->ctor_call = lp + 3, s->init_resume = lp + 18;

    static const Pattern parts = pattern("33 C9 44 8B 45 ?? 4C 8B 4D ?? 85 FF 74 22 0F 1F 40 00 ?? 8D 04 ?? 33 D2 41 F7 F0 "
                                         "8B C2 48 03 C0 49 39 34 C1 0F 84 ?? ?? ?? ?? FF C1 3B CF 72 E2");
    static const Pattern lea_rcx_r12[] = {pattern("42 8D 04 21"), pattern("41 8D 04 0C")};
    auto is_lea = [&](size_t off) { return at(p, n, off, lea_rcx_r12[0]) || at(p, n, off, lea_rcx_r12[1]); };
    if (find_all(p, n, parts, o, 4) != 1) return false;
    const size_t ps = o[0];
    if (!is_lea(ps + 18)) return false;
    const int8_t cap = static_cast<int8_t>(p[ps + 5]), list = static_cast<int8_t>(p[ps + 9]);
    if (cap != list + 8) return false;
    const size_t found = rel32_target(p, ps + 0x2a);
    static const Pattern found_code = pattern("?? 8D 04 ?? 33 D2 41 F7 F0");
    static const Pattern missing_code = pattern("41 3B F8 75");
    if (found >= n || !at(p, n, found, found_code) || !is_lea(found) || !at(p, n, ps + 0x30, missing_code)) return false;
    s->parts = ps, s->parts_found = found, s->parts_missing = ps + 0x30, s->part_list = list;

    static const Pattern blocks = pattern("33 C0 44 8B C0 44 8B 4B 10 45 85 C9 74 2C 44 8B 53 0C 44 8B 5B 08 48 8B 33 66 90 "
                                          "43 8D 04 ?? 33 D2 41 F7 F3 48 8D 0C 52 48 39 3C CE 74 77 41 FF C0 45 3B C1 72 E5 "
                                          "48 8B 75 ?? 44 8B 43 08 45 3B C8");
    static const Pattern blocks1 = pattern("33 C0 44 8B C0 44 8B 4B 10 45 85 C9 74 2B 44 8B 53 0C 44 8B 5B 08 48 8B 33 90 "
                                           "43 8D 04 ?? 33 D2 41 F7 F3 48 8D 0C 52 48 39 3C CE 74 77 41 FF C0 45 3B C1 72 E5 "
                                           "48 8B 75 ?? 44 8B 43 08 45 3B C8");
    size_t o1[4];
    const size_t n2 = find_all(p, n, blocks, o, 4), n1 = find_all(p, n, blocks1, o1, 4);
    if (n2 + n1 != 2) return false;
    size_t at_[2];
    int shift[2]; // 0: the "66 90" form, -1: the "90" form (everything after the nop one byte earlier)
    for (size_t i = 0, j = 0, k = 0; k < 2; k++) {
        if (j >= n1 || (i < n2 && o[i] < o1[j])) at_[k] = o[i++], shift[k] = 0;
        else at_[k] = o1[j++], shift[k] = -1;
    }
    for (int k = 0; k < 2; k++) {
        const size_t b = at_[k];
        const size_t d = static_cast<size_t>(static_cast<ptrdiff_t>(shift[k]));
        if (p[b + 30 + d] != 0x10 && p[b + 30 + d] != 0x02) return false;
        const size_t f = b + 0xa5 + d;
        if (f + 4 > n || p[f] != 0x48 || p[f + 1] != 0x8B || p[f + 2] != 0x75 || p[f + 3] != p[b + 57 + d]) return false;
        s->blocks[k] = b, s->blocks_found[k] = f, s->blocks_missing[k] = b + 0x3a + d;
    }

    static const Pattern oct1 = pattern("C7 44 24 20 00 01 00 00 4C 8D 4D ?? 48 8D 95 ?? ?? ?? ?? 49 8D 8A ?? ?? ?? ?? E8");
    static const Pattern oct2 = pattern("C7 44 24 20 00 01 00 00 4C 8D 4D ?? 48 8D 55 ?? 49 8D 8A ?? ?? ?? ?? E8");
    if (find_all(p, n, oct1, o, 4) != 1) return false;
    s->octree_calls[0] = o[0] + oct1.len - 1;
    if (find_all(p, n, oct2, o, 4) != 1) return false;
    s->octree_calls[1] = o[0] + oct2.len - 1;
    static const Pattern ent = pattern("48 8B 4D ?? E8"), ent32 = pattern("48 8B 8D ?? ?? ?? ?? E8");
    int32_t slot0 = 0;
    for (int k = 0; k < 2; k++) {
        size_t call = 0;
        int32_t slot = 0;
        const size_t lo = s->blocks[k] > 0x100 ? s->blocks[k] - 0x100 : 0;
        for (size_t b = s->blocks[k]; b-- > lo;) {
            if (at(p, n, b, ent)) {
                call = b + 4, slot = static_cast<int8_t>(p[b + 3]);
                break;
            }
            if (at(p, n, b, ent32)) {
                call = b + 7, slot = load<int32_t>(p + b + 3);
                break;
            }
        }
        if (!call) return false;
        const intptr_t t = static_cast<intptr_t>(rel32_target(p, call + 5));
        if (k == 1 && (t != s->entry_target || slot != slot0)) return false;
        s->entry_target = t, s->entry_calls[k] = call, slot0 = slot;
    }
    const intptr_t t0 = static_cast<intptr_t>(rel32_target(p, s->octree_calls[0] + 5));
    const intptr_t t1 = static_cast<intptr_t>(rel32_target(p, s->octree_calls[1] + 5));
    if (t0 != t1 || t0 == s->entry_target) return false;
    s->octree_target = t0;
    // order of the code: cells, loop 1 (octree, parts), loop 2 (entries, blocks)
    return s->init < s->octree_calls[0] && s->octree_calls[0] < s->parts && s->parts < s->octree_calls[1] &&
           s->octree_calls[1] < s->entry_calls[0] && s->entry_calls[0] < s->blocks[0] && s->blocks[0] < s->entry_calls[1] &&
           s->entry_calls[1] < s->blocks[1];
}

// --- the two loops as a whole (area_damage_loops.h) ---------------------------------------------------------------------
// Where each begins (after its test that there is a voxel at all) and goes on, and what it reads from the function's frame.
struct Loops {
    size_t one = 0, one_end = 0, two = 0, two_end = 0;
    int32_t body = 0, middle[3] = {}, list = 0, group = 0;
    uint8_t rest = 0;
    static constexpr uint8_t kSize = 0x74, kLow = 0x78;
    uint32_t parts_at = 0, inside_at = 0;                 // the body's octrees: their eight slots
    uint32_t damage = 0, definition = 0, type = 0;        // part, part, definition
    size_t grow_parts = 0, grow_blocks = 0;               // calls that make a list longer
};
inline bool find_loops(const uint8_t* p, size_t n, const Sites& s, Loops* l)
{
    size_t o[4];
    auto one = [&](const char* what, size_t* at) { return find_all(p, n, pattern(what), o, 4) == 1 && (*at = o[0], true); };
    size_t a = 0;
    if (!one("8B 5C 24 74 44 8B CB 41 F7 D9 44 89 4C 24 78 45 8B C1 44 89 4C 24 6C 44 3B CB 0F 8D ?? ?? ?? ?? 41 8D 41 10 4C 63 D8 4C 89 5D ?? 49 6B C3 21", &a)) return false;
    l->one = a + 32, l->one_end = rel32_target(p, a + 32);
    if (l->one_end >= n || !at(p, n, l->one_end, pattern("45 33 ED 4C 89 6D ?? 4C 89 6D ?? 44 89 6D ?? 85 FF 0F 84"))) return false;
    if (!one("44 8B 44 24 78 41 8B D0 89 54 24 70 8B 4C 24 74 44 3B C1 0F 8D ?? ?? ?? ?? 41 8D 40 10 48 98 48 89 45 ??", &a)) return false;
    l->two = a + 25, l->two_end = rel32_target(p, a + 25);
    if (l->two_end >= n || !at(p, n, l->two_end, pattern("41 8B DD 48 8B 7D ?? 8B 75 ?? 44 8B 75 ?? 44 8B 7D ?? 4C 8B A5"))) return false;
    if (!at(p, n, l->two_end - 3, pattern("45 33 ED"))) return false;
    l->rest = p[l->two_end + 6];
    // the hit's voxel: its x and y are loaded back at the ends of the loops over y and x, its z before the loop over z
    if (!one("44 8B 74 24 ?? 4C 8B 5D ?? 44 8B 4C 24 78 0F 8C", &a) && !one("44 8B 75 ?? 4C 8B 5D ?? 44 8B 4C 24 78 0F 8C", &a)) return false;
    if (p[a + 2] != 0x75) return false;
    l->middle[0] = static_cast<int8_t>(p[a + 3]);
    if (!one("44 3B C3 44 8B 6D ?? 0F 8C", &a)) return false;
    l->middle[1] = static_cast<int8_t>(p[a + 6]);
    if (!one("44 0F AF D3 44 89 55 ?? 44 8B B5 ?? ?? ?? ?? 45 03 F5", &a)) return false;
    l->middle[2] = load<int32_t>(p + a + 11);
    if (find_all(p, n, pattern("4D 8D 82 ?? ?? ?? ?? 4D 85 C0"), o, 4) != 2) return false;
    l->parts_at = load<uint32_t>(p + o[0] + 3), l->inside_at = load<uint32_t>(p + o[1] + 3);
    for (int k = 0; k < 2; k++)
        if (load<uint32_t>(p + s.octree_calls[k] - 4) + 8 != (k ? l->inside_at : l->parts_at) || o[k] > s.octree_calls[k]) return false;
    if (!one("41 3B C2 0F 8D ?? ?? ?? ?? 4C 8B 55 ?? F3 0F 7E 75", &a) && !one("41 3B C2 0F 8D ?? ?? ?? ?? 4C 8B 55 ?? F2 0F 11 B5", &a)) return false;
    l->body = static_cast<int8_t>(p[a + 12]);
    if (find_all(p, n, pattern("48 8B 07 83 78 ?? 00 0F 86 ?? ?? ?? ?? 48 8B 40 ?? 83 B8 ?? ?? ?? ?? 00 0F 85"), o, 4) != 2) return false;
    for (int k = 0; k < 2; k++) {
        const uint32_t d = p[o[k] + 5], f = p[o[k] + 16], t = load<uint32_t>(p + o[k] + 19);
        if (k && (d != l->damage || f != l->definition || t != l->type)) return false;
        l->damage = d, l->definition = f, l->type = t;
    }
    l->list = s.part_list;
    a = s.parts_missing;
    if (!at(p, n, a, pattern("41 3B F8 75 ?? 43 8D 14 ?? 83 FA 20 B8 20 00 00 00 0F 42 D0 48 8D 4D ?? E8")) || static_cast<int8_t>(p[a + 23]) != s.part_list) return false;
    l->grow_parts = a + 24;
    for (int k = 0; k < 2; k++) {
        a = s.blocks_missing[k];
        if (!at(p, n, a, pattern("44 8B 43 08 45 3B C8 75 ?? 43 8D 14 ?? 83 FA 20 B8 20 00 00 00 0F 42 D0 48 8B CB E8"))) return false;
        const size_t call = a + 27;
        if (k && rel32_target(p, call + 5) != rel32_target(p, l->grow_blocks + 5)) return false;
        l->grow_blocks = call;
    }
    // the breach group: what the entry lookups are given
    a = s.entry_calls[0];
    l->group = p[a - 4] == 0x48 && p[a - 2] == 0x4D ? static_cast<int8_t>(p[a - 1]) : load<int32_t>(p + a - 4);
    return l->one < l->one_end && l->one_end < l->two && l->two < l->two_end && s.octree_calls[1] < l->one_end && s.parts > l->one;
}

struct Ring {
    const uint8_t* data;
    uint32_t cap, first, count;
};
static_assert(offsetof(Ring, cap) == 8 && offsetof(Ring, first) == 0xc && offsetof(Ring, count) == 0x10, "ring");

// The game's search, as its code does it: the first position i < count whose element's key (its first 8 bytes)
// is `key`, or -1.
inline int64_t search_exact(const uint8_t* data, uint32_t cap, uint32_t first, uint32_t count, uint64_t key, size_t stride)
{
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t idx = static_cast<uint32_t>(i + first) % cap;
        if (load<uint64_t>(data + size_t(idx) * stride) == key) return i;
    }
    return -1;
}

// Stepping the index with a wrap visits the same slots as the DIVs when first < cap and count <= cap.
inline bool steppable(uint32_t cap, uint32_t first, uint32_t count)
{
    return cap != 0 && first < cap && count <= cap;
}

// The position index of the lists one area damage call builds (one per thread; begin() at the call's start).
class Index {
public:
    // find(list, ...): the search's answer. A miss means the game appends `key` at position `count` next, which the
    // index records (the code after each patched search does exactly that).
    int64_t find(uintptr_t list, const uint8_t* data, uint32_t cap, uint32_t first, uint32_t count, uint64_t key, size_t stride)
    {
        if (!steppable(cap, first, count) || overflow_) return search_exact(data, cap, first, count, key, stride);
        Container* c = container(list);
        if (!c) return search_exact(data, cap, first, count, key, stride);
        if (c->recorded != count) rebuild(*c, data, cap, first, count, stride);
        if (overflow_) return search_exact(data, cap, first, count, key, stride);
        const uint64_t tag = c->epoch;
        Slot* s = probe(tag, key);
        if (s->gen == gen_) {
            uint32_t idx = first + uint32_t(s->index);
            if (idx >= cap) idx -= cap;
            if (load<uint64_t>(data + size_t(idx) * stride) == key) return s->index;
            // the list isn't what the index says (can't happen for the code the shapes allow): rebuild, answer exactly
            stale_++;
            c->recorded = ~0u;
            return search_exact(data, cap, first, count, key, stride);
        }
        put(s, tag, key, int32_t(count));
        c->recorded = count + 1;
        if (used_ * 2 > slots_.size()) grow();
        return -1;
    }
    void begin()
    {
        if (++gen_ == 0) { // every 2^32 calls: forget the slots' generations
            for (Slot& s : slots_) s.gen = 0;
            gen_ = 1;
        }
        used_ = 0, ncont_ = 0, epochs_ = 0, overflow_ = false;
    }
    uint64_t stale() const { return stale_; }
    size_t slots() const { return slots_.size(); }

private:
    struct Slot {
        uint64_t tag, key;
        uint32_t gen;
        int32_t index;
    };
    struct Container {
        uintptr_t list;
        uint32_t epoch, recorded;
    };
    static constexpr size_t kMaxContainers = 64, kMaxSlots = size_t(1) << 20;

    Container* container(uintptr_t list)
    {
        for (size_t i = 0; i < ncont_; i++)
            if (cont_[i].list == list) return &cont_[i];
        if (ncont_ == kMaxContainers) return nullptr;
        cont_[ncont_] = Container{list, ++epochs_, ~0u};
        return &cont_[ncont_++];
    }
    static uint64_t mix(uint64_t tag, uint64_t key)
    {
        uint64_t h = key ^ (tag * 0x9E3779B97F4A7C15ull);
        h ^= h >> 31;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 29;
        return h;
    }
    Slot* probe(uint64_t tag, uint64_t key)
    {
        if (slots_.empty()) slots_.assign(4096, Slot{0, 0, 0, 0});
        const size_t mask = slots_.size() - 1;
        for (size_t i = mix(tag, key) & mask;; i = (i + 1) & mask) {
            Slot& s = slots_[i];
            if (s.gen != gen_ || (s.tag == tag && s.key == key)) return &s;
        }
    }
    void put(Slot* s, uint64_t tag, uint64_t key, int32_t index)
    {
        *s = Slot{tag, key, gen_, index};
        used_++;
    }
    void grow()
    {
        if (slots_.size() >= kMaxSlots) {
            overflow_ = true;
            return;
        }
        std::vector<Slot> old;
        old.swap(slots_);
        slots_.assign(old.size() * 2, Slot{0, 0, 0, 0});
        used_ = 0;
        for (const Slot& s : old)
            if (s.gen == gen_) put(probe(s.tag, s.key), s.tag, s.key, s.index);
    }
    // index every element of the list as it is now (first position wins), under a new epoch
    void rebuild(Container& c, const uint8_t* data, uint32_t cap, uint32_t first, uint32_t count, size_t stride)
    {
        c.epoch = ++epochs_;
        uint32_t idx = first;
        for (uint32_t i = 0; i < count; i++) {
            const uint64_t key = load<uint64_t>(data + size_t(idx) * stride);
            Slot* s = probe(c.epoch, key);
            if (s->gen != gen_) put(s, c.epoch, key, int32_t(i));
            if (used_ * 2 > slots_.size()) grow();
            if (overflow_) return;
            if (++idx == cap) idx = 0;
        }
        c.recorded = count;
    }

    std::vector<Slot> slots_;
    Container cont_[kMaxContainers];
    size_t ncont_ = 0, used_ = 0;
    uint32_t gen_ = 1, epochs_ = 0; // slots start at generation 0: empty
    bool overflow_ = false;
    uint64_t stale_ = 0;
};

constexpr size_t kEntryId = 0x18;
inline const uint8_t* entry_scan(const Ring& g, int32_t id, bool* exact_needed)
{
    *exact_needed = false;
    if (g.count == 0) return nullptr;
    if (!steppable(g.cap, g.first, g.count)) {
        *exact_needed = true;
        return nullptr;
    }
    uint32_t idx = g.first;
    for (uint32_t i = 0; i < g.count; i++) {
        const uint8_t* e = load<const uint8_t*>(g.data + size_t(idx) * 8);
        if (load<int32_t>(e + kEntryId) == id) return e;
        if (++idx == g.cap) idx = 0;
    }
    return nullptr;
}
inline const uint8_t* entry_exact(const Ring& g, int32_t id)
{
    for (uint32_t i = 0; i < g.count; i++) {
        const uint8_t* e = load<const uint8_t*>(g.data + size_t((g.first + i) % g.cap) * 8);
        if (load<int32_t>(e + kEntryId) == id) return e;
    }
    return nullptr;
}

inline uint64_t octree_exact(const int32_t* key, const uint8_t* slot, const int32_t* origin, int32_t size)
{
    int32_t o[3] = {origin[0], origin[1], origin[2]};
    for (;;) {
        const uint8_t* node = load<const uint8_t*>(slot);
        if (!node) return 0;
        if (size == 1) return load<uint64_t>(node);
        const int32_t half = size / 2;
        size_t off = 0;
        for (int a = 0; a < 3; a++) {
            const int32_t mid = static_cast<int32_t>(static_cast<uint32_t>(o[a]) + static_cast<uint32_t>(half));
            if (key[a] >= mid) off += size_t(8) << a, o[a] = mid;
        }
        slot = node + off;
        size = half;
    }
}

// The same answers, starting from the deepest level of the previous lookup whose box holds the key. Valid while the
// tree doesn't change (one area damage call's loop 1: reset() at the call's start). A level k >= 1 box lies inside
// every box above it and every key in it makes the choices that led there, so the walk from there is the walk from the
// root; a key in no cached box (also any key outside the root's box) starts at the root.
class Finger {
public:
    void reset() { valid_ = false; }
    uint64_t lookup(const int32_t* key, const uint8_t* slot, const int32_t* origin, int32_t size)
    {
        // sane boxes only: no 32-bit overflow anywhere below
        constexpr int32_t kLimit = 1 << 29;
        if (size <= 0 || size > kLimit) return octree_exact(key, slot, origin, size);
        for (int a = 0; a < 3; a++)
            if (origin[a] < -kLimit || origin[a] > kLimit) return octree_exact(key, slot, origin, size);
        if (!valid_ || slot != root_ || size != size0_ || memcmp(origin, org0_, sizeof org0_) != 0) {
            valid_ = true, root_ = slot, size0_ = size, depth_ = -1;
            memcpy(org0_, origin, sizeof org0_);
        }
        int k = depth_;
        while (k >= 1 && !inside(lv_[k], key)) k--;
        Level cur;
        if (k < 0) { // nothing cached: the root
            cur.node = load<const uint8_t*>(slot);
            if (!cur.node) return 0;
            memcpy(cur.org, origin, sizeof cur.org);
            cur.size = size;
            lv_[0] = cur;
            depth_ = 0, k = 0;
        } else {
            cur = lv_[k];
        }
        for (;;) {
            if (cur.size == 1) {
                depth_ = k;
                return load<uint64_t>(cur.node);
            }
            const int32_t half = cur.size / 2;
            size_t off = 0;
            Level next;
            for (int a = 0; a < 3; a++) {
                const int32_t mid = cur.org[a] + half;
                next.org[a] = cur.org[a];
                if (key[a] >= mid) off += size_t(8) << a, next.org[a] = mid;
            }
            next.node = load<const uint8_t*>(cur.node + off);
            next.size = half;
            if (!next.node) {
                depth_ = k;
                return 0;
            }
            lv_[++k] = next;
            cur = next;
        }
    }

private:
    struct Level {
        const uint8_t* node;
        int32_t org[3];
        int32_t size;
    };
    static bool inside(const Level& l, const int32_t* key)
    {
        for (int a = 0; a < 3; a++)
            if (key[a] < l.org[a] || int64_t(key[a]) >= int64_t(l.org[a]) + l.size) return false;
        return true;
    }
    bool valid_ = false;
    const uint8_t* root_ = nullptr;
    int32_t org0_[3] = {}, size0_ = 0;
    int depth_ = -1;
    Level lv_[32] = {};
};

struct StubFrame {
    uint8_t* begin = nullptr;
    uint8_t* end = nullptr;
};

struct StubEmit {
    uint8_t* p;
    void b(std::initializer_list<uint8_t> v)
    {
        for (uint8_t x : v) *p++ = x;
    }
    void q(uint64_t v) { memcpy(p, &v, 8), p += 8; }
};

constexpr size_t kInitStubSize = 64;
inline void build_init_stub(uint8_t* out, uint64_t fn, uint64_t resume, StubFrame* f = nullptr)
{
    StubFrame local;
    if (!f) f = &local;
    StubEmit e{stub_frame::enter(out, resume, &f->begin)};
    e.b({0x48, 0xB8}), e.q(fn);
    e.b({0xFF, 0xD0});
    f->end = e.p = stub_frame::leave(e.p);
    e.b({0x31, 0xFF});
    e.b({0xFF, 0x25, 0x02, 0, 0, 0});
    e.b({0xCC, 0xCC});
    e.q(resume);
    memset(e.p, 0xCC, kInitStubSize - size_t(e.p - out));
}

constexpr size_t kPartStubSize = 112;
inline void build_part_stub(uint8_t* out, uint64_t fn, int8_t list, uint64_t found, uint64_t missing, StubFrame* f = nullptr)
{
    StubFrame local;
    if (!f) f = &local;
    const uint8_t l = static_cast<uint8_t>(list), c = static_cast<uint8_t>(list + 8);
    StubEmit e{out};
    e.b({0x48, 0xB8}), e.q(found);
    e.b({0x50});
    f->begin = e.p;
    e.b({0x41, 0x53});
    e.b({0x48, 0x83, 0xEC, 0x20});
    e.b({0x48, 0x8D, 0x4D, l});
    e.b({0x48, 0x89, 0xF2});
    e.b({0x41, 0x89, 0xF8});
    e.b({0x45, 0x89, 0xE1});
    e.b({0x48, 0xB8}), e.q(fn);
    e.b({0xFF, 0xD0});
    e.b({0x48, 0x83, 0xC4, 0x20});
    f->end = e.p;
    e.b({0x41, 0x5B});
    e.b({0x48, 0x8D, 0x64, 0x24, 0x08});
    e.b({0x44, 0x8B, 0x45, c});
    e.b({0x4C, 0x8B, 0x4D, l});
    e.b({0x85, 0xC0});
    e.b({0x78, 0x08});                         // js missing
    e.b({0x89, 0xC1});
    e.b({0xFF, 0x25, 0x08, 0, 0, 0});
    e.b({0xFF, 0x25, 0x0A, 0, 0, 0});
    e.b({0xCC, 0xCC});
    e.q(found);
    e.q(missing);
    memset(e.p, 0xCC, kPartStubSize - size_t(e.p - out));
}
inline const uint8_t* part_frame_info(stub_frame::Table& t)
{
    return t.info(stub_frame::Codes{}.alloc(6, 0x20).push(2, swml4::patch::unwind::r11), 6);
}

constexpr size_t kBlockStubSize = 96;
inline void build_block_stub(uint8_t* out, uint64_t fn, uint64_t found, uint64_t missing, StubFrame* f = nullptr)
{
    StubFrame local;
    if (!f) f = &local;
    StubEmit e{out};
    e.b({0x48, 0x89, 0xD9});
    e.b({0x48, 0x89, 0xFA});
    e.p = stub_frame::enter(e.p, missing, &f->begin);
    e.b({0x48, 0xB8}), e.q(fn);
    e.b({0xFF, 0xD0});
    f->end = e.p = stub_frame::leave(e.p);
    e.b({0x84, 0xC0});                         // test al, al
    e.b({0x75, 0x0A});                         // jnz found
    e.b({0x44, 0x8B, 0x4B, 0x10});
    e.b({0xFF, 0x25, 0x08, 0, 0, 0});
    e.b({0xFF, 0x25, 0x0A, 0, 0, 0});
    e.b({0xCC, 0xCC});
    e.q(missing);
    e.q(found);
    memset(e.p, 0xCC, kBlockStubSize - size_t(e.p - out));
}

constexpr size_t kOctreeThunkSize = 40, kOctreeThunkCode = 33;
inline void build_octree_thunk(uint8_t* out, uint64_t fn)
{
    static const uint8_t code[] = {
        0x41, 0x53,
        0x48, 0x83, 0xEC, 0x30,
        0x8B, 0x44, 0x24, 0x60,
        0x89, 0x44, 0x24, 0x20,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x30,
        0x41, 0x5B,
        0xC3,                               // 32 ret
    };
    static_assert(sizeof code == kOctreeThunkCode, "octree thunk");
    memcpy(out, code, sizeof code);
    memcpy(out + 16, &fn, 8);
    memset(out + 33, 0xCC, kOctreeThunkSize - 33);
}
inline const uint8_t* octree_thunk_info(stub_frame::Table& t)
{
    return t.info(stub_frame::Codes{}.alloc(6, 0x30).push(2, swml4::patch::unwind::r11), 6);
}

constexpr size_t kLoopStubSize = 128;
inline void build_loop_stub(uint8_t* out, uint64_t fn, std::initializer_list<uint8_t> keep, uint64_t keep_at, std::initializer_list<uint8_t> done, uint64_t done_at,
                            StubFrame* f)
{
    StubEmit e{out};
    e.b({0x48, 0x89, 0xE9, 0x48, 0x89, 0xE2});
    e.p = stub_frame::enter(e.p, keep_at, &f->begin);
    e.b({0x48, 0xB8}), e.q(fn);
    e.b({0xFF, 0xD0});
    f->end = e.p = stub_frame::leave(e.p);
    e.b({0x84, 0xC0, 0x75, static_cast<uint8_t>(keep.size() + 6)});
    e.b(keep);
    e.b({0xFF, 0x25}), e.p += 4;
    uint8_t* to_keep = e.p;
    e.b(done);
    e.b({0xFF, 0x25}), e.p += 4;
    uint8_t* to_done = e.p;
    const int32_t a = static_cast<int32_t>(e.p - to_keep), b = static_cast<int32_t>(e.p + 8 - to_done);
    memcpy(to_keep - 4, &a, 4), memcpy(to_done - 4, &b, 4);
    e.q(keep_at), e.q(done_at);
    memset(e.p, 0xCC, kLoopStubSize - size_t(e.p - out));
}

// The three of them (kLoopStubSize each) for an area damage function at fn.
inline void build_loop_stubs(uint8_t* out, const Loops& l, uint64_t fn, uint64_t one, uint64_t two, uint64_t over, StubFrame (&f)[3])
{
    const auto list = [&](int at) { return static_cast<uint8_t>(l.list + at); };
    build_loop_stub(out, one, {0x44, 0x8B, 0x4C, 0x24, Loops::kLow, 0x45, 0x8B, 0xC1, 0x31, 0xD2, 0x41, 0x8D, 0x41, 0x10, 0x4C, 0x63, 0xD8}, fn + l.one + 7,
                    {0x8B, 0x7D, list(0x10), 0x44, 0x8B, 0x65, list(0xc)}, fn + l.one_end, &f[0]);
    build_loop_stub(out + kLoopStubSize, two,
                    {0x44, 0x8B, 0x44, 0x24, Loops::kLow, 0x41, 0x8B, 0xD0, 0x8B, 0x4C, 0x24, Loops::kSize, 0x41, 0x8D, 0x40, 0x10, 0x48, 0x98}, fn + l.two + 6, {},
                    fn + l.two_end, &f[1]);
    build_loop_stub(out + 2 * kLoopStubSize, over, {0x41, 0x8B, 0xDD, 0x48, 0x8B, 0x7D, l.rest}, fn + l.two_end + 7, {}, fn + l.two_end + 7, &f[2]);
}

constexpr size_t kJumpThunkSize = 16;
inline void build_jump_thunk(uint8_t* out, uint64_t fn)
{
    static const uint8_t code[] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(out, code, sizeof code);
    memcpy(out + 6, &fn, 8);
    memset(out + 14, 0xCC, 2);
}

} // namespace area_damage
