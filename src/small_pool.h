#pragma once
#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace small_pool {

constexpr size_t kSlabSize = 64 * 1024; // = VirtualAlloc's granularity, so a block's slab is its address & ~0xffff
constexpr uint32_t kSlabHdr = 64;
constexpr uint32_t kClassSize[] = {48,  64,  80,  96,  112, 128,  160,  192,  224,  256,  320,  384,
                                   448, 512, 640, 768, 1024, 1280, 1536, 2048, 2560, 3072, 4096};
constexpr int kClasses = sizeof(kClassSize) / sizeof(kClassSize[0]);
constexpr int kPools = 64; // threads beyond that share (still correct: every pool has its lock)
constexpr uint32_t kKeepBytes = 8192; // of a size class, by one thread
struct Pool;
struct Slab {
    Slab *next, *prev; // the class's partial list
    void* free;        // freed blocks
    Pool* pool;
    uint32_t cls, live, used, cap; // used: blocks handed out from the never-used end
    bool listed;
};
static_assert(sizeof(Slab) <= kSlabHdr, "slab header");
struct Pool {
    SRWLOCK lock = SRWLOCK_INIT;
    Slab* partial[kClasses] = {};
    uint32_t slabs = 0;
    uint64_t blocks = 0;
    uint8_t apart[64] = {}; // threads that write side by side use neighbours: not in one cache line
};
struct Kept {
    void* head[kClasses];
    uint32_t bytes[kClasses];
};
inline Pool g_pools[kPools];
inline std::atomic<int> g_next_pool{0};
inline thread_local Pool* tl_pool = nullptr;
inline thread_local Kept tl_kept{};

inline void unlink(Slab* s)
{
    if (s->prev) s->prev->next = s->next;
    else s->pool->partial[s->cls] = s->next;
    if (s->next) s->next->prev = s->prev;
    s->next = s->prev = nullptr;
    s->listed = false;
}

inline void link(Slab* s)
{
    Slab*& head = s->pool->partial[s->cls];
    s->prev = nullptr;
    s->next = head;
    if (head) head->prev = s;
    head = s;
    s->listed = true;
}

inline Slab* slab_of(void* block) { return reinterpret_cast<Slab*>(reinterpret_cast<uintptr_t>(block) & ~(kSlabSize - 1)); }

// `size` bytes; nullptr: too many for a pool, or no memory. mine: one this thread kept will do.
inline void* take(size_t size, bool mine)
{
    int c = 0;
    while (c < kClasses && kClassSize[c] < size) c++;
    if (c == kClasses) return nullptr;
    if (mine) {
        if (void* block = tl_kept.head[c]) {
            tl_kept.head[c] = *static_cast<void**>(block);
            tl_kept.bytes[c] -= kClassSize[c];
            return block;
        }
    }
    Pool* pl = tl_pool;
    if (!pl) pl = tl_pool = &g_pools[g_next_pool.fetch_add(1) % kPools];
    AcquireSRWLockExclusive(&pl->lock);
    Slab* s = pl->partial[c];
    if (!s) {
        s = static_cast<Slab*>(VirtualAlloc(nullptr, kSlabSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!s) {
            ReleaseSRWLockExclusive(&pl->lock);
            return nullptr;
        }
        s->free = nullptr;
        s->pool = pl;
        s->cls = c, s->live = 0, s->used = 0, s->cap = (kSlabSize - kSlabHdr) / kClassSize[c];
        link(s);
        pl->slabs++;
    }
    uint8_t* block;
    if (s->free) {
        block = static_cast<uint8_t*>(s->free);
        s->free = *reinterpret_cast<void**>(block);
    } else {
        block = reinterpret_cast<uint8_t*>(s) + kSlabHdr + static_cast<size_t>(s->used++) * kClassSize[c];
    }
    s->live++;
    pl->blocks++;
    if (!s->free && s->used == s->cap) unlink(s); // full
    ReleaseSRWLockExclusive(&pl->lock);
    return block;
}

// Any thread's block. mine: this thread may keep it (it counts as in use until flush()).
inline void give(void* block, bool mine)
{
    Slab* s = slab_of(block);
    if (mine) { // its class doesn't change while the slab is there, and the slab is there while a block of it is out
        const uint32_t c = s->cls;
        if (tl_kept.bytes[c] + kClassSize[c] <= kKeepBytes) {
            *static_cast<void**>(block) = tl_kept.head[c];
            tl_kept.head[c] = block;
            tl_kept.bytes[c] += kClassSize[c];
            return;
        }
    }
    Pool* pl = s->pool; // set once when the slab was made; the slab stays until its pool frees it under this lock
    void* release = nullptr;
    AcquireSRWLockExclusive(&pl->lock);
    *static_cast<void**>(block) = s->free;
    s->free = block;
    s->live--;
    pl->blocks--;
    if (!s->listed) link(s); // was full
    if (s->live == 0 && (s->next || s->prev)) { // empty, and not the class's last partial slab
        unlink(s);
        pl->slabs--;
        release = s;
    }
    ReleaseSRWLockExclusive(&pl->lock);
    if (release) VirtualFree(release, 0, MEM_RELEASE);
}

inline void flush()
{
    for (int c = 0; c < kClasses; c++) {
        void* block = tl_kept.head[c];
        tl_kept.head[c] = nullptr;
        tl_kept.bytes[c] = 0;
        while (block) {
            void* next = *static_cast<void**>(block);
            give(block, false);
            block = next;
        }
    }
}

inline void stats(uint32_t& slabs, uint64_t& blocks)
{
    slabs = 0;
    blocks = 0;
    for (Pool& pl : g_pools) {
        AcquireSRWLockShared(&pl.lock);
        slabs += pl.slabs;
        blocks += pl.blocks;
        ReleaseSRWLockShared(&pl.lock);
    }
}

} // namespace small_pool
