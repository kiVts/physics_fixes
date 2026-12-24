#pragma once
// Vehicles and objects come into the world, and leave it, a few at a time (arrivals.cpp hooks the game; this part is tested without it).
//
// The game's own unit is the group: whatever touches (boxes, and the ropes between vehicles) is put into one group and comes or goes together.
// Every 60 ticks it makes such groups of what came near a player or is too far away now, and reads the vehicles' files for the threads that
// load them. A group waits until all its vehicles are loaded and no tile is on its way, for as long as that takes, on its own; then all
// groups that are ready are taken over in one tick: the whole harbour at once.
//
// What is done here is what the game would do had the loads finished one after another:
//  - taking over: a group that has to wait for a later tick looks for the length of one call as if one of its vehicles were still being loaded.
//  - starting:    a vehicle whose files are to be read in a later pass looks for the length of one call as if it were loaded already; that pass is made at
//                 one of the next ticks instead of 60 ticks later.
//  - growing:     the game lets a new group take in whatever touches it, and reads those vehicles' files too, at once. Here it does that for one group after
//                 another, with its own function. A group that hasn't grown yet isn't taken over.
//  - leaving:     a group that has to wait is given back to the world the way the game does it when a player is near the group after all, and the
//                 next pass, at the next tick, finds it again. A group is never left half way: it would stand still without its ground.
// Whatever happens to a vehicle meanwhile (a save, a despawn, the player going away again) meets it in a state the game has anyway.
#include "save_arriving.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace arrivals {

using save_arriving::Ring;

struct Load { // the background load of a vehicle
    const void* vtable;
    volatile int32_t done;
    uint32_t pad;
    uint8_t mutex[0x50];
};
struct Instance { // a vehicle as it is in the world, or on its way there
    uint8_t removed, pad[3];
    uint32_t id;
    void* vehicle;
    int32_t state; // 2 loading, 6 loaded and waiting for its group, 5 in the world, 3 leaving, 0 gone
    uint32_t pad2;
    Load* load;
};
struct Record { // a vehicle the world knows, loaded or not
    uint8_t removed, pad[3];
    uint32_t id, group_id;
    int32_t state;
    uint8_t pad2[0x60];
    double pos[3];
    uint8_t pad3[0x4c];
    uint8_t fresh;
    uint8_t always;
    uint8_t pad4[10];
    Instance* instance;
    uint8_t pad5[0x30];
    float distance;
};
struct Object {
    int32_t state; // 1 on its way, 4 in the world, 3 leaving, 0 gone
    uint8_t pad[0x94];
    uint32_t id;
    float distance;
};
struct Group {
    Ring<uint32_t> object_ids, vehicle_ids;
    double offset[3];
    float margin, pad;
    Ring<Object*> objects;
    Ring<Record*> vehicles;
    double lo[3], hi[3];
};
struct Pass {
    float near_player, start_radius2, pad0, leave_radius2; // the game's distances
    float around;                                          // so far from a player's tile a group finds what touches it
    uint8_t pad1[0x14];
    Ring<Group*> arriving, leaving, moving;
    uint8_t pad2[0x10];
    int32_t countdown;
};
static_assert(offsetof(Load, mutex) == 0x10);
static_assert(offsetof(Instance, vehicle) == 8 && offsetof(Instance, state) == 0x10 && offsetof(Instance, load) == 0x18);
static_assert(offsetof(Record, pos) == 0x70 && offsetof(Record, fresh) == 0xd4 && offsetof(Record, always) == 0xd5 && offsetof(Record, instance) == 0xe0 && offsetof(Record, distance) == 0x118);
static_assert(offsetof(Object, id) == 0x98 && offsetof(Object, distance) == 0x9c);
static_assert(offsetof(Group, vehicle_ids) == 0x18 && offsetof(Group, offset) == 0x30 && offsetof(Group, margin) == 0x48);
static_assert(offsetof(Group, hi) == offsetof(Group, lo) + 0x18);
static_assert(offsetof(Group, objects) == 0x50 && offsetof(Group, vehicles) == 0x68 && offsetof(Group, lo) == 0x80 && sizeof(Group) == 0xb0);
static_assert(offsetof(Pass, start_radius2) == 4 && offsetof(Pass, leave_radius2) == 0xc && offsetof(Pass, around) == 0x10 && offsetof(Pass, arriving) == 0x28);
static_assert(offsetof(Pass, leaving) == 0x40 && offsetof(Pass, moving) == 0x58 && offsetof(Pass, countdown) == 0x80);

