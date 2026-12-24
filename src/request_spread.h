#pragma once
// Vehicle requests spread over ticks (serialize.cpp): the pure part, separate for the test.
//
// A player who joins asks for every vehicle of the world in one bundle, and when many vehicles appear at once every player asks for all of
// them in one tick. The host answers everything that came in within one tick: with 77 vehicles there one join stopped a server for
// 140-170 ms, for all its players. Here a pass (all bundles of a tick) answers as many vehicles as fit a budget; the
// other requests are taken out of their bundles and put back into the same player's next ones. Only requests for a vehicle's data are
// held back: they read the vehicle and answer the player, nothing else, so one that is answered some ticks later is one that came
// some ticks later. Everything else a player asks or does stays where it is.
//
// The requests stay the game's own objects; only their pointers move between its rings. A request in one of our lists belongs to
// nobody else; put back into a bundle it is the game's again and ends with it.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace request_spread {

struct Ring { // the game's: element i at data[(head + i) % cap]
    uint8_t** data;
    uint32_t cap, head, count, pad;
};
static_assert(sizeof(Ring) == 0x18);
constexpr size_t kPeer = 0x10, kRequests = 0x18; // of a bundle
constexpr size_t kKind = 8, kVehicle = 0x10;     // of a request
constexpr uint32_t kVehicleData = 0x1b;
// Passes after which a player who sends nothing is taken for gone. Long, for nobody asks again: a player whose PC stands still while it
// loads (a minute, on a slow one) and comes back would never see those vehicles. What waits for one who has left costs a few bytes.
constexpr uint64_t kForgotten = 60000;

template <class T> inline T at(const uint8_t* p, size_t offset)
{
    T v;
    std::memcpy(&v, p + offset, sizeof v);
    return v;
}
inline bool sound(const Ring& r) { return !r.count || (r.data && r.cap && r.count <= r.cap && r.head < r.cap); }
inline Ring& requests_of(uint8_t* bundle) { return *reinterpret_cast<Ring*>(bundle + kRequests); }
inline uint8_t* get(const Ring& r, uint32_t i) { return r.data[(uint64_t(r.head) + i) % r.cap]; }

struct Budget {
    uint32_t vehicles = 64; // a pass
    uint64_t parts = 40000; // their components together; the first vehicle always fits
};

// How many components fit a pass, from what the last passes took: a slow PC answers fewer in a tick than a fast one.
class Pace {
public:
    explicit Pace(double target_ms = 10) : target_(target_ms) {}
    // a vehicle's share of the budget: its components, and what every vehicle costs whatever its size
    static uint64_t weight(uint64_t parts) { return 300 + parts; }
    // What a pass may take: the target, or a fifth of the time since vehicle requests were last answered (or none waited), 100 ms at most. On a
    // host whose ticks take 270 ms the target alone would be a vehicle a tick, four a second; the same for a player who joins on
    // a slow PC and sends seldom.
    double allowed(double since_ms) const { return std::max(target_, std::min(since_ms / 5, 100.0)); }
    uint64_t budget(double since_ms = 0) const
    {
        const double n = allowed(since_ms) / each_;
        return n < 1 ? 1 : n > 1e9 ? uint64_t(1e9) : uint64_t(n);
    }
    // one pass: its weight and how long all its bundles took
    void took(uint64_t weight, double ms)
    {
        if (!weight || !(ms > 0)) return;
        const double now = ms / double(weight);
        each_ += (now - each_) * (now > each_ ? 0.5 : 0.2); // dearer than thought: at once; cheaper: step by step
        each_ = each_ < 1e-6 ? 1e-6 : each_ > 0.1 ? 0.1 : each_;
    }
    double each() const { return each_; }

private:
    double target_, each_ = 0.004;
};

class Spread {
public:
    uint64_t held_back = 0, put_back = 0, lost = 0; // requests
    uint64_t used = 0, vehicles = 0;                 // of the last pass: what its vehicles come to, and how many

