#pragma once

#include <cstdint>

namespace hitbox_pairs {

constexpr int kGhostType = 4;       // btCollisionObject::CO_GHOST_OBJECT
constexpr int kHitboxGroup = 0x820; // exact filter group of a bone hitbox (sensors are 0x220 / 0x1220)

struct Side {
    int internal_type;
    int group;          // broadphase proxy filter group
    uintptr_t owner;
};

inline bool is_hitbox(const Side& s) { return s.internal_type == kGhostType && s.group == kHitboxGroup; }

// Two hitboxes of the same character: the pair the game meant to exclude.
inline bool same_character(const Side& a, const Side& b)
{
    return is_hitbox(a) && is_hitbox(b) && a.owner != 0 && a.owner == b.owner;
}

} // namespace hitbox_pairs
