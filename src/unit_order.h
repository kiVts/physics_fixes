#pragma once
// The order the vehicle loop's threads take the units in: the one that took longest in the last ticks first. The loop is over
// when the last unit is, so a long one started late keeps everybody waiting. The number of parts, which decided before, says
// little: a small vehicle with a heavy script takes longer than a ship without one.
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace unit_order {

// How long each unit took, by the id of its first vehicle.
class Times {
public:
    // After the loop: a unit that ran.
    void note(uint32_t id, int cost, uint64_t cycles)
    {
        if (!cycles) return; // not run in this tick
        Entry& e = units_[id];
        // Part of a tick's time is waiting and luck: a quarter of the way each tick. A new unit starts at what it took.
        e.cycles = e.seen ? e.cycles + (static_cast<int64_t>(cycles) - static_cast<int64_t>(e.cycles)) / 4 : cycles;
        e.seen = tick_;
        all_cycles_ += cycles;
        all_cost_ += static_cast<uint64_t>(std::max(cost, 1));
    }
    void end_tick()
    {
        if (all_cost_) per_cost_ = all_cycles_ / all_cost_;
        all_cycles_ = all_cost_ = 0;
        if (++tick_ % 256 == 0) std::erase_if(units_, [&](const auto& u) { return tick_ - u.second.seen > 256; });
    }
    // Before the loop: what it will take. One not seen yet: as its parts say.
    uint64_t expected(uint32_t id, int cost) const
    {
        const auto it = units_.find(id);
        return it != units_.end() ? it->second.cycles : per_cost_ * static_cast<uint64_t>(std::max(cost, 1));
    }
    bool known() const { return !units_.empty(); }
    size_t size() const { return units_.size(); }

private:
    struct Entry {
        uint64_t cycles = 0, seen = 0;
    };
    std::unordered_map<uint32_t, Entry> units_;
    uint64_t tick_ = 1, all_cycles_ = 0, all_cost_ = 0, per_cost_ = 1;
};

// `order`: the units' numbers, as they are to be taken. Units that are expected to take the same stay in their order.
inline void longest_first(std::vector<int>& order, const std::vector<uint64_t>& expected)
{
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return expected[size_t(a)] > expected[size_t(b)]; });
}

} // namespace unit_order
