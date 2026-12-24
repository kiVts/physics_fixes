#pragma once

#include "stub_frame.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace script_events {

constexpr size_t kThunkSize = 120, kThunkTrampoline = 112;
inline void build_thunk(uint8_t* out, uint64_t decide, uint64_t event)
{
    static const uint8_t code[] = {
        0x51, 0x52, 0x41, 0x50, 0x41, 0x51,
        0x48, 0x83, 0xEC, 0x68,
        0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20,
        0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30,
        0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40,
        0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50,
        0x48, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20,
        0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30,
        0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40,
        0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50,
        0x48, 0x83, 0xC4, 0x68,
        0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,
        0x84, 0xC0,                               // 90 test al, al
        0x74, 0x06,                               // 92 jz 100
        0xFF, 0x25, 0x0C, 0, 0, 0,
        0xC3,                                     // 100 ret
    };
    static_assert(sizeof code == 101, "thunk");
    memset(out, 0xCC, kThunkSize);
    memcpy(out, code, sizeof code);
    memcpy(out + 36, &event, 8);
    memcpy(out + 46, &decide, 8);
}

constexpr size_t kThunkFrameEnd = 84;
inline const uint8_t* thunk_info(stub_frame::Table& t)
{
    namespace u = swml4::patch::unwind;
    return t.info(stub_frame::Codes{}.alloc(10, 0x68).push(6, u::r9).push(4, u::r8).push(2, u::rdx).push(1, u::rcx), 10);
}

inline size_t find_dispatch_call(const uint8_t* op, size_t n)
{
    static const uint8_t pat[] = {0x48, 0x83, 0xC1, 0x18, 0xE8};
    size_t found = 0, count = 0;
    for (size_t i = 0; i + sizeof pat + 4 <= n; i++)
        if (!memcmp(op + i, pat, sizeof pat)) found = i + 4, count++;
    return count == 1 ? found : 0;
}

inline int count_name_leas(const uint8_t* f, size_t n, uintptr_t at, const char* name, uintptr_t* literal)
{
    int count = 0;
    for (size_t i = 0; i + 7 <= n; i++) {
        if (f[i] != 0x48 || f[i + 1] != 0x8D || f[i + 2] != 0x15) continue;
        int32_t rel;
        memcpy(&rel, f + i + 3, 4);
        const uintptr_t target = at + i + 7 + static_cast<intptr_t>(rel);
        if (strcmp(reinterpret_cast<const char*>(target), name) == 0) {
            if (literal) *literal = target;
            count++;
        }
    }
    return count;
}

} // namespace script_events