    // Before the first bundle of a pass is worked off. parts(vehicle id): its components; 0: there is no such vehicle (any more), which is
    // answered with nothing and costs nothing.
    // room(size): memory of the kind the rings are made of, drop(p) gives it back. False: some ring isn't as expected; nothing was changed.
    template <class Parts, class Room, class Drop> bool pass(const Ring& bundles, const Budget& budget, Parts&& parts, Room&& room, Drop&& drop)
    {
        ++pass_;
        used = vehicles = 0;
        if (!sound(bundles)) return false;
        bool any = !waiting_.empty();
        for (uint32_t i = 0; i < bundles.count; ++i) {
            uint8_t* b = get(bundles, i);
            if (!b || !sound(requests_of(b))) return false;
            const Ring& r = requests_of(b);
            for (uint32_t k = 0; k < r.count; ++k) {
                const uint8_t* q = get(r, k);
                if (!q) return false;
                any |= at<uint32_t>(q, kKind) == kVehicleData;
            }
        }
        if (!any) return true;

        std::unordered_set<uint32_t> now;
        const auto fits = [&](uint32_t id) {
            if (now.count(id)) return true; // written once for all who ask in this pass
            const uint64_t n = parts(id);
            if (!n) return true;
            if (now.size() >= budget.vehicles || (!now.empty() && used + n > budget.parts)) return false;
            used += n;
            now.insert(id);
            return true;
        };
        // first those that wait already, of players who sent something in this tick: the players in turns, each one's oldest first, so
        // that one who joins and waits for hundreds doesn't keep the others from a vehicle that has just appeared. Who was left
        // out the longest begins: the first vehicle always fits.
        std::vector<std::vector<uint8_t*>> back(bundles.count);
        struct Turn {
            uint16_t peer;
            uint32_t bundle;
            Waiting* w;
            bool done = false;
        };
        std::vector<Turn> turns;
        if (!waiting_.empty()) {
            std::unordered_set<uint16_t> seen;
            for (uint32_t i = 0; i < bundles.count; ++i) {
                const uint16_t peer = at<uint16_t>(get(bundles, i), kPeer);
                const auto w = waiting_.find(peer);
                if (w == waiting_.end() || !seen.insert(peer).second) continue;
                w->second.seen = pass_;
                turns.push_back({peer, i, &w->second});
            }
            std::stable_sort(turns.begin(), turns.end(), [](const Turn& a, const Turn& b) { return a.w->served < b.w->served; });
        }
        for (bool more = true; more;) {
            more = false;
            for (Turn& t : turns) {
                if (t.done || t.w->requests.empty()) continue;
                uint8_t* q = t.w->requests.front();
                if (!fits(at<uint32_t>(q, kVehicle))) {
                    t.done = true;
                    continue;
                }
                t.w->requests.pop_front(), --count_;
                back[t.bundle].push_back(q);
                t.w->served = pass_;
                more = true;
            }
        }
        for (Turn& t : turns) { // and whoever waits for one of the same vehicles
            auto& of = t.w->requests;
            const auto rest = std::stable_partition(of.begin(), of.end(), [&](uint8_t* q) { return !now.count(at<uint32_t>(q, kVehicle)); });
            back[t.bundle].insert(back[t.bundle].end(), rest, of.end());
            count_ -= size_t(of.end() - rest);
            of.erase(rest, of.end());
            if (of.empty()) waiting_.erase(t.peer);
        }
        for (uint32_t i = 0; i < bundles.count; ++i) {
            uint8_t* b = get(bundles, i);
            Ring& r = requests_of(b);
            const uint16_t peer = at<uint16_t>(b, kPeer);
            // the new ones that don't fit, out; the others keep their order. A player's own ones that wait go first.
            uint32_t kept = 0;
            for (uint32_t k = 0; k < r.count; ++k) {
                uint8_t* q = get(r, k);
                if (at<uint32_t>(q, kKind) == kVehicleData && !fits(at<uint32_t>(q, kVehicle))) {
                    waits(peer).requests.push_back(q), ++count_;
                    ++held_back;
                    continue;
                }
                r.data[(uint64_t(r.head) + kept++) % r.cap] = q;
            }
            r.count = kept;
            size_t put = 0;
            while (put < back[i].size() && append(r, back[i][put], room, drop)) ++put;
            put_back += put;
            if (put < back[i].size()) { // no memory: they go on waiting
                auto& of = waits(peer).requests;
                of.insert(of.begin(), back[i].begin() + ptrdiff_t(put), back[i].end());
                count_ += back[i].size() - put;
            }
        }
        vehicles = now.size();
        forget();
        return true;
    }

    size_t waiting() const { return count_; }
    // Another world or session: nobody waits for these any more. The few bytes of each request stay behind.
    void clear()
    {
        lost += count_;
        count_ = 0;
        waiting_.clear();
    }

private:
    struct Waiting {
        std::deque<uint8_t*> requests; // the oldest first
        uint64_t seen = 0;             // the last pass with something from this player
        uint64_t served = 0;           // the last pass that answered one of these; at first the one they began to wait in
    };
    Waiting& waits(uint16_t peer)
    {
        const auto [it, fresh] = waiting_.try_emplace(peer);
        if (fresh) it->second.served = pass_;
        it->second.seen = pass_;
        return it->second;
    }
    template <class Room, class Drop> static bool append(Ring& r, uint8_t* q, Room&& room, Drop&& drop)
    {
        if (r.count == r.cap) {
            const uint32_t cap = r.cap ? r.cap * 2 : 32;
            auto** data = static_cast<uint8_t**>(room(size_t(cap) * 8));
            if (!data) return false;
            for (uint32_t i = 0; i < r.count; ++i) data[i] = get(r, i);
            if (r.data) drop(r.data);
            r.data = data, r.cap = cap, r.head = 0;
        }
        r.data[(uint64_t(r.head) + r.count++) % r.cap] = q;
        return true;
    }
    void forget()
    {
        for (auto it = waiting_.begin(); it != waiting_.end();) {
            if (pass_ - it->second.seen <= kForgotten) {
                ++it;
                continue;
            }
            lost += it->second.requests.size(), count_ -= it->second.requests.size();
            it = waiting_.erase(it);
        }
    }

    std::unordered_map<uint16_t, Waiting> waiting_; // by who asked
    size_t count_ = 0;                              // all of them
    uint64_t pass_ = 0;
};

} // namespace request_spread
