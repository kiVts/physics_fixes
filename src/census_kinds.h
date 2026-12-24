#pragma once

#include <cmath>
#include <cstdint>

namespace census_kinds {

enum Kind : unsigned char {
    kUnknown,
    kCopyI,     // host-moved vehicle body (flag 0x800), would-be Tier I
    kCopyP,     // host-moved vehicle body, would-be Tier P
    kOwn,       // this PC's character: bodies and sensor ghosts
    kPlayer,    // another player's character
    kCrewI,     // seated non-player character on a Tier I vehicle (or within reach)
    kCrewP,     // seated non-player character on a Tier P vehicle beyond reach: what C2 would pin
    kNpc,       // standing non-player character
    kWheel,     // dynamic, not host-moved, not a character, collision mask 0 (modular wheel helper bodies)
    kLoose,     // dynamic, not host-moved, not a character, collides (loose objects, claimed objects)
    kStatic,    // static (terrain, tiles)
    kKinematic, // kinematic
    kGhostI,    // a ghost that isn't a character's, within reach (zones, sensors)
    kGhostP,    // a ghost that isn't a character's, beyond reach
    kOther,
    kHitboxCrewP, // a bone hitbox (hitbox_pairs.h: ghost in filter group 0x820) of pinned crew (crew P)
    kHitbox,      // a bone hitbox of any other character
    kThrusterI,   // a thruster's exhaust ghost (group 0x1, mask 0x100: jets, rockets, steam, force emitters), within reach
    kThrusterP,   // the same beyond reach
    kKindN
};

inline const char* kind_name(int k)
{
    static const char* const kNames[kKindN] = {"unknown", "copy I", "copy P", "own", "player", "crew I", "crew P", "npc",
                                               "wheel", "loose", "static", "kinematic", "ghost I", "ghost P", "other",
                                               "hitbox crew P", "hitbox", "thruster I", "thruster P"};
    return k >= 0 && k < kKindN ? kNames[k] : "?";
}

constexpr int kHitboxGroup = 0x820;
constexpr int kThrusterGroup = 0x1, kThrusterMask = 0x100;

// A ghost that isn't one of a character's three sensor ghosts. owner_role: the hitbox's character's role (as
// character_kind), -1 when it has none; crew_tier_i as character_kind; in_reach: within reach of this PC's character.
inline Kind ghost_kind(int group, int mask, int owner_role, bool crew_tier_i, bool in_reach)
{
    if (group == kHitboxGroup) return owner_role == 2 && !crew_tier_i ? kHitboxCrewP : kHitbox;
    if (group == kThrusterGroup && mask == kThrusterMask) return in_reach ? kThrusterI : kThrusterP;
    return in_reach ? kGhostI : kGhostP;
}

constexpr double kReachM = 25.0; // plan section 3: reach 3.02 m plus margin
constexpr double kOnM = 3.0;     // another player on or inside a vehicle

// Bullet collision flags and object types (btCollisionObject, small and stable).
constexpr int kCfStatic = 1, kCfKinematic = 2, kCfDriven = 0x800;
constexpr int kTypeRigid = 2, kTypeGhost = 4;

struct Box {
    double mn[3], mx[3];
};

inline Box empty_box() { return {{INFINITY, INFINITY, INFINITY}, {-INFINITY, -INFINITY, -INFINITY}}; }
inline void grow(Box& b, const Box& o)
{
    for (int k = 0; k < 3; k++) {
        if (o.mn[k] < b.mn[k]) b.mn[k] = o.mn[k];
        if (o.mx[k] > b.mx[k]) b.mx[k] = o.mx[k];
    }
}
inline bool valid(const Box& b) { return b.mn[0] <= b.mx[0] && b.mn[1] <= b.mx[1] && b.mn[2] <= b.mx[2]; }

// Distance from a point to a box (0 inside).
inline double distance(const double p[3], const Box& b)
{
    double d2 = 0;
    for (int k = 0; k < 3; k++) {
        double d = p[k] < b.mn[k] ? b.mn[k] - p[k] : p[k] > b.mx[k] ? p[k] - b.mx[k] : 0.0;
        d2 += d * d;
    }
    return std::sqrt(d2);
}

inline double distance(const double a[3], const double b[3])
{
    double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// own = null while this PC's character isn't known.
inline bool tier_i(const Box& vehicle, const double* own, const double (*others)[3], int nothers)
{
    if (!own) return true;
    if (!valid(vehicle)) return true; // unreadable boxes: don't call it far
    if (distance(own, vehicle) <= kReachM) return true;
    for (int i = 0; i < nothers; i++)
        if (distance(others[i], vehicle) <= kOnM) return true;
    return false;
}

// A rigid body that isn't a character's part (characters are matched first by their slots).
inline Kind rigid_kind(int flags, int mask, bool tier_i_vehicle)
{
    if (flags & kCfStatic) return kStatic;
    if (flags & kCfKinematic) return kKinematic;
    if (flags & kCfDriven) return tier_i_vehicle ? kCopyI : kCopyP;
    return mask == 0 ? kWheel : kLoose;
}

// A character part. role as lod_characters: 0 own, 1 other player, 2 seated non-player, 3 standing non-player.
// crew_tier_i: the crew's vehicle is Tier I (or, without a vehicle group, the crew is within reach).
inline Kind character_kind(int role, bool crew_tier_i)
{
    switch (role) {
    case 0: return kOwn;
    case 1: return kPlayer;
    case 2: return crew_tier_i ? kCrewI : kCrewP;
    case 3: return kNpc;
    default: return kOther;
    }
}

// Islands by the kinds of their dynamic members: one bit per kind.
inline uint32_t bit(Kind k) { return 1u << k; }

// C2 (pinned crew) would leave an island unsolved when its dynamic members are only Tier P copies and pinned crew, with
// at least one pinned crew member (islands of copies alone are already left out by solver_skip_copies).
inline bool pinnable_island(uint32_t kinds) { return (kinds & bit(kCrewP)) && (kinds & ~(bit(kCrewP) | bit(kCopyP))) == 0; }

} // namespace census_kinds