constexpr int32_t kLoading = 2, kInWorld = 5, kObjectInWorld = 4;
constexpr uint32_t kMostGroups = 65536, kMostVehicles = 65536, kMostObjects = 1u << 20;

inline bool sane(const Pass& p) { return p.arriving.sane(kMostGroups) && p.leaving.sane(kMostGroups) && p.moving.sane(kMostGroups); }
inline bool sane(const Group* g) { return g && g->objects.sane(kMostObjects) && g->vehicles.sane(kMostVehicles); }
inline bool all_sane(const Pass& p)
{
    if (!sane(p)) return false;
    for (const Ring<Group*>* r : {&p.arriving, &p.leaving})
        for (uint32_t i = 0; i < r->count; i++)
            if (!sane((*r)[i])) return false;
    return true;
}

// Would the game take the group over in this call? (Its own test.)
inline bool ready(const Group& g)
{
    for (uint32_t i = 0; i < g.vehicles.count; i++) {
        const Instance* v = g.vehicles[i]->instance;
        if (v && v->state == kLoading && (!v->load || !v->load->done)) return false;
    }
    return true;
}

// The game's look for who comes says of each vehicle it reads that it isn't fresh any more. Its other reader, a group that takes in what touches it, forgets
// that: such a vehicle is put away without its state, and comes back as if it had just been spawned, with its place in the file added once more to where it
// is (loose pieces, in each other then, are pushed out). Rare in the game alone; here most vehicles are read that way. -> how many
inline uint32_t not_fresh(const Ring<Group*>& arriving)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < arriving.count; i++) {
        const Group* g = arriving[i];
        if (!sane(g)) continue;
        for (uint32_t k = 0; k < g->vehicles.count; k++)
            if (Record* v = g->vehicles[k]; v && v->instance && v->fresh) v->fresh = 0, n++;
    }
    return n;
}

// What a group costs, guessed from what it holds, and corrected by what the last ones took.
struct Cost {
    double vehicle_ms, part_us, object_ms;
    double factor = 1;
    double guess(uint32_t vehicles, uint64_t parts, uint32_t objects) const
    {
        return factor * raw(vehicles, parts, objects);
    }
    double raw(uint32_t vehicles, uint64_t parts, uint32_t objects) const { return vehicles * vehicle_ms + double(parts) * part_us / 1000 + objects * object_ms; }
    void learn(double raw_ms, double took_ms)
    {
        if (raw_ms < 0.5) return; // too little to tell
        factor = std::clamp(factor * 0.7 + 0.3 * took_ms / raw_ms, 0.2, 60.0); // 60: five file accesses a vehicle on a disk that needs 10 ms and more for each
    }
};

struct Item { // a group (or a vehicle to be read) that could be dealt with in this tick
    double distance = 0, ms = 0;
    bool overdue = false; // waited long enough: before the others
    bool now = false;     // out: in this tick
};
// The nearest first, as long as the time lasts; one at least, whatever it costs.
inline int pick(std::vector<Item>& items, double budget_ms)
{
    std::vector<uint32_t> order(items.size());
    for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        if (items[a].overdue != items[b].overdue) return items[a].overdue;
        return items[a].distance < items[b].distance;
    });
    double left = budget_ms;
    int n = 0;
    for (const uint32_t i : order) {
        if (n && items[i].ms > left) continue; // a smaller one further away may still fit
        items[i].now = true;
        left -= items[i].ms;
        n++;
    }
    return n;
}

struct Step {
    static constexpr size_t kIn = 0x1000, kRunning = 0xb0; // the task is part of the scene; set when it is handed to its thread, 0 again when its run is over
    const uint8_t* scene = nullptr;
    uint8_t* task = nullptr;
    bool find(uint8_t* in, uintptr_t vtable) // the one object of the task's class in the scene
    {
        if (in == scene) return task != nullptr;
        scene = in, task = nullptr;
        int n = 0;
        for (size_t i = 0; in && vtable && i < kIn; i += 8)
            if (*reinterpret_cast<const uintptr_t*>(in + i) == vtable) task = in + i, n++;
        if (n != 1) task = nullptr;
        return task != nullptr;
    }
    bool running() const { return task && *const_cast<const volatile uint8_t*>(task + kRunning) != 0; }
};

