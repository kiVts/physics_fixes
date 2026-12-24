#pragma once
#include "fall_guard_core.h"

#include <cstdint>
#include <cstring>
#include <unordered_map>

namespace frozen_hold {

using fall_guard::kBodyAngVel;
using fall_guard::kBodyLinVel;
using fall_guard::kDisableSimulation;
using fall_guard::kHostMoved;
using fall_guard::kObjActivation;
using fall_guard::kObjFlags;
using fall_guard::kObjOrigin;
using fall_guard::kObjShape;
using fall_guard::kObjType;
using fall_guard::kObjUser;
using fall_guard::kRigidType;
using fall_guard::kStaticOrKinematic;
constexpr double kMovedM = 0.25;     // the game posted it somewhere else: its wheel ticks again
constexpr uint64_t kGraceScans = 64; // a held body missing from the world this long is gone
constexpr uint64_t kForeignScans = 600; // another world stepping alone this long: ours is gone, its records too

// A frozen vehicle's wheel sphere: its rigid body and the scene object that must still own it.
struct Want {
    const void* body;
    const void* user;
};
inline bool want_less(const Want& a, const Want& b) { return a.body < b.body || (a.body == b.body && a.user < b.user); }
inline bool want_same(const Want& a, const Want& b) { return a.body == b.body && a.user == b.user; }

// A body to take: dynamic, simulated by this PC (not static / kinematic, not a host-moved copy), simulating now
// (activation 1-4: one another guard holds already is left alone).
inline bool may_take(int type, int flags, int activation)
{
    return type == kRigidType && !(flags & kStaticOrKinematic) && !(flags & kHostMoved) && activation >= 1 && activation <= 4;
}

// Whether (body, user) is listed: want sorted by want_less.
inline bool listed(const Want* want, size_t n, const void* body, const void* user)
{
    size_t lo = 0, hi = n;
    const Want key{body, user};
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (want_less(want[mid], key)) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && want_same(want[lo], key);
}

class Hold {
public:
    struct Held {
        const void* user; // its owner and shape when taken: a body freed and another made at the same address is told
        const void* shape; // apart by these and forgotten, never written
        double pos[3];
        int activation;
        uint64_t seen;
    };
    // One pass over a world's collision objects (physics thread, between steps). want: sorted by want_less.
    void scan(const void* world, const uint8_t* const* objs, int n, const Want* want, size_t nwant)
    {
        if (!held_.empty() && world != world_) { // another world: this one's records stay as they are
            if (++foreign_ < kForeignScans) return;
            gone_ += held_.size(); // ours hasn't stepped for a long while: gone with its bodies
            held_.clear();
        }
        world_ = world;
        foreign_ = 0;
        scan_no_++;
        for (int i = 0; i < n; i++) {
            uint8_t* o = const_cast<uint8_t*>(objs[i]);
            if (!o) continue;
            const void* user = rd<const void*>(o, kObjUser);
            if (!held_.empty()) {
                auto it = held_.find(o);
                if (it != held_.end()) {
                    Held& h = it->second;
                    h.seen = scan_no_;
                    if (user != h.user || rd<const void*>(o, kObjShape) != h.shape) {
                        held_.erase(it); // another body at this address
                        gone_++;
                        continue;
                    }
                    if (rd<int>(o, kObjActivation) != kDisableSimulation) {
                        held_.erase(it); // the game changed its activation itself: no longer ours
                        lost_++;
                        continue;
                    }
                    const double* p = reinterpret_cast<const double*>(o + kObjOrigin);
                    const double dx = p[0] - h.pos[0], dy = p[1] - h.pos[1], dz = p[2] - h.pos[2];
                    const bool moved = !(dx * dx + dy * dy + dz * dz <= kMovedM * kMovedM);
                    if (!listed(want, nwant, o, h.user) || moved) {
                        wr<int>(o, kObjActivation, h.activation); // its vehicle runs again (or the game moved it)
                        held_.erase(it);
                        released_++;
                    }
                    continue;
                }
            }
            if (!listed(want, nwant, o, user)) continue;
            if (!may_take(rd<int>(o, kObjType), rd<int>(o, kObjFlags), rd<int>(o, kObjActivation))) {
                skipped_++;
                continue;
            }
            Held h;
            h.user = user;
            h.shape = rd<const void*>(o, kObjShape);
            memcpy(h.pos, o + kObjOrigin, sizeof h.pos);
            h.activation = rd<int>(o, kObjActivation);
            h.seen = scan_no_;
            double* v = reinterpret_cast<double*>(o + kBodyLinVel);
            double* a = reinterpret_cast<double*>(o + kBodyAngVel);
            v[0] = v[1] = v[2] = 0;
            a[0] = a[1] = a[2] = 0;
            wr<int>(o, kObjActivation, kDisableSimulation);
            held_[o] = h;
            taken_++;
        }
        // bodies missing from the world: kept a while (one taken out and put back is still ours), then forgotten,
        // never touched again
        for (auto it = held_.begin(); it != held_.end();)
            it = scan_no_ - it->second.seen > kGraceScans ? (gone_++, held_.erase(it)) : std::next(it);
    }
    size_t held() const { return held_.size(); }
    uint64_t take_taken() { return take(taken_); }
    uint64_t take_released() { return take(released_); }
    uint64_t take_lost() { return take(lost_); }
    uint64_t take_gone() { return take(gone_); }
    uint64_t take_skipped() { return take(skipped_); }

private:
    static uint64_t take(uint64_t& v)
    {
        const uint64_t r = v;
        v = 0;
        return r;
    }
    template <typename T> static T rd(const uint8_t* p, size_t off)
    {
        T v;
        memcpy(&v, p + off, sizeof v);
        return v;
    }
    template <typename T> static void wr(uint8_t* p, size_t off, T v) { memcpy(p + off, &v, sizeof v); }
    std::unordered_map<const uint8_t*, Held> held_;
    const void* world_ = nullptr;
    uint64_t scan_no_ = 0, foreign_ = 0, taken_ = 0, released_ = 0, lost_ = 0, gone_ = 0, skipped_ = 0;
};

} // namespace frozen_hold
