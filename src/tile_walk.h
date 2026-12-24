#pragma once
// The walk over the world's tiles, every tick, straight to the next tile that has something to do (tile_walk.cpp has the how and
// why): the pure part, separate for tile_walk_test.
//
// The game goes through every tile of its two grids each tick and calls the tile's step. A tile that isn't loaded, isn't to be loaded
// and whose "shown" flag is already followed (a step begins by comparing two bytes) is left again without anything done. That is all of
// the map but the few tiles around the players, and each of them costs waiting for two cache lines and a call.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace tile_walk {

// Offsets, read from the game's own code. The state is a tile's first number, what it is to become the second.
struct Layout {
    uint32_t data = 0, cap = 0, head = 0, count = 0; // the grid's ring of tiles
    uint32_t flag = 0, followed = 0;                 // two bytes of a tile
};

template <class T> inline T at(const uint8_t* p, uint32_t offset)
{
    T v;
    std::memcpy(&v, p + offset, sizeof v);
    return v;
}

// Does the tile's step do nothing? `load`: the number that tells a tile that isn't loaded to load (clients 4, hosts 1).
inline bool idle(const uint8_t* tile, const Layout& l, uint32_t load)
{
    return at<uint32_t>(tile, 0) == 0 && at<uint32_t>(tile, 4) != load && tile[l.flag] == tile[l.followed];
}

// The first tile from `index` on that isn't idle, or the number of tiles.
inline uint32_t next(const uint8_t* grid, const Layout& l, uint32_t index, uint32_t load)
{
    constexpr uint32_t kAhead = 16;
    const uint32_t n = at<uint32_t>(grid, l.count), cap = at<uint32_t>(grid, l.cap), head = at<uint32_t>(grid, l.head);
    const auto* const* tiles = at<const uint8_t* const*>(grid, l.data);
    if (!cap) return index; // the game divides by it
    const auto tile = [&](uint32_t i) {
        const uint32_t sum = head + i; // wraps as the game's
        return tiles[sum < cap ? sum : sum % cap];
    };
    for (uint32_t i = index; i < n; ++i) {
        if (n - i > kAhead) {
            const uint8_t* later = tile(i + kAhead);
            _mm_prefetch(reinterpret_cast<const char*>(later), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(later + l.flag), _MM_HINT_T0);
        }
        if (!idle(tile(i), l, load)) return i;
    }
    return n;
}

// --- reading the game's code -----------------------------------------------------------------------------------------------

struct Code {
    const uint8_t* p;
    const uint8_t* end;
    // `pattern`: hex bytes, ?? = any
    bool is(const char* pattern) const
    {
        const uint8_t* c = p;
        for (const char* s = pattern; *s;) {
            if (*s == ' ') { ++s; continue; }
            if (c >= end) return false;
            const auto digit = [](char x) { return x <= '9' ? x - '0' : (x | 0x20) - 'a' + 10; };
            if (*s != '?' && *c != uint8_t(digit(s[0]) << 4 | digit(s[1]))) return false;
            ++c, s += 2;
        }
        return true;
    }
    Code plus(ptrdiff_t n) const { return {p + n, end}; }
    Code jump(int at_, int size) const // the target of a jump or call whose 1 or 4 byte distance is at `at_`
    {
        const ptrdiff_t d = size == 1 ? int8_t(p[at_]) : ptrdiff_t(tile_walk::at<int32_t>(p, uint32_t(at_)));
        return {p + at_ + size + d, end};
    }
};
inline uint64_t hash(const uint8_t* p, size_t n, size_t hole = size_t(1) << 40) // FNV-1a, four bytes at `hole` taken as 0
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ (i - hole < 4 ? 0 : p[i])) * 0x100000001b3ull;
    return h;
}

// The loop, from its head: the ring's fields, the state, the "this is the host" byte, the way to the host's step, and state 6 out of line.
inline constexpr char kHead[] =
    "8B 45 ?? 41 03 C6 33 D2 F7 75 ?? 48 8B 45 ?? 48 8B 34 D0 8B 1E 80 3D ?? ?? ?? ?? 00 0F 85 ?? ?? ?? ?? 83 FB 06 0F 85 ?? ?? ?? ??";
inline constexpr int kHeadPatch = 8; // the first three instructions
// The call of the host's step to the loop's end: a tile that was and is in state 0 changes nothing there either.
inline constexpr char kHostTail[] =
    "48 8B CE E8 ?? ?? ?? ?? 8B 06 83 FB 01 74 09 83 F8 01 74 08 85 DB 74 0E 85 C0 75 0A C7 85 ?? ?? ?? ?? 05 00 00 00 "
    "41 FF C6 44 3B B5 ?? ?? ?? ?? 4C 8B 94 24 ?? ?? ?? ?? 0F 82 ?? ?? ?? ??";
