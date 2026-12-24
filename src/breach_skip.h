#pragma once

#include "stub_frame.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <utility>
#include <vector>

namespace breach_skip {

struct Ring {
    const uint8_t* data;
    uint32_t cap, first, count;
};
static_assert(offsetof(Ring, cap) == 8 && offsetof(Ring, first) == 0xc && offsetof(Ring, count) == 0x10, "ring");
constexpr size_t kBlockSize = 0x18, kPartDamage = 8;

// The index of element i is (first + i) % cap in 32 bits. Stepping it with a wrap gives the same indices while
// first + count doesn't pass 2^32; otherwise (and for a zero capacity, where the game divides by zero) let the game run.
inline bool steppable(const Ring& r)
{
    return r.cap != 0 && uint64_t(r.first) + r.count <= 0xffffffffull;
}

template <typename T> inline T load(const uint8_t* p)
{
    T v;
    memcpy(&v, p, sizeof v);
    return v;
}

// true: the cleanup would remove something (or the rings aren't plain): run it. Reads only what it reads.
inline bool need_cleanup(const Ring& groups)
{
    if (groups.count == 0) return false;
    if (!steppable(groups)) return true;
    uint32_t gi = groups.first % groups.cap;
    for (uint32_t g = 0; g < groups.count; g++) {
        const auto* group = load<const Ring*>(groups.data + size_t(gi) * 8);
        if (group->count <= 1) return true; // a group with 1 entry or none is removed
        if (!steppable(*group)) return true;
        uint32_t ei = group->first % group->cap;
        for (uint32_t e = 0; e < group->count; e++) {
            const auto* entry = load<const Ring*>(group->data + size_t(ei) * 8);
            if (entry->count == 0) return true; // an entry with no block is removed
            if (!steppable(*entry)) return true;
            uint32_t bi = entry->first % entry->cap;
            for (uint32_t b = 0; b < entry->count; b++) {
                const uint8_t* leaf = load<const uint8_t*>(entry->data + size_t(bi) * kBlockSize);
                const uint8_t* part = load<const uint8_t*>(leaf);
                if (load<uint32_t>(part + kPartDamage) == 0) return true; // a repaired part's block is removed
                if (++bi == entry->cap) bi = 0;
            }
            if (++ei == group->cap) ei = 0;
        }
        if (++gi == groups.cap) gi = 0;
    }
    return false;
}

// need_cleanup over groups [from, to) only (the verify mode compares the incremental answer with it).
inline bool need_cleanup_range(const Ring& groups, uint32_t from, uint32_t to)
{
    if (!steppable(groups)) return true;
    for (uint32_t g = from; g < to && g < groups.count; g++) {
        const auto* group = load<const Ring*>(groups.data + size_t((groups.first + g) % groups.cap) * 8);
        if (group->count <= 1 || !steppable(*group)) return true;
        for (uint32_t e = 0; e < group->count; e++) {
            const auto* entry = load<const Ring*>(group->data + size_t((group->first + e) % group->cap) * 8);
            if (entry->count == 0 || !steppable(*entry)) return true;
            for (uint32_t b = 0; b < entry->count; b++) {
                const uint8_t* leaf = load<const uint8_t*>(entry->data + size_t((entry->first + b) % entry->cap) * kBlockSize);
                if (load<uint32_t>(load<const uint8_t*>(leaf) + kPartDamage) == 0) return true;
            }
        }
    }
    return false;
}

class Incremental {
public:
    // -1: nothing to remove; otherwise the group index the game's cleanup starts at. *checked: the groups [first, second)
    // that were walked in this call and have nothing to remove.
    int64_t start(const uint8_t* body, const Ring& groups, std::pair<uint32_t, uint32_t>* checked = nullptr)
    {
        if (checked) *checked = {0, 0};
        if (groups.count == 0) { // a new body too: what is remembered may be of one that was at this address before (its parts are freed)
            empty(body);
            return -1;
        }
        if (!steppable(groups)) return 0;
        Slot& s = lock(body);
        uint32_t from = 0;
        const int64_t r = answer(s, groups, from);
        if (checked) *checked = {from, s.verified};
        s.busy.store(false, std::memory_order_release);
        return r;
    }