// The ground stays until everybody has left it. A player who jumps away leaves up to 25 tiles behind; the game puts one away every 6 ticks, and
// looks for those that have to leave within 60: what stands on a tile that goes first falls until then (and is stored where it is then). Here the tiles
// wait, from the jump until nobody has to leave any more, 600 ticks at most.
struct Ground {
    static constexpr int kMost = 600;
    enum { kNobody, kJumped, kLeaving } state = kNobody;
    int held = 0; // ticks
    void jumped() { state = kJumped; }
    void looked() { if (state == kJumped) state = kLeaving; } // who has to leave is known now
    void tick(bool somebody_left_to_go)
    {
        if (somebody_left_to_go && state == kNobody) state = kLeaving;
        if (!somebody_left_to_go && state == kLeaving) state = kNobody;
        held = state == kNobody ? 0 : std::min(held + 1, kMost);
    }
    bool stays() const { return state != kNobody && held < kMost; }
};

// What a tick may cost. A big vehicle costs several ticks' share at once; the ticks after it do nothing until that is made good, so the world keeps
// its pace on average and has time to catch up between two of them.
struct Credit {
    static constexpr double kMostDebt = 20; // shares: after the largest ship the others don't wait for seconds
    double share = 0, left = 0;
    void begin(double ms) { share = left = ms; }
    void tick(double ms) // a new tick, with this share
    {
        share = ms;
        left = std::max(std::min(left, 0.0) + share, -kMostDebt * share);
    }
    void spend(double ms) { left -= ms; }
    bool open() const { return left > 0; }
    int closed_for() const { return open() || share <= 0 ? 0 : static_cast<int>(-left / share) + 1; } // ticks
};

// The middle of a group's box, and how far it reaches from there.
inline const double* place(const Group& g, double (&middle)[3])
{
    for (int k = 0; k < 3; k++) middle[k] = (g.lo[k] + g.hi[k]) / 2;
    return middle;
}
inline double reach(const Group& g)
{
    double r2 = 0;
    for (int k = 0; k < 3; k++) r2 += (g.hi[k] - g.lo[k]) * (g.hi[k] - g.lo[k]) / 4;
    return std::sqrt(r2);
}

// Groups that have taken in all that touches them. A group that was put together with another one afterwards, or took in more, has another box: it
// has to look around again. (Told by the box and not by a mark, because the game frees a group it puts into another one. Whoever uses this has to say
// keep_only() before new groups are made: a new one can get the place of a freed one, and have the very same box.)
class Grown {
public:
    bool has(const Group* g) const
    {
        for (const Entry& e : all_)
            if (e.group == g) return memcmp(e.box, g->lo, sizeof e.box) == 0;
        return false;
    }
    void add(const Group* g)
    {
        Entry n{g, {}};
        memcpy(n.box, g->lo, sizeof n.box);
        for (Entry& e : all_)
            if (e.group == g) return void(e = n);
        all_.push_back(n);
    }
    void keep_only(const Ring<Group*>& ring) // the others are gone
    {
        std::erase_if(all_, [&](const Entry& e) {
            for (uint32_t i = 0; i < ring.count; i++)
                if (ring[i] == e.group) return false;
            return true;
        });
    }
    void clear() { all_.clear(); }
    size_t count() const { return all_.size(); }

private:
    struct Entry {
        const Group* group;
        double box[6];
    };
    std::vector<Entry> all_;
};

// One vehicle that is never loaded, for the groups that have to wait. Its load's lock is a free one of the kind a real load has.
struct StillLoading {
    Record record{};
    Instance instance{};
    alignas(16) uint8_t load[0xb8]{};
    Record* entry = &record;
    StillLoading()
    {
        record.instance = &instance;
        instance.state = kLoading;
        instance.load = reinterpret_cast<Load*>(load);
    }
    StillLoading(const StillLoading&) = delete;
};

// Hides groups behind it for the length of a call. The group's own list of vehicles isn't touched, only what the group says it is.
class Hidden {
public:
    explicit Hidden(StillLoading& one) : one_(one) {}
    void hide(Group* g)
    {
        kept_.push_back({g, g->vehicles});
        g->vehicles = Ring<Record*>{&one_.entry, 1, 0, 1, 0};
    }
    void show() // after the call; a group the call dealt with isn't among them: it saw a vehicle still loading in each
    {
        for (const Kept& k : kept_) k.group->vehicles = k.vehicles;
        kept_.clear();
    }
    size_t count() const { return kept_.size(); }

private:
    struct Kept {
        Group* group;
        Ring<Record*> vehicles;
    };
    StillLoading& one_;
    std::vector<Kept> kept_;
};