inline constexpr char kClientCall[] = "48 8B CE E8 ?? ?? ?? ?? E9 ?? ?? ?? ??";

struct Found {
    Layout l;
    const uint8_t* is_host = nullptr;
    const uint8_t* exit = nullptr; // what follows the loop
    uint32_t client_load = 0, host_load = 0;
};

// What the two steps do before they look at the flags: only their own stack frame and registers. Compared as a whole.
inline constexpr size_t kClientStart = 0x2c, kHostStart = 0x12f, kHostCookie = 0x65;
inline constexpr uint64_t kClientHash = 0xaf31a44307ee68ceull, kHostHash = 0x691c7f98e2c3280full;

// Follows a tile in state 0 that isn't to be loaded, with equal flags, through one of the steps to its end. False: something else happens.
inline bool read_client_step(Code f, Layout& l, uint32_t& load)
{
    if (f.end - f.p < 0x400 || hash(f.p, kClientStart) != kClientHash) return false;
    f = f.plus(kClientStart);
    if (!f.is("0F B6 81 ?? ?? ?? ?? 3A 41 ?? 74 ??")) return false;
    l.flag = at<uint32_t>(f.p, 3), l.followed = f.p[9];
    f = f.jump(11, 1);
    if (!f.is("8B 0B 85 C9 0F 84 ?? ?? ?? ??")) return false; // the state; 0 goes to
    f = f.jump(6, 4);
    if (!f.is("83 7B 04 ?? 0F 85 ?? ?? ?? ??")) return false; // to be loaded? if not
    load = f.p[3];
    f = f.jump(6, 4);
    return f.is("4C 8D 5C 24 60 49 8B 5B 28 49 8B 6B 30 49 8B 73 38 49 8B E3 41 5F 41 5C 5F C3"); // back
}
inline bool read_host_step(Code f, Layout& l, uint32_t& load)
{
    if (f.end - f.p < 0x2000 || hash(f.p, kHostStart, kHostCookie) != kHostHash) return false;
    f = f.plus(kHostStart);
    if (!f.is("0F B6 81 ?? ?? ?? ?? 3A 41 ?? 74 ??")) return false;
    l.flag = at<uint32_t>(f.p, 3), l.followed = f.p[9];
    f = f.jump(11, 1);
    if (!f.is("41 8B 0F 85 C9 0F 84 ?? ?? ?? ??")) return false;
    f = f.jump(7, 4);
    if (!f.is("41 83 7F 04 ?? 0F 85 ?? ?? ?? ??")) return false;
    load = f.p[4];
    f = f.jump(7, 4);
    if (!f.is("4C 8B 6C 24 78 41 83 3F 01 75 ??")) return false; // only loaded tiles go on
    f = f.jump(10, 1);
    return f.is("48 8B 8D E0 00 00 00 48 33 CC E8 ?? ?? ?? ?? 4C 8D 9C 24 98 02 00 00 41 0F 28 73 E8 41 0F 28 7B D8 45 0F 28 43 C8 "
                "45 0F 28 4B B8 45 0F 28 53 A8 45 0F 28 5B 98 45 0F 28 63 88 45 0F 28 AB 78 FF FF FF 45 0F 28 B3 68 FF FF FF "
                "45 0F 28 BB 58 FF FF FF 49 8B E3 41 5F 41 5E 41 5D 41 5C 5F 5E 5B 5D C3");
}

// `head`: the loop's first instruction (kHead matches there).
inline bool read(Code head, Found& out)
{
    if (!head.is(kHead)) return false;
    Layout& l = out.l;
    l.head = head.p[2], l.cap = head.p[10], l.data = head.p[14];
    out.is_host = head.p + 28 + at<int32_t>(head.p, 23);
    const Code host = head.jump(30, 4), client = head.jump(39, 4);
    const auto within = [](Code c, const char* pattern, int bytes) {
        for (int i = 0; i < bytes; ++i)
            if (c.plus(i).is(pattern)) return c.plus(i);
        return Code{nullptr, nullptr};
    };
    const Code tail = within(host, kHostTail, 0x180), call = within(client, kClientCall, 0x100);
    if (!tail.p || !call.p) return false;
    l.count = at<uint32_t>(tail.p, 44);
    const Code after = tail.plus(38);
    if (tail.jump(58, 4).p != head.p || call.jump(9, 4).p != after.p) return false;
    out.exit = tail.p + 62;
    Layout client_l = l;
    if (!read_client_step(call.jump(4, 4), client_l, out.client_load) || !read_host_step(tail.jump(4, 4), l, out.host_load)) return false;
    return client_l.flag == l.flag && client_l.followed == l.followed;
}

} // namespace tile_walk