    // The body's groups were freed or moved by someone else (breach_replay.h merges copies): what is remembered of
    // their addresses may now be other groups (the heap hands freed addresses out again), so it is walked again.
    void forget(const uint8_t* body)
    {
        Slot& s = lock(body);
        s.reset();
        s.busy.store(false, std::memory_order_release);
    }

    // What is remembered of all bodies, in bytes (for the log and the tests; no body may be checked meanwhile).
    size_t bytes() const
    {
        size_t n = 0;
        for (const Slot& s : slots_)
            n += s.groups.capacity() * sizeof(s.groups[0]) + s.entries.capacity() * sizeof(s.entries[0]) +
                 (s.leaves.capacity() + s.fresh.capacity()) * sizeof(s.leaves[0]);
        return n;
    }

private:
    struct Slot {
        std::atomic<bool> busy{false};
        const uint8_t* body = nullptr;
        uint32_t verified = 0;
        std::vector<const uint8_t*> groups;
        std::vector<std::pair<const uint8_t*, uint32_t>> entries; // per verified group: its entry ring data, count
        std::vector<const uint8_t*> leaves;                       // open addressing, power of two, nullptr = free
        uint32_t n_leaves = 0;
        std::vector<const uint8_t*> fresh; // scratch: one new group's leaves
        void reset() // gives the memory back: the next body here may be a small one, and there are kSlots of these
        {
            verified = 0;
            n_leaves = 0;
            decltype(groups)().swap(groups);
            decltype(entries)().swap(entries);
            decltype(leaves)().swap(leaves);
            decltype(fresh)().swap(fresh);
        }
    };
    static constexpr size_t kSlots = 1024;
    Slot slots_[kSlots];

    Slot& take(const uint8_t* body) // the slot this body goes to, whoever's it is
    {
        const size_t h = (reinterpret_cast<uintptr_t>(body) >> 4) * 0x9e3779b97f4a7c15ull >> 54; // 10 bits
        Slot& s = slots_[h & (kSlots - 1)];
        bool expected = false;
        while (!s.busy.compare_exchange_weak(expected, true, std::memory_order_acquire)) expected = false;
        return s;
    }
    Slot& lock(const uint8_t* body)
    {
        Slot& s = take(body);
        if (s.body != body) s.body = body, s.reset();
        return s;
    }
    void empty(const uint8_t* body) // (most bodies, every tick: another one's slot stays as it is)
    {
        Slot& s = take(body);
        if (s.body == body && s.verified) s.reset();
        s.busy.store(false, std::memory_order_release);
    }

    static void add_leaf(Slot& s, const uint8_t* leaf)
    {
        if (s.leaves.empty() || (s.n_leaves + 1) * 2 > s.leaves.size()) {
            std::vector<const uint8_t*> old;
            old.swap(s.leaves);
            s.leaves.assign(old.empty() ? 64 : old.size() * 2, nullptr);
            s.n_leaves = 0;
            for (const uint8_t* l : old)
                if (l) add_leaf(s, l);
        }
        const size_t mask = s.leaves.size() - 1;
        size_t i = (reinterpret_cast<uintptr_t>(leaf) >> 3) * 0x9e3779b97f4a7c15ull >> 40 & mask;
        while (s.leaves[i]) {
            if (s.leaves[i] == leaf) return;
            i = (i + 1) & mask;
        }
        s.leaves[i] = leaf;
        s.n_leaves++;
    }

