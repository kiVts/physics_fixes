#pragma once

#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace body_pass_filter {

inline constexpr uint32_t kCastSlots[] = {0x50, 0x60, 0x78, 0xa8, 0xc0, 0x190, 0x1a0, 0x1c0};

enum class CastCode { kNull, kThis, kUnknown };
inline CastCode cast_code(const uint8_t* c)
{
    if (c[0] == 0xe9) {
        int32_t d;
        std::memcpy(&d, c + 1, 4);
        c = c + 5 + d;
    }
    if (c[0] == 0x33 && c[1] == 0xc0 && c[2] == 0xc3) return CastCode::kNull;
    if (c[0] == 0x31 && c[1] == 0xc0 && c[2] == 0xc3) return CastCode::kNull;
    if (c[0] == 0x48 && (c[1] == 0x8b || c[1] == 0x89) && (c[2] == 0xc1 || c[2] == 0xc8) && c[3] == 0xc3) return CastCode::kThis;
    if (c[0] == 0x48 && c[1] == 0x8d && c[2] == 0x41 && c[4] == 0xc3) return CastCode::kThis;
    if (c[0] == 0x48 && c[1] == 0x8d && c[2] == 0x81 && c[7] == 0xc3) return CastCode::kThis;
    return CastCode::kUnknown;
}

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

inline uintptr_t ring_at(const Ring& r, uint32_t i)
{
    uintptr_t p;
    std::memcpy(&p, reinterpret_cast<const void*>(r.data + 8ull * ((static_cast<uint64_t>(r.head) + i) % r.cap)), 8);
    return p;
}

inline uintptr_t vtable_of(uintptr_t part)
{
    uintptr_t v;
    std::memcpy(&v, reinterpret_cast<const void*>(part), 8);
    return v;
}

struct Entry {
    std::vector<uintptr_t> seen;  // the ring's parts, in ring order, when the list was built
    std::vector<uintptr_t> kinds; // their vtables then (a part freed and another class made at its address is a change)
    std::vector<uintptr_t> fluid; // those that answer a cast, same order
    uint64_t used = 0;            // pass number of the last use (stale entries are dropped)
};

// Does the ring still hold exactly the parts of `e`, in that order, each of the same class?
inline bool same(const Ring& r, const Entry& e)
{
    if (r.count != e.seen.size()) return false;
    if (!r.count) return true;
    if (!r.data || !r.cap || r.count > r.cap) return false;
    for (uint32_t i = 0; i < r.count; i++) {
        const uintptr_t p = ring_at(r, i);
        if (p != e.seen[i] || vtable_of(p) != e.kinds[i]) return false;
    }
    return true;
}

template <class Answers> void rebuild(const Ring& r, Entry& e, Answers&& answers)
{
    e.seen.clear();
    e.kinds.clear();
    e.fluid.clear();
    for (uint32_t i = 0; i < r.count; i++) {
        const uintptr_t p = ring_at(r, i);
        e.seen.push_back(p);
        e.kinds.push_back(vtable_of(p));
        if (answers(p)) e.fluid.push_back(p);
    }
}

struct Stats {
    uint64_t passes = 0, filtered = 0, rebuilds = 0, parts = 0, kept = 0;
};

// Per-body lists, shared by the vehicle loop's threads (a body is in one vehicle, so one thread uses its entry at a time;
// the shard lock covers the map itself).
class Cache {
public:
    // Runs pass() with body's ring (at ring_field) narrowed to its fluid parts. A body whose parts all answer, or whose
    // ring is empty or unreadable, runs unchanged.
    template <class Answers, class Pass> void run(uintptr_t ring_field, uint64_t pass_no, Answers&& answers, Pass&& pass, Stats& st)
    {
        const Ring r = read_ring(ring_field);
        st.passes++;
        if (!r.count || !r.data || !r.cap || r.count > r.cap) {
            pass();
            return;
        }
        Shard& s = shard(ring_field);
        Entry* e;
        {
            std::lock_guard<std::mutex> lock(s.mu);
            e = &s.map[ring_field];
        }
        if (!same(r, *e)) {
            rebuild(r, *e, answers);
            st.rebuilds++;
        }
        e->used = pass_no;
        st.parts += r.count;
        st.kept += e->fluid.size();
        if (e->fluid.size() == r.count) {
            pass();
            return;
        }
        Ring narrow;
        narrow.data = reinterpret_cast<uintptr_t>(e->fluid.data());
        narrow.count = static_cast<uint32_t>(e->fluid.size());
        narrow.cap = narrow.count ? narrow.count : 1;
        narrow.head = 0;
        write_ring(ring_field, narrow);
        pass();
        write_ring(ring_field, r);
        st.filtered++;
    }

    // Entries not used since pass number `before` (their bodies are gone or not ticking): dropped. Between batches only.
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

} // namespace body_pass_filter
