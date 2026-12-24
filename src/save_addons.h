#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace save_addons {

struct Text { // the game's string: _aligned_malloc'd
    uint8_t* ptr;
    uint32_t size, room;
};
struct Entry { // one addon in a save's job
    Text text, name;
};
struct Ring {
    Entry** data;
    uint32_t cap, head, count;
};
constexpr size_t kJobSize = 0x170; // what the game's save asks for

inline bool same(const Text& a, const char* p, size_t n) { return a.ptr && a.size == n && memcmp(a.ptr, p, n) == 0; }

inline Entry* entry(const Ring& r, uint32_t i) { return r.data && r.cap && r.count <= r.cap && i < r.count ? r.data[(uint64_t(r.head) + i) % r.cap] : nullptr; }

// Where in a job the addons' texts are, after the first one went in: the only list with one entry, whose text is that one's. 0: none or several.
inline size_t list_in(const uint8_t* job, const char* text, size_t size)
{
    size_t found = 0;
    for (size_t at = 8; at + sizeof(Ring) <= kJobSize; at += 8) {
        __try {
            Ring r;
            memcpy(&r, job + at, sizeof r);
            if (r.count != 1 || r.cap < 1 || r.cap > 1u << 20 || r.head >= r.cap) continue;
            const Entry* e = entry(r, 0);
            if (!e || !same(e->text, text, size)) continue;
            if (found) return 0;
            found = at;
        } __except (1) { // most of a job isn't a list
        }
    }
    return found;
}

struct Code {
    uintptr_t write = 0, submit = 0;
};
template <class End, class F> void each_call(End&& end_of, uintptr_t fn, F&& f)
{
    const uintptr_t end = end_of(fn);
    for (uintptr_t p = fn; end && p + 5 <= end; p++) {
        if (*reinterpret_cast<const uint8_t*>(p) != 0xE8) continue;
        int32_t to;
        memcpy(&to, reinterpret_cast<const void*>(p + 1), 4);
        if (const uintptr_t t = p + 5 + to; end_of(t)) f(t);
    }
}
template <class End> Code find_code(End&& end_of, uintptr_t save, uintptr_t walk)
{
    static const uint8_t given[] = {0xC6, 0x82, 0xB0, 0, 0, 0, 1};
    Code r;
    bool twice = false;
    std::vector<uintptr_t> seen;
    each_call(end_of, save, [&](uintptr_t t) {
        for (const uintptr_t s : seen)
            if (s == t) return;
        seen.push_back(t);
        const uintptr_t end = end_of(t);
        for (uintptr_t p = t; p + sizeof given <= end && p < t + 0x40; p++)
            if (memcmp(reinterpret_cast<const void*>(p), given, sizeof given) == 0) twice |= r.submit != 0, r.submit = t;
        bool writes = false;
        each_call(end_of, t, [&](uintptr_t u) { each_call(end_of, u, [&](uintptr_t v) { writes |= v == walk; }); });
        if (writes && t != walk) twice |= r.write != 0, r.write = t;
    });
    return twice || !r.write || !r.submit ? Code{} : r;
}

} // namespace save_addons

// serialize.cpp: work for its helper threads; the threads of a save help with the heaviest first. Null: no such threads.
void* helper_job(void (*work)(void*), void* arg, uint32_t weight);
void helper_job_end(void* job); // over when this returns; one that hadn't begun never begins
uint64_t save_files_job(uint64_t game); // save_files.cpp: the save's job as it is in the game object now; 0: unknown

void save_addons_begin(uint64_t game); // around the game's world save, game thread
void save_addons_end();
