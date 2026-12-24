#pragma once

#include "breach_skip.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace breach_skip {

class Shared {
public:
    static constexpr uint32_t kTag = 0x80000000u;
    static constexpr size_t kBlockUsed = 0x14; // of kBlockSize; the rest is padding

    void(__fastcall* free_array)(void*) = nullptr;

    std::atomic<int64_t> lists{0}, arrays{0}, bytes{0}; // now: entries that share, arrays they share, the arrays' bytes
    std::atomic<int64_t> instead{0};                    // bytes of the arrays the sharing entries had, or would have now

    static bool is_shared(const Ring& list) { return (list.cap & kTag) != 0; }

    // Groups [from, to) of the body's list were just found to have nothing to remove.
    void share(const uint8_t* body, const Ring& groups, uint32_t from, uint32_t to)
    {
        if (from >= to) return;
        Lock lock(slots_[index_of(body)]);
        for (uint32_t g = from; g < to; g++) {
            const Ring* group = load<const Ring*>(groups.data + size_t((groups.first + g) % groups.cap) * 8);
            for (uint32_t e = 0; e < group->count; e++) {
                Ring* list = entry_of(*group, e);
                if (is_shared(*list) || !list->count || !steppable(*list)) continue;
                Head* a = find_or_add(lock.s, body, *list);
                if (!a) return; // no memory: the lists stay as they are
                uint8_t* old = const_cast<uint8_t*>(list->data);
                a->refs++;
                list->data = blocks_of(a), list->cap = kTag | a->n, list->first = 0;
                lists.fetch_add(1, std::memory_order_relaxed);
                instead.fetch_add(game_bytes(a->n), std::memory_order_relaxed);
                free_array(old);
            }
        }
    }

    // The game's cleanup is about to walk groups [start, end) of the body's list.
    void before_cleanup(const uint8_t* body, const Ring& groups, uint32_t start)
    {
        if (!lists.load(std::memory_order_relaxed) || !groups.cap) return;
        Lock lock(slots_[index_of(body)]);
        if (++lock.s.call == 0) lock.s.call = 1;
        for (uint32_t g = start; g < groups.count; g++) {
            const Ring* group = load<const Ring*>(groups.data + size_t((groups.first + g) % groups.cap) * 8);
            for (uint32_t e = 0; group && group->cap && e < group->count; e++) {
                Ring* list = entry_of(*group, e);
                if (!list || !is_shared(*list)) continue;
                Head* a = head_of(*list);
                if (a->call != lock.s.call) a->call = lock.s.call, drop_repaired(lock.s, a); // once per call
                if (list->count == a->n) continue;
                instead.fetch_add(game_bytes(a->n) - game_bytes(list->count), std::memory_order_relaxed);
                list->count = a->n, list->cap = kTag | a->n;
                if (!a->n) forget(lock.s, list, a);
            }
        }
    }

    // The game is about to free this group.
    void release(Ring* group)
    {
        if (!lists.load(std::memory_order_relaxed) || !group || !group->cap) return;
        for (uint32_t e = 0; e < group->count; e++) {
            Ring* list = entry_of(*group, e);
            if (!list || !is_shared(*list)) continue;
            Head* a = head_of(*list);
            Lock lock(slots_[a->slot]);
            forget(lock.s, list, a);
        }
    }

