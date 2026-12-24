#pragma once
// Which vehicles' hull tasks have to follow which: what one vehicle's hull pass shares with another's.
//
// The game runs all hull tasks one after the other on one thread, vehicle by vehicle. Nearly everything a task touches is its own
// vehicle's; the exceptions are all in the pass over the vehicle's doors:
//   - a door dock that is docked moves air, water and their contents between a compartment of its own vehicle and one of the other's;
//   - an open door writes the flow through it into one list of the world, by which characters in doorways are pushed, and takes and
//     gives oil and radiation from and to the world outside.
// So of two docked vehicles the later one's tasks start when the earlier one's are done, and vehicles with an open door go one after
// the other. All others run at once. Everything then sees and leaves the same numbers as on the game's one thread.
//
// The door pass is found in the game's code by its bytes, and the places of the fields are read from it (find_doors). Pure otherwise,
// for hull_order_test.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hull_order {

// The fields of the door pass.
struct Doors {
    uint32_t body = 0;    // in a body: what the hull pass gets
    uint32_t list = 0;
    uint8_t side[2] = {}; // in a door: the compartments on both sides (null: outside)
    uint8_t part = 0;     // in a door: the door component's own record
    uint8_t open = 0, dock = 0, partner = 0; // in that: is it open, can it dock, the record of the door it is docked to
    uint8_t partner_door = 0;                // in the partner's record: its door
};

// Bytes with ?? as holes, compared at one place.
struct Shape {
    std::vector<int> bytes; // -1: a hole
    explicit Shape(const char* text)
    {
        for (const char* s = text; *s;) {
            if (*s == ' ') { ++s; continue; }
            const auto hex = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
            bytes.push_back(*s == '?' ? -1 : hex(s[0]) * 16 + hex(s[1]));
            s += 2;
        }
    }
    bool at(const uint8_t* p) const
    {
        for (size_t i = 0; i < bytes.size(); ++i)
            if (bytes[i] >= 0 && p[i] != uint8_t(bytes[i])) return false;
        return true;
    }
    // the only place in [from, from + n), or null
    const uint8_t* only(const uint8_t* from, size_t n) const
    {
        const uint8_t* hit = nullptr;
        for (size_t i = 0; i + bytes.size() <= n; ++i)
            if (from[i] == uint8_t(bytes[0]) && at(from + i)) {
                if (hit) return nullptr;
                hit = from + i;
            }
        return hit;
    }
};

// `run`: the hull task's own function (its first bytes); `pass`: the code of the hull pass it calls (n bytes, its fragments behind it).
// null: found; else what isn't as expected.
inline const char* find_doors(const uint8_t* run, const uint8_t* pass, size_t n, Doors& d)
{
    const auto u32 = [](const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; };
    static const Shape task("48 8B 89 B8 00 00 00 48 81 C1 ?? ?? 00 00");
    const uint8_t* t = task.only(run, 0x30);
    if (!t) return "the hull task doesn't hand its body over as expected";
    static const Shape head("8B 86 ?? ?? 00 00 41 03 C7 F7 B6 ?? ?? 00 00 48 8B 86 ?? ?? 00 00 48 8B 3C D0 48 8B 47 ?? 80 78 ?? 00 0F 84");
    const uint8_t* h = head.only(pass, n);
    if (!h) return "the hull pass doesn't go through the doors as expected";
    static const Shape one("48 8B 5F ?? 66 0F 6E 70 54"), other("48 8B 7F ?? F2 0F 59 CA");
    static const Shape dock("80 78 ?? 00 74 ?? 48 8B 48 ?? 48 85 C9 74 ?? 80 79 ?? 00 0F 84 ?? ?? ?? ?? 48 8B 41 ??");
    const size_t rest = n - size_t(h - pass);
    const uint8_t *a = one.only(h, rest), *b = other.only(h, rest), *k = dock.only(h, rest);
    if (!a || !b || !k) return "a door's sides or its dock aren't read as expected";
    d.body = u32(t + 10);
    d.list = u32(h + 18);
    d.part = h[29], d.open = h[32];
    d.side[0] = a[3], d.side[1] = b[3];
    d.dock = k[2], d.partner = k[9], d.partner_door = k[28];
    if (u32(h + 2) != d.list + 0xc || u32(h + 11) != d.list + 8) return "the doors aren't kept in a ring as expected";
    if (k[17] != d.open || d.body >= 0x4000 || d.list >= 0x4000) return "the door fields aren't as expected";
    return nullptr;
}

