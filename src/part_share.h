#pragma once
// One thread's list of small jobs, opened to the threads that have nothing left to do.
//
// The owner puts the list on the board, works on it itself and comes back when all of it is done. Another thread that is free
// takes a few jobs at a time from any open list. A thread counts itself in before it looks whether the list is still open, and
// the owner closes the list before it looks whether somebody is in: so nobody touches a list its owner has already left.
#include <atomic>
#include <cstdint>
#include <intrin.h>
#include <windows.h>

namespace part_share {

constexpr int kSlots = 17, kChunk = 4;

// Runner: made from a const Context& by each thread that works on a list, then called with one const Part& at a time.
template <class Context, class Part, class Runner> class Board {
public:
    // The thread `slot` does these jobs together with whoever comes. Returns the cycles the others spent on them.
    uint64_t share(int slot, const Context& context, const Part* parts, int count)
    {
        List& l = lists_[slot];
        l.context = &context;
        l.parts = parts;
        l.count.store(count, std::memory_order_relaxed);
        l.others.store(0, std::memory_order_relaxed);
        l.next.store(0, std::memory_order_relaxed);
        l.open.store(true); // sequentially consistent, as the three below: see above
        {
            Runner run(context);
            work(l, run);
        }
        l.open.store(false);
        for (uint32_t n = 0; l.in.load() != 0; ++n) n < 4096 ? _mm_pause() : static_cast<void>(SwitchToThread());
        return l.others.load(std::memory_order_relaxed);
    }
    // A free thread: works on the open lists. Returns the cycles it spent, 0 when there was nothing to do.
    uint64_t help()
    {
        uint64_t spent = 0;
        for (List& l : lists_) {
            if (!l.open.load(std::memory_order_relaxed) || l.next.load(std::memory_order_relaxed) >= l.count.load(std::memory_order_relaxed)) continue;
            l.in.fetch_add(1);
            if (l.open.load()) {
                const uint64_t t = __rdtsc();
                bool any;
                {
                    Runner run(*l.context);
                    any = work(l, run);
                }
                if (any) {
                    const uint64_t d = __rdtsc() - t;
                    l.others.fetch_add(d, std::memory_order_relaxed);
                    spent += d;
                }
            }
            l.in.fetch_sub(1);
        }
        return spent;
    }

private:
#pragma warning(push)
#pragma warning(disable : 4324) // padded on purpose: what many threads write lies on lines of its own
    struct alignas(64) List {
        const Context* context = nullptr;
        const Part* parts = nullptr;
        std::atomic<int> count{0};
        std::atomic<uint64_t> others{0};
        alignas(64) std::atomic<int> next{0};
        alignas(64) std::atomic<int> in{0};
        std::atomic<bool> open{false};
    };
#pragma warning(pop)
    bool work(List& l, Runner& run)
    {
        const int count = l.count.load(std::memory_order_relaxed);
        bool any = false;
        for (;;) {
            const int from = l.next.fetch_add(kChunk, std::memory_order_relaxed);
            if (from >= count) return any;
            any = true;
            for (int i = from, to = from + kChunk < count ? from + kChunk : count; i < to; ++i) run(l.parts[i]);
        }
    }
    List lists_[kSlots];
};

} // namespace part_share