    // For verify_every and the tests: how many of the body's shared lists aren't as they were left (somebody wrote to a shared
    // array, or to a list that points at one).
    uint32_t check(const uint8_t* body, const Ring& groups)
    {
        if (!lists.load(std::memory_order_relaxed) || !groups.cap) return 0;
        Lock lock(slots_[index_of(body)]);
        uint32_t wrong = 0;
        for (uint32_t g = 0; g < groups.count; g++) {
            const Ring* group = load<const Ring*>(groups.data + size_t((groups.first + g) % groups.cap) * 8);
            for (uint32_t e = 0; group && group->cap && e < group->count; e++) {
                const Ring* list = entry_of(*group, e);
                if (!list || !is_shared(*list)) continue;
                Head* a = head_of(*list);
                wrong += list->first != 0 || list->cap != (kTag | a->n) || list->count != a->n || a->sum != sum_of(a);
            }
        }
        return wrong;
    }

private:
    struct Head { // in front of the blocks of a shared array
        Head* next;          // others in the same place of the table
        const uint8_t* body; // whose groups they are
        uint64_t hash;
        uint32_t refs, slot; // lists that point here; the slot whose table it is in
        uint32_t n, size;    // blocks now, and as it was made
        uint32_t call, sum;  // the before_cleanup call that looked at its parts; its blocks' sum, for check()
    };
    static_assert(sizeof(Head) == 0x30, "the blocks stay aligned to 16 bytes");
    struct Slot {
        std::atomic<bool> busy{false};
        uint32_t call = 0, n = 0;
        std::vector<Head*> table;   // by hash, a power of two
    };
    struct Lock {
        Slot& s;
        explicit Lock(Slot& slot) : s(slot)
        {
            bool expected = false;
            for (uint32_t i = 1; !s.busy.compare_exchange_weak(expected, true, std::memory_order_acquire); i++, expected = false)
                if (i % 256 == 0) std::this_thread::yield(); // the thread that frees a removed body may hold it and not be running
        }
        ~Lock() { s.busy.store(false, std::memory_order_release); }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;
    };
    static constexpr size_t kSlots = 1024;
    Slot slots_[kSlots];

    static uint32_t index_of(const uint8_t* body)
    {
        return static_cast<uint32_t>((reinterpret_cast<uintptr_t>(body) >> 4) * 0x9e3779b97f4a7c15ull >> 54);
    }
    static Ring* entry_of(const Ring& group, uint32_t e)
    {
        return const_cast<Ring*>(load<const Ring*>(group.data + size_t((group.first + e) % group.cap) * 8));
    }
    static uint8_t* blocks_of(Head* a) { return reinterpret_cast<uint8_t*>(a + 1); }
    static Head* head_of(const Ring& list) { return reinterpret_cast<Head*>(const_cast<uint8_t*>(list.data)) - 1; }
    static uint32_t sum_of(Head* a) // of what the game set in the blocks
    {
        uint64_t h = a->n;
        for (uint32_t b = 0; b < a->n; b++) {
            const uint8_t* p = blocks_of(a) + size_t(b) * kBlockSize;
            h = mix(mix(h, load<uint64_t>(p)), load<uint64_t>(p + 8) ^ uint64_t(load<uint32_t>(p + 16)) << 24);
        }
        return uint32_t(h ^ h >> 32);
    }
    static int64_t head_bytes(const Head* a) { return int64_t(sizeof(Head) + size_t(a->size) * kBlockSize); }
    static int64_t game_bytes(uint32_t n) // about what the game's own list of n blocks takes: its array doubles from 16 on
    {
        if (!n) return 0;
        int64_t cap = 16;
        while (cap < n) cap *= 2;
        return cap * int64_t(kBlockSize);
    }
    static uint64_t mix(uint64_t h, uint64_t v)
    {
        h = (h ^ v) * 0x9e3779b97f4a7c15ull;
        return h ^ h >> 32;
    }

