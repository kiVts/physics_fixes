#pragma once

#include <cstdint>

namespace unsolved_pairs {

constexpr int kRigidBody = 2;          // btCollisionObject::CO_RIGID_BODY
constexpr int kCfStatic = 1, kCfNoContactResponse = 4;
constexpr int kCharacterBodyGroup = 0x120;
constexpr int kOwnerCharacter = 2, kOwnerVehicleBody = 1, kOwnerNone = -1;

struct Side {
    int internal_type;
    int flags;
    int group;         // broadphase proxy filter group
    int owner_kind;    // first int of the scene object's back pointer, kOwnerNone without one
};

inline bool unsolved_character_body(const Side& s)
{
    return s.internal_type == kRigidBody && s.group == kCharacterBodyGroup && s.owner_kind == kOwnerCharacter &&
           (s.flags & kCfNoContactResponse) != 0;
}

inline bool vehicle_or_terrain(const Side& s)
{
    if (s.internal_type != kRigidBody) return false; // ghosts read their own pairs
    if (s.owner_kind == kOwnerVehicleBody) return true;
    return s.owner_kind == kOwnerNone && (s.flags & kCfStatic) != 0;
}

inline bool skip(const Side& a, const Side& b)
{
    return (unsolved_character_body(a) && vehicle_or_terrain(b)) || (unsolved_character_body(b) && vehicle_or_terrain(a));
}

} // namespace unsolved_pairs
