#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace crew_pin {

// Pinned beyond kPinM from this PC's character, awake again within kWakeM (hysteresis).
constexpr double kPinM = 30.0, kWakeM = 25.0;
constexpr int kMaxHitboxes = 0x20;

// Bullet layout (btCollisionObject / btBroadphaseProxy; stable across game builds).
constexpr size_t kSceneGhostBt = 0x148;                                  // scene object -> its Bullet ghost
constexpr size_t kObjProxy = 0x180, kObjActivation = 0x1b0, kObjType = 0x1f0, kObjUser = 0x1f8;
constexpr size_t kProxyGroup = 0x08, kProxyMask = 0x0c;
constexpr int kGhostType = 4, kHitboxGroup = 0x820, kDisableSimulation = 5;

// kFree: native. kPinned: hitboxes out of the collision work, logic pose skipped. kWaking (one step): the pose runs
// again (so the hitboxes get this tick's transforms) while the hitboxes stay pinned; the next step restores them.
enum State : uint8_t { kFree, kPinned, kWaking };

inline State next_state(State cur, bool eligible, double dist_m)
{
    const bool want = eligible && dist_m >= 0 && dist_m > (cur == kFree ? kPinM : kWakeM);
    if (want) return kPinned; // a waking one whose hitboxes are still pinned may go back without a gap
    return cur == kPinned ? kWaking : kFree;
}

template <typename T> inline T rd(const void* p, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(p) + off); }
inline void wr32(void* p, size_t off, int v) { *reinterpret_cast<int*>(static_cast<uint8_t*>(p) + off) = v; }

// The Bullet ghost of a bone hitbox scene object, or null if it isn't one (back pointer, ghost type, a proxy).
inline uint8_t* hitbox_bt(const uint8_t* scene)
{
    if (!scene) return nullptr;
    uint8_t* bt = rd<uint8_t*>(scene, kSceneGhostBt);
    if (!bt || rd<const uint8_t*>(bt, kObjUser) != scene || rd<int>(bt, kObjType) != kGhostType || !rd<const uint8_t*>(bt, kObjProxy))
        return nullptr;
    return bt;
}

using RemovePairs = void(__fastcall*)(void* cache, void* proxy, void* dispatcher);
struct PairCache {
    void* cache;
    void* dispatcher;
    RemovePairs remove;
};

struct Saved {
    int slot;
    const uint8_t* scene;
    uint8_t* bt;
    int group, mask, activation;
};

// Pins one hitbox ghost: filter group and mask 0 (no new pairs; ray callbacks test the filter, so rays pass), activation
// DISABLE_SIMULATION (updateAabbs skips it), its existing pairs removed. Only a hitbox with the game's own filter
// (kHitboxGroup) is taken. True when pinned now (s filled).
inline bool pin(int slot, const uint8_t* scene, uint8_t* bt, const PairCache& pc, Saved& s)
{
    uint8_t* proxy = rd<uint8_t*>(bt, kObjProxy);
    if (rd<int>(proxy, kProxyGroup) != kHitboxGroup) return false;
    s = {slot, scene, bt, rd<int>(proxy, kProxyGroup), rd<int>(proxy, kProxyMask), rd<int>(bt, kObjActivation)};
    wr32(proxy, kProxyGroup, 0);
    wr32(proxy, kProxyMask, 0);
    wr32(bt, kObjActivation, kDisableSimulation);
    pc.remove(pc.cache, proxy, pc.dispatcher);
    return true;
}

inline bool still_ours(const Saved& s, const uint8_t* live_scene)
{
    if (!live_scene || live_scene != s.scene || hitbox_bt(live_scene) != s.bt) return false;
    const uint8_t* proxy = rd<const uint8_t*>(s.bt, kObjProxy);
    return rd<int>(proxy, kProxyGroup) == 0 && rd<int>(proxy, kProxyMask) == 0;
}

inline void restore(const Saved& s)
{
    uint8_t* proxy = rd<uint8_t*>(s.bt, kObjProxy);
    wr32(proxy, kProxyGroup, s.group);
    wr32(proxy, kProxyMask, s.mask);
    wr32(s.bt, kObjActivation, s.activation);
}

