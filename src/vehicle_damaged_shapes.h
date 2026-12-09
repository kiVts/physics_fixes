#pragma once
#include "code_shape.h"

namespace code_shape {

inline constexpr uint16_t kLuacallFields0[] = {0x36, 0x98, 0xad};
inline constexpr Shape kLuacallShapes[] = {
    {"6a9a9e20 6b0b0b98 server_6b0b0094", 0xc8, 0, 0x50642b0c8f55b9c0ull, kLuacallFields0, 3},
};

inline constexpr uint16_t kAuxgetstrFields0[] = {0x19, 0x55, 0x7a};
inline constexpr Shape kAuxgetstrShapes[] = {
    {"6a9a9e20 6b0b0b98 server_6b0b0094", 0x99, 0, 0x2a8f631fc9fd0c1dull, kAuxgetstrFields0, 3},
};

inline constexpr uint16_t kFinishgetFields0[] = {0x20, 0x41, 0xeb, 0x127, 0x159, 0x164, 0x16c, 0x174};
inline constexpr Shape kFinishgetShapes[] = {
    {"6a9a9e20 6b0b0b98 server_6b0b0094", 0x179, 0, 0x9fbd52aeffdbbfc6ull, kFinishgetFields0, 8},
};

inline constexpr uint16_t kLuasnewFields0[] = {0xa1};
inline constexpr Shape kLuasnewShapes[] = {
    {"6a9a9e20 6b0b0b98 server_6b0b0094", 0xc5, 0, 0x20652e90188da1b5ull, kLuasnewFields0, 1},
};

inline constexpr uint16_t kScriptloopFields0[] = {0x72};
inline constexpr Shape kScriptloopShapes[] = {
    {"6a9a9e20 6b0b0b98 server_6b0b0094", 0x98, 16, 0xbb82056f0fb255d4ull, kScriptloopFields0, 1},
};

inline constexpr uint16_t kOilspillOpFields0[] = {0x71};
inline constexpr Shape kOilspillOpShapes[] = {
    {"6a9a9e20 6b0b0b98 server_6b0b0094", 0x9e, 0, 0x42402a95fb6ff3e5ull, kOilspillOpFields0, 1},
};

inline constexpr uint16_t kOilspillDispFields0[] = {0x53, 0x70, 0x8b, 0xa7, 0xc3, 0xde, 0xf0, 0x113, 0x121, 0x12d, 0x13e, 0x14e, 0x157, 0x179, 0x187, 0x190, 0x19f, 0x1b4};
inline constexpr Shape kOilspillDispShapes[] = {
    {"6a9a9e20 6b0b0b98 server_6b0b0094", 0x1df, 0, 0x19bf8b5a8ad6facaull, kOilspillDispFields0, 18},
};

} // namespace code_shape
