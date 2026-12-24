#pragma once
#include <cstddef>
#include <cstdint>

namespace gone_vehicle {

inline constexpr char kPattern[] =
    "89 7E 0C 48 89 BE E0 00 00 00 41 8B 57 04 48 8B BD 68 01 00 00 48 8B CF E8 ?? ?? ?? ?? 80 7E 01 00 74 22 B8 FF FF 00 00 "
    "66 89 85 E0 00 00 00 4C 8D 85 E0 00 00 00 49 8D 57 04 48 8B CF E8 ?? ?? ?? ?? C6 06 01";
inline constexpr size_t kSize = 69, kFirstCall = 24, kSecondCall = 61;

inline constexpr size_t kReadAt = 10, kPlaceAt = 54;
inline constexpr uint8_t kRead[] = {0x41, 0x8B, 0x57, 0x04};
inline constexpr uint8_t kReadNew[] = {0x8B, 0x56, 0x04, 0x90};
inline constexpr uint8_t kPlace[] = {0x49, 0x8D, 0x57, 0x04};
inline constexpr uint8_t kPlaceNew[] = {0x48, 0x8D, 0x56, 0x04};

} // namespace gone_vehicle
