#pragma once
#include "code_shape.h"

namespace mesh_parts {

struct Form {
    code_shape::Shape walk, part, concave, triangle;
    uint32_t leaf_call;     // the walk's call of the part function
    uint32_t callback_var;  // in the part function: the distance to Bullet's callback for single parts
};

inline constexpr uint16_t kWalkFields0[] = {0xb8, 0x132, 0x175, 0x1b4, 0x1f0, 0x234, 0x31e, 0x364, 0x3b1, 0x3f4, 0x43b};
inline constexpr uint16_t kPartFields0[] = {0x1a, 0x3b, 0x5f7};
inline constexpr uint16_t kConcaveFields0[] = {0x25, 0x2f, 0x9e, 0x113, 0x127};
inline constexpr uint16_t kTriangleFields0[] = {0x1f, 0x39, 0x43, 0x17e, 0x185, 0x2e6, 0x2f1, 0x2fd};
inline constexpr uint16_t kWalkFields1[] = {0xb8, 0x132, 0x175, 0x1b4, 0x1f0, 0x234, 0x31e, 0x364, 0x3b1, 0x3f4, 0x43b};
inline constexpr uint16_t kPartFields1[] = {0x1a, 0x3b, 0x5f7};
inline constexpr uint16_t kConcaveFields1[] = {0x25, 0x2f, 0x9e, 0x113, 0x127};
inline constexpr uint16_t kTriangleFields1[] = {0x1f, 0x39, 0x43, 0x17e, 0x185, 0x2e6, 0x2f1, 0x2fd};
inline constexpr uint16_t kWalkFields2[] = {0xb9, 0xbf, 0x133, 0x16c, 0x17c, 0x1b5, 0x1bb, 0x1f0, 0x202, 0x245, 0x24b, 0x333, 0x345, 0x385, 0x38b, 0x3d1, 0x3e3, 0x425, 0x42b, 0x472};
inline constexpr uint16_t kPartFields2[] = {0x19, 0x3f, 0xec, 0x406, 0x4a8, 0x729};
inline constexpr uint16_t kConcaveFields2[] = {0x2d, 0x32, 0xa1, 0x116, 0x143};
inline constexpr uint16_t kTriangleFields2[] = {0x16, 0x34, 0x39, 0x189, 0x2b9, 0x2bf, 0x2cf};

inline constexpr Form kForms[] = {
    {{"server_6ae2196c server_6ae31a04 server_6afb8253 server_6b17cf52 server_6b1c084e server_6b1d3b44 server_6b21adec", 0x4a4, 0, 0x5bf7a00f62a264ddull, kWalkFields0, 11},
     {"server_6ae2196c server_6ae31a04 server_6afb8253 server_6b17cf52 server_6b1c084e server_6b1d3b44 server_6b21adec", 0x60a, 0, 0x17633d5c89772982ull, kPartFields0, 3},
     {"server_6ae2196c server_6ae31a04 server_6afb8253 server_6b17cf52 server_6b1c084e server_6b1d3b44 server_6b21adec", 0x142, 5, 0x90bdb1987cff96fcull, kConcaveFields0, 5},
     {"server_6ae2196c server_6ae31a04 server_6afb8253 server_6b17cf52 server_6b1c084e server_6b1d3b44 server_6b21adec", 0x31c, 5, 0x42740ab92ba7081cull, kTriangleFields0, 8},
     0x43a, 0x3b},
    {{"server_6b0b0094", 0x4a4, 0, 0x5bf7a00f62a264ddull, kWalkFields1, 11},
     {"server_6b0b0094", 0x60a, 0, 0x17633d5c89772982ull, kPartFields1, 3},
     {"server_6b0b0094", 0x142, 5, 0xb7a8bf255f08da64ull, kConcaveFields1, 5},
     {"server_6b0b0094", 0x31c, 5, 0x42740ab92ba7081cull, kTriangleFields1, 8},
     0x43a, 0x3b},
    {{"6a9a9e20 6ae218ec 6ae31989 6afb81d6 6b0b0b98 6b17ced0 6b1c07cc 6b1d3ac3 6b21ad68", 0x4db, 0, 0x77545b99686e7340ull, kWalkFields2, 20},
     {"6a9a9e20 6ae218ec 6ae31989 6afb81d6 6b0b0b98 6b17ced0 6b1c07cc 6b1d3ac3 6b21ad68", 0x73b, 0, 0x8079aad6fbf79c3bull, kPartFields2, 6},
     {"6a9a9e20 6ae218ec 6ae31989 6afb81d6 6b0b0b98 6b17ced0 6b1c07cc 6b1d3ac3 6b21ad68", 0x147, 5, 0xf93df86e63f806b2ull, kConcaveFields2, 5},
     {"6a9a9e20 6ae218ec 6ae31989 6afb81d6 6b0b0b98 6b17ced0 6b1c07cc 6b1d3ac3 6b21ad68", 0x2ea, 5, 0xdd4d20f684acc3e8ull, kTriangleFields2, 7},
     0x471, 0x3f},
};

} // namespace mesh_parts
