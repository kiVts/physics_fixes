#pragma once
// Finds the walk over a vehicle's part tree and the function for one part in Bullet's code, and says whether they are the ones
// mesh_parts.cpp was made for (mesh_parts_shapes.h). `Image` answers whether an address range is the program's code.
#include "mesh_parts_shapes.h"

#include <cstring>

namespace mesh_parts {

struct Found {
    uintptr_t walk = 0, part = 0;
    uintptr_t callback = 0; // Bullet's variable with a function to ask before each part; the game never sets it
};

template <class Image> uintptr_t call_target(const Image& image, uintptr_t at)
{
    if (!image.code(at, 5) || *reinterpret_cast<const uint8_t*>(at) != 0xe8) return 0;
    int32_t d;
    std::memcpy(&d, reinterpret_cast<const void*>(at + 1), 4);
    const uintptr_t t = at + 5 + static_cast<intptr_t>(d);
    return image.code(t, 1) ? t : 0;
}
template <class Image> bool is(const Image& image, uintptr_t at, const code_shape::Shape& s)
{
    return image.code(at, s.size) && code_shape::masked_hash(reinterpret_cast<const uint8_t*>(at), s) == s.hash;
}

// process: btCompoundCollisionAlgorithm::processCollision; concave: btConvexConcaveCollisionAlgorithm::processCollision; triangle:
// btConvexTriangleCallback::processTriangle. nullptr = all found and known, else what isn't.
template <class Image> const char* find(const Image& image, uintptr_t process, uintptr_t concave, uintptr_t triangle, Found& out)
{
    constexpr size_t kMost = 0x1000;
    if (!process || !concave || !triangle) return "a vehicle's collision with the ground";
    for (const Form& f : kForms) {
        if (!is(image, concave, f.concave) || !is(image, triangle, f.triangle)) continue;
        for (uintptr_t at = process; at < process + kMost; ++at) {
            const uintptr_t walk = call_target(image, at);
            if (!walk || !is(image, walk, f.walk)) continue;
            const uintptr_t part = call_target(image, walk + f.leaf_call);
            if (!part || !is(image, part, f.part)) return "the function for one part of a vehicle";
            int32_t d;
            std::memcpy(&d, reinterpret_cast<const void*>(part + f.callback_var), 4);
            out = {walk, part, part + f.callback_var + 4 + static_cast<intptr_t>(d)};
            return nullptr;
        }
        return "the walk over a vehicle's parts";
    }
    return "the collision of a part with the ground";
}

} // namespace mesh_parts
