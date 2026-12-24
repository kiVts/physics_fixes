#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace load_task_code {

constexpr uint32_t kMinOffset = 0x80, kMaxOffset = 0x400; // inside the task object

inline uint32_t stored_lea(const uint8_t* code, size_t n, uint8_t slot, size_t* store_at)
{
    size_t store = SIZE_MAX;
    int reg = -1;
    for (size_t i = 0; i + 5 <= n; i++) {
        if ((code[i] & 0xFB) != 0x48 || code[i + 1] != 0x89 || (code[i + 2] & 0xC7) != 0x44 || code[i + 3] != 0x24 ||
            code[i + 4] != slot)
            continue;
        if (store != SIZE_MAX) return 0; // stored twice: not the shape we know
        store = i;
        reg = ((code[i] & 4) << 1) | ((code[i + 2] >> 3) & 7);
    }
    if (store == SIZE_MAX) return 0;
    size_t lea = SIZE_MAX;
    uint32_t offset = 0;
    for (size_t i = 0; i + 7 <= store; i++) {
        if ((code[i] & 0xFB) != 0x48 || code[i + 1] != 0x8D || (code[i + 2] & 0xC7) != 0x81) continue;
        if ((((code[i] & 4) << 1) | ((code[i + 2] >> 3) & 7)) != reg) continue;
        lea = i;
        memcpy(&offset, code + i + 3, 4);
    }
    if (lea == SIZE_MAX) return 0;
    for (size_t i = lea + 7; i + 3 <= store; i++) {
        if ((code[i] & 0xF0) != 0x40) continue;
        const uint8_t rex = code[i], op = code[i + 1];
        const uint8_t m = op == 0x0F ? code[i + 3] : code[i + 2];
        const int dst_reg = ((rex & 4) << 1) | ((m >> 3) & 7), dst_rm = ((rex & 1) << 3) | (m & 7);
        if ((op == 0x8B || op == 0x8D || (op == 0x0F && code[i + 2] == 0xB6)) && dst_reg == reg) return 0;
        if (op == 0x89 && (m & 0xC0) == 0xC0 && dst_rm == reg) return 0;
    }
    *store_at = store;
    return offset;
}

inline uint32_t definitions_offset(const uint8_t* code, size_t n)
{
    size_t store9 = 0, store8 = 0;
    const uint32_t offset = stored_lea(code, n, 0x40, &store9);
    if (offset < kMinOffset || offset > kMaxOffset || (offset & 7)) return 0;
    if (stored_lea(code, n, 0x38, &store8) != offset - 0x10) return 0;
    for (size_t i = store9 + 5; i + 5 <= n; i++)
        if (code[i] == 0xE8) return offset; // the call (an E8 inside another instruction is also accepted: see above)
    return 0;
}

inline uint32_t record_offset(const uint8_t* code, size_t n, uint32_t definitions)
{
    if (definitions < 0x18 + kMinOffset) return 0;
    const uint32_t offset = definitions - 0x18;
    size_t at = SIZE_MAX;
    for (size_t i = 0; i + 7 <= n && code[i] != 0xE8; i++) {
        uint32_t disp;
        memcpy(&disp, code + i + 3, 4);
        if (code[i] != 0x48 || code[i + 1] != 0x8B || code[i + 2] != 0x89 || disp != offset) continue;
        if (at != SIZE_MAX) return 0;
        at = i;
    }
    if (at == SIZE_MAX) return 0;
    for (size_t i = at + 7; i + 4 <= n && i < at + 0x40; i++) {
        if (code[i] == 0x48 && code[i + 1] == 0x8B && code[i + 2] == 0x49) return code[i + 3] == 8 ? offset : 0;
        if (code[i] == 0x48 && (code[i + 1] == 0x8B || code[i + 1] == 0x8D) && ((code[i + 2] >> 3) & 7) == 1) return 0;
    }
    return 0;
}

inline uint32_t world_offset(const uint8_t* code, size_t n, uint32_t record)
{
    if (record < 8 + kMinOffset) return 0;
    const uint32_t offset = record - 8;
    bool task = false;
    for (size_t i = 0; i + 7 <= n && code[i] != 0xE8; i++) {
        uint32_t disp;
        memcpy(&disp, code + i + 3, 4);
        task |= code[i] == 0x4C && code[i + 1] == 0x8B && code[i + 2] == 0xD1;
        if (task && code[i] == 0x49 && code[i + 1] == 0x8B && code[i + 2] == 0x92 && disp == offset) return offset;
    }
    return 0;
}

// The task brings component definitions along (the load would create unknown ones in the world's shared lists).
inline bool brings_definitions(const uint8_t* task, uint32_t offset)
{
    uint32_t count;
    memcpy(&count, task + offset + 8, 4);
    return count != 0;
}

} // namespace load_task_code
