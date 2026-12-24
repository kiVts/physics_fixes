#pragma once
#include <cstdint>
#include <cstring>

namespace lua_skip {

struct Layout {
    uint32_t video = 0, src = 0, script = 0, id = 0, count = 0, stop = 0, flag = 0, error = 0; // block / script fields
    uint32_t http_pending = 0, http_flight = 0;                                                // script fields (tail)
    uint64_t copy_fn = 0, tail = 0;                                                            // absolute targets
};

namespace detail {
inline uint32_t u32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline int32_t i32(const uint8_t* p) { int32_t v; std::memcpy(&v, p, 4); return v; }
// `*` bytes are captured / unchecked; the pattern is given as text pairs, "??" for any byte
inline bool match(const uint8_t* code, size_t n, const char* pat)
{
    size_t i = 0;
    for (const char* p = pat; *p;) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (i >= n) return false;
        if (p[0] != '?') {
            auto hex = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
            if (code[i] != uint8_t(hex(p[0]) << 4 | hex(p[1]))) return false;
        }
        p += 2, i++;
    }
    return true;
}
} // namespace detail

constexpr size_t kHeadSize = 0xc8, kTailJmp = 0x1dc;
inline constexpr const char* kHead =
    "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 41 56 41 57 48 83 ec 50 4c 8b fa 48 8b f1 "
    "4c 8d 81 ?? ?? ?? ?? "
    "48 8d 91 ?? ?? ?? ?? "
    "49 8b c8 e8 ?? ?? ?? ?? "
    "48 8d 9e ?? ?? ?? ?? "
    "44 8b 96 ?? ?? ?? ?? "
    "45 8b 88 ?? ?? ?? ?? "
    "45 33 f6 41 83 f9 20 72 0a "
    "41 c6 80 ?? ?? ?? ?? 01 eb 53 "
    "41 8b c6 49 8d 48 20 41 3b c1 73 1a 48 39 19 74 0d ff c0 48 83 c1 10 83 f8 20 72 eb eb 08 "
    "41 c6 80 ?? ?? ?? ?? 01 "
    "45 38 b0 ?? ?? ?? ?? 75 24 "
    "49 8b c1 48 03 c0 45 89 54 c0 18 "
    "41 8b 80 ?? ?? ?? ?? "
    "48 83 c0 02 48 03 c0 49 89 1c c0 "
    "41 ff 80 ?? ?? ?? ?? "
    "c6 86 ?? ?? ?? ?? 01 "
    "44 39 b3 ?? ?? ?? ?? 0f 85 ?? ?? ?? ?? "
    "e8 ?? ?? ?? ??";
constexpr size_t kTailSize = 0x37;
inline constexpr const char* kTail =
    "48 89 5c 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 d9 48 81 ec d0 00 00 00 48 8b da 4c 8b f1 "
    "e8 ?? ?? ?? ?? 8b f0 "
    "41 83 7e ?? 00 74 ?? "
    "41 83 7e ?? 04 73 ??";

// head: the function's bytes as mapped at `at` (at least kTailJmp + 5). false: not this code.
inline bool match_head(const uint8_t* c, size_t n, uint64_t at, Layout& o)
{
    using namespace detail;
    if (n < kTailJmp + 5 || !match(c, n, kHead) || c[kTailJmp] != 0xE9) return false;
    if (!match(c + 0x1b4, n - 0x1b4, "c6 86 ?? ?? ?? ?? 00 49 8b d7 48 8b cb")) return false;
    Layout l;
    l.video = u32(c + 0x21), l.src = u32(c + 0x28), l.copy_fn = at + 0x34 + i32(c + 0x30);
    l.script = u32(c + 0x37), l.id = u32(c + 0x3e), l.count = u32(c + 0x45), l.stop = u32(c + 0x55);
    l.flag = u32(c + 0xb1), l.error = u32(c + 0xb9);
    if (u32(c + 0x7d) != l.stop || u32(c + 0x85) != l.stop || u32(c + 0x99) != l.count || u32(c + 0xab) != l.count ||
        u32(c + 0x1b6) != l.flag)
        return false;
    if (l.video > 0x10000 || l.src > 0x10000 || l.script > 0x10000 || l.id > 0x10000 || l.count > 0x400 ||
        l.stop > 0x400 || l.flag > 0x10000 || l.error > 0x1000)
        return false;
    l.tail = at + kTailJmp + 5 + i32(c + kTailJmp + 1);
    o = l;
    return true;
}
inline bool match_tail(const uint8_t* c, size_t n, Layout& o)
{
    if (!detail::match(c, n, kTail)) return false;
    o.http_pending = c[0x2c], o.http_flight = c[0x33];
    return o.http_pending && o.http_flight && o.http_pending != o.http_flight;
}

