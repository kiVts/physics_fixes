#pragma once
#include <cstddef>
#include <cstdint>

namespace overlay_build {

struct Edge {
    int32_t at;      // kind 0: offset of the rel32; kind 1: the target distance from the start
    uint16_t kind;
    uint16_t callee; // group
};
struct Fn {
    const char* name;
    uint32_t size;
    uint64_t hash;
    const uint16_t* fields;
    uint16_t num_fields;
    const Edge* edges;
    uint16_t num_edges;
};
inline constexpr uint32_t kHead = 5, kHeadMin = 8; // the head is masked in functions of at least kHeadMin bytes

inline constexpr uint16_t kFields0[] = {0x65, 0x8c, 0x94, 0xec, 0x148, 0x176, 0x181, 0x18a, 0x1a8, 0x1b3, 0x1be, 0x1c9, 0x1dd, 0x3e1, 0x41d, 0x468, 0x4b4, 0x500, 0x54c, 0x592, 0x5de, 0x629, 0x675, 0x6bd, 0x709, 0x836, 0x986, 0xa03, 0xae6, 0xb66, 0xc48, 0xd8a, 0xdca, 0xe3a, 0xe7a, 0xea2, 0xf67, 0xf6e, 0x1015, 0x1032, 0x1054, 0x10a5, 0x110b, 0x12b9, 0x12e5};
inline constexpr Edge kEdges0[] = {{140, 0, 1}, {148, 0, 4}, {236, 0, 15}, {328, 0, 35}, {477, 0, 36}, {993, 0, 4}, {1053, 0, 38}, {1128, 0, 38}, {1204, 0, 38}, {1280, 0, 38}, {1356, 0, 38}, {1426, 0, 38}, {1502, 0, 38}, {1577, 0, 38}, {1653, 0, 38}, {1725, 0, 38}, {1801, 0, 38}, {2102, 0, 46}, {2438, 0, 46}, {2790, 0, 46}, {3144, 0, 46}, {3642, 0, 4}, {3706, 0, 3}, {3746, 0, 3}, {4117, 0, 54}, {4146, 0, 60}, {4180, 0, 4}, {4261, 0, 38}, {4363, 0, 46}, {4837, 0, 61}};
inline constexpr uint16_t kFields1[] = {0x65, 0x8c, 0x94, 0xec, 0x148, 0x176, 0x181, 0x18a, 0x1a8, 0x1b3, 0x1be, 0x1c9, 0x1dd, 0x3e1, 0x41d, 0x468, 0x4b4, 0x500, 0x54c, 0x592, 0x5de, 0x629, 0x675, 0x6bd, 0x709, 0x838, 0x988, 0xa05, 0xae8, 0xb69, 0xc49, 0xd8c, 0xdcc, 0xe3c, 0xe7c, 0xea4, 0xf69, 0xf70, 0x1017, 0x1034, 0x1056, 0x10a5, 0x110b, 0x12bb, 0x12e7};
inline constexpr Edge kEdges1[] = {{140, 0, 1}, {148, 0, 4}, {236, 0, 15}, {328, 0, 35}, {477, 0, 36}, {993, 0, 4}, {1053, 0, 38}, {1128, 0, 38}, {1204, 0, 38}, {1280, 0, 38}, {1356, 0, 38}, {1426, 0, 38}, {1502, 0, 38}, {1577, 0, 38}, {1653, 0, 38}, {1725, 0, 38}, {1801, 0, 38}, {2104, 0, 46}, {2440, 0, 46}, {2792, 0, 46}, {3145, 0, 46}, {3644, 0, 4}, {3708, 0, 3}, {3748, 0, 3}, {4119, 0, 54}, {4148, 0, 60}, {4182, 0, 4}, {4261, 0, 38}, {4363, 0, 46}, {4839, 0, 61}};
inline constexpr uint16_t kFields2[] = {0x3b, 0x50};
inline constexpr Edge kEdges2[] = {{59, 0, 2}, {80, 0, 3}};
inline constexpr uint16_t kFields3[] = {0x21, 0x41, 0x5b, 0x75, 0x8f, 0xa8};
inline constexpr Edge kEdges3[] = {{33, 0, 3}, {65, 0, 3}, {91, 0, 3}, {117, 0, 3}, {143, 0, 3}, {168, 0, 3}};
inline constexpr uint16_t kFields4[] = {0x12};
inline constexpr uint16_t kFields5[] = {0x27};
inline constexpr Edge kEdges5[] = {{39, 0, 5}};
inline constexpr uint16_t kFields6[] = {0x11};
inline constexpr Edge kEdges6[] = {{17, 0, 6}, {21, 1, 7}};
inline constexpr uint16_t kFields8[] = {0x9, 0x1b, 0x2a};
inline constexpr Edge kEdges8[] = {{9, 0, 8}, {27, 0, 9}, {42, 0, 10}, {156, 1, 11}, {99, 1, 13}};
inline constexpr uint16_t kFields9[] = {0x9, 0x23, 0x38, 0x44};
inline constexpr Edge kEdges9[] = {{9, 0, 8}, {35, 0, 9}, {56, 0, 97}, {68, 0, 98}, {72, 1, 99}};
inline constexpr uint16_t kFields10[] = {0x4};
inline constexpr Edge kEdges10[] = {{4, 0, 3}, {21, 1, 6}};
inline constexpr uint16_t kFields11[] = {0x35, 0x45, 0x62, 0x6d};
inline constexpr uint16_t kFields13[] = {0x9, 0x18};
inline constexpr Edge kEdges13[] = {{9, 0, 12}, {24, 0, 3}};
inline constexpr uint16_t kFields14[] = {0x6, 0x24, 0x152, 0x171, 0x178, 0x26b, 0x39b, 0x44b, 0x452, 0x50f};
inline constexpr uint16_t kFields15[] = {0x14, 0x2e};
inline constexpr Edge kEdges15[] = {{20, 0, 12}, {46, 0, 12}, {70, 1, 14}};
inline constexpr uint16_t kFields16[] = {0xb};
inline constexpr Edge kEdges16[] = {{11, 0, 3}};
inline constexpr uint16_t kFields17[] = {0x25, 0x32, 0x40, 0x4e, 0x5b, 0x69, 0x77};
inline constexpr Edge kEdges17[] = {{37, 0, 16}, {50, 0, 16}, {64, 0, 16}, {78, 0, 16}, {91, 0, 16}, {105, 0, 16}, {119, 0, 16}, {123, 1, 17}};
inline constexpr uint16_t kFields19[] = {0x9d};
inline constexpr Edge kEdges19[] = {{157, 0, 18}, {270, 1, 16}};
inline constexpr uint16_t kFields20[] = {0x37};
inline constexpr Edge kEdges20[] = {{55, 0, 19}, {59, 1, 20}};
inline constexpr uint16_t kFields22[] = {0x18, 0x26, 0x34};
inline constexpr Edge kEdges22[] = {{24, 0, 21}, {38, 0, 21}, {52, 0, 21}, {56, 1, 22}};
inline constexpr Edge kEdges23[] = {{8, 1, 19}};
inline constexpr uint16_t kFields24[] = {0x18, 0x26, 0x34};
inline constexpr Edge kEdges24[] = {{24, 0, 23}, {38, 0, 23}, {52, 0, 23}, {56, 1, 24}};
inline constexpr Edge kEdges25[] = {{8, 1, 21}};
inline constexpr uint16_t kFields26[] = {0x2f, 0x53};
inline constexpr Edge kEdges26[] = {{87, 1, 25}, {47, 0, 27}, {83, 0, 26}};
inline constexpr uint16_t kFields27[] = {0xbf};
inline constexpr Edge kEdges27[] = {{191, 0, 18}, {344, 1, 26}};
inline constexpr Edge kEdges28[] = {{8, 1, 23}};
inline constexpr uint16_t kFields29[] = {0x11};
inline constexpr Edge kEdges29[] = {{17, 0, 28}, {21, 1, 29}};
inline constexpr uint16_t kFields31[] = {0x9, 0x19, 0x28};
inline constexpr Edge kEdges31[] = {{9, 0, 30}, {25, 0, 9}, {40, 0, 31}, {144, 1, 32}, {90, 1, 33}};
inline constexpr uint16_t kFields32[] = {0x9, 0x21, 0x36};
inline constexpr Edge kEdges32[] = {{9, 0, 8}, {33, 0, 9}, {54, 0, 97}, {189, 1, 98}, {66, 1, 100}};
inline constexpr uint16_t kFields33[] = {0x4};
inline constexpr Edge kEdges33[] = {{4, 0, 3}, {21, 1, 28}};
inline constexpr uint16_t kFields35[] = {0x8, 0x17};
inline constexpr Edge kEdges35[] = {{8, 0, 12}, {23, 0, 3}};
inline constexpr uint16_t kFields36[] = {0x14, 0x2b};
inline constexpr Edge kEdges36[] = {{20, 0, 12}, {43, 0, 12}, {66, 1, 34}};
inline constexpr uint16_t kFields37[] = {0xb};
inline constexpr Edge kEdges37[] = {{11, 0, 3}};
inline constexpr uint16_t kFields38[] = {0x8d};
inline constexpr Edge kEdges38[] = {{141, 0, 27}};
inline constexpr uint16_t kFields39[] = {0xa4};
inline constexpr Edge kEdges39[] = {{164, 0, 37}};
inline constexpr uint16_t kFields41[] = {0x11};
inline constexpr Edge kEdges41[] = {{17, 0, 39}, {21, 1, 40}};
inline constexpr uint16_t kFields43[] = {0x9, 0x18, 0x27};
inline constexpr Edge kEdges43[] = {{9, 0, 41}, {24, 0, 9}, {39, 0, 42}, {138, 1, 43}, {89, 1, 44}};
inline constexpr uint16_t kFields44[] = {0x9, 0x20, 0x35};
inline constexpr Edge kEdges44[] = {{9, 0, 8}, {32, 0, 9}, {53, 0, 97}, {183, 1, 98}, {65, 1, 101}};
inline constexpr uint16_t kFields45[] = {0x4};
inline constexpr Edge kEdges45[] = {{4, 0, 3}, {21, 1, 39}};
inline constexpr uint16_t kFields47[] = {0x7, 0x16};
inline constexpr Edge kEdges47[] = {{7, 0, 12}, {22, 0, 3}};
inline constexpr uint16_t kFields48[] = {0x10, 0x26};
inline constexpr Edge kEdges48[] = {{16, 0, 12}, {38, 0, 12}, {60, 1, 45}};
inline constexpr uint16_t kFields49[] = {0xb};
inline constexpr Edge kEdges49[] = {{11, 0, 3}};
inline constexpr uint16_t kFields50[] = {0x11};
inline constexpr Edge kEdges50[] = {{17, 0, 47}, {21, 1, 48}};
inline constexpr uint16_t kFields52[] = {0x9, 0x17, 0x26};
inline constexpr Edge kEdges52[] = {{9, 0, 49}, {23, 0, 9}, {38, 0, 50}, {141, 1, 51}, {91, 1, 52}};
inline constexpr uint16_t kFields53[] = {0x9, 0x1f, 0x34};
inline constexpr Edge kEdges53[] = {{9, 0, 8}, {31, 0, 9}, {52, 0, 97}, {187, 1, 98}, {64, 1, 102}};
inline constexpr uint16_t kFields54[] = {0x4};
inline constexpr Edge kEdges54[] = {{4, 0, 3}, {21, 1, 47}};
inline constexpr uint16_t kFields56[] = {0x5, 0x14};
inline constexpr Edge kEdges56[] = {{5, 0, 12}, {20, 0, 3}};
inline constexpr uint16_t kFields57[] = {0x10, 0x27};
inline constexpr Edge kEdges57[] = {{16, 0, 12}, {39, 0, 12}, {59, 1, 53}};
inline constexpr uint16_t kFields58[] = {0xb};
inline constexpr Edge kEdges58[] = {{11, 0, 3}};
inline constexpr uint16_t kFields59[] = {0x29};
inline constexpr Edge kEdges59[] = {{41, 0, 55}, {76, 1, 56}};
inline constexpr uint16_t kFields60[] = {0x29};
inline constexpr Edge kEdges60[] = {{41, 0, 55}, {76, 1, 56}};
inline constexpr uint16_t kFields62[] = {0x6a};
inline constexpr Edge kEdges62[] = {{106, 0, 57}};
inline constexpr uint16_t kFields63[] = {0x18};
inline constexpr Edge kEdges63[] = {{24, 0, 58}, {56, 1, 59}};
inline constexpr uint16_t kFields65[] = {0xbb};
inline constexpr Edge kEdges65[] = {{187, 0, 57}};
inline constexpr uint16_t kFields66[] = {0x5e, 0x154, 0x16d, 0x23d, 0x247, 0x24e, 0x25a, 0x26a, 0x3c7, 0x3cf, 0x3d6, 0x404, 0x46b, 0x472, 0x489, 0x4e1, 0x58f, 0x703};
inline constexpr Edge kEdges66[] = {{1028, 0, 61}, {1249, 0, 36}, {1423, 0, 36}};
inline constexpr uint16_t kFields67[] = {0x3, 0x1a};
inline constexpr uint16_t kFields70[] = {0x22};
inline constexpr Edge kEdges70[] = {{34, 0, 65}};
inline constexpr uint16_t kFields71[] = {0x12, 0x57, 0x98, 0xc8, 0xd8};
inline constexpr Edge kEdges71[] = {{87, 0, 66}, {152, 0, 66}, {200, 0, 67}, {216, 0, 61}};
inline constexpr uint16_t kFields73[] = {0x5f, 0x90, 0xc1};
inline constexpr Edge kEdges73[] = {{95, 0, 68}, {144, 0, 68}, {193, 0, 68}};
inline constexpr uint16_t kFields74[] = {0x50};
inline constexpr Edge kEdges74[] = {{80, 0, 69}, {84, 1, 70}};
inline constexpr uint16_t kFields76[] = {0xa5, 0x2f1, 0x355};
inline constexpr Edge kEdges76[] = {{165, 0, 46}, {753, 0, 38}, {853, 0, 38}, {993, 1, 69}};
inline constexpr uint16_t kFields83[] = {0x60, 0xc2, 0x1be, 0x1fb, 0x21b, 0x26b, 0x28b, 0x2da, 0x2fa, 0x33c, 0x35c, 0x39c, 0x3bc, 0x3d0, 0x3dc};
inline constexpr Edge kEdges83[] = {{194, 0, 66}, {446, 0, 77}, {507, 0, 86}, {539, 0, 67}, {619, 0, 86}, {651, 0, 67}, {730, 0, 86}, {762, 0, 67}, {828, 0, 86}, {860, 0, 67}, {924, 0, 86}, {956, 0, 67}, {976, 0, 87}, {988, 0, 61}};
inline constexpr uint16_t kFields84[] = {0x60, 0xc2, 0x1be, 0x1fb, 0x21b, 0x26b, 0x28b, 0x2da, 0x2fa, 0x33c, 0x35c, 0x39c, 0x3bc, 0x3d0, 0x3dc};
inline constexpr Edge kEdges84[] = {{194, 0, 66}, {446, 0, 77}, {507, 0, 86}, {539, 0, 67}, {619, 0, 86}, {651, 0, 67}, {730, 0, 86}, {762, 0, 67}, {828, 0, 86}, {860, 0, 67}, {924, 0, 86}, {956, 0, 67}, {976, 0, 87}, {988, 0, 61}};
inline constexpr uint16_t kFields85[] = {0x65, 0xca, 0xd8, 0x101, 0x10e, 0x11c, 0x134, 0x13c, 0x15f, 0x170, 0x179, 0x19a, 0x1d8, 0x221, 0x269, 0x26e, 0x27f, 0x284, 0x295, 0x2b8, 0x303, 0x351, 0x399, 0x39e, 0x3aa, 0x3af, 0x3b6, 0x429, 0x481, 0x4c9, 0x4ce, 0x4da, 0x4df, 0x4e6, 0x547, 0x5a1, 0x5ea, 0x621, 0x630, 0x643, 0x6a0, 0x6f3, 0x73a, 0x798, 0x7f3, 0x87c, 0x888, 0x8a3, 0x903, 0x953, 0x99a, 0x9fc, 0xa53, 0xab6, 0xacd, 0xae5, 0xb70, 0xbcf, 0xbdc, 0xc44, 0xc8a, 0xd44, 0xda8};
inline constexpr Edge kEdges85[] = {{202, 0, 78}, {216, 0, 78}, {257, 0, 78}, {270, 0, 78}, {284, 0, 78}, {308, 0, 78}, {351, 0, 81}, {368, 0, 82}, {472, 0, 83}, {545, 0, 83}, {622, 0, 81}, {644, 0, 82}, {771, 0, 83}, {849, 0, 83}, {926, 0, 81}, {943, 0, 82}, {1065, 0, 83}, {1153, 0, 83}, {1230, 0, 81}, {1247, 0, 82}, {1351, 0, 83}, {1441, 0, 83}, {1696, 0, 83}, {1779, 0, 83}, {1944, 0, 83}, {2035, 0, 83}, {2307, 0, 83}, {2387, 0, 83}, {2556, 0, 83}, {2643, 0, 83}, {2928, 0, 83}, {3023, 0, 84}, {3036, 0, 85}, {3210, 0, 36}, {3396, 0, 83}, {3496, 0, 61}};
inline constexpr uint16_t kFields86[] = {0x65, 0xca, 0xd8, 0x101, 0x10e, 0x11c, 0x134, 0x13c, 0x15f, 0x170, 0x179, 0x19a, 0x1d8, 0x221, 0x269, 0x26e, 0x27f, 0x284, 0x295, 0x2b8, 0x303, 0x351, 0x399, 0x39e, 0x3aa, 0x3af, 0x3b6, 0x429, 0x481, 0x4c9, 0x4ce, 0x4da, 0x4df, 0x4e6, 0x547, 0x5a1, 0x5ea, 0x621, 0x630, 0x643, 0x6a0, 0x6f3, 0x73a, 0x798, 0x7f3, 0x87c, 0x888, 0x8a3, 0x903, 0x953, 0x99a, 0x9fc, 0xa53, 0xab6, 0xacd, 0xae5, 0xb70, 0xbcf, 0xbdc, 0xc44, 0xc8a, 0xd44, 0xda8};
inline constexpr Edge kEdges86[] = {{202, 0, 78}, {216, 0, 78}, {257, 0, 78}, {270, 0, 78}, {284, 0, 78}, {308, 0, 78}, {351, 0, 81}, {368, 0, 82}, {472, 0, 83}, {545, 0, 83}, {622, 0, 81}, {644, 0, 82}, {771, 0, 83}, {849, 0, 83}, {926, 0, 81}, {943, 0, 82}, {1065, 0, 83}, {1153, 0, 83}, {1230, 0, 81}, {1247, 0, 82}, {1351, 0, 83}, {1441, 0, 83}, {1696, 0, 83}, {1779, 0, 83}, {1944, 0, 83}, {2035, 0, 83}, {2307, 0, 83}, {2387, 0, 83}, {2556, 0, 83}, {2643, 0, 83}, {2928, 0, 83}, {3023, 0, 84}, {3036, 0, 85}, {3210, 0, 36}, {3396, 0, 83}, {3496, 0, 61}};
inline constexpr uint16_t kFields87[] = {0x65, 0xca, 0xd8, 0x101, 0x10e, 0x11c, 0x134, 0x13c, 0x15f, 0x170, 0x179, 0x19a, 0x1d8, 0x221, 0x269, 0x26e, 0x27f, 0x284, 0x295, 0x2b8, 0x303, 0x351, 0x399, 0x39e, 0x3aa, 0x3af, 0x3b6, 0x429, 0x481, 0x4c9, 0x4ce, 0x4da, 0x4df, 0x4e6, 0x547, 0x5a1, 0x5ea, 0x621, 0x630, 0x643, 0x6a0, 0x6f3, 0x73a, 0x798, 0x7f3, 0x87c, 0x888, 0x8a3, 0x903, 0x953, 0x99a, 0x9fc, 0xa53, 0xab6, 0xacd, 0xae5, 0xb70, 0xbcf, 0xbdc, 0xc44, 0xc8a, 0xd44, 0xda8};
inline constexpr Edge kEdges87[] = {{202, 0, 78}, {216, 0, 78}, {257, 0, 78}, {270, 0, 78}, {284, 0, 78}, {308, 0, 78}, {351, 0, 81}, {368, 0, 82}, {472, 0, 83}, {545, 0, 83}, {622, 0, 81}, {644, 0, 82}, {771, 0, 83}, {849, 0, 83}, {926, 0, 81}, {943, 0, 82}, {1065, 0, 83}, {1153, 0, 83}, {1230, 0, 81}, {1247, 0, 82}, {1351, 0, 83}, {1441, 0, 83}, {1696, 0, 83}, {1779, 0, 83}, {1944, 0, 83}, {2035, 0, 83}, {2307, 0, 83}, {2387, 0, 83}, {2556, 0, 83}, {2643, 0, 83}, {2928, 0, 83}, {3023, 0, 84}, {3036, 0, 85}, {3210, 0, 36}, {3396, 0, 83}, {3496, 0, 61}};
inline constexpr uint16_t kFields88[] = {0x14};
inline constexpr Edge kEdges88[] = {{20, 0, 79}, {27, 1, 80}};
inline constexpr uint16_t kFields90[] = {0xd, 0x28};
inline constexpr Edge kEdges90[] = {{13, 0, 3}, {40, 0, 9}, {153, 1, 79}};
inline constexpr uint16_t kFields91[] = {0xd};
inline constexpr Edge kEdges91[] = {{13, 0, 3}, {81, 1, 103}, {39, 1, 104}};
inline constexpr uint16_t kFields92[] = {0x6, 0x25, 0x37, 0x49, 0x5c, 0x64, 0x70, 0x94, 0xa1, 0xff, 0x10b, 0x12f, 0x143, 0x14f, 0x157, 0x169, 0x198, 0x1a0, 0x1a8, 0x1c6, 0x1d2, 0x1da, 0x1e2, 0x1fa, 0x202, 0x20a, 0x222, 0x263, 0x279, 0x289, 0x295, 0x2ad, 0x2b9, 0x2c1, 0x2c9, 0x2dd, 0x318, 0x324, 0x32b, 0x339, 0x354, 0x363, 0x36a, 0x386, 0x39b, 0x3a2, 0x3af, 0x3b8, 0x3c6, 0x3ce, 0x3db, 0x3e3, 0x3ec, 0x406, 0x40f, 0x418, 0x421, 0x42a, 0x433, 0x43c, 0x448, 0x460, 0x46b, 0x486, 0x4ac, 0x4b5, 0x4be, 0x4c7, 0x4d0, 0x4f1, 0x4fa, 0x503, 0x50c, 0x51c, 0x531, 0x546, 0x561, 0x571};
inline constexpr uint16_t kFields93[] = {0x6, 0x25, 0x37, 0x49, 0x5c, 0x64, 0x70, 0x94, 0xa1, 0xff, 0x10b, 0x12f, 0x143, 0x14f, 0x157, 0x169, 0x198, 0x1a0, 0x1a8, 0x1c6, 0x1d2, 0x1da, 0x1e2, 0x1fa, 0x202, 0x20a, 0x222, 0x263, 0x279, 0x289, 0x295, 0x2ad, 0x2b9, 0x2c1, 0x2c9, 0x2dd, 0x318, 0x324, 0x32b, 0x339, 0x354, 0x363, 0x36a, 0x386, 0x39b, 0x3a2, 0x3af, 0x3b8, 0x3c6, 0x3ce, 0x3db, 0x3e3, 0x3ec, 0x406, 0x40f, 0x418, 0x421, 0x42a, 0x433, 0x43c, 0x448, 0x460, 0x46b, 0x486, 0x4ac, 0x4b5, 0x4be, 0x4c7, 0x4d0, 0x4f1, 0x4fa, 0x503, 0x50c, 0x51c, 0x531, 0x546, 0x561, 0x571};
inline constexpr uint16_t kFields94[] = {0x6, 0x25, 0x37, 0x49, 0x5c, 0x64, 0x70, 0x94, 0xa1, 0xff, 0x10b, 0x12f, 0x143, 0x14f, 0x157, 0x169, 0x198, 0x1a0, 0x1a8, 0x1c6, 0x1d2, 0x1da, 0x1e2, 0x1fa, 0x202, 0x20a, 0x222, 0x263, 0x279, 0x289, 0x295, 0x2ad, 0x2b9, 0x2c1, 0x2c9, 0x2dd, 0x318, 0x324, 0x32b, 0x339, 0x354, 0x363, 0x36a, 0x386, 0x39b, 0x3a2, 0x3af, 0x3b8, 0x3c6, 0x3ce, 0x3db, 0x3e3, 0x3ec, 0x406, 0x40f, 0x418, 0x421, 0x42a, 0x433, 0x43c, 0x448, 0x460, 0x46b, 0x486, 0x4ac, 0x4b5, 0x4be, 0x4c7, 0x4d0, 0x4f1, 0x4fa, 0x503, 0x50c, 0x51c, 0x531, 0x546, 0x561, 0x571};
inline constexpr uint16_t kFields95[] = {0x6, 0x2b, 0x44, 0x56, 0x69, 0x71, 0x7d, 0xa1, 0xae, 0x10c, 0x118, 0x13c, 0x150, 0x15c, 0x164, 0x176, 0x1a8, 0x1b0, 0x1b8, 0x1d6, 0x1e2, 0x1ea, 0x1f2, 0x20a, 0x212, 0x21a, 0x232, 0x283, 0x291, 0x299, 0x2ae, 0x2ba, 0x2d2, 0x2e6, 0x2f2, 0x2fe, 0x323, 0x32f, 0x356, 0x370, 0x37d, 0x386, 0x390, 0x398, 0x3bd, 0x3d4, 0x3e1, 0x3ea, 0x3f3, 0x3fc, 0x409, 0x423, 0x435, 0x440, 0x453, 0x45c, 0x465, 0x46e, 0x477, 0x487, 0x49c, 0x4bc, 0x4d0, 0x4e2, 0x4eb, 0x4f4, 0x4fd, 0x506, 0x519, 0x525, 0x546, 0x561};
inline constexpr uint16_t kFields96[] = {0x6, 0x2b, 0x44, 0x56, 0x69, 0x71, 0x7d, 0xa1, 0xae, 0x10c, 0x118, 0x13c, 0x150, 0x15c, 0x164, 0x176, 0x1a8, 0x1b0, 0x1b8, 0x1d6, 0x1e2, 0x1ea, 0x1f2, 0x20a, 0x212, 0x21a, 0x232, 0x283, 0x291, 0x299, 0x2ae, 0x2ba, 0x2d2, 0x2e6, 0x2f2, 0x2fe, 0x323, 0x32f, 0x356, 0x370, 0x37d, 0x386, 0x390, 0x398, 0x3bd, 0x3d4, 0x3e1, 0x3ea, 0x3f3, 0x3fc, 0x409, 0x423, 0x435, 0x440, 0x453, 0x45c, 0x465, 0x46e, 0x477, 0x487, 0x49c, 0x4bc, 0x4d0, 0x4e2, 0x4eb, 0x4f4, 0x4fd, 0x506, 0x519, 0x525, 0x546, 0x561};
inline constexpr uint16_t kFields97[] = {0x6, 0x2b, 0x44, 0x56, 0x69, 0x71, 0x7d, 0xa1, 0xae, 0x10c, 0x118, 0x13c, 0x150, 0x15c, 0x164, 0x176, 0x1a8, 0x1b0, 0x1b8, 0x1d6, 0x1e2, 0x1ea, 0x1f2, 0x20a, 0x212, 0x21a, 0x232, 0x283, 0x291, 0x299, 0x2ae, 0x2ba, 0x2d2, 0x2e6, 0x2f2, 0x2fe, 0x323, 0x32f, 0x356, 0x370, 0x37d, 0x386, 0x390, 0x398, 0x3bd, 0x3d4, 0x3e1, 0x3ea, 0x3f3, 0x3fc, 0x409, 0x423, 0x435, 0x440, 0x453, 0x45c, 0x465, 0x46e, 0x477, 0x487, 0x49c, 0x4bc, 0x4d0, 0x4e2, 0x4eb, 0x4f4, 0x4fd, 0x506, 0x519, 0x525, 0x546, 0x561};
inline constexpr uint16_t kFields99[] = {0x1d, 0x24};
inline constexpr uint16_t kFields100[] = {0x1d, 0x24};
inline constexpr uint16_t kFields102[] = {0x23, 0x40, 0x60, 0x80, 0xa0, 0xbf};
inline constexpr Edge kEdges102[] = {{35, 0, 3}, {64, 0, 3}, {96, 0, 3}, {128, 0, 3}, {160, 0, 3}, {191, 0, 3}};
inline constexpr uint16_t kFields104[] = {0x21, 0x3c};
inline constexpr uint16_t kFields105[] = {0x21, 0x3c};
inline constexpr Edge kEdges106[] = {{94, 1, 91}, {37, 1, 92}};
inline constexpr Edge kEdges107[] = {{94, 1, 91}, {37, 1, 92}};
inline constexpr uint16_t kFields108[] = {0x1b};
inline constexpr Edge kEdges108[] = {{27, 0, 65}};
inline constexpr uint16_t kFields109[] = {0x19};
inline constexpr Edge kEdges109[] = {{25, 0, 93}};
inline constexpr uint16_t kFields110[] = {0x1a, 0x47, 0x4e, 0x58, 0x64, 0x71, 0xb2, 0xba, 0xd0, 0xd8, 0x10d, 0x11e, 0x12e, 0x146, 0x14d, 0x238, 0x244};
inline constexpr Edge kEdges110[] = {{71, 0, 94}, {269, 0, 66}, {286, 0, 66}, {302, 0, 66}, {568, 0, 67}, {580, 0, 61}};
inline constexpr uint16_t kFields111[] = {0x1a, 0x47, 0x4e, 0x58, 0x64, 0x71, 0xb2, 0xba, 0xd0, 0xd8, 0x10d, 0x11e, 0x12e, 0x146, 0x14d, 0x238, 0x244};
inline constexpr Edge kEdges111[] = {{71, 0, 94}, {269, 0, 66}, {286, 0, 66}, {302, 0, 66}, {568, 0, 67}, {580, 0, 61}};
inline constexpr uint16_t kFields112[] = {0x6c, 0x78, 0x80, 0x8b, 0x99};
inline constexpr Edge kEdges112[] = {{128, 0, 95}, {139, 0, 96}};
inline constexpr uint16_t kFields113[] = {0x6, 0x68, 0x88, 0x9a, 0xa6, 0xbd, 0xc9, 0xed, 0xfa, 0x15d, 0x184, 0x18c, 0x1ad, 0x1cb, 0x1e7, 0x201, 0x215, 0x229, 0x235, 0x254, 0x264, 0x270, 0x280, 0x28c, 0x29c, 0x2ca, 0x2e7, 0x308, 0x315, 0x31e, 0x328, 0x344, 0x34d, 0x374, 0x380, 0x389, 0x392, 0x39b, 0x3c8, 0x3e3, 0x40a, 0x412, 0x438, 0x43f, 0x451, 0x460, 0x46d, 0x476, 0x47f, 0x4a0, 0x4ac, 0x4b5, 0x4be, 0x4c7, 0x4f6};
inline constexpr uint16_t kFields114[] = {0x6, 0x68, 0x88, 0x9a, 0xa6, 0xbd, 0xc9, 0xed, 0xfa, 0x15d, 0x184, 0x18c, 0x1ad, 0x1cb, 0x1e7, 0x201, 0x215, 0x229, 0x235, 0x254, 0x264, 0x270, 0x280, 0x28c, 0x29c, 0x2ca, 0x2e7, 0x308, 0x315, 0x31e, 0x328, 0x344, 0x34d, 0x374, 0x380, 0x389, 0x392, 0x39b, 0x3c8, 0x3e3, 0x40a, 0x412, 0x438, 0x43f, 0x451, 0x460, 0x46d, 0x476, 0x47f, 0x4a0, 0x4ac, 0x4b5, 0x4be, 0x4c7, 0x4f6};
inline constexpr uint16_t kFields115[] = {0x6, 0x68, 0x88, 0x9a, 0xa6, 0xbd, 0xc9, 0xed, 0xfa, 0x15d, 0x184, 0x18c, 0x1ad, 0x1cb, 0x1e7, 0x201, 0x215, 0x229, 0x235, 0x254, 0x264, 0x270, 0x280, 0x28c, 0x29c, 0x2ca, 0x2e7, 0x308, 0x315, 0x31e, 0x328, 0x344, 0x34d, 0x374, 0x380, 0x389, 0x392, 0x39b, 0x3c8, 0x3e3, 0x40a, 0x412, 0x438, 0x43f, 0x451, 0x460, 0x46d, 0x476, 0x47f, 0x4a0, 0x4ac, 0x4b5, 0x4be, 0x4c7, 0x4f6};
inline constexpr uint16_t kFields116[] = {0x6, 0x85, 0x8d, 0xa8, 0xdc, 0xec, 0x104, 0x110, 0x14c, 0x15e, 0x16a, 0x181, 0x18d, 0x1b1, 0x1be, 0x221, 0x244, 0x24c, 0x26d, 0x295, 0x2bf, 0x2d3, 0x2e7, 0x2f3, 0x314, 0x324, 0x330, 0x340, 0x34c, 0x35c, 0x391, 0x3a7, 0x3c8, 0x3d5, 0x3de, 0x3ec, 0x3f4, 0x40d, 0x428, 0x435, 0x43e, 0x447, 0x468, 0x483, 0x4aa, 0x4b2, 0x4d3, 0x622, 0x639, 0x646, 0x64f, 0x658, 0x681, 0x689, 0x692, 0x69b, 0x6a4, 0x6ba, 0x6c3, 0x6ed};
inline constexpr uint16_t kFields117[] = {0x6, 0x85, 0x8d, 0xa8, 0xdc, 0xec, 0x104, 0x110, 0x14c, 0x15e, 0x16a, 0x181, 0x18d, 0x1b1, 0x1be, 0x221, 0x244, 0x24c, 0x26d, 0x295, 0x2bf, 0x2d3, 0x2e7, 0x2f3, 0x314, 0x324, 0x330, 0x340, 0x34c, 0x35c, 0x391, 0x3a7, 0x3c8, 0x3d5, 0x3de, 0x3ec, 0x3f4, 0x40d, 0x428, 0x435, 0x43e, 0x447, 0x468, 0x483, 0x4aa, 0x4b2, 0x4d3, 0x622, 0x639, 0x646, 0x64f, 0x658, 0x681, 0x689, 0x692, 0x69b, 0x6a4, 0x6ba, 0x6c3, 0x6ed};
inline constexpr uint16_t kFields118[] = {0x6, 0x85, 0x8d, 0xa8, 0xdc, 0xec, 0x104, 0x110, 0x14c, 0x15e, 0x16a, 0x181, 0x18d, 0x1b1, 0x1be, 0x221, 0x244, 0x24c, 0x26d, 0x295, 0x2bf, 0x2d3, 0x2e7, 0x2f3, 0x314, 0x324, 0x330, 0x340, 0x34c, 0x35c, 0x391, 0x3a7, 0x3c8, 0x3d5, 0x3de, 0x3ec, 0x3f4, 0x40d, 0x428, 0x435, 0x43e, 0x447, 0x468, 0x483, 0x4aa, 0x4b2, 0x4d3, 0x622, 0x639, 0x646, 0x64f, 0x658, 0x681, 0x689, 0x692, 0x69b, 0x6a4, 0x6ba, 0x6c3, 0x6ed};
inline constexpr uint16_t kFields119[] = {0xc, 0x1e, 0x24, 0x37};
inline constexpr uint16_t kFields121[] = {0x44, 0x64, 0x73};
inline constexpr Edge kEdges121[] = {{68, 0, 12}, {100, 0, 12}, {115, 0, 3}, {134, 1, 98}};
inline constexpr uint16_t kFields122[] = {0x3d, 0x59, 0x68};
inline constexpr Edge kEdges122[] = {{61, 0, 12}, {89, 0, 12}, {104, 0, 3}, {123, 1, 98}};
inline constexpr uint16_t kFields123[] = {0x39, 0x54, 0x63};
inline constexpr Edge kEdges123[] = {{57, 0, 12}, {84, 0, 12}, {99, 0, 3}, {118, 1, 98}};
inline constexpr uint16_t kFields124[] = {0x3c, 0x59, 0x68};
inline constexpr Edge kEdges124[] = {{60, 0, 12}, {89, 0, 12}, {104, 0, 3}, {123, 1, 98}};
inline constexpr Edge kEdges125[] = {{104, 1, 79}};
inline constexpr uint16_t kFields126[] = {0x6, 0x1b};
inline constexpr Edge kEdges126[] = {{6, 0, 9}, {27, 0, 97}, {42, 1, 103}};
inline constexpr Fn kFns[] = {
    {"FUN_1404a30d0", 0x133c, 0x6e70a2712d82daf7ull, kFields0, 45, kEdges0, 30}, // 6a9a9e20 6b0b0b98
    {"FUN_1404a30d0", 0x1340, 0x127d8fcc622b552dull, kFields1, 45, kEdges1, 30}, // 6b17ced0
    {"FUN_1408b8a50", 0x82, 0xd37deae8fd6392c6ull, kFields2, 2, kEdges2, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408dadd0", 0xd0, 0x95f9cec05a476792ull, kFields3, 6, kEdges3, 6}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"_aligned_free", 0x1b, 0xc3d96fa795cd7f9cull, kFields4, 1, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408b8ae0", 0xa7, 0xde20ff4a3390e3d0ull, kFields5, 1, kEdges5, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e01d0", 0x15, 0xe7cd2dac25c6c09bull, kFields6, 1, kEdges6, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e02d3", 0x7, 0x2be6c41bded5347eull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e01e5", 0x63, 0xb78ec4ba7443ccf0ull, kFields8, 3, kEdges8, 5}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e01e5", 0x48, 0xd75a24cea67a2803ull, kFields9, 4, kEdges9, 5}, // 6b17ced0
    {"FUN_1408e02be", 0x15, 0x3baa9bb0e1685102ull, kFields10, 1, kEdges10, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"_aligned_malloc", 0x7f, 0xacbc79ed855ddc88ull, kFields11, 4, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e02c8", 0x12, 0xc3aabddb96ecba78ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e0281", 0x3d, 0xf877f37acf273531ull, kFields13, 2, kEdges13, 2}, // 6a9a9e20 6b0b0b98
    {"memcpy", 0x675, 0x475033b932d208b4ull, kFields14, 10, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e0248", 0x39, 0xdb3badc53003f15cull, kFields15, 2, kEdges15, 3}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e028e", 0x30, 0x3be4a026a3337a06ull, kFields16, 1, kEdges16, 1}, // 6a9a9e20 6b0b0b98
    {"FUN_1408cd090", 0x7b, 0xada6944ac88fc17eull, kFields17, 7, kEdges17, 8}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408cd219", 0xd, 0x91c655b127e7f2e1ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408cd10b", 0x10e, 0x072539b526dd200bull, kFields19, 1, kEdges19, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e4140", 0x3b, 0x34b8435ba05c38a5ull, kFields20, 1, kEdges20, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e43b2", 0x9, 0xe726233a2586e1b5ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e417b", 0x38, 0x88d531ee4ebb7fd5ull, kFields22, 3, kEdges22, 4}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e43aa", 0x8, 0xa8c7f832281a39c5ull, nullptr, 0, kEdges23, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e41b3", 0x38, 0xac1886e6c68afbaaull, kFields24, 3, kEdges24, 4}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e43a2", 0x8, 0xa8c7f832281a39c5ull, nullptr, 0, kEdges25, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e41eb", 0x57, 0x3d6c86e4269e500aull, kFields26, 2, kEdges26, 3}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e4242", 0x158, 0x6c1e75fbf7313bc4ull, kFields27, 1, kEdges27, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e439a", 0x8, 0xa8c7f832281a39c5ull, nullptr, 0, kEdges28, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408de0b0", 0x15, 0xe7cd2dac25c6c09bull, kFields29, 1, kEdges29, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408de1a6", 0x7, 0x2be6c41bded5347eull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408de0c5", 0x5a, 0xf0448606680d514full, kFields31, 3, kEdges31, 5}, // 6a9a9e20 6b0b0b98
    {"FUN_1408de0c5", 0x42, 0xf927698c2ea0e09aull, kFields32, 3, kEdges32, 5}, // 6b17ced0
    {"FUN_1408de191", 0x15, 0x3baa9bb0e1685102ull, kFields33, 1, kEdges33, 2}, // 6a9a9e20 6b0b0b98
    {"FUN_1408de19b", 0x12, 0xc3aabddb96ecba78ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98
    {"FUN_1408de155", 0x3c, 0xec91c11decd13d75ull, kFields35, 2, kEdges35, 2}, // 6a9a9e20 6b0b0b98
    {"FUN_1408de11f", 0x36, 0x30537770a47c02ebull, kFields36, 2, kEdges36, 3}, // 6a9a9e20 6b0b0b98
    {"FUN_1408de161", 0x30, 0x3be4a026a3337a06ull, kFields37, 1, kEdges37, 1}, // 6a9a9e20 6b0b0b98
    {"FUN_1408b8480", 0x163, 0x6f0691db72842803ull, kFields38, 1, kEdges38, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_14017aac0", 0x12b, 0xcc790b423010d35bull, kFields39, 1, kEdges39, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_140175620", 0xc, 0xfdef38a48aa8b8eaull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e9340", 0x15, 0xe7cd2dac25c6c09bull, kFields41, 1, kEdges41, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e942f", 0x7, 0x2be6c41bded5347eull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e9355", 0x59, 0xe4902e76f75612c5ull, kFields43, 3, kEdges43, 5}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e9355", 0x41, 0xe1def218866b3f32ull, kFields44, 3, kEdges44, 5}, // 6b17ced0
    {"FUN_1408e941a", 0x15, 0x3baa9bb0e1685102ull, kFields45, 1, kEdges45, 2}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e9424", 0x12, 0xc3aabddb96ecba78ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e93df", 0x3b, 0x4245d4d6b3df0870ull, kFields47, 2, kEdges47, 2}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e93ae", 0x31, 0x7dc5e9dc1d02b8f4ull, kFields48, 2, kEdges48, 3}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e93ea", 0x30, 0x3be4a026a3337a06ull, kFields49, 1, kEdges49, 1}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e5530", 0x15, 0xe7cd2dac25c6c09bull, kFields50, 1, kEdges50, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e5620", 0x7, 0x2be6c41bded5347eull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408e5545", 0x5b, 0xda1e1be20617b0b6ull, kFields52, 3, kEdges52, 5}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e5545", 0x40, 0x01dc4eec6b41adbbull, kFields53, 3, kEdges53, 5}, // 6b17ced0
    {"FUN_1408e560b", 0x15, 0x3baa9bb0e1685102ull, kFields54, 1, kEdges54, 2}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e5615", 0x12, 0xc3aabddb96ecba78ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e55d2", 0x39, 0x229987691a180ed0ull, kFields56, 2, kEdges56, 2}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e55a0", 0x32, 0x0132f2c37e7826afull, kFields57, 2, kEdges57, 3}, // 6a9a9e20 6b0b0b98
    {"FUN_1408e55db", 0x30, 0x3be4a026a3337a06ull, kFields58, 1, kEdges58, 1}, // 6a9a9e20 6b0b0b98
    {"FUN_1404aa100", 0x4c, 0x29befbdc7e7ab5c9ull, kFields59, 1, kEdges59, 2}, // 6a9a9e20 6b0b0b98
    {"FUN_1404aa100", 0x4c, 0xa79f596000c44021ull, kFields60, 1, kEdges60, 2}, // 6b17ced0
    {"FUN_1404aa1c5", 0xc, 0x1609397ae85b8384ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1404aa14c", 0x79, 0x89a21451057d6e8full, kFields62, 1, kEdges62, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408dd3f0", 0x38, 0x3c31147f80fc1dc7ull, kFields63, 1, kEdges63, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408dd511", 0xb, 0x063acd2fe6de7837ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408dd428", 0xe9, 0xa5a0d1ecb0ec9bc7ull, kFields65, 1, kEdges65, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1404ae410", 0x788, 0xcc6dd0a03664fb71ull, kFields66, 18, kEdges66, 3}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"__security_check_cookie", 0x1e, 0xdb61e1378ed1d56cull, kFields67, 2, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot28_14008fd10", 0x3, 0x58389c18233078ffull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot65_140325ac0", 0xe, 0xb687197af8d1217aull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot66_140337d50", 0x2b, 0x89c908c9906b6452ull, kFields70, 1, kEdges70, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_140320cf0", 0xef, 0xfe34b193bd4e272aull, kFields71, 5, kEdges71, 4}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_140178690", 0x16b, 0x641137009167ce00ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1402cb910", 0xe4, 0xa8db79de4c736a6full, kFields73, 3, kEdges73, 3}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1402cc550", 0x54, 0x372c64a16cc09738ull, kFields74, 1, kEdges74, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1402cc985", 0x7, 0x28e8accdd346dfadull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1402cc5a4", 0x3e1, 0x5a986d56cd1d3b57ull, kFields76, 3, kEdges76, 4}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot80_140328e50", 0x8, 0x7d3d6530ed1b2d94ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot66_14008fd00", 0x3, 0x69bc481c23de2d4dull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot28_1400cb6a0", 0x4, 0xcc8f62da6a2da724ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot65_14033b700", 0x19, 0x5d1551e0a7784c70ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot65_140393b30", 0x82, 0x9bd0e262bab5d1a0ull, nullptr, 0, nullptr, 0}, // 6a9a9e20
    {"slot65_140393b30", 0x82, 0xb054853d43aea108ull, nullptr, 0, nullptr, 0}, // 6b0b0b98 6b17ced0
    {"slot66_140393bc0", 0x42e, 0x0f0f5cd00e24bec3ull, kFields83, 15, kEdges83, 14}, // 6a9a9e20
    {"slot66_140393bc0", 0x42e, 0xa3ff9c3176727dfbull, kFields84, 15, kEdges84, 14}, // 6b0b0b98 6b17ced0
    {"FUN_1403957d0", 0xdff, 0x6246494486866a19ull, kFields85, 63, kEdges85, 36}, // 6a9a9e20
    {"FUN_1403957d0", 0xdff, 0x873796e27cea1e7eull, kFields86, 63, kEdges86, 36}, // 6b0b0b98
    {"FUN_1403957d0", 0xdff, 0x4c91b448d548ca8full, kFields87, 63, kEdges87, 36}, // 6b17ced0
    {"FUN_1408c18f0", 0x1b, 0xa0ffdc7bbfec6145ull, kFields88, 1, kEdges88, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408c19a4", 0xb, 0xddf80dab376aae08ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1408c190b", 0x99, 0xf3ebb75de7288348ull, kFields90, 2, kEdges90, 3}, // 6a9a9e20 6b0b0b98
    {"FUN_1408c190b", 0x27, 0x46f81b2aea2b50c6ull, kFields91, 1, kEdges91, 3}, // 6b17ced0
    {"cos (double)", 0x57a, 0xda733642d99d5b2cull, kFields92, 78, nullptr, 0}, // 6a9a9e20
    {"cos (double)", 0x57a, 0x18d6cb54d5389704ull, kFields93, 78, nullptr, 0}, // 6b0b0b98
    {"cos (double)", 0x57a, 0xd5b547d55454c05dull, kFields94, 78, nullptr, 0}, // 6b17ced0
    {"sin (double)", 0x56a, 0xb6c236e039f06a8cull, kFields95, 72, nullptr, 0}, // 6a9a9e20
    {"sin (double)", 0x56a, 0xc1f9de2b8f308590ull, kFields96, 72, nullptr, 0}, // 6b0b0b98
    {"sin (double)", 0x56a, 0x4d53e16b263565d4ull, kFields97, 72, nullptr, 0}, // 6b17ced0
    {"FUN_14017a380", 0x17b, 0x2a5241dc65a37bb1ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_14017a710", 0x3c, 0x18a4b873cd927a99ull, kFields99, 2, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_14017a770", 0x3c, 0x8b1195d98a3807c6ull, kFields100, 2, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_140179ec0", 0x172, 0x457d210a9dec4440ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1403965d0", 0xdb, 0x21d25a83243341f6ull, kFields102, 6, kEdges102, 6}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot80_140393a40", 0x7, 0x15ad929f8487c420ull, nullptr, 0, nullptr, 0}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"slot65_1403a0b00", 0xab, 0xca808227f15225b6ull, kFields104, 2, nullptr, 0}, // 6a9a9e20
    {"slot65_1403a0b00", 0xab, 0x82de2d9d4acd724eull, kFields105, 2, nullptr, 0}, // 6b0b0b98 6b17ced0
    {"slot66_1403a0bf0", 0x25, 0xbe43d2ea2e1316cfull, nullptr, 0, kEdges106, 2}, // 6a9a9e20
    {"slot66_1403a0bf0", 0x25, 0x76b8d4b2fca05637ull, nullptr, 0, kEdges107, 2}, // 6b0b0b98 6b17ced0
    {"FUN_1403a0c4e", 0x2f, 0x71afec5960bdafb4ull, kFields108, 1, kEdges108, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1403a0c15", 0x39, 0x1300b54575d9891aull, kFields109, 1, kEdges109, 1}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"FUN_1403a2930", 0x25c, 0x51ad0fc948ad420full, kFields110, 17, kEdges110, 6}, // 6a9a9e20
    {"FUN_1403a2930", 0x25c, 0xf94a36dda87acadfull, kFields111, 17, kEdges111, 6}, // 6b0b0b98 6b17ced0
    {"FUN_14039d720", 0xcf, 0x9ed89f1cd9022a05ull, kFields112, 5, kEdges112, 2}, // 6a9a9e20 6b0b0b98 6b17ced0
    {"cosf", 0x4ff, 0xece44191fe5ae2e7ull, kFields113, 55, nullptr, 0}, // 6a9a9e20
    {"cosf", 0x4ff, 0xd5d8ceca41dbfc9full, kFields114, 55, nullptr, 0}, // 6b0b0b98
    {"cosf", 0x4ff, 0x9ed6185ebc5a6086ull, kFields115, 55, nullptr, 0}, // 6b17ced0
    {"sinf", 0x6f6, 0x04049fafac7ab014ull, kFields116, 60, nullptr, 0}, // 6a9a9e20
    {"sinf", 0x6f6, 0xcbc8c1eeb92b51a8ull, kFields117, 60, nullptr, 0}, // 6b0b0b98
    {"sinf", 0x6f6, 0xa6264d21202058f0ull, kFields118, 60, nullptr, 0}, // 6b17ced0
    {"out-of-memory exit (logs, then terminates the process; never returns)", 0x3b, 0x0e6199b7a8d54282ull, kFields119, 4, nullptr, 0}, // 6b17ced0
    {"6b17ced0_FUN_140944d33", 0x17, 0x0b5fe53e1e8e1ff5ull, nullptr, 0, nullptr, 0}, // 6b17ced0
    {"6b17ced0_FUN_140944cad", 0x86, 0xdbbd8b919f7731ffull, kFields121, 3, kEdges121, 4}, // 6b17ced0
    {"6b17ced0_FUN_140942ad7", 0x7b, 0x2300b4b81a9296b6ull, kFields122, 3, kEdges122, 4}, // 6b17ced0
    {"6b17ced0_FUN_14094daa6", 0x76, 0xc388ba1e36453dc6ull, kFields123, 3, kEdges123, 4}, // 6b17ced0
    {"6b17ced0_FUN_14094a075", 0x7b, 0xe8fc7e3586fc981aull, kFields124, 3, kEdges124, 4}, // 6b17ced0
    {"6b17ced0_FUN_14092736c", 0x68, 0x3e7c13fe3be17c13ull, nullptr, 0, kEdges125, 1}, // 6b17ced0
    {"6b17ced0_FUN_140927342", 0x2a, 0x4f64a5a3272c5bd0ull, kFields126, 2, kEdges126, 3}, // 6b17ced0
};
inline constexpr uint16_t kGroups = 105;
inline constexpr uint16_t kGroupStart[] = {0, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 45, 46, 47, 48, 49, 50, 51, 52, 54, 55, 56, 57, 58, 59, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 83, 85, 88, 89, 90, 92, 95, 98, 99, 100, 101, 102, 103, 104, 106, 108, 109, 110, 112, 113, 116, 119, 120, 121, 122, 123, 124, 125, 126, 127}; // variants of group g: [kGroupStart[g], kGroupStart[g + 1])
inline constexpr uint16_t kRoot = 0;
inline constexpr uint16_t kSlot28[] = {62, 73};
inline constexpr uint16_t kSlot36[] = {62, 73};
inline constexpr uint16_t kSlot65[] = {63, 74, 75, 89};
inline constexpr uint16_t kSlot66[] = {64, 72, 76, 90};
inline constexpr uint16_t kSlot80[] = {71, 88};
struct SlotGroups {
    int slot;
    const uint16_t* groups;
    size_t n;
};
inline constexpr SlotGroups kSlotGroups[] = {{28, kSlot28, 2}, {36, kSlot36, 2}, {65, kSlot65, 4}, {66, kSlot66, 4}, {80, kSlot80, 2}};

} // namespace overlay_build