    int64_t answer(Slot& s, const Ring& groups, uint32_t& from)
    {
        // the verified groups: still the same objects?
        bool same = groups.count >= s.verified;
        uint32_t gi = groups.first % groups.cap;
        for (uint32_t g = 0; same && g < s.verified; g++) {
            const uint8_t* group = load<const uint8_t*>(groups.data + size_t(gi) * 8);
            const Ring* r = reinterpret_cast<const Ring*>(group);
            same = group == s.groups[g] && r->data == s.entries[g].first && r->count == s.entries[g].second;
            if (++gi == groups.cap) gi = 0;
        }
        if (!same) s.reset(), gi = groups.first % groups.cap;
        from = s.verified;
        // their parts: none repaired?
        for (const uint8_t* leaf : s.leaves)
            if (leaf && load<uint32_t>(load<const uint8_t*>(leaf) + kPartDamage) == 0) {
                s.reset();
                from = 0;
                return 0;
            }
        // the groups added since, up to the first that needs the cleanup: nothing to remove in them, so they are verified
        // now. Their leaves go into the set group by group: a pile-up names the same few thousand parts millions of times.
        for (; s.verified < groups.count; s.verified++) {
            const uint8_t* group = load<const uint8_t*>(groups.data + size_t(gi) * 8);
            const Ring* r = reinterpret_cast<const Ring*>(group);
            s.fresh.clear();
            if (!walk(*r, s.fresh)) return int64_t(s.verified);
            for (const uint8_t* leaf : s.fresh) add_leaf(s, leaf);
            s.groups.push_back(group);
            s.entries.emplace_back(r->data, r->count);
            if (++gi == groups.cap) gi = 0;
        }
        return -1;
    }

    // A group's blocks; false when the cleanup would remove something in it (or its rings aren't plain).
    static bool walk(const Ring& group, std::vector<const uint8_t*>& leaves)
    {
        if (group.count <= 1 || !steppable(group)) return false;
        uint32_t ei = group.first % group.cap;
        for (uint32_t e = 0; e < group.count; e++) {
            const auto* entry = load<const Ring*>(group.data + size_t(ei) * 8);
            if (entry->count == 0 || !steppable(*entry)) return false;
            uint32_t bi = entry->first % entry->cap;
            for (uint32_t b = 0; b < entry->count; b++) {
                const uint8_t* leaf = load<const uint8_t*>(entry->data + size_t(bi) * kBlockSize);
                if (load<uint32_t>(load<const uint8_t*>(leaf) + kPartDamage) == 0) return false;
                leaves.push_back(leaf);
                if (++bi == entry->cap) bi = 0;
            }
            if (++ei == group.cap) ei = 0;
        }
        return true;
    }
};

struct GroupFns {
    void(__fastcall* destroy)(void* group) = nullptr;
    void(__fastcall* release)(void* p, size_t size) = nullptr;
    void(__fastcall* free)(void* p) = nullptr;
    void(__fastcall* resize)(void* ring, uint32_t cap) = nullptr;
};

class ListCap {
public:
    uint32_t k = 0;
    uint64_t removed = 0, kept = 0;
    uint32_t budget = 8192; // new groups looked at per call (a pile found at start-up goes in steps)

    // Before the cleanup: drop the copies past k among the groups added since. -1: nothing changed; else the lowest
    // ring index that did (groups from there on moved).
    int64_t apply(const uint8_t* body, Ring* ring, const GroupFns& f)
    {
        if (!k || !ring->count || !steppable(*ring)) return -1;
        Slot& s = lock(body);
        int64_t r = apply_locked(s, ring, f);
        s.busy.store(false, std::memory_order_release);
        return r;
    }
    // The game's cleanup ran from `start` on this body: groups from there on may have changed.
    void note_cleanup(const uint8_t* body, int64_t start)
    {
        if (!k || start < 0) return;
        Slot& s = lock(body);
        if (s.pending < 0 || start < s.pending) s.pending = start;
        s.busy.store(false, std::memory_order_release);
    }

private:
    struct Slot {
        std::atomic<bool> busy{false};
        const uint8_t* body = nullptr;
        const uint8_t* data = nullptr;
        uint32_t cap = 0, first = 0;
        int64_t pending = -1;
        std::vector<const uint8_t*> groups; // the groups looked at, in ring order
        std::vector<uint32_t> sig_of, counts;
        std::vector<std::vector<uint64_t>> sigs;
        std::vector<uint32_t> table; // sig id + 1, 0 free
        void reset()
        {
            data = nullptr, cap = first = 0, pending = -1;
            groups.clear(), sig_of.clear(), counts.clear(), sigs.clear(), table.clear();
        }
    };
    static constexpr size_t kSlots = 1024;
    Slot slots_[kSlots];

