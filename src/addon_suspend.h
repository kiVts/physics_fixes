#pragma once
// Addon scripts suspending this mod's parallel work for a while (addon_api.cpp: swml.physics_fixes.*). Pure code: the
// caller passes the time and takes a lock. A phase stays on the game's own path until the last suspension naming it
// ends or is released.
#include <algorithm>
#include <cstdint>
#include <vector>

namespace addon_suspend {

enum Phase { vehicle_logic, collision_dispatch, kPhases };
constexpr int kMinSeconds = 1, kMaxSeconds = 600;
constexpr size_t kMaxActive = 64;

struct Item {
    uint64_t handle, until_ms;
    bool phase[kPhases];
};

class Registry {
public:
    // 0 when no phase is named.
    uint64_t add(const bool (&phases)[kPhases], double seconds, uint64_t now)
    {
        if (std::none_of(phases, phases + kPhases, [](bool b) { return b; })) return 0;
        if (items_.size() >= kMaxActive) items_.erase(items_.begin());
        Item i{++next_, now + uint64_t(std::clamp(seconds, double(kMinSeconds), double(kMaxSeconds))) * 1000, {}};
        std::copy(phases, phases + kPhases, i.phase);
        items_.push_back(i);
        return i.handle;
    }
    bool release(uint64_t handle)
    {
        auto it = std::find_if(items_.begin(), items_.end(), [&](const Item& i) { return i.handle == handle; });
        if (it == items_.end()) return false;
        items_.erase(it);
        return true;
    }
    std::vector<Item> expire(uint64_t now)
    {
        std::vector<Item> gone;
        for (auto it = items_.begin(); it != items_.end();) {
            if (now >= it->until_ms) {
                gone.push_back(*it);
                it = items_.erase(it);
            } else {
                ++it;
            }
        }
        return gone;
    }
    // When the last suspension of `p` ends (0: none). Readers compare it with the time, so no lock is needed there.
    uint64_t until(Phase p) const
    {
        uint64_t u = 0;
        for (const Item& i : items_)
            if (i.phase[p]) u = std::max(u, i.until_ms);
        return u;
    }
    size_t size() const { return items_.size(); }

private:
    std::vector<Item> items_;
    uint64_t next_ = 0;
};

} // namespace addon_suspend
