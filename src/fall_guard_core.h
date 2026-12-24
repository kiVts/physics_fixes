#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>

namespace fall_guard {

constexpr double kDeepM = -2500.0, kFallMps = -300.0, kMovedM = 1.0;
constexpr uint64_t kGraceScans = 64, kForeignScans = 600;
// btCollisionObject / btRigidBody (double precision; the offsets far_physics.cpp and sanity.cpp read)
constexpr size_t kObjOrigin = 0x70, kObjShape = 0x188, kObjUser = 0x1f8, kObjFlags = 0x1a0, kObjActivation = 0x1b0, kObjType = 0x1f0, kBodyLinVel = 0x390, kBodyAngVel = 0x3b0;
constexpr int kRigidType = 2, kDisableSimulation = 5, kHostMoved = 0x800, kStaticOrKinematic = 3;
constexpr size_t kUserTag = 0xc0;
constexpr uint32_t kTagVehicle = 1, kTagVehiclePart = 5;
constexpr double kPartBelowM = 30.0, kPartFallMps = -10.0;

// A part to stop: a dynamic body this PC simulates, simulating now, falling faster than kPartFallMps and more than
// kPartBelowM under its vehicle's lowest host-moved body (vehicle_low_y; NaN when its vehicle has none here).
inline bool should_stop_part(int type, int flags, int activation, double y, double vy, double vehicle_low_y)
{
    if (type != kRigidType || (flags & kStaticOrKinematic) || (flags & kHostMoved)) return false;
    if (activation < 1 || activation > 4) return false;
    return std::isfinite(y) && std::isfinite(vy) && std::isfinite(vehicle_low_y) && vy < kPartFallMps &&
           y < vehicle_low_y - kPartBelowM;
}

// A body to stop: a dynamic rigid body this PC simulates (not static / kinematic, not a host-moved copy), simulating
// now, deep and falling fast.
inline bool should_stop(int type, int flags, int activation, double y, double vy)
{
    if (type != kRigidType || (flags & kStaticOrKinematic) || (flags & kHostMoved)) return false;
    if (activation < 1 || activation > 4) return false;
    return std::isfinite(y) && std::isfinite(vy) && y < kDeepM && vy < kFallMps;
}

struct Held {
    const void* user; // the body's owner and shape when stopped: a body freed and another made at the same address is
    const void* shape; // told apart by these and forgotten, never written
    double pos[3];
    int activation;
    uint64_t seen; // scan number
};

class Guard {
public:
    int scan(const void* world, const uint8_t* const* objs, int n, bool active = true)
    {
        if (!held_.empty() && world != world_) { // another world: this one's records stay as they are
            if (++foreign_ < kForeignScans) return 0;
            gone_ += held_.size();
            held_.clear();
        }
        world_ = world;
        foreign_ = 0;
        scan_no_++;
        int stopped = 0;
        // each vehicle's lowest host-moved body this scan (the detached-parts rule)
        low_.clear();
        if (active && parts_)
            for (int i = 0; i < n; i++) {
                const uint8_t* o = objs[i];
                if (!o || rd<int>(o, kObjType) != kRigidType || !(rd<int>(o, kObjFlags) & kHostMoved)) continue;
                uint32_t kind = 0, id = 0;
                if (!tag_of(o, kind, id) || kind != kTagVehicle) continue;
                const double y = reinterpret_cast<const double*>(o + kObjOrigin)[1];
                if (!std::isfinite(y)) continue;
                auto [it, fresh] = low_.try_emplace(id, y);
                if (!fresh && y < it->second) it->second = y;
            }
        for (int i = 0; i < n; i++) {
            uint8_t* o = const_cast<uint8_t*>(objs[i]);
            if (!o) continue;
            const int type = rd<int>(o, kObjType);
            if (type != kRigidType) continue;
            const double* p = reinterpret_cast<const double*>(o + kObjOrigin);
            auto it = held_.find(o);
            if (it != held_.end()) {
                Held& h = it->second;
                h.seen = scan_no_;
                if (rd<const void*>(o, kObjUser) != h.user || rd<const void*>(o, kObjShape) != h.shape) {
                    held_.erase(it); // another body at this address
                    gone_++;
                    continue;
                }
                const double dx = p[0] - h.pos[0], dy = p[1] - h.pos[1], dz = p[2] - h.pos[2];
                const bool ours = rd<int>(o, kObjActivation) == kDisableSimulation;
                const double* v = reinterpret_cast<const double*>(o + kBodyLinVel);
                const double* w = reinterpret_cast<const double*>(o + kBodyAngVel);
                // a held body doesn't integrate: a velocity now is the game recovering it (not by a teleport)
                const bool pushed = v[0] != 0 || v[1] != 0 || v[2] != 0 || w[0] != 0 || w[1] != 0 || w[2] != 0;
                if (ours && (!active || pushed)) {
                    wr<int>(o, kObjActivation, h.activation);
                    held_.erase(it);
                    released_++;
                } else if (!ours) {
                    held_.erase(it); // the game changed its activation itself: no longer ours
                    lost_++;
                } else if (!(dx * dx + dy * dy + dz * dz <= kMovedM * kMovedM)) {
                    wr<int>(o, kObjActivation, h.activation); // moved by the game: simulating again, as it was
                    held_.erase(it);
                    released_++;
                }
                continue;
            }
            if (!active) continue;
            const double vy = reinterpret_cast<const double*>(o + kBodyLinVel)[1];
            const int flags = rd<int>(o, kObjFlags), act = rd<int>(o, kObjActivation);
            bool part = false;
            if (!should_stop(type, flags, act, p[1], vy)) {
                if (low_.empty() || vy >= kPartFallMps) continue; // cheap: most bodies aren't falling
                uint32_t kind = 0, id = 0;
                if (!tag_of(o, kind, id) || (kind != kTagVehicle && kind != kTagVehiclePart)) continue;
                const auto lo = low_.find(id);
                if (lo == low_.end() || !should_stop_part(type, flags, act, p[1], vy, lo->second)) continue;
                part = true;
            }
            Held h;
            h.user = rd<const void*>(o, kObjUser);
            h.shape = rd<const void*>(o, kObjShape);
            memcpy(h.pos, p, sizeof h.pos);
            h.activation = rd<int>(o, kObjActivation);
            h.seen = scan_no_;
            double* v = reinterpret_cast<double*>(o + kBodyLinVel);
            double* w = reinterpret_cast<double*>(o + kBodyAngVel);
            v[0] = v[1] = v[2] = 0;
            w[0] = w[1] = w[2] = 0;
            wr<int>(o, kObjActivation, kDisableSimulation);
            held_[o] = h;
            stopped++;
            stopped_++;
            parts_stopped_ += part;
        }
        // bodies missing from the world: kept a while (one taken out and put back is still ours), then forgotten,
        // never touched again
        for (auto it = held_.begin(); it != held_.end();)
            it = scan_no_ - it->second.seen > kGraceScans ? (gone_++, held_.erase(it)) : std::next(it);
        return stopped;
    }
    size_t held() const { return held_.size(); }
    uint64_t take_stopped() { uint64_t v = stopped_; stopped_ = 0; return v; }
    uint64_t take_released() { uint64_t v = released_; released_ = 0; return v; }
    uint64_t take_lost() { uint64_t v = lost_; lost_ = 0; return v; }
    uint64_t take_gone() { uint64_t v = gone_; gone_ = 0; return v; }
    uint64_t take_parts() { uint64_t v = parts_stopped_; parts_stopped_ = 0; return v; } // of take_stopped's, detached parts
    void set_parts(bool on) { parts_ = on; }
    void clear() { held_.clear(); }

private:
    template <typename T> static T rd(const uint8_t* p, size_t off) { T v; memcpy(&v, p + off, sizeof v); return v; }
    template <typename T> static void wr(uint8_t* p, size_t off, T v) { memcpy(p + off, &v, sizeof v); }
    // The body's tag {kind, vehicle id} through its user (scene object) +kUserTag; false when it has none.
    static bool tag_of(const uint8_t* o, uint32_t& kind, uint32_t& id)
    {
        const uint8_t* user = rd<const uint8_t*>(o, kObjUser);
        const uint8_t* tag = user ? rd<const uint8_t*>(user, kUserTag) : nullptr;
        if (!tag) return false;
        kind = rd<uint32_t>(tag, 0);
        id = rd<uint32_t>(tag, 4);
        return true;
    }
    std::unordered_map<const uint8_t*, Held> held_;
    std::unordered_map<uint32_t, double> low_; // vehicle id -> lowest host-moved body (this scan)
    const void* world_ = nullptr;
    bool parts_ = true;
    uint64_t scan_no_ = 0, foreign_ = 0, stopped_ = 0, released_ = 0, lost_ = 0, gone_ = 0, parts_stopped_ = 0;
};

} // namespace fall_guard