    Slot& lock(const uint8_t* body)
    {
        const size_t h = (reinterpret_cast<uintptr_t>(body) >> 4) * 0x9e3779b97f4a7c15ull >> 54;
        Slot& s = slots_[h & (kSlots - 1)];
        bool expected = false;
        while (!s.busy.compare_exchange_weak(expected, true, std::memory_order_acquire)) expected = false;
        if (s.body != body) s.body = body, s.reset();
        return s;
    }

    // Everything the flow and the cleanup read from a group: its box, and per entry the compartment, the block count
    // and the blocks' octree leaves.
    static void signature(const uint8_t* g, std::vector<uint64_t>& out)
    {
        out.clear();
        for (int i = 0; i < 3; i++) out.push_back(load<uint64_t>(g + 0x24 + 8 * i));
        const Ring* e = reinterpret_cast<const Ring*>(g);
        out.push_back(e->count);
        for (uint32_t j = 0; j < e->count; j++) {
            const Ring* en = load<const Ring*>(e->data + size_t((e->first + j) % e->cap) * 8);
            out.push_back(uint64_t(load<uint32_t>(reinterpret_cast<const uint8_t*>(en) + 0x18)) << 32 | en->count);
            for (uint32_t b = 0; b < en->count; b++)
                out.push_back(reinterpret_cast<uint64_t>(load<const uint8_t*>(en->data + size_t((en->first + b) % en->cap) * kBlockSize)));
        }
    }
    static uint64_t hash(const std::vector<uint64_t>& v)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint64_t x : v) h = (h ^ x) * 0x100000001b3ull, h ^= h >> 29;
        return h;
    }
    uint32_t intern(Slot& s, const std::vector<uint64_t>& v)
    {
        if (s.table.empty() || (s.sigs.size() + 1) * 2 > s.table.size()) {
            s.table.assign(s.table.empty() ? 64 : s.table.size() * 2, 0);
            for (uint32_t i = 0; i < s.sigs.size(); i++) {
                size_t j = hash(s.sigs[i]) & (s.table.size() - 1);
                while (s.table[j]) j = (j + 1) & (s.table.size() - 1);
                s.table[j] = i + 1;
            }
        }
        size_t j = hash(v) & (s.table.size() - 1);
        while (s.table[j]) {
            if (s.sigs[s.table[j] - 1] == v) return s.table[j] - 1;
            j = (j + 1) & (s.table.size() - 1);
        }
        s.sigs.push_back(v);
        s.counts.push_back(0);
        s.table[j] = static_cast<uint32_t>(s.sigs.size());
        return static_cast<uint32_t>(s.sigs.size() - 1);
    }

    void truncate(Slot& s, size_t n)
    {
        for (size_t i = n; i < s.groups.size(); i++) s.counts[s.sig_of[i]]--;
        s.groups.resize(n), s.sig_of.resize(n);
    }

    int64_t apply_locked(Slot& s, Ring* ring, const GroupFns& f)
    {
        if (s.pending >= 0) truncate(s, std::min<size_t>(s.groups.size(), size_t(s.pending))), s.pending = -1;
        // the groups looked at before: still the same, in the same places?
        bool same = ring->data == s.data && ring->cap == s.cap && ring->first == s.first && ring->count >= s.groups.size();
        for (size_t i = 0; same && i < s.groups.size(); i++)
            same = load<const uint8_t*>(ring->data + size_t((ring->first + i) % ring->cap) * 8) == s.groups[i];
        if (!same) truncate(s, 0), s.sigs.clear(), s.counts.clear(), s.table.clear();
        const uint32_t from = static_cast<uint32_t>(s.groups.size());
        uint32_t w = from, left = budget;
        std::vector<uint64_t> sig;
        bool any = false;
        for (uint32_t i = from; i < ring->count; i++) {
            uint8_t** at = reinterpret_cast<uint8_t**>(const_cast<uint8_t*>(ring->data)) + (ring->first + i) % ring->cap;
            uint8_t* g = *at;
            bool keep = true;
            if (!g) left = 0; // (never seen) not looked at, nor anything after it this time
            if (left) {
                left--;
                signature(g, sig);
                const uint32_t id = intern(s, sig);
                if (s.counts[id] >= k) {
                    keep = false;
                } else { // the looked-at groups stay the ring's first ones, in order
                    s.counts[id]++;
                    s.groups.push_back(g), s.sig_of.push_back(id);
                }
            }
            if (!keep) {
                f.destroy(g);
                f.release(g, 0x40);
                removed++, any = true;
                continue;
            }
            if (w != i) *(reinterpret_cast<uint8_t**>(const_cast<uint8_t*>(ring->data)) + (ring->first + w) % ring->cap) = g;
            w++;
        }
        kept = s.groups.size();
        if (!any) {
            s.data = ring->data, s.cap = ring->cap, s.first = ring->first;
            return -1;
        }
        ring->count = w;
        if (w == 0) {
            if (ring->cap) f.free(const_cast<uint8_t*>(ring->data)), ring->data = nullptr, ring->cap = 0;
        } else {
            uint32_t cap = ring->cap;
            while (w < (cap >> 1) && cap > 0x20) cap >>= 1;
            if (cap != ring->cap) f.resize(ring, cap);
        }
        s.data = ring->data, s.cap = ring->cap, s.first = ring->first;
        return from;
    }
};