constexpr size_t kSceneBodyBt = 0xb8; // scene object -> its Bullet rigid body
constexpr int kRigidType = 2, kCapsules = 3, kCapsuleSettle = 60, kSettledSteps = 10;
constexpr double kSettledM = 0.5, kTickS = 1.0 / 30.0;
constexpr size_t kSceneCopyOrigin = 0x18 + 12 * 8, kBodyOrigin = 0x70, kBodyLinVel = 0x390;
inline bool capsule_on_seat(const uint8_t* scene, const uint8_t* bt)
{
    const double* copy = reinterpret_cast<const double*>(scene + kSceneCopyOrigin);
    const double* body = reinterpret_cast<const double*>(bt + kBodyOrigin);
    const double* v = reinterpret_cast<const double*>(bt + kBodyLinVel);
    const double dx = body[0] - copy[0], dy = body[1] - copy[1], dz = body[2] - copy[2];
    const double speed = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
    return std::isfinite(d) && std::isfinite(speed) && d <= kSettledM + speed * kTickS;
}

inline uint8_t* capsule_bt(const uint8_t* scene)
{
    if (!scene) return nullptr;
    uint8_t* bt = rd<uint8_t*>(scene, kSceneBodyBt);
    if (!bt || rd<const uint8_t*>(bt, kObjUser) != scene || rd<int>(bt, kObjType) != kRigidType || !rd<const uint8_t*>(bt, kObjProxy))
        return nullptr;
    return bt;
}

struct Capsule {
    const uint8_t* scene;
    uint8_t* bt;
    int group, mask, activation;
};

// Pins a capsule body: only one simulating now (activation 1-4) with a filter of its own (not 0 / 0).
inline bool pin_capsule(const uint8_t* scene, uint8_t* bt, const PairCache& pc, Capsule& s)
{
    uint8_t* proxy = rd<uint8_t*>(bt, kObjProxy);
    const int act = rd<int>(bt, kObjActivation), group = rd<int>(proxy, kProxyGroup), mask = rd<int>(proxy, kProxyMask);
    if (act < 1 || act > 4 || (group == 0 && mask == 0)) return false;
    s = {scene, bt, group, mask, act};
    wr32(proxy, kProxyGroup, 0);
    wr32(proxy, kProxyMask, 0);
    wr32(bt, kObjActivation, kDisableSimulation);
    pc.remove(pc.cache, proxy, pc.dispatcher);
    return true;
}

// Still the capsule pinned, filter still 0 / 0 (the character's field still points at the same scene object and body).
inline bool capsule_ours(const Capsule& s, const uint8_t* live_scene)
{
    if (!live_scene || live_scene != s.scene || capsule_bt(live_scene) != s.bt) return false;
    const uint8_t* proxy = rd<const uint8_t*>(s.bt, kObjProxy);
    return rd<int>(proxy, kProxyGroup) == 0 && rd<int>(proxy, kProxyMask) == 0;
}

// Waking, first half: simulating again (only if still ours: DISABLE_SIMULATION), filter still 0.
inline void wake_capsule(const Capsule& s)
{
    if (rd<int>(s.bt, kObjActivation) == kDisableSimulation) wr32(s.bt, kObjActivation, s.activation);
}
// Pinned again while settling: back to DISABLE_SIMULATION (the filter is still 0).
inline void repin_capsule(const Capsule& s) { wr32(s.bt, kObjActivation, kDisableSimulation); }

// Waking, second half (or at once): the filter back, and the activation if it is still ours.
inline void restore_capsule(const Capsule& s)
{
    uint8_t* proxy = rd<uint8_t*>(s.bt, kObjProxy);
    wr32(proxy, kProxyGroup, s.group);
    wr32(proxy, kProxyMask, s.mask);
    wake_capsule(s);
}

using PoseFn = void(__fastcall*)(uint8_t* character, void* scene);
inline void pose_without_skeleton(PoseFn pose, uint8_t* ch, void* scene, size_t bones_off, size_t anims_off)
{
    uint32_t* bones = reinterpret_cast<uint32_t*>(ch + bones_off);
    uint32_t* anims = reinterpret_cast<uint32_t*>(ch + anims_off);
    const uint32_t b = *bones, a = *anims;
    *bones = 0;
    *anims = 0;
    __try {
        pose(ch, scene);
    } __finally {
        *bones = b;
        *anims = a;
    }
}

} // namespace crew_pin
