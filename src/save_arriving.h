#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace save_arriving {

template <class T> struct Ring { // the game's list: data, room, first, how many
    T* data;
    uint32_t cap, head, count, pad;
    T& operator[](uint32_t i) const { return data[(head + i) % cap]; }
    bool sane(uint32_t most) const { return !count || (data && cap && count <= cap && count <= most); }
};
static_assert(sizeof(Ring<void*>) == 0x18);

struct Vehicle { // an entry of the world's list
    uint8_t removed, pad[3];
    uint32_t id;
    void* body;
    int32_t state;
};
static_assert(offsetof(Vehicle, body) == 8 && offsetof(Vehicle, state) == 0x10);
constexpr int32_t kMade = 1, kLoading = 2, kInWorld = 5, kLoaded = 6; // 3 leaving, 0 gone
inline bool on_its_way(const Vehicle& v) { return v.state == kMade || v.state == kLoading || v.state == kLoaded; }

class OutOfSave {
public:
    uint32_t begin(Ring<Vehicle*>& ring, uint32_t most = 65536) // -> how many are left out
    {
        if (ring_ || !ring.sane(most)) return 0;
        std::vector<Vehicle*> in;
        out_.clear();
        for (uint32_t i = 0; i < ring.count; i++) (ring[i] && on_its_way(*ring[i]) ? out_ : in).push_back(ring[i]);
        if (out_.empty()) return 0;
        ring_ = &ring, data_ = ring.data, all_.clear(), kept_ = static_cast<uint32_t>(in.size());
        for (uint32_t i = 0; i < ring.count; i++) all_.push_back(ring[i]);
        in.insert(in.end(), out_.begin(), out_.end());
        for (uint32_t i = 0; i < ring.count; i++) ring[i] = in[i];
        ring.count = kept_;
        return static_cast<uint32_t>(out_.size());
    }
    // As it was. false: somebody changed the list meanwhile, which no save does; the ones left out are at its end then. `room`: the game's own, (ring, room).
    template <class Room> bool end(Room&& room)
    {
        if (!ring_) return true;
        Ring<Vehicle*>& ring = *ring_;
        ring_ = nullptr;
        if (ring.data == data_ && ring.count == kept_) {
            ring.count = static_cast<uint32_t>(all_.size());
            for (uint32_t i = 0; i < ring.count; i++) ring[i] = all_[i];
            return true;
        }
        for (Vehicle* v : out_) {
            if (ring.count == ring.cap) room(&ring, std::max(ring.cap * 2, 32u));
            ring.count++;
            ring[ring.count - 1] = v;
        }
        return false;
    }

private:
    Ring<Vehicle*>* ring_ = nullptr;
    Vehicle** data_ = nullptr;
    std::vector<Vehicle*> all_, out_;
    uint32_t kept_ = 0;
};

} // namespace save_arriving

void save_arriving_begin(uint64_t save); // serialize.cpp, right before and after the game's world save, on its thread; the save's first argument
void save_arriving_end();