struct Site {
    size_t site = 0, cont = 0, flow = 0; // offsets in the function
    uint32_t count = 0;
    bool index_r12 = false;
};

inline size_t count_of(const uint8_t* p, size_t n, const uint8_t* pat, size_t m)
{
    size_t c = 0;
    for (size_t i = 0; i + m <= n; i++)
        if (!memcmp(p + i, pat, m)) c++;
    return c;
}

// fn: the function's bytes (at least `avail` readable). Fills *s and returns true only when everything matches.
inline bool find_site(const uint8_t* fn, size_t avail, Site* s)
{
    static const uint8_t head[] = {0x8B, 0x81};
    static const uint8_t mid[] = {0x85, 0xC0, 0x0F, 0x84};
    static const uint8_t lea[] = {0x48, 0x8D, 0xB1};
    size_t found = 0, at = 0;
    for (size_t i = 0; i + 21 <= 0x100 && i + 21 <= avail; i++)
        if (!memcmp(fn + i, head, 2) && !memcmp(fn + i + 6, mid, 4) && !memcmp(fn + i + 14, lea, 3)) found++, at = i;
    if (found != 1) return false;
    const uint32_t count = load<uint32_t>(fn + at + 2), ring = load<uint32_t>(fn + at + 17);
    if (count < 0x10 || ring != count - 0x10) return false;
    const int32_t rel = load<int32_t>(fn + at + 10);
    const size_t cont = at + 14;
    static const uint8_t t0[] = {0x41, 0x8B, 0x85};
    static const uint8_t t1_r15[] = {0x44, 0x3B, 0xF8, 0x0F, 0x82}, t1_r12[] = {0x44, 0x3B, 0xE0, 0x0F, 0x82};
    size_t flow = 0;
    bool r12 = false;
    if (rel >= 0x300 && rel <= 0x400) {
        flow = cont + size_t(rel);
        if (flow + 12 > avail) return false;
        if (memcmp(fn + flow + 8, mid, 4) != 0) return false;
    } else if (rel > 0x400 && rel <= 0x800) { // past the flow, to the end (1.15.28): FLOW from the loop test
        const size_t end = cont + size_t(rel);
        size_t tests = 0, t_at = 0;
        for (size_t i = cont; i + 16 <= avail && i + 16 <= cont + 0x400; i++)
            if (!memcmp(fn + i, t0, 3) && load<uint32_t>(fn + i + 3) == count && !memcmp(fn + i + 7, t1_r12, 5)) tests++, t_at = i;
        if (tests != 1) return false;
        flow = t_at + 16;
        static const uint8_t reload[] = {0x48, 0x8B, 0x7C, 0x24, 0x00, 0x48, 0x8B, 0x74, 0x24, 0x00, 0x4C, 0x8B, 0x7C, 0x24, 0x00};
        if (flow + 23 > avail) return false;
        for (size_t i = 0; i < sizeof reload; i++)
            if (i % 5 != 4 && fn[flow + i] != reload[i]) return false;
        if (memcmp(fn + flow + 15, mid, 4) != 0 || int64_t(flow) + 23 + load<int32_t>(fn + flow + 19) != int64_t(end))
            return false;
        r12 = true;
    } else {
        return false;
    }
    const uint8_t* t = fn + flow - 16;
    if (memcmp(t, t0, 3) != 0 || load<uint32_t>(t + 3) != count || memcmp(t + 7, r12 ? t1_r12 : t1_r15, 5) != 0) return false;
    const int64_t back = int64_t(flow) + load<int32_t>(t + 12);
    if (back <= int64_t(cont) || back >= int64_t(flow - 16)) return false;
    static const uint8_t block[] = {0x48, 0x8D, 0x0C, 0x52, 0x48, 0x8B, 0x03, 0x48, 0x8B, 0x0C, 0xC8, // block * 0x18
                                    0x48, 0x8B, 0x01, 0x83, 0x78, 0x08, 0x00, 0x0F, 0x85};           // part +8 == 0
    static const uint8_t entry[] = {0x83, 0x7F, 0x10, 0x00, 0x0F, 0x85}; // entry count == 0
    static const uint8_t group[] = {0x83, 0x7B, 0x10, 0x01, 0x0F, 0x87}; // group count <= 1
    static const uint8_t rings[] = {0x44, 0x8B, 0x56, 0x0C, 0x44, 0x8B, 0x4E, 0x08}; // first +0xc, capacity +8
    const uint8_t* r = fn + cont;
    const size_t n = flow - cont;
    if (count_of(r, n, block, sizeof block) != 1 || count_of(r, n, entry, sizeof entry) != 1 ||
        count_of(r, n, group, sizeof group) != 1 || count_of(r, n, rings, sizeof rings) != 3)
        return false;
    s->site = at, s->cont = cont, s->flow = flow, s->count = count, s->index_r12 = r12;
    return true;
}

