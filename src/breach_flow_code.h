#pragma once
#include <cstddef>
#include <cstdint>

namespace breach_flow_code {
constexpr size_t kEnvLen = 0x2a4, kRayLen = 0xa4e;
// Calls in the query, in address order (offsets of the E8): the ray first, the pollution read second.
constexpr size_t kEnvRayCall = 0xaa, kEnvPollutionCall = 0xee;
constexpr const char* kEnvPattern =
    "48 89 5c 24 10 48 89 6c 24 18 56 41 56 41 57 48 81 ec a0 00 00 00 48 8b b4 24 f0 00 00 00 48 8b "
    "c1 48 8b 8c 24 f8 00 00 00 4d 8b f9 48 8b 9c 24 00 01 00 00 49 8b e8 4c 8b f2 c7 06 00 00 80 3f "
    "48 85 c9 74 14 48 8b 84 24 e8 00 00 00 48 83 c1 30 48 89 08 e9 32 02 00 00 48 89 bc 24 c0 00 00 "
    "00 48 8d 8c 24 f0 00 00 00 48 8b bc 24 e0 00 00 00 4c 8d 4c 24 30 48 89 4c 24 20 48 8d 54 24 50 "
    "0f 29 b4 24 90 00 00 00 4c 8b c7 0f 29 bc 24 80 00 00 00 48 8b c8 44 0f 29 44 24 70 0f 57 ff c7 "
    "84 24 f0 00 00 00 00 00 00 00 e8 ?? ?? ?? ?? f3 0f 10 b4 24 f0 00 00 00 48 8b 84 24 e8 00 00 00 "
    "44 0f 5a c6 48 89 18 66 44 0f 2f 47 08 0f 86 b6 00 00 00 0f 10 07 48 8d 54 24 30 49 8b cf f2 0f "
    "10 4f 10 0f 29 44 24 30 f2 0f 11 4c 24 40 e8 ?? ?? ?? ?? f3 0f 11 43 20 48 8b d7 f3 0f 58 05 ?? "
    "?? ?? ?? 49 8b ce c7 43 24 00 00 a0 41 f3 0f 11 43 40 e8 ?? ?? ?? ?? f3 0f 10 0d ?? ?? ?? ?? f3 "
    "0f 10 5b 40 f3 0f 58 1d ?? ?? ?? ?? f3 0f 11 43 44 f3 0f 11 33 c7 43 04 00 00 fa c4 f2 44 0f 5c "
    "47 08 66 41 0f 5a c0 f3 0f 5f f8 f3 0f 10 05 ?? ?? ?? ?? f3 0f 59 3d ?? ?? ?? ?? f3 0f 5c c7 f3 "
    "0f 5e c8 f3 0f 58 0d ?? ?? ?? ?? f3 0f 59 0d ?? ?? ?? ?? f3 0f 5e 0d ?? ?? ?? ?? f3 0f 5c d9 f3 "
    "0f 11 5b 08 e9 d1 00 00 00 f3 0f 10 43 38 41 b0 01 f3 0f 58 05 ?? ?? ?? ?? f3 0f 10 4b 34 48 8b "
    "d7 f3 0f 58 0d ?? ?? ?? ?? 49 8b ce c7 43 40 00 00 a0 41 c7 43 18 00 00 00 00 f3 0f 11 43 38 f3 "
    "0f 10 43 1c f3 0f 58 05 ?? ?? ?? ?? f3 0f 11 4b 34 f3 0f 11 43 1c e8 ?? ?? ?? ?? f3 0f 11 73 04 "
    "f3 0f 10 35 ?? ?? ?? ?? f3 0f 11 43 44 c7 03 00 24 74 49 f2 0f 10 47 08 66 0f 2f 05 ?? ?? ?? ?? "
    "77 27 66 0f 5a c8 0f 28 c6 f3 0f 5c cf f3 0f 59 0d ?? ?? ?? ?? f3 0f 5c c1 f3 0f 10 0d ?? ?? ?? "
    "?? e8 ?? ?? ?? ?? 0f 28 f8 f3 0f 10 4b 40 48 8b d7 f3 0f 59 0d ?? ?? ?? ?? 48 8b cd f3 0f 5e cf "
    "f3 0f 11 4b 08 e8 ?? ?? ?? ?? f3 0f 5c f0 f3 0f 5f 35 ?? ?? ?? ?? f3 0f 11 36 45 33 c0 48 8b d5 "
    "48 8b cf e8 ?? ?? ?? ?? 44 0f 28 44 24 70 0f 28 bc 24 80 00 00 00 0f 28 b4 24 90 00 00 00 48 8b "
    "bc 24 c0 00 00 00 f3 0f 11 43 48 4c 8d 9c 24 a0 00 00 00 49 8b 5b 28 49 8b 6b 30 49 8b e3 41 5f "
    "41 5e 5e c3 ";
constexpr const char* kRayPattern =
    "48 8b c4 55 41 54 41 55 48 8d 6c 24 80 48 81 ec 80 01 00 00 f3 0f 10 81 c4 3b 0b 00 4d 8b e9 0f "
    "29 70 a8 4c 8b e2 0f 29 78 98 0f 57 ff 44 0f 29 40 88 44 0f 29 88 78 ff ff ff 44 0f 29 90 68 ff "
    "ff ff 45 0f 57 d2 44 0f 29 98 58 ff ff ff 45 0f 57 db 44 0f 29 a0 48 ff ff ff 45 0f 57 e4 44 0f "
    "29 a8 38 ff ff ff 45 0f 57 ed 44 0f 29 b0 28 ff ff ff f3 44 0f 10 35 ?? ?? ?? ?? 44 0f 29 b8 18 "
    "ff ff ff 45 0f 57 ff 48 89 70 d8 48 8b f1 48 89 78 d0 33 ff 41 0f 2f c4 4c 89 70 c8 4d 8b f0 4c "
    "89 78 c0 4c 8b bd c0 00 00 00 41 89 3f f2 0f 11 7c 24 50 f2 44 0f 11 54 24 60 f2 0f 11 7c 24 58 "
    "f3 44 0f 11 64 24 40 f3 44 0f 11 64 24 44 0f 86 6a 06 00 00 f2 41 0f 10 08 f2 45 0f 10 58 10 66 "
    "0f 5a c9 66 45 0f 5a db f3 0f 5c 89 bc 3b 0b 00 f3 44 0f 5c 99 c0 3b 0b 00 0f 28 c1 f3 0f 11 8d "
    "b0 00 00 00 f3 0f 59 c1 41 0f 28 d3 f3 41 0f 59 d3 f3 0f 58 d0 0f 57 c0 0f 2e c2 77 11 0f 57 f6 "
    "f3 0f 51 f2 f3 0f 11 b5 a0 00 00 00 eb 1b 0f 28 c2 e8 ?? ?? ?? ?? f3 0f 10 8d b0 00 00 00 0f 28 "
    "f0 f3 0f 11 85 a0 00 00 00 41 0f 2f f4 76 1d 44 0f 28 c9 45 0f 28 c3 f3 44 0f 5e ce f3 44 0f 5e "
    "c6 f3 44 0f 11 8d c0 00 00 00 eb 11 f3 44 0f 11 b5 c0 00 00 00 45 0f 28 ce 45 0f 57 c0 8b 86 dc "
    "3b 0b 00 f3 44 0f 11 85 a8 00 00 00 85 c0 0f 85 e3 01 00 00 8b 86 b4 f8 07 00 0f 57 c0 2b 86 d8 "
    "3b 0b 00 f3 45 0f 59 d8 f3 41 0f 59 c9 f3 48 0f 2a c0 f3 44 0f 58 d9 f3 0f 5e 05 ?? ?? ?? ?? f3 "
    "44 0f 59 1d ?? ?? ?? ?? f3 0f 59 05 ?? ?? ?? ?? f3 44 0f 5c d8 44 0f 2f 1d ?? ?? ?? ?? 0f 86 57 "
    "05 00 00 f3 0f 10 05 ?? ?? ?? ?? 41 0f 2f c3 0f 86 45 05 00 00 41 0f 28 c3 48 89 9c 24 78 01 00 "
    "00 f3 0f 58 05 ?? ?? ?? ?? 41 0f 28 ce f3 0f 59 05 ?? ?? ?? ?? f3 0f 5e 05 ?? ?? ?? ?? f3 48 0f "
    "2c d8 8b c3 f3 0f 10 b4 86 e0 3b 0b 00 e8 ?? ?? ?? ?? 8d 43 01 25 ff 01 00 00 f3 0f 10 8c 86 e0 "
    "3b 0b 00 f3 0f 5c ce f3 0f 59 c1 f3 0f 58 c6 e8 ?? ?? ?? ?? 48 8b 9c 24 78 01 00 00 41 0f 28 ce "
    "41 0f 28 d3 0f 28 d8 f3 0f 10 86 c4 3b 0b 00 f3 41 0f 59 d3 f3 44 0f 59 1d ?? ?? ?? ?? f3 41 0f "
    "58 d6 f3 0f 5e ca f3 0f 5c 0d ?? ?? ?? ?? 44 0f 5a d1 0f 5a c8 f2 44 0f 59 15 ?? ?? ?? ?? f3 0f "
    "10 05 ?? ?? ?? ?? 44 0f 2f d8 f2 44 0f 59 d1 f2 44 0f 58 d7 66 41 0f 5a ca f3 41 0f 58 cc f3 41 "
    "0f 11 0f 77 06 44 0f 28 d8 eb 0a 45 0f 2f f3 77 04 45 0f 28 de f3 0f 10 05 ?? ?? ?? ?? f3 41 0f "
    "58 de f3 0f 5c 0d ?? ?? ?? ?? 45 0f 28 f9 f3 44 0f 59 fb 44 0f 28 eb f3 45 0f 59 eb 45 0f 28 d8 "
    "f3 44 0f 59 db f3 44 0f 59 f8 f3 44 0f 59 d8 f3 44 0f 59 e8 f3 45 0f 58 fc f3 45 0f 58 dc 0f 5a "
    "c1 f3 45 0f 58 ec f2 41 0f 10 4e 08 f2 0f 5c c8 66 0f 5a d9 f3 0f 5e 1d ?? ?? ?? ?? 41 0f 2f dc "
    "77 17 0f 57 db f3 44 0f 59 fb f3 44 0f 59 eb f3 44 0f 59 db e9 e5 03 00 00 44 0f 2f f3 77 04 41 "
    "0f 28 de f3 44 0f 59 fb f3 44 0f 59 eb f3 44 0f 59 db e9 c7 03 00 00 83 f8 01 0f 85 ba 03 00 00 "
    "f3 0f 10 3d ?? ?? ?? ?? 41 0f 28 d3 f3 41 0f 59 d0 0f 28 c1 f3 41 0f 59 c1 f3 0f 58 d0 f3 0f 59 "
    "15 ?? ?? ?? ?? 0f 28 c2 f3 0f 11 95 b8 00 00 00 f3 0f 59 c7 0f 2f 05 ?? ?? ?? ?? f3 0f 11 44 24 "
    "48 0f 86 51 03 00 00 f3 0f 10 0d ?? ?? ?? ?? 0f 2f c8 0f 86 40 03 00 00 e8 ?? ?? ?? ?? f3 44 0f "
    "10 15 ?? ?? ?? ?? 44 0f 28 c0 f3 44 0f 10 0d ?? ?? ?? ?? f3 45 0f 58 c6 0f 28 c6 f3 41 0f 58 c2 "
    "f3 44 0f 59 c7 f3 44 0f 59 86 c4 3b 0b 00 f3 44 0f 59 05 ?? ?? ?? ?? f3 44 0f 5e c0 41 0f 28 f0 "
    "41 0f 57 f1 0f 28 c6 e8 ?? ?? ?? ?? 0f 28 f8 0f 28 c6 e8 ?? ?? ?? ?? f3 0f 10 a5 c0 00 00 00 f3 "
    "44 0f 10 bd a8 00 00 00 0f 28 dc f3 0f 59 df 41 0f 28 cf f3 0f 59 c8 f3 0f 5c d9 41 0f 28 cf f3 "
    "0f 59 cf f3 0f 59 9d a0 00 00 00 f3 0f 5c 9d b0 00 00 00 f3 0f 11 5c 24 40 0f 28 dc f3 0f 59 d8 "
    "41 0f 28 c0 f3 0f 58 d9 f3 0f 59 9d a0 00 00 00 f3 41 0f 5c db f3 0f 11 5c 24 44 e8 ?? ?? ?? ?? "
    "0f 28 f0 41 0f 28 c0 e8 ?? ?? ?? ?? f3 0f 10 bd c0 00 00 00 41 0f 28 cf f3 0f 59 c8 0f 28 d7 f3 "
    "0f 59 d6 f3 0f 5c d1 f3 0f 59 95 a0 00 00 00 f3 0f 5c 95 b0 00 00 00 0f 5a ca 0f 57 d2 f2 0f 58 "
    "ca f2 0f 11 4c 24 50 0f 28 cf f3 0f 59 c8 41 0f 28 c7 f3 0f 59 c6 f3 0f 10 35 ?? ?? ?? ?? f3 0f "
    "58 c8 f3 0f 59 8d a0 00 00 00 f3 41 0f 5c cb 0f 5a c1 f2 0f 58 c2 f2 0f 11 44 24 58 f3 0f 10 85 "
    "b8 00 00 00 0f 28 c8 f3 0f 59 c8 0f 28 c1 f3 0f 11 8d b0 00 00 00 f3 0f 10 4c 24 48 f3 0f 58 c6 "
    "f3 0f 59 c9 f3 0f 58 0d ?? ?? ?? ?? f3 0f 5e f0 41 0f 28 c6 f3 0f 5c 35 ?? ?? ?? ?? f3 0f 5e c1 "
    "f3 0f 11 b5 a0 00 00 00 e8 ?? ?? ?? ?? 44 0f 28 c0 f3 44 0f 5c 05 ?? ?? ?? ?? 0f 28 cf 48 8d 4c "
    "24 30 41 0f 57 c9 0f 28 d6 f3 0f 11 4c 24 30 41 0f 57 d1 41 0f 28 cf f3 0f 11 54 24 34 41 0f 57 "
    "c9 f3 0f 11 4c 24 38 e8 ?? ?? ?? ?? f3 0f 10 35 ?? ?? ?? ?? 0f 28 c6 e8 ?? ?? ?? ?? 0f 28 f8 0f "
    "28 c6 e8 ?? ?? ?? ?? f3 0f 10 ae c4 3b 0b 00 0f 28 d0 f3 0f 10 a5 c0 00 00 00 41 0f 28 c0 f3 0f "
    "10 9d a8 00 00 00 44 0f 28 dc f3 44 0f 10 6c 24 34 0f 28 cb f3 41 0f 59 c4 44 0f 28 fc f3 0f 59 "
    "ca f3 0f 59 c5 f3 44 0f 59 da f3 41 0f 59 c2 f3 44 0f 59 ff f3 45 0f 59 e8 f3 44 0f 5c f9 f3 0f "
    "59 df f3 0f 10 4c 24 30 f3 44 0f 59 ed f3 44 0f 58 db f3 41 0f 59 c8 f3 45 0f 59 f8 f3 45 0f 59 "
    "ea f3 45 0f 59 d8 f3 0f 59 cd f3 45 0f 58 ec f3 44 0f 59 dd f3 44 0f 59 fd f3 44 0f 58 e8 f3 41 "
    "0f 59 ca f3 0f 10 44 24 38 f3 41 0f 59 c0 f3 45 0f 59 da f3 41 0f 58 cc f3 0f 59 c5 f3 45 0f 59 "
    "fa f3 41 0f 59 c2 f3 44 0f 58 f9 f3 41 0f 58 c4 f3 44 0f 58 d8 f3 0f 10 85 b8 00 00 00 0f 2f 05 "
    "?? ?? ?? ?? 76 78 f3 0f 10 0d ?? ?? ?? ?? 0f 2f c8 76 6b f3 0f 10 8d a0 00 00 00 45 0f 57 d2 0f "
    "5a c9 0f 5a c5 f2 0f 59 0d ?? ?? ?? ?? f2 0f 59 c8 f2 44 0f 5c d1 f3 0f 10 8d b0 00 00 00 66 41 "
    "0f 5a c2 f3 41 0f 58 07 f3 41 0f 11 07 f3 0f 10 05 ?? ?? ?? ?? f3 0f 58 c8 f3 0f 5e c1 f3 0f 5c "
    "05 ?? ?? ?? ?? f3 0f 59 c5 f3 0f 59 05 ?? ?? ?? ?? f3 44 0f 5c e8 eb 0d 45 0f 57 db eb 07 f2 44 "
    "0f 10 54 24 60 f3 41 0f 10 07 f3 0f 5c 05 ?? ?? ?? ?? 0f 5a c0 e9 ec fb ff ff 45 0f 57 db f3 0f "
    "10 44 24 40 f3 0f 10 4c 24 44 f3 44 0f 10 0d ?? ?? ?? ?? f3 0f 10 35 ?? ?? ?? ?? 0f 5a c0 0f 5a "
    "c9 f2 41 0f 58 06 f2 41 0f 58 4e 10 66 0f 5a c0 66 0f 5a f9 44 0f 28 c0 f3 0f 11 85 c0 00 00 00 "
    "f3 45 0f 58 c1 f3 0f 11 bd a0 00 00 00 41 0f 28 c0 f3 0f 5e c6 e8 ?? ?? ?? ?? f3 0f 59 c6 f3 41 "
    "0f 58 f9 f3 44 0f 5c c0 0f 28 c7 f3 0f 5e c6 e8 ?? ?? ?? ?? f3 44 0f 58 05 ?? ?? ?? ?? 4c 8b 96 "
    "30 c0 00 00 8b c7 f3 0f 59 c6 0f 57 f6 89 7c 24 38 89 45 a8 41 0f 5a c8 48 89 7c 24 30 89 7c 24 "
    "38 f3 0f 5c f8 f2 0f 10 05 ?? ?? ?? ?? 66 0f 14 c8 f3 45 0f 58 c1 0f 57 c0 0f 11 4d 88 f3 0f 58 "
    "3d ?? ?? ?? ?? f3 44 0f 5e 05 ?? ?? ?? ?? f3 0f 10 0d ?? ?? ?? ?? 0f 5a d7 f3 41 0f 58 f9 0f 14 "
    "c1 f3 41 0f 2c d0 f2 0f 11 45 a0 0f 57 c0 f3 0f 5e 3d ?? ?? ?? ?? 83 e2 1f 48 c1 e2 05 f2 0f 11 "
    "55 80 f3 0f 2c cf f2 0f 11 75 80 83 e1 1f f2 0f 11 55 98 48 03 d1 0f 11 44 24 70 48 8d 0c 52 41 "
    "39 3c ca 76 4a 66 66 66 0f 1f 84 00 00 00 00 00 48 8d 44 24 30 48 89 44 24 28 4c 8d 04 ff 48 8d "
    "44 24 60 49 c1 e0 04 4d 03 44 ca 08 4c 8d 4c 24 70 48 8d 55 88 48 89 44 24 20 e8 ?? ?? ?? ?? 84 "
    "c0 0f 85 ab 00 00 00 ff c7 41 3b 3c ca 72 c1 f3 0f 10 85 c0 00 00 00 41 0f 28 fc f3 0f 10 8d a0 "
    "00 00 00 45 0f 28 c4 0f 5a c0 0f 5a c9 45 0f 28 cc 49 8b d6 f2 0f 11 8d a0 00 00 00 48 8b ce f2 "
    "0f 11 85 c0 00 00 00 e8 ?? ?? ?? ?? 48 8b bc 24 68 01 00 00 0f 57 c9 48 8b b4 24 70 01 00 00 f3 "
    "0f 5a c8 f2 0f 59 ce 66 0f 5a d1 f2 41 0f 10 4e 08 f3 41 0f 58 17 4c 8b b4 24 60 01 00 00 f3 41 "
    "0f 11 17 f3 0f 5c 15 ?? ?? ?? ?? 4c 8b bc 24 58 01 00 00 0f 5a c2 f2 0f 5c c8 66 0f 5a d1 f3 0f "
    "5e 15 ?? ?? ?? ?? 41 0f 2f d4 77 3f 41 0f 28 d4 eb 43 f3 0f 10 7c 24 30 f3 44 0f 10 44 24 34 f3 "
    "41 0f 58 fc f3 44 0f 10 4c 24 38 f3 45 0f 58 c4 f2 0f 10 44 24 70 f3 45 0f 58 cc f2 0f 10 74 24 "
    "78 f2 0f 10 4d 80 e9 46 ff ff ff 44 0f 2f f2 77 04 41 0f 28 d6 f2 0f 10 85 c0 00 00 00 4c 8d 9c "
    "24 80 01 00 00 f2 0f 58 44 24 50 45 0f 28 a3 60 ff ff ff f2 41 0f 58 f2 45 0f 28 53 80 49 8b c4 "
    "45 0f 28 b3 40 ff ff ff f3 0f 59 fa f3 44 0f 59 c2 f3 41 0f 58 ff f3 44 0f 59 ca 45 0f 28 bb 30 "
    "ff ff ff f3 45 0f 58 c5 45 0f 28 ab 50 ff ff ff f3 45 0f 58 cb f2 41 0f 11 04 24 f2 0f 10 85 a0 "
    "00 00 00 f2 0f 58 44 24 58 45 0f 28 9b 70 ff ff ff f3 41 0f 11 7d 00 41 0f 28 7b b0 f3 45 0f 11 "
    "45 04 45 0f 28 43 a0 f3 45 0f 11 4d 08 45 0f 28 4b 90 f2 41 0f 11 74 24 08 41 0f 28 73 c0 f2 41 "
    "0f 11 44 24 10 49 8b e3 41 5d 41 5c 5d c3 ";

constexpr size_t kQueryLen = 0x2b2, kQueryPollutionCall = 0x149, kQueryScale = 0x14e;
constexpr const char* kQueryPattern =
    "48 8b c4 48 89 58 08 48 89 68 10 48 89 70 18 57 48 81 ec a0 00 00 00 0f 29 70 e8 49 8b f8 0f 29 "
    "78 d8 48 8b da f3 0f 10 bc 24 d0 00 00 00 48 8b f1 44 0f 29 40 c8 0f 57 f6 44 0f 29 48 b8 44 0f "
    "28 c3 44 0f 29 58 a8 f3 44 0f 10 9c 24 d8 00 00 00 f3 41 0f 58 fb 44 0f 29 60 98 f3 44 0f 10 25 "
    "?? ?? ?? ?? f3 0f 59 3d ?? ?? ?? ?? 0f 28 c7 f3 41 0f 5f c0 0f 5a c8 66 0f 2f 0d ?? ?? ?? ?? 76 "
    "06 45 0f 57 c9 eb 29 66 0f 5a c9 41 0f 28 c4 f3 0f 5c ce f3 0f 59 0d ?? ?? ?? ?? f3 0f 5c c1 f3 "
    "0f 10 0d ?? ?? ?? ?? e8 ?? ?? ?? ?? 44 0f 28 c8 44 0f 2f 84 24 d0 00 00 00 0f 97 c0 33 ed 45 0f "
    "2f d8 76 5a 41 0f 28 d4 f3 41 0f 5d d1 f3 0f 59 15 ?? ?? ?? ?? 0f 2f d6 f3 0f 11 53 18 76 3f 0f "
    "28 c2 89 6b 18 f3 0f 59 05 ?? ?? ?? ?? 0f 28 ca f3 0f 59 0d ?? ?? ?? ?? f3 0f 59 15 ?? ?? ?? ?? "
    "f3 0f 58 43 38 f3 0f 58 4b 34 f3 0f 58 53 1c f3 0f 11 43 38 f3 0f 11 4b 34 f3 0f 11 53 1c 84 c0 "
    "74 4b 48 8b 8c 24 f0 00 00 00 48 8d 54 24 20 c7 43 24 00 00 fa 44 0f 10 07 f2 0f 10 4f 10 0f 29 "
    "44 24 20 f2 0f 11 4c 24 30 e8 ?? ?? ?? ?? f3 0f 59 05 ?? ?? ?? ?? 48 8b d7 48 8b 8c 24 e8 00 00 "
    "00 f3 0f 11 43 20 e8 ?? ?? ?? ?? eb 13 48 8b 8c 24 e8 00 00 00 41 b0 01 48 8b d7 e8 ?? ?? ?? ?? "
    "f3 0f 11 43 44 4c 8d 9c 24 a0 00 00 00 f3 0f 10 4b 0c 0f 57 d2 f3 0f 10 05 ?? ?? ?? ?? f3 0f 58 "
    "ce 45 0f 28 5b b0 f3 41 0f 5f c1 f3 0f 58 4b 10 f3 0f 58 4b 14 f3 0f 58 4b 18 f3 0f 58 4b 1c f3 "
    "0f 58 4b 20 f3 0f 58 4b 24 f3 0f 58 4b 28 f3 0f 58 4b 2c f3 0f 58 4b 30 f3 0f 58 4b 34 f3 0f 58 "
    "4b 38 f3 0f 58 4b 3c f3 0f 11 4b 40 f3 0f 59 0d ?? ?? ?? ?? f3 0f 5e c8 f3 0f 10 05 ?? ?? ?? ?? "
    "f3 0f 5f c1 41 0f 28 c8 f3 0f 5c cf 41 0f 28 7b e0 f3 0f 11 43 08 f3 0f 10 84 24 e0 00 00 00 f3 "
    "0f 5f d1 f3 0f 10 0d ?? ?? ?? ?? f3 0f 11 43 48 f3 0f 10 05 ?? ?? ?? ?? f3 44 0f 11 4e 14 f3 0f "
    "5f f2 f3 44 0f 11 46 18 f3 0f 59 15 ?? ?? ?? ?? 48 89 2e 45 0f 28 43 d0 48 89 5e 08 f3 0f 59 35 "
    "?? ?? ?? ?? 49 8b 5b 10 48 89 6e 1c 89 6e 24 f3 0f 5c c6 40 88 6e 28 49 8b 6b 18 41 0f 28 73 f0 "
    "f3 0f 5e c8 f3 0f 58 0d ?? ?? ?? ?? f3 41 0f 5c cc 45 0f 28 63 a0 f3 41 0f 58 c9 45 0f 28 4b c0 "
    "f3 0f 5c ca f3 0f 11 4e 10 49 8b 73 20 49 8b e3 5f c3 ";

struct FlowShape {
    uint32_t start, len;
    uint64_t hash;
    uint32_t head, head_len, tail, idx, count, poll;
    // the replay: E8 offsets of a call to each pressure function (a compartment above volume 8, the outside),
    // the mixing calls per entry, their fluid masks and their E8 offsets
    uint32_t press_big, press_out, n_masks, masks[2], mix[2];
    const uint32_t* spans;
    uint32_t n_spans;
    const uint32_t* rel;
    uint32_t n_rel;
    const char* builds;
};
inline constexpr uint32_t kSpans0[] = {0x42c, 0x4, 0x435, 0x4, 0x43e, 0x4, 0x447, 0x4, 0x450, 0x4, 0x459, 0x4, 0x47f, 0x4, 0x562, 0x4, 0x5e4, 0x4, 0x67d, 0x4, 0x691, 0x4, 0x6f6, 0x4, 0x77f, 0x4, 0x84f, 0x4, 0x866, 0x4, 0x8c2, 0x4, 0x8d4, 0x4, 0x8ed, 0x4, 0x926, 0x4, 0xa65, 0x4, 0xa91, 0x4, 0xab2, 0x4, 0xae0, 0x4, 0xb28, 0x4, 0xb57, 0x4, 0xbae, 0x2};
inline constexpr uint32_t kRel0[] = {0xbb0, 0xbb4, 0xbb8, 0xbbc, 0xbc0, 0xbc4, 0xbc8, 0xbcc, 0xbd0, 0xbd4, 0xbd8, 0xbdc, 0xbe0};
inline constexpr uint32_t kSpans1[] = {0x444, 0x4, 0x44d, 0x4, 0x456, 0x4, 0x45f, 0x4, 0x468, 0x4, 0x492, 0x4, 0x575, 0x4, 0x5f5, 0x4, 0x69b, 0x4, 0x6af, 0x4, 0x712, 0x4, 0x796, 0x4, 0x86a, 0x4, 0x881, 0x4, 0x8de, 0x4, 0x8e6, 0x4, 0x900, 0x4, 0x93d, 0x4, 0xa74, 0x4, 0xa84, 0x4, 0xaa5, 0x4, 0xaad, 0x4, 0xad6, 0x4, 0xae1, 0x4, 0xb04, 0x4, 0xb36, 0x4, 0xb74, 0x4, 0xba2, 0x4, 0xbf9, 0x3};
inline constexpr uint32_t kRel1[] = {0xbfc, 0xc00, 0xc04, 0xc08, 0xc0c, 0xc10, 0xc14, 0xc18, 0xc1c, 0xc20, 0xc24, 0xc28, 0xc2c, 0xc30, 0xc34, 0xc38, 0xc3c, 0xc40, 0xc44, 0xc48, 0xc4c, 0xc50, 0xc54, 0xc58, 0xc5c, 0xc60};
inline constexpr FlowShape kShapes[] = {
    {0x3ff, 0x7e5, 0x04df86ed058081a6ull, 0x460, 9, 0xb2c, 0x54, 0x230, 0xadf, 0x67c, 0x690, 1, {0xffffffff, 0x0}, {0xa90, 0x0}, kSpans0, 26, kRel0, 13, "6a9a9e20"},
    {0x416, 0x84e, 0xf8dd503b335f9ddeull, 0x470, 7, 0xb78, 0x50, 0x230, 0xb35, 0x69a, 0x6ae, 2, {0x1c98, 0x367}, {0xad5, 0xae0}, kSpans1, 29, kRel1, 26, "6b0b0b98, server_6b0b0094"},
};

// The cleanup loop (from breach_skip's cont to the flow loop): FNV-1a with spans as 0, one row per distinct code.
struct CleanupShape {
    uint32_t cont, len;
    uint64_t hash;
    const uint32_t* spans;
    uint32_t n_spans;
    const char* builds;
    // the group removal's four calls (E8 offsets in the function): the group's destructor, its sized delete,
    // the ring array's free, the ring resize
    uint32_t destroy, release, free, resize;
};
inline constexpr uint32_t kCleanupSpans0[] = {0x1d0, 0x4, 0x1f0, 0x4, 0x26e, 0x4, 0x286, 0x4, 0x2e8, 0x4, 0x308, 0x4, 0x35b, 0x4, 0x368, 0x4, 0x3c6, 0x4, 0x3e6, 0x4};
inline constexpr uint32_t kCleanupSpans1[] = {0x1d0, 0x4, 0x1f1, 0x4, 0x26f, 0x4, 0x28c, 0x4, 0x2f8, 0x4, 0x319, 0x4, 0x36c, 0x4, 0x379, 0x4, 0x3d6, 0x4, 0x3fd, 0x4};
inline constexpr uint32_t kCleanupSpans2[] = {0x1b0, 0x4, 0x1d0, 0x4, 0x24d, 0x4, 0x265, 0x4, 0x2c8, 0x4, 0x2e8, 0x4, 0x33a, 0x4, 0x347, 0x4, 0x3a6, 0x4, 0x3c6, 0x4};
inline constexpr CleanupShape kCleanupShapes[] = {
    {0xa2, 0x35d, 0x600b237c101bc943ull, kCleanupSpans0, 10, "6a9a9e20", 0x35a, 0x367, 0x3c5, 0x3e5},
    {0x9f, 0x377, 0xba9c0edeb7776d0dull, kCleanupSpans1, 10, "6b0b0b98, server_6b0b0094", 0x36b, 0x378, 0x3d5, 0x3fc},
    {0x7b, 0x364, 0x951a47d8775e6e0bull, kCleanupSpans2, 10, "6b17ced0, server_6b17cf52", 0x339, 0x346, 0x3a5, 0x3c5},
};
} // namespace breach_flow_code
