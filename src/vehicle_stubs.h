#pragma once
// The vehicle logic's code stubs (vehicle_mt.cpp) and their unwind data (stub_frame.h). The functions they call are
// parameters, so tests build them around stand-ins.
#include "stub_frame.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace vehicle_stubs {

using swml4::patch::unwind::Codes;
using swml4::patch::unwind::Table;
namespace reg = swml4::patch::unwind;

struct Emit {
    uint8_t* p;
    void b(std::initializer_list<uint8_t> v)
    {
        for (uint8_t x : v) *p++ = x;
    }
    void q(uint64_t v)
    {
        memcpy(p, &v, 8);
        p += 8;
    }
};

inline uint8_t* align16(uint8_t* p) { return reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(p) + 15) & ~uintptr_t(15)); }

// A stub and the part of it that has a frame (stub_frame::frame_info) or its own unwind data.
struct Made {
    uint8_t* end = nullptr;   // the next free byte (16-aligned)
    uint8_t* frame = nullptr; // [frame, frame_end): described
    uint8_t* frame_end = nullptr;
};

inline Made loop_stub(uint8_t* mem, uint64_t run, uint64_t done, uint64_t body)
{
    Made m;
    Emit e{mem};
    e.b({0x48, 0x89, 0xE9});
    e.b({0x4C, 0x89, 0xEA});
    e.b({0x49, 0x89, 0xF8});
    e.b({0x4D, 0x89, 0xF1});
    e.p = stub_frame::enter(e.p, body, &m.frame);
    e.b({0x48, 0xB8}), e.q(run);
    e.b({0xFF, 0xD0});
    m.frame_end = e.p = stub_frame::leave(e.p);
    e.b({0x85, 0xC0});
    e.b({0x74, 0x0C});                     // jz original
    e.b({0x48, 0xB8}), e.q(done);
    e.b({0xFF, 0xE0});
    e.b({0x33, 0xC9});
    e.b({0x89, 0x4D, 0x84});
    e.b({0x48, 0xB8}), e.q(body);
    e.b({0xFF, 0xE0});
    m.end = align16(e.p);
    return m;
}

inline Made server_loop_stub(uint8_t* mem, uint64_t run, uint64_t done, uint64_t body)
{
    Made m;
    Emit e{mem};
    e.b({0x48, 0x89, 0xE9});
    e.b({0x4C, 0x89, 0xEA});
    e.b({0x49, 0x89, 0xF8});
    e.b({0x4D, 0x89, 0xF1});
    e.p = stub_frame::enter(e.p, body, &m.frame);
    e.b({0x48, 0xB8}), e.q(run);
    e.b({0xFF, 0xD0});
    m.frame_end = e.p = stub_frame::leave(e.p);
    e.b({0x85, 0xC0});
    e.b({0x74, 0x0C});                     // jz original
    e.b({0x48, 0xB8}), e.q(done);
    e.b({0xFF, 0xE0});
    e.b({0x33, 0xC9});
    e.b({0x89, 0x4D, 0x84});
    e.b({0x41, 0x8B, 0x85, 0x30, 0x03, 0x00, 0x00});
    e.b({0xFF, 0x25, 0x00, 0x00, 0x00, 0x00}), e.q(body);
    m.end = align16(e.p);
    return m;
}

constexpr size_t kZ33StubSize = 96;
inline Made z33_stub(uint8_t* mem, uint64_t run33, uint64_t done, uint64_t body)
{
    Made m;
    Emit e{mem};
    e.b({0x48, 0x89, 0xE9});
    e.b({0x4C, 0x89, 0xEA});
    e.p = stub_frame::enter(e.p, body, &m.frame);
    e.b({0x48, 0xB8}), e.q(run33);
    e.b({0xFF, 0xD0});
    m.frame_end = e.p = stub_frame::leave(e.p);
    e.b({0x85, 0xC0});
    e.b({0x74, 0x14});                     // jz original
    e.b({0x41, 0x8B, 0x85, 0x30, 0x03, 0x00, 0x00});
    e.b({0x49, 0xBA}), e.q(done);
    e.b({0x41, 0xFF, 0xE2});
    e.b({0x45, 0x33, 0xF6});
    e.b({0x4C, 0x89, 0x75, 0xA0});
    e.b({0x48, 0xB8}), e.q(body);
    e.b({0xFF, 0xE0});
    m.end = align16(e.p);
    return m;
}

constexpr size_t kSinkStride = 112;
inline Made sink_stub(uint8_t* mem, int sink, uint64_t enter, void** tramp_slot)
{
    Made m;
    Emit e{mem};
    m.frame = mem;
    e.b({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});
    e.b({0x48, 0x83, 0xEC, 0x68});
    e.b({0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20});
    e.b({0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30});
    e.b({0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40});
    e.b({0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50});
    e.b({0x48, 0x8D, 0x8C, 0x24, 0x88, 0, 0, 0});
    e.b({0xBA});
    memcpy(e.p, &sink, 4), e.p += 4;
    e.b({0x48, 0xB8}), e.q(enter);
    e.b({0xFF, 0xD0});
    e.b({0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20});
    e.b({0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30});
    e.b({0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40});
    e.b({0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50});
    e.b({0x48, 0xB8}), e.q(reinterpret_cast<uint64_t>(tramp_slot));
    e.b({0x48, 0x83, 0xC4, 0x68});
    e.b({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});
    e.b({0x48, 0xFF, 0x20});
    m.frame_end = e.p;
    m.end = mem + kSinkStride;
    return m;
}
inline const uint8_t* sink_info(Table& t)
{
    return t.info(Codes{}.alloc(10, 0x68).push(6, reg::r9).push(4, reg::r8).push(2, reg::rdx).push(1, reg::rcx), 10);
}

inline uint8_t* post_stub(uint8_t* mem, uint64_t leave)
{
    Emit e{mem};
    e.b({0x48, 0x83, 0xEC, 0x08});
    e.b({0x50, 0x52});
    e.b({0x48, 0x83, 0xEC, 0x48});
    e.b({0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20});
    e.b({0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30});
    e.b({0x48, 0xB8}), e.q(leave);
    e.b({0xFF, 0xD0});
    e.b({0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20});
    e.b({0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30});
    e.b({0x48, 0x83, 0xC4, 0x48});
    e.b({0x48, 0x89, 0x44, 0x24, 0x10});
    e.b({0x5A, 0x58});
    e.b({0xC3});                                     // ret
    return align16(e.p);
}

inline Made ray_stub(uint8_t* mem, uint64_t stack_fn, uint8_t mov_modrm = 0xC6)
{
    Made m;
    Emit e{mem};
    m.frame = mem;
    e.b({0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});
    e.b({0x48, 0x83, 0xEC, 0x20});
    e.b({0x48, 0xB8}), e.q(stack_fn);
    e.b({0xFF, 0xD0});
    e.b({0x48, 0x89, mov_modrm});
    e.b({0x48, 0x83, 0xC4, 0x20});
    e.b({0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58});
    e.b({0xC3});                                     // ret
    m.frame_end = e.p;
    m.end = align16(e.p);
    return m;
}
inline const uint8_t* ray_info(Table& t)
{
    return t.info(Codes{}
                      .alloc(15, 0x20)
                      .push(11, reg::r11)
                      .push(9, reg::r10)
                      .push(7, reg::r9)
                      .push(5, reg::r8)
                      .push(3, reg::rdx)
                      .push(2, reg::rcx)
                      .push(1, reg::rax),
                  15);
}

} // namespace vehicle_stubs