constexpr size_t kStubSize = 96;
inline void build_stub(uint8_t* out, uint64_t fn, uint32_t count, uint64_t cont, uint64_t flow, bool index_r12 = false,
                       uint8_t** frame = nullptr, uint8_t** frame_end = nullptr)
{
    uint8_t* p = out;
    auto emit = [&](std::initializer_list<uint8_t> b) {
        for (uint8_t x : b) *p++ = x;
    };
    const uint8_t index = index_r12 ? 0xE0 : 0xF8;
    uint8_t* f = nullptr;
    emit({0x4C, 0x89, 0xE9});
    p = stub_frame::enter(p, flow, &f);
    emit({0x48, 0xB8});
    memcpy(p, &fn, 8), p += 8;
    emit({0xFF, 0xD0});
    p = stub_frame::leave(p);
    if (frame) *frame = f;
    if (frame_end) *frame_end = p;
    emit({0x4C, 0x89, 0xE9});
    emit({0x83, 0xF8, 0xFF});
    emit({0x74, 0x09});                           // je none
    emit({0x44, 0x8B, index});
    emit({0xFF, 0x25, 0x18, 0, 0, 0});
    emit({0x41, 0x8B, 0x85});
    memcpy(p, &count, 4), p += 4;
    emit({0x44, 0x8B, index});
    emit({0xFF, 0x25, 0x00, 0, 0, 0});
    memcpy(p, &flow, 8), p += 8;
    memcpy(p, &cont, 8), p += 8;
}

} // namespace breach_skip