// A leaving group given back to the world, as the game does when a player is near it after all: its objects are in the world's list again,
// its vehicles are in the world. The caller takes the (empty) group out of the ring with the game's own function.
template <class PushObject> void stay(Group& g, PushObject&& push)
{
    for (uint32_t i = 0; i < g.objects.count; i++) {
        g.objects[i]->state = kObjectInWorld;
        push(g.objects[i]);
    }
    for (uint32_t i = 0; i < g.vehicles.count; i++) {
        Instance* v = g.vehicles[i]->instance;
        if (v && v->vehicle) v->state = kInWorld;
    }
}
// Can it be given back? The game's own way back needs every vehicle to be there.
inline bool can_stay(const Group& g)
{
    for (uint32_t i = 0; i < g.vehicles.count; i++) {
        const Record* r = g.vehicles[i];
        if (!r || !r->instance || !r->instance->vehicle) return false;
    }
    return true;
}

inline const uint8_t* distance_function(const uint8_t* code, size_t n)
{
    static constexpr uint8_t site[] = {0x4D, 0x8D, 0x4C, 0x24, 0x70, 0x4D, 0x8B, 0x47, 0x10, 0x49, 0x8B, 0xD5, 0xE8};
    const uint8_t* found = nullptr;
    for (size_t i = 0; i + sizeof site + 4 <= n; i++) {
        if (memcmp(code + i, site, sizeof site) != 0) continue;
        if (found) return nullptr;
        int32_t rel;
        memcpy(&rel, code + i + sizeof site, 4);
        found = code + i + sizeof site + 4 + rel;
    }
    return found;
}
inline bool is_distance_function(const uint8_t* fn)
{
    static constexpr uint8_t a[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x4C, 0x89, 0x74, 0x24, 0x20, 0xF3, 0x0F, 0x10, 0x1D};
    static constexpr uint8_t b[] = {0x45, 0x33, 0xF6, 0x8B, 0x9A, 0xD0, 0x01, 0x00, 0x00};
    static constexpr uint8_t c[] = {0xF2, 0x0F, 0x10, 0x52, 0x48, 0xF2, 0x41, 0x0F, 0x5C, 0x51, 0x08, 0xF2, 0x0F, 0x10, 0x42, 0x50, 0xF2,
                                    0x41, 0x0F, 0x5C, 0x41, 0x10, 0xF2, 0x0F, 0x10, 0x4A, 0x40, 0xF2, 0x41, 0x0F, 0x5C, 0x09};
    if (memcmp(fn, a, sizeof a) != 0 || memcmp(fn + sizeof a + 4, b, sizeof b) != 0) return false;
    for (size_t i = sizeof a + 4 + sizeof b; i < 0xa0; i++)
        if (memcmp(fn + i, c, sizeof c) == 0) return true;
    return false;
}

// Did a player jump (a teleport, a new life) since the last tick? Then everything around them changes, and the game's next look at who has to come
// and go would be up to 60 ticks away; meanwhile the ground goes, one tile in six ticks.
struct Jumps {
    static constexpr double kFar = 300; // metres in a tick
    struct Place {
        const uint8_t* player;
        double at[3];
    };
    std::vector<Place> last, now;
    bool any(const Ring<const uint8_t*>& players)
    {
        bool jumped = false;
        now.clear();
        if (players.sane(4096))
            for (uint32_t i = 0; i < players.count; i++) {
                if (!players[i]) continue;
                Place p{players[i], {}};
                memcpy(p.at, players[i] + 0x40, sizeof p.at);
                for (const Place& l : last) {
                    if (l.player != p.player) continue;
                    double d2 = 0;
                    for (int k = 0; k < 3; k++) d2 += (p.at[k] - l.at[k]) * (p.at[k] - l.at[k]);
                    jumped |= d2 > kFar * kFar;
                }
                now.push_back(p);
            }
        last.swap(now);
        return jumped;
    }
};

} // namespace arrivals

bool arrivals_ground_stays();               // fast_spawn.cpp, before a tile is put away: not yet, something on it has to leave first
void arrivals_spawning_screen();            // fast_spawn.cpp, every frame of the local player's Spawning screen: nobody sees a long tick, all at once is faster
uint32_t vehicle_part_count(const void* v); // serialize.cpp: how many parts a vehicle has (0: unknown)
