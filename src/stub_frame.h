#pragma once
#include "native_patch.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace stub_frame {

using swml4::patch::unwind::Codes;
using swml4::patch::unwind::Table;

constexpr size_t kEnterSize = 15, kLeaveSize = 4;

inline uint8_t* enter(uint8_t* p, uint64_t return_to, uint8_t** frame)
{
    *p++ = 0x48, *p++ = 0xB8;
    memcpy(p, &return_to, 8), p += 8;
    *p++ = 0x50;
    *frame = p;
    *p++ = 0x48, *p++ = 0x83, *p++ = 0xEC, *p++ = 0x28;
    return p;
}

inline uint8_t* leave(uint8_t* p)
{
    *p++ = 0x48, *p++ = 0x83, *p++ = 0xC4, *p++ = 0x30;
    return p;
}

// The frame's UNWIND_INFO (one per table serves every such frame).
inline const uint8_t* frame_info(Table& t) { return t.info(Codes{}.alloc(4, 0x28), 4); }

} // namespace stub_frame