    // The body's shared array with this list's blocks: one that is there, or a new copy (null: no memory).
    Head* find_or_add(Slot& s, const uint8_t* body, const Ring& list)
    {
        const auto at = [&](uint32_t b) { return list.data + size_t((list.first + b) % list.cap) * kBlockSize; };
        uint64_t h = mix(reinterpret_cast<uintptr_t>(body), list.count);
        for (uint32_t b = 0; b < list.count; b++) {
            const uint8_t* p = at(b);
            h = mix(mix(h, load<uint64_t>(p)), load<uint64_t>(p + 8) ^ uint64_t(load<uint32_t>(p + 16)) << 24);
        }
        if (!s.table.empty())
            for (Head* a = s.table[h & (s.table.size() - 1)]; a; a = a->next) {
                bool same = a->hash == h && a->body == body && a->n == list.count;
                for (uint32_t b = 0; same && b < list.count; b++) same = !memcmp(blocks_of(a) + size_t(b) * kBlockSize, at(b), kBlockUsed);
                if (same) return a;
            }
        auto* a = static_cast<Head*>(malloc(sizeof(Head) + size_t(list.count) * kBlockSize));
        if (!a) return nullptr;
        *a = Head{nullptr, body, h, 0, static_cast<uint32_t>(&s - slots_), list.count, list.count, 0, 0};
        for (uint32_t b = 0; b < list.count; b++) memcpy(blocks_of(a) + size_t(b) * kBlockSize, at(b), kBlockSize);
        a->sum = sum_of(a);
        if (s.n >= s.table.size()) {
            std::vector<Head*> old(s.table.empty() ? 16 : s.table.size() * 2, nullptr);
            old.swap(s.table);
            for (Head* x : old)
                while (x) {
                    Head* next = x->next;
                    link(s, x);
                    x = next;
                }
        }
        link(s, a);
        s.n++;
        arrays.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(head_bytes(a), std::memory_order_relaxed);
        return a;
    }
    static void link(Slot& s, Head* a)
    {
        Head*& to = s.table[a->hash & (s.table.size() - 1)];
        a->next = to, to = a;
    }
    static void unlink(Slot& s, Head* a)
    {
        Head** p = &s.table[a->hash & (s.table.size() - 1)];
        while (*p != a) p = &(*p)->next;
        *p = a->next;
    }
    // Takes the blocks of repaired parts out, in place. What is left is not looked for again (its hash is no list's).
    static void drop_repaired(Slot& s, Head* a)
    {
        uint8_t* blocks = blocks_of(a);
        uint32_t w = 0;
        for (uint32_t b = 0; b < a->n; b++) {
            const uint8_t* block = blocks + size_t(b) * kBlockSize;
            if (load<uint32_t>(load<const uint8_t*>(load<const uint8_t*>(block)) + kPartDamage) == 0) continue;
            if (w != b) memcpy(blocks + size_t(w) * kBlockSize, block, kBlockSize);
            w++;
        }
        if (w == a->n) return;
        unlink(s, a);
        a->n = w, a->body = nullptr, a->sum = sum_of(a);
        link(s, a);
    }
    // The list no longer points at a and is the empty list the game's cleanup leaves. The array goes with its last list.
    void forget(Slot& s, Ring* list, Head* a)
    {
        lists.fetch_sub(1, std::memory_order_relaxed);
        instead.fetch_sub(game_bytes(list->count), std::memory_order_relaxed);
        list->data = nullptr, list->cap = 0, list->first = 0, list->count = 0;
        if (--a->refs) return;
        unlink(s, a);
        arrays.fetch_sub(1, std::memory_order_relaxed);
        bytes.fetch_sub(head_bytes(a), std::memory_order_relaxed);
        free(a);
        if (--s.n == 0) std::vector<Head*>().swap(s.table); // the last wreck here is gone
    }
};

constexpr size_t kDestroySize = 181;
constexpr uint32_t kDestroyCalls[] = {0x44, 0x5b, 0x70, 0x88}; // offsets of the E8s: free, delete, free, free
constexpr uint64_t kDestroyHash = 0xd517637df090bcc8ull;

// free_array, release: the cleanup's own free of a list's array and its sized delete; the destructor must call the same.
inline bool is_group_destroy(const uint8_t* fn, uintptr_t at, uintptr_t free_array, uintptr_t release)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < kDestroySize; i++) {
        uint8_t b = fn[i];
        for (uint32_t c : kDestroyCalls)
            if (i > c && i < c + 5) b = 0;
        h = (h ^ b) * 0x100000001b3ull;
    }
    if (h != kDestroyHash) return false;
    for (uint32_t c : kDestroyCalls)
        if (at + c + 5 + intptr_t(load<int32_t>(fn + c + 1)) != (c == kDestroyCalls[1] ? release : free_array)) return false;
    return true;
}

} // namespace breach_skip
