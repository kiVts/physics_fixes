#pragma once
#include "breach_pairs_find.h"

namespace breach_pairs {

inline constexpr uint16_t kFields_pair_0[] = {0x7b, 0x8c, 0x9d, 0xcf, 0xe9, 0xfc, 0x103, 0x12b, 0x178, 0x18b, 0x192, 0x1ba, 0x267, 0x2a5, 0x2c0, 0x310};
inline constexpr Site kCalls_pair_0[] = {{0x12b, 1}, {0x1ba, 1}, {0x267, 2}, {0x2a5, 2}, {0x2c0, 8}, {0x310, 10}};
inline constexpr Site kConsts_pair_0[] = {{0x7b, -1}, {0x8c, 1}, {0x9d, 0}};
inline constexpr Site kBody_pair_0[] = {{0xcf, 16}, {0xe9, 12}, {0xfc, 8}, {0x103, 0}, {0x178, 12}, {0x18b, 8}, {0x192, 0}};
inline constexpr Switch kSwitches_pair_0[] = {{0, 0, {}}};
inline constexpr uint16_t kFields_end_0[] = {0x33, 0x38, 0x43, 0x4b, 0x5f, 0x6a, 0x89, 0xa4, 0xac, 0xe8};
inline constexpr Site kCalls_end_0[] = {{0x38, 6}, {0x43, 7}};
inline constexpr Site kConsts_end_0[] = {{0x33, 2}, {0x4b, 3}, {0x5f, 4}, {0x6a, 5}, {0x89, 6}, {0xa4, 7}, {0xac, 8}, {0xe8, 9}};
inline constexpr Site kBody_end_0[] = {{0, 0}};
inline constexpr Switch kSwitches_end_0[] = {{0, 0, {}}};
inline constexpr uint16_t kFields_one_way_0[] = {0x9a, 0xc1, 0xe8, 0x121, 0x12f, 0x137, 0x1b6, 0x1c6, 0x208, 0x24a, 0x25a, 0x26d, 0x277, 0x2a1, 0x2a8, 0x2b3, 0x2d4, 0x4b6, 0x4be};
inline constexpr Site kCalls_one_way_0[] = {{0x9a, 3}, {0xc1, 3}, {0xe8, 3}, {0x25a, 6}, {0x26d, 6}, {0x277, 7}, {0x2a1, 6}, {0x2a8, 7}, {0x4b6, 1}, {0x4be, 1}};
inline constexpr Site kConsts_one_way_0[] = {{0x121, -1}, {0x12f, -2}, {0x137, 11}, {0x1b6, 9}, {0x1c6, 12}, {0x208, 5}, {0x24a, 10}, {0x2b3, -3}};
inline constexpr Site kBody_one_way_0[] = {{0, 0}};
inline constexpr Switch kSwitches_one_way_0[] = {{0x2d4, 0x4fc, {0x2e1, 0x2e1, 0x2e1, 0x2dd, 0x2dd, 0x2e1, 0x2e1, 0x2dd, 0x2e1, 0x2e1, 0x2dd, 0x2dd, 0x2dd}}};
inline constexpr uint16_t kFields_stretch_0[] = {0x67, 0x102, 0x162};
inline constexpr Site kCalls_stretch_0[] = {{0x102, 4}, {0x162, 4}};
inline constexpr Site kConsts_stretch_0[] = {{0x67, 8}};
inline constexpr Site kBody_stretch_0[] = {{0, 0}};
inline constexpr Switch kSwitches_stretch_0[] = {{0, 0, {}}};
inline constexpr uint16_t kFields_part_0[] = {0x57, 0x63, 0xe1, 0xec, 0xf3, 0x113, 0x11f, 0x127, 0x151, 0x15d, 0x165, 0x175, 0x22a, 0x231};
inline constexpr Site kCalls_part_0[] = {{0x113, 5}, {0x151, 5}};
inline constexpr Site kConsts_part_0[] = {{0x57, 8}, {0x63, 5}, {0xe1, 9}, {0xec, 12}, {0xf3, -2}, {0x11f, 13}, {0x127, 14}, {0x15d, 15}, {0x165, 14}, {0x175, 7}, {0x22a, -2}, {0x231, -2}};
inline constexpr Site kBody_part_0[] = {{0, 0}};
inline constexpr Switch kSwitches_part_0[] = {{0, 0, {}}};
inline constexpr uint16_t kFields_root_0[] = {0x8, 0x3c, 0x64};
inline constexpr Site kCalls_root_0[] = {{0x3c, -2}, {0x64, -2}};
inline constexpr Site kConsts_root_0[] = {{0x8, 16}};
inline constexpr Site kBody_root_0[] = {{0, 0}};
inline constexpr Switch kSwitches_root_0[] = {{0, 0, {}}};
inline constexpr uint16_t kFields_liquids_0[] = {0x16, 0x24};
inline constexpr Site kCalls_liquids_0[] = {{0, 0}};
inline constexpr Site kConsts_liquids_0[] = {{0x16, -3}};
inline constexpr Site kBody_liquids_0[] = {{0, 0}};
inline constexpr Switch kSwitches_liquids_0[] = {{0x24, 0x48, {0x2d, 0x2d, 0x2d, 0x32, 0x32, 0x2d, 0x2d, 0x32, 0x2d, 0x2d, 0x32, 0x32, 0x32}}};
inline constexpr uint16_t kFields_gases_0[] = {0x16, 0x24};
inline constexpr Site kCalls_gases_0[] = {{0, 0}};
inline constexpr Site kConsts_gases_0[] = {{0x16, -3}};
inline constexpr Site kBody_gases_0[] = {{0, 0}};
inline constexpr Switch kSwitches_gases_0[] = {{0x24, 0x48, {0x32, 0x32, 0x32, 0x2d, 0x2d, 0x32, 0x32, 0x2d, 0x32, 0x32, 0x2d, 0x2d, 0x2d}}};
inline constexpr uint16_t kFields_exchange_0[] = {0x18, 0x76, 0x85, 0xb7, 0xc5, 0x10f};
inline constexpr Site kCalls_exchange_0[] = {{0xb7, 9}, {0x10f, 9}};
inline constexpr Site kConsts_exchange_0[] = {{0x18, 9}, {0x76, -3}};
inline constexpr Site kBody_exchange_0[] = {{0, 0}};
inline constexpr Switch kSwitches_exchange_0[] = {{0x85, 0x114, {0x92, 0x92, 0x92, 0x8e, 0x8e, 0x92, 0x92, 0x8e, 0x92, 0x92, 0x8e, 0x8e, 0x8e}}, {0xc5, 0x148, {0xce, 0xce, 0xce, 0xd1, 0xd1, 0xce, 0xce, 0xd1, 0xce, 0xce, 0xd1, 0xd1, 0xd1}}};
inline constexpr uint16_t kFields_mix_0[] = {0x135, 0x156};
inline constexpr Site kCalls_mix_0[] = {{0, 0}};
inline constexpr Site kConsts_mix_0[] = {{0x135, 17}, {0x156, 5}};
inline constexpr Site kBody_mix_0[] = {{0, 0}};
inline constexpr Switch kSwitches_mix_0[] = {{0, 0, {}}};
inline constexpr uint16_t kFields_pollution_0[] = {0x4d, 0x90, 0x9e, 0xb6, 0xe7, 0xf3, 0xff, 0x10b, 0x110, 0x11b, 0x123, 0x128, 0x134, 0x13c, 0x257, 0x2fd, 0x358, 0x35f};
inline constexpr Site kCalls_pollution_0[] = {{0, 0}};
inline constexpr Site kConsts_pollution_0[] = {{0, 0}};
inline constexpr Site kBody_pollution_0[] = {{0, 0}};
inline constexpr Switch kSwitches_pollution_0[] = {{0, 0, {}}};
inline constexpr uint16_t kFields_loop_0[] = {0x3, 0x16, 0x1d, 0x29, 0x30, 0x3d, 0x46, 0x4f, 0x10b, 0x165, 0x175, 0x1f5, 0x1fc, 0x208, 0x211, 0x23d, 0x247, 0x25c};
inline constexpr Site kBody_loop_0[] = {{0x1d, 12}, {0x29, 8}, {0x30, 0}, {0x1fc, 12}, {0x208, 8}, {0x211, 0}, {0x247, 16}};
inline constexpr Row kRow0 = {"6b17ced0, 6b1c07cc, 6b1d3ac3, 6b21ad68, server 6b17cf52, server 6b1c084e, server 6b1d3b44, server 6b21adec", 0x413, 0x64f,
    {0x28c, 0x17b2eb64882bb596ull, kFields_loop_0, 18, nullptr, 0, nullptr, 0, kBody_loop_0, 7, nullptr, 0},
    {
        {0x3c2, 0xf1b6bb76886d061cull, kFields_pair_0, 16, kCalls_pair_0, 6, kConsts_pair_0, 3, kBody_pair_0, 7, kSwitches_pair_0, 0}, // pair
        {0x149, 0x342e72807a262f85ull, kFields_end_0, 10, kCalls_end_0, 2, kConsts_end_0, 8, kBody_end_0, 0, kSwitches_end_0, 0}, // end
        {0x4fb, 0x7bc9ad428c5755b7ull, kFields_one_way_0, 19, kCalls_one_way_0, 10, kConsts_one_way_0, 8, kBody_one_way_0, 0, kSwitches_one_way_0, 1}, // one_way
        {0x166, 0x5c0c2b0a78cc67b3ull, kFields_stretch_0, 3, kCalls_stretch_0, 2, kConsts_stretch_0, 1, kBody_stretch_0, 0, kSwitches_stretch_0, 0}, // stretch
        {0x27f, 0x8947cb88dadeda7eull, kFields_part_0, 14, kCalls_part_0, 2, kConsts_part_0, 12, kBody_part_0, 0, kSwitches_part_0, 0}, // part
        {0x79, 0x90e67c60e24749dcull, kFields_root_0, 3, kCalls_root_0, 2, kConsts_root_0, 1, kBody_root_0, 0, kSwitches_root_0, 0}, // root
        {0x45, 0x3c1b8598aad2eee4ull, kFields_liquids_0, 2, kCalls_liquids_0, 0, kConsts_liquids_0, 1, kBody_liquids_0, 0, kSwitches_liquids_0, 1}, // liquids
        {0x45, 0x3c1b8598aad2eee4ull, kFields_gases_0, 2, kCalls_gases_0, 0, kConsts_gases_0, 1, kBody_gases_0, 0, kSwitches_gases_0, 1}, // gases
        {0x113, 0xfd81c7cbdac0e6e9ull, kFields_exchange_0, 6, kCalls_exchange_0, 2, kConsts_exchange_0, 2, kBody_exchange_0, 0, kSwitches_exchange_0, 2}, // exchange
        {0x53f, 0x770d29272942b938ull, kFields_mix_0, 2, kCalls_mix_0, 0, kConsts_mix_0, 2, kBody_mix_0, 0, kSwitches_mix_0, 0}, // mix
        {0x364, 0x81b6b8b80f84f613ull, kFields_pollution_0, 18, kCalls_pollution_0, 0, kConsts_pollution_0, 0, kBody_pollution_0, 0, kSwitches_pollution_0, 0}, // pollution
    }};
inline constexpr const Row* kRows[] = {&kRow0};

} // namespace breach_pairs
