#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace tree_hits {

inline int find_call(const uint8_t* code, size_t size)
{
    int found = -1;
    for (size_t i = 0; i + 5 + 13 + 22 <= size; i++) {
        const uint8_t* p = code + i;
        if (p[0] != 0xE8) continue;
        p += 5;
        if ((p[0] & 0xfe) != 0x48 || p[1] != 0x8b || (p[2] & 0xf8) != 0x48 || p[3] != 0x28) continue;
        if (memcmp(p + 4, "\x48\x8b\x01", 3)) continue;
        if ((p[7] & 0xfb) != 0x48 || p[8] != 0x8b || (p[9] & 0xf8) != 0xd0) continue;
        if (memcmp(p + 10, "\xff\x50\x20", 3)) continue;
        uint32_t body0, body1, zero0, zero1;
        const uint8_t* q = p + 13;
        if ((q[0] & 0xfe) != 0x48 || q[1] != 0xc7 || (q[2] & 0xf8) != 0x80 || q[11] != q[0] || q[12] != 0xc7 || q[13] != q[2]) continue;
        memcpy(&body0, q + 3, 4), memcpy(&zero0, q + 7, 4), memcpy(&body1, q + 14, 4), memcpy(&zero1, q + 18, 4);
        if (zero0 || zero1 || body1 != body0 + 8) continue;
        if (found >= 0) return -1;
        found = int(i);
    }
    return found;
}

using Hit = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

// The hits of the running step. note() on the physics thread, replay() on the thread that waited for the step.
class Notes {
public:
    static constexpr size_t kMost = 4096;       // more in one step than a world has hits: those go the game's way
    // Older than this: from a world that is gone (nobody waited for its last step; what the call names is gone with it).
    // A server has one world as long as it runs: never.
    uint64_t old_ms = 3000;

    std::atomic<uint32_t> waiter{0};            // the thread that waits for the steps; 0: not seen yet
    std::atomic<uint64_t> noted{0}, replayed{0}, old{0}, direct{0};

    // false: do it now (nobody waits for this step, or this is the thread that does).
    bool note(const uint64_t (&a)[6], uint64_t now)
    {
        const uint32_t w = waiter.load(std::memory_order_acquire);
        if (!w || w == GetCurrentThreadId() || on_this_stack(a)) return direct.fetch_add(1, std::memory_order_relaxed), false;
        AcquireSRWLockExclusive(&lock_);
        const bool room = list_.size() < kMost;
        if (room) {
            Note n;
            memcpy(n.a, a, sizeof n.a);
            n.at = now;
            list_.push_back(n);
            any_.store(true, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&lock_);
        (room ? noted : direct).fetch_add(1, std::memory_order_relaxed);
        return room;
    }

    // The step is over: the calls, in their order.
    void replay(Hit hit, uint64_t now)
    {
        if (!any_.load(std::memory_order_acquire)) return;
        std::vector<Note> list;
        AcquireSRWLockExclusive(&lock_);
        list.swap(list_);
        any_.store(false, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&lock_);
        for (const Note& n : list) {
            if (now - n.at > old_ms) {
                old.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            hit(n.a[0], n.a[1], n.a[2], n.a[3], n.a[4], n.a[5]);
            replayed.fetch_add(1, std::memory_order_relaxed);
        }
    }

private:
    struct Note { uint64_t a[6], at; };
    static bool on_this_stack(const uint64_t (&a)[6])
    {
        ULONG_PTR low, high;
        GetCurrentThreadStackLimits(&low, &high);
        for (int i = 0; i < 5; i++) // (the server's function has five arguments: the sixth is whatever lies there)
            if (a[i] >= low && a[i] < high) return true;
        return false;
    }
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<bool> any_{false};
    std::vector<Note> list_;
};

} // namespace tree_hits
