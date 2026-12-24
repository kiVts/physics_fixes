#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace unseen {

struct Code {
    uint8_t* p;
    void b(std::initializer_list<uint8_t> v) { for (uint8_t x : v) *p++ = x; }
    void raw(const uint8_t* s, size_t n) { std::memcpy(p, s, n), p += n; }
    void d32(uint32_t v) { std::memcpy(p, &v, 4), p += 4; }
    void d64(uint64_t v) { std::memcpy(p, &v, 8), p += 8; }
    void jmp_abs(uint64_t t) { b({0xFF, 0x25, 0, 0, 0, 0}), d64(t); }
    void mov_rax(uint64_t v) { b({0x48, 0xB8}), d64(v); }
    uint8_t* align() { while (reinterpret_cast<uintptr_t>(p) & 15) *p++ = 0xCC; return p; }
    void save()
    {
        b({0x48, 0x81, 0xEC}), d32(0xC0);
        b({0x48, 0x89, 0x44, 0x24, 0x20, 0x48, 0x89, 0x4C, 0x24, 0x28, 0x48, 0x89, 0x54, 0x24, 0x30});
        b({0x4C, 0x89, 0x44, 0x24, 0x38, 0x4C, 0x89, 0x4C, 0x24, 0x40, 0x4C, 0x89, 0x54, 0x24, 0x48, 0x4C, 0x89, 0x5C, 0x24, 0x50});
        for (int x = 0; x < 6; x++) b({0xF3, 0x0F, 0x7F, uint8_t(0x84 | x << 3), 0x24}), d32(0x60 + 16 * x); // movdqu
    }
    void restore(bool test)
    {
        for (int x = 0; x < 6; x++) b({0xF3, 0x0F, 0x6F, uint8_t(0x84 | x << 3), 0x24}), d32(0x60 + 16 * x);
        b({0x48, 0x8B, 0x4C, 0x24, 0x28, 0x48, 0x8B, 0x54, 0x24, 0x30});
        b({0x4C, 0x8B, 0x44, 0x24, 0x38, 0x4C, 0x8B, 0x4C, 0x24, 0x40, 0x4C, 0x8B, 0x54, 0x24, 0x48, 0x4C, 0x8B, 0x5C, 0x24, 0x50});
        if (test) b({0x80, 0x7C, 0x24, 0x58, 0x00});
        b({0x48, 0x8B, 0x44, 0x24, 0x20});
        b({0x48, 0x8D, 0xA4, 0x24}), d32(0xC0);
    }
    void call(uint64_t fn) { mov_rax(fn), b({0xFF, 0xD0}); }
    void keep_al() { b({0x88, 0x44, 0x24, 0x58}); }
};

struct StubInput {
    uint64_t site_a, end1, site_b, end2;              // game addresses (site C is end2)
    const uint8_t *bytes_a, *bytes_b, *bytes_c;       // the game's 14 / 14 / 7 bytes there
    uint64_t fn_a, fn_b, fn_c;                        // unseen_block1 / unseen_block2 / unseen_block2_end
};
struct Stubs {
    uint8_t *a, *b, *c, *end;
};

inline Stubs build_stubs(uint8_t* mem, const StubInput& in)
{
    Code c{mem};
    Stubs s;
    s.a = c.align();
    c.save();
    c.b({0x48, 0x8B, 0xCE, 0x48, 0x8B, 0xD5, 0x4D, 0x8B, 0xC5});
    c.call(in.fn_a);
    c.keep_al();
    c.restore(true);
    c.b({0x75, 0x14});
    c.raw(in.bytes_a, 8);
    c.b({0x0F, 0x85, 0x06, 0, 0, 0});                          // jne +6 -> END1
    c.b({0xFF, 0x25, 0x0E, 0, 0, 0});
    c.jmp_abs(in.end1);                                        // skip: END1
    c.d64(in.site_a + 14);
    s.b = c.align();
    c.save();
    c.b({0x48, 0x8B, 0xCE});
    c.call(in.fn_b);
    c.keep_al();
    c.restore(true);
    c.b({0x75, 0x1C});
    c.raw(in.bytes_b, 14);
    c.jmp_abs(in.site_b + 14);
    c.jmp_abs(in.end2);                                        // skip: END2
    s.c = c.align();
    c.save();
    c.b({0x48, 0x8B, 0xCE});
    c.call(in.fn_c);
    c.restore(false);
    c.raw(in.bytes_c, 7);
    c.jmp_abs(in.end2 + 7);
    s.end = c.p;
    return s;
}

} // namespace unseen