// What one vehicle's doors mean for the order.
struct Vehicle {
    uintptr_t key = 0;
    bool open = false;             // it has an open door
    std::vector<uintptr_t> docked; // its docked doors and the doors they are docked to
    void begin(uintptr_t k) { key = k, open = false, docked.clear(); }
    void read(uintptr_t body, const Doors& d) // one body's doors (the caller guards against bad memory)
    {
        const auto ptr = [](uintptr_t a) { return *reinterpret_cast<const uintptr_t*>(a); };
        const uintptr_t ring = body + d.body + d.list, data = ptr(ring);
        const uint32_t capacity = *reinterpret_cast<const uint32_t*>(ring + 8), first = *reinterpret_cast<const uint32_t*>(ring + 0xc),
                       count = *reinterpret_cast<const uint32_t*>(ring + 0x10);
        if (!data || !capacity || count > capacity) return;
        for (uint32_t i = 0; i < count; ++i) {
            const uintptr_t door = ptr(data + size_t((first + i) % capacity) * 8);
            if (!door || (!ptr(door + d.side[0]) && !ptr(door + d.side[1]))) continue;
            const uintptr_t part = ptr(door + d.part);
            if (!part) continue;
            if (*reinterpret_cast<const uint8_t*>(part + d.open)) open = true;
            const uintptr_t partner = *reinterpret_cast<const uint8_t*>(part + d.dock) ? ptr(part + d.partner) : 0;
            if (!partner) continue;
            docked.push_back(door);
            if (const uintptr_t theirs = ptr(partner + d.partner_door)) docked.push_back(theirs);
        }
    }
};

// The vehicles of a tick as they come; for each the ones before it that have to be done first.
class Order {
public:
    const std::vector<uintptr_t>& add(const Vehicle& v)
    {
        if (!seen_.insert(v.key).second) { // it was here already: the next tick
            seen_.clear(), of_door_.clear(), last_open_ = 0;
            seen_.insert(v.key);
        }
        after_.clear();
        const auto follow = [&](uintptr_t k) {
            if (k && k != v.key && std::find(after_.begin(), after_.end(), k) == after_.end()) after_.push_back(k);
        };
        for (uintptr_t door : v.docked) { // the last one that had to do with this door; that one followed those before it
            uintptr_t& k = of_door_[door];
            follow(k);
            k = v.key;
        }
        if (v.open) follow(last_open_), last_open_ = v.key;
        return after_;
    }

private:
    std::unordered_set<uintptr_t> seen_;
    std::unordered_map<uintptr_t, uintptr_t> of_door_;
    uintptr_t last_open_ = 0;
    std::vector<uintptr_t> after_;
};

// The tasks waiting for a thread: a vehicle's in order on one thread, vehicles beside each other unless one follows another.
// Not locked: the caller is.
template <class Task> class Queue {
public:
    // after: the vehicles that have to be done first (those that have no tasks any more don't count). true: a thread is wanted.
    bool put(uintptr_t key, Task task, const std::vector<uintptr_t>* after)
    {
        auto [it, fresh] = groups_.try_emplace(key);
        Group& g = it->second;
        // Through with the tick before (all its tasks are taken, and the tick only goes on when they are done), but its thread isn't back in
        // next() yet: for the order it is a new one.
        const bool through = !fresh && g.at == g.tasks.size() && g.followers.empty();
        if ((fresh || through) && after)
            for (uintptr_t k : *after) {
                auto before = groups_.find(k);
                if (k == key || before == groups_.end()) continue;
                before->second.followers.push_back(key), ++g.waits;
            }
        g.tasks.push_back(task);
        if (g.running || g.waits || g.tasks.size() > 1) return false;
        ready_.push_back(key);
        return true;
    }
    bool ready() const { return !ready_.empty(); }
    uintptr_t take()
    {
        const uintptr_t key = ready_.front();
        ready_.erase(ready_.begin());
        groups_.find(key)->second.running = true;
        return key;
    }
    // The next task of a vehicle taken before; false: it has none left, and the vehicles that waited for it are ready (how many: *freed).
    bool next(uintptr_t key, Task* task, int* freed)
    {
        auto it = groups_.find(key);
        Group& g = it->second;
        if (g.at < g.tasks.size() && g.waits) { // the next tick's already, and another vehicle goes first: ready when that one is through
            g.running = false, *freed = 0;
            return false;
        }
        if (g.at < g.tasks.size()) {
            *task = g.tasks[g.at++];
            return true;
        }
        const std::vector<uintptr_t> followers = std::move(g.followers);
        groups_.erase(it);
        *freed = 0;
        for (auto k = followers.rbegin(); k != followers.rend(); ++k) {
            Group& f = groups_.find(*k)->second; // it has a task: it waits
            if (--f.waits == 0 && !f.running) ready_.insert(ready_.begin(), *k), ++*freed; // before the others: it is an earlier vehicle than they are
        }
        return false;
    }

private:
    struct Group {
        std::vector<Task> tasks;
        size_t at = 0;
        bool running = false;
        int waits = 0;
        std::vector<uintptr_t> followers;
    };
    std::unordered_map<uintptr_t, Group> groups_;
    std::vector<uintptr_t> ready_;
};

} // namespace hull_order
