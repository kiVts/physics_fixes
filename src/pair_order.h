#pragma once
// How the collision pass's threads share the pairs. They took them in the list's order, eight at a time: a vehicle lying on
// eight pieces of ground is eight dear pairs in a row, all for one thread, while the others had nothing left to do. Now the
// pairs that took long in the last step go first, one by one and the longest before the others; the rest as before.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <utility>
#include <vector>

namespace pair_order {

constexpr int kChunk = 8;

class Sharing {
public:
    void long_first(bool on) { long_first_ = on; } // off: in the list's order, eight at a time
    // Before a pass: `count` pairs in the list, `threads` to share them.
    void begin(int count, int threads)
    {
        if (static_cast<int>(costs_.size()) < count) costs_.resize(size_t(count) + size_t(count) / 4);
        // A pair is long when eight of its kind would keep one thread for more than an eighth of its share.
        limit_ = std::max<uint64_t>(work_ / uint64_t(std::max(threads, 1)) / 64, kLeast);
        long_.clear();
        rest_.clear();
        next_long_.store(0, std::memory_order_relaxed);
        next_rest_.store(0, std::memory_order_relaxed);
    }
    // Pair i of the list, of these two objects. (A pair that moved in the list since is new here, for one step.)
    void add(int i, const void* a, const void* b)
    {
        const Cost& c = costs_[size_t(i)];
        if (long_first_ && c.a == a && c.b == b && c.cycles > limit_) long_.emplace_back(c.cycles, i);
        else rest_.push_back(i);
    }
    void ready()
    {
        std::sort(long_.begin(), long_.end(), [](const auto& x, const auto& y) { return x.first != y.first ? x.first > y.first : x.second < y.second; });
    }
    // Any thread, until it returns false: run(i) for each pair of its share.
    template <class Run> bool take(Run&& run)
    {
        const int l = next_long_.load(std::memory_order_relaxed) < static_cast<int>(long_.size()) ? next_long_.fetch_add(1, std::memory_order_relaxed)
                                                                                                 : static_cast<int>(long_.size());
        if (l < static_cast<int>(long_.size())) {
            run(long_[size_t(l)].second);
            return true;
        }
        const int count = static_cast<int>(rest_.size()), start = next_rest_.fetch_add(kChunk, std::memory_order_relaxed);
        if (start >= count) return false;
        for (int i = start, end = std::min(start + kChunk, count); i < end; ++i) run(rest_[size_t(i)]);
        return true;
    }
    // The thread that ran pair i: what it took.
    void note(int i, const void* a, const void* b, uint64_t cycles)
    {
        costs_[size_t(i)] = {a, b, static_cast<uint32_t>(std::min<uint64_t>(cycles, UINT32_MAX))};
    }
    // After a pass, or one the game ran itself on one thread: the work of all threads together.
    void end(uint64_t work) { work_ = work; }

    // Whether a pass is worth waking the threads for: many pairs, or few that took long last time.
    bool worth(int count, int min_pairs) const { return count >= min_pairs || (count > kChunk && work_ > kWorth); }

    size_t long_ones() const { return long_.size(); }
    uint64_t longest() const { return long_.empty() ? 0 : long_.front().first; } // as of the step before

private:
    static constexpr uint64_t kLeast = 10'000;  // cycles, ~3 us: below that a pair is not worth a turn of its own
    static constexpr uint64_t kWorth = 400'000; // ~0.1 ms
    struct Cost {
        const void* a = nullptr;
        const void* b = nullptr;
        uint32_t cycles = 0;
    };
    std::vector<Cost> costs_;                    // by place in the list
    std::vector<std::pair<uint64_t, int>> long_; // cycles, place
    std::vector<int> rest_;
    std::atomic<int> next_long_{0}, next_rest_{0};
    uint64_t work_ = 0, limit_ = kLeast;
    bool long_first_ = true;
};

} // namespace pair_order