constexpr uint32_t kTTable = 0x45, kTShortStr = 0x44;
constexpr uint8_t kAbsent = 0x80, kPresent = 0x40, kOurs = 0xC0;

enum class Seen { unknown, absent, present };
inline Seen cached(uint8_t flags)
{
    const uint8_t b = flags & kOurs;
    return b == kAbsent ? Seen::absent : b == kPresent ? Seen::present : Seen::unknown;
}
inline uint8_t remember(uint8_t flags, bool present) { return uint8_t((flags & ~kOurs) | (present ? kPresent : kAbsent)); }

// The globals table of a lua_State, or 0. Every pointer is read through `rd` (false: unreadable).
template <class Rd>
uintptr_t globals(uintptr_t L, Rd rd)
{
    uint64_t G = 0, rg = 0, arr = 0, t = 0;
    uint32_t tt = 0, size = 0;
    if (!L || !rd(L + 0x18, &G, 8) || !G) return 0;
    if (!rd(G + 0x40, &rg, 8) || !rd(G + 0x48, &tt, 4) || tt != kTTable || !rg) return 0;
    if (!rd(rg + 0xc, &size, 4) || size < 2 || !rd(rg + 0x10, &arr, 8) || !arr) return 0;
    if (!rd(arr + 0x10, &t, 8) || !rd(arr + 0x18, &tt, 4) || tt != kTTable || !t) return 0;
    return uintptr_t(t);
}
// Looks a short string key up in a table's hash part by walking every node (the globals of a script are small).
// 1 present (non-nil value), 0 absent / nil, -1 unreadable.
template <class Rd>
int has_key(uintptr_t t, const char* key, Rd rd)
{
    uint8_t lsize = 0;
    uint64_t node = 0;
    if (!rd(t + 0xb, &lsize, 1) || lsize > 20 || !rd(t + 0x18, &node, 8) || !node) return -1;
    const size_t len = std::strlen(key);
    for (uint64_t i = 0, n = 1ull << lsize; i < n; i++) {
        const uint64_t nd = node + i * 32;
        uint32_t ktt = 0, vtt = 0;
        uint64_t ks = 0;
        if (!rd(nd + 0x18, &ktt, 4)) return -1;
        if (ktt != kTShortStr) continue;
        uint8_t slen = 0;
        char buf[32];
        if (!rd(nd + 0x10, &ks, 8) || !ks || !rd(ks + 0xb, &slen, 1)) return -1;
        if (slen != len || len > sizeof buf || !rd(ks + 0x18, buf, len) || std::memcmp(buf, key, len) != 0) continue;
        if (!rd(nd + 0x8, &vtt, 4)) return -1;
        return (vtt & 0xf) != 0 ? 1 : 0;
    }
    return 0;
}

// The block's call may be skipped: onTick known absent, no HTTP request pending or in flight, no error state (the
// game's error path skips the lookup too, but still runs the tail: left to the original).
inline bool may_skip(uint8_t flags, uint32_t pending, uint32_t flight, uint32_t error, uintptr_t metatable)
{
    return cached(flags) == Seen::absent && pending == 0 && flight == 0 && error == 0 && metatable == 0;
}

template <class Copy>
void head_only(uintptr_t comp, const Layout& l, Copy copy)
{
    const uintptr_t v = comp + l.video, script = comp + l.script;
    copy(v, comp + l.src);
    const uint32_t id = *reinterpret_cast<const uint32_t*>(comp + l.id);
    const uint32_t n = *reinterpret_cast<const uint32_t*>(v + l.count);
    volatile uint8_t* const stop = reinterpret_cast<uint8_t*>(v + l.stop);
    if (n >= 32) {
        *stop = 1;
        return;
    }
    for (uint32_t i = 0; i < n && i < 32; i++)
        if (*reinterpret_cast<const uintptr_t*>(v + 0x20 + size_t(i) * 0x10) == script) {
            *stop = 1;
            break;
        }
    if (*stop) return;
    *reinterpret_cast<uint32_t*>(v + 0x18 + size_t(n) * 0x10) = id;
    const uint32_t c = *reinterpret_cast<const uint32_t*>(v + l.count);
    *reinterpret_cast<uintptr_t*>(v + 0x20 + size_t(c) * 0x10) = script;
    *reinterpret_cast<uint32_t*>(v + l.count) = c + 1;
}

} // namespace lua_skip
