// Physics Fixes: the large-block cache behind [render] big_pool (render_mt.cpp). Blocks of 64 KB and up by
// power-of-two class, at most kKeep per class and kCap bytes in all; anything else goes to Windows as before.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace big_pool {

constexpr size_t kMin = 64 * 1024; // smallest block taken
constexpr size_t kHdr = 64;        // bytes before the user part (the caller's header lives there)
// 64 KB << 0..5 (up to 2 MB: render prep's largest, harbour 2 LP). Bigger requests (the joins' 15 MB stream buffers,
// world loads) go to Windows as before: they touch a little of a lot of fresh pages, which a reused block would have
// to zero in full.
constexpr int kClasses = 6;
constexpr size_t kKeep = 16, kCap = 48ull << 20;

constexpr size_t kHeapFreshFrom = 0xFE000;
constexpr size_t kZeroFrom = 1000 * 1024;
static_assert(kZeroFrom + 256 <= kHeapFreshFrom, "zero every block the heap would have given fresh pages");

inline int size_class(size_t size) // the smallest class holding size bytes, or -1 (too big)
{
    for (int c = 0; c < kClasses; c++)
        if (size <= (kMin << c)) return c;
    return -1;
}

struct Pool {
    struct Class {
        SRWLOCK lock = SRWLOCK_INIT;
        void* free[kKeep] = {};
        size_t n = 0;
    };
    Class cls[kClasses];
    std::atomic<size_t> cached{0};
    std::atomic<uint64_t> hits{0}, fresh{0}, kept{0}, released{0};

    // A raw block with kHdr + size bytes (user part at raw + kHdr), or nullptr (not ours: size, alignment or no memory)
    void* take(size_t size, size_t align)
    {
        const int c = size_class(size);
        if (c < 0 || size < kMin || align > kHdr) return nullptr;
        const size_t cap = kMin << c;
        void* raw = nullptr;
        AcquireSRWLockExclusive(&cls[c].lock);
        if (cls[c].n) raw = cls[c].free[--cls[c].n];
        ReleaseSRWLockExclusive(&cls[c].lock);
        if (raw) {
            cached.fetch_sub(cap, std::memory_order_relaxed);
            hits.fetch_add(1, std::memory_order_relaxed);
            if (size >= kZeroFrom) memset(static_cast<uint8_t*>(raw) + kHdr, 0, size);
            return raw;
        }
        raw = VirtualAlloc(nullptr, cap + kHdr, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (raw) fresh.fetch_add(1, std::memory_order_relaxed);
        return raw;
    }
    // A block from take(size) back: kept for the next take of its class, or released
    void give(void* raw, size_t size)
    {
        const int c = size_class(size);
        const size_t cap = c >= 0 ? kMin << c : 0;
        bool keep = false;
        if (c >= 0 && cached.load(std::memory_order_relaxed) + cap <= kCap) {
            AcquireSRWLockExclusive(&cls[c].lock);
            if (cls[c].n < kKeep) cls[c].free[cls[c].n++] = raw, keep = true;
            ReleaseSRWLockExclusive(&cls[c].lock);
        }
        if (keep) {
            cached.fetch_add(cap, std::memory_order_relaxed);
            kept.fetch_add(1, std::memory_order_relaxed);
        } else {
            VirtualFree(raw, 0, MEM_RELEASE);
            released.fetch_add(1, std::memory_order_relaxed);
        }
    }
};

} // namespace big_pool
