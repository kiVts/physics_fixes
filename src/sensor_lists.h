#pragma once
// The addresses of the world's sensor source lists the scans have met (vehicle_mt.cpp copies each one every tick).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sensor_lists {

class Known {
public:
    explicit Known(size_t most) : most_(most) {}
    void add(uintptr_t list)
    {
        if (lists_.size() < most_ && std::find(lists_.begin(), lists_.end(), list) == lists_.end()) lists_.push_back(list);
    }
    // An earlier world's lists leave: they would keep the places of this world's.
    template <class InWorld> void keep(InWorld in_world)
    {
        lists_.erase(std::remove_if(lists_.begin(), lists_.end(), [&](uintptr_t a) { return !in_world(a); }), lists_.end());
    }
    const std::vector<uintptr_t>& lists() const { return lists_; }

private:
    size_t most_;
    std::vector<uintptr_t> lists_;
};

} // namespace sensor_lists
