#pragma once
// lua_gate's start-up check and patch bytes, free of game state so the standalone tests run the same code.
#include "lua_gate_contract.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>

namespace lua_gate {
// the contract audited on that build (lua_gate_contract_<build>.h), nullptr if none: tests and the log; the mod picks a
// contract by content (select below)
inline const Contract* contract_for(uint32_t build)
{
    for (const Contract* c : kContracts)
        if (c->build == build) return c;
    return nullptr;
}
constexpr size_t max_over_contracts(size_t Contract::*field)
{
    size_t m = 0;
    for (const Contract* c : kContracts) m = c->*field > m ? c->*field : m;
    return m;
}
inline constexpr size_t kMaxAnchors = max_over_contracts(&Contract::num_anchors);
inline constexpr size_t kMaxUnits = max_over_contracts(&Contract::num_units);

inline uint64_t fnv(const uint8_t* p, size_t n)
{
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// exactly one match in [beg, end), or 0
inline uintptr_t find_unique(uintptr_t beg, uintptr_t end, const uint8_t* pat, size_t len)
{
    if (end - beg < len) return 0;
    uintptr_t found = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(beg);
    const uint8_t* stop = reinterpret_cast<const uint8_t*>(end) - len;
    while (p <= stop) {
        p = static_cast<const uint8_t*>(memchr(p, pat[0], size_t(stop - p) + 1));
        if (!p) break;
        if (!memcmp(p, pat, len)) {
            if (found) return 0;
            found = reinterpret_cast<uintptr_t>(p);
        }
        ++p;
    }
    return found;
}

// The image (mapped at `image`, `image_size` bytes; .text [text_beg, text_end)) against one contract: its anchors at
// their audited places and found exactly once, every unit, every data and pointer pin, and the patch site.
// nullptr = verified (anchors[] / units[] filled; arrays of kMaxAnchors / kMaxUnits), else the reason.
inline const char* locate(uintptr_t image, size_t image_size, uintptr_t text_beg, uintptr_t text_end, const Contract* c,
                          uintptr_t* anchors, uintptr_t* units)
{
    if (!c) return "not an audited build";
    if (text_beg < image || text_end < text_beg || text_end - image > image_size) return "the code section isn't inside the image";
    for (size_t i = 0; i < c->num_anchors; ++i) {
        const Anchor& a = c->anchors[i];
        const uintptr_t at = image + a.rva;
        if (at < text_beg || at > text_end || a.len > text_end - at || memcmp(reinterpret_cast<const void*>(at), a.bytes, a.len))
            return "an anchor isn't at its audited place";
        if (find_unique(text_beg, text_end, a.bytes, a.len) != at) return "an anchor isn't found exactly once";
        anchors[i] = at;
    }
    for (size_t i = 0; i < c->num_units; ++i) {
        const Unit& u = c->units[i];
        if (u.anchor >= c->num_anchors) return "a code unit names a missing anchor";
        const uintptr_t at = anchors[u.anchor] + intptr_t(u.delta);
        if (at < text_beg || at + u.size > text_end || fnv(reinterpret_cast<const uint8_t*>(at), u.size) != u.hash)
            return "an audited code unit differs";
        units[i] = at;
    }
    for (size_t i = 0; i < c->num_data_pins; ++i) {
        const DataPin& d = c->data_pins[i];
        if (d.rva > image_size || d.size > image_size - d.rva || fnv(reinterpret_cast<const uint8_t*>(image + d.rva), d.size) != d.hash)
            return "read-only data the audit compared differs";
    }
    for (size_t i = 0; i < c->num_pointer_pins; ++i) {
        const PointerPin& p = c->pointer_pins[i];
        uint64_t v;
        if (p.rva > image_size || sizeof v > image_size - p.rva) return "a pointer the audit compared is outside the image";
        memcpy(&v, reinterpret_cast<const void*>(image + p.rva), sizeof v);
        if (v - image != p.target) return "a pointer the audit compared differs";
    }
    for (uint16_t k : {c->precall_unit, c->timeout_hook_unit, c->alloc_unit, c->caller_unit, c->http_tail_unit})
        if (k >= c->num_units) return "a named unit is out of range";
    for (size_t i = 0; i < c->num_named; ++i)
        if (c->named[i].unit >= c->num_units) return "a named unit is out of range";
    if (c->precall_site_offset + sizeof kSiteBytes > c->units[c->precall_unit].size ||
        memcmp(reinterpret_cast<const void*>(units[c->precall_unit] + c->precall_site_offset), kSiteBytes, sizeof kSiteBytes))
        return "the Lua runtime's C-function call isn't the expected instruction";
    return nullptr;
}

// The first audited contract that holds on this image (*out; nullptr and the reason when none does), whatever the
// game's build number says: an update that leaves the audited code and data alone keeps unlocked Lua, one that changes
// any of it keeps the lock. The reason given is the one of the contract that got furthest.
inline const char* select(uintptr_t image, size_t image_size, uintptr_t text_beg, uintptr_t text_end, uint32_t running,
                          const Contract** out, uintptr_t* anchors, uintptr_t* units)
{
    auto stage = [](const char* why) {
        static const char* const order[] = {"an anchor isn't at its audited place", "an anchor isn't found exactly once",
                                            "an audited code unit differs", "read-only data the audit compared differs",
                                            "a pointer the audit compared differs"};
        for (size_t i = 0; i < std::size(order); ++i)
            if (!strcmp(why, order[i])) return int(i);
        return int(std::size(order));
    };
    *out = nullptr;
    const char* best = "no audited contract";
    int best_stage = -1;
    // the contract audited on the running build first, then the others
    if (const Contract* own = contract_for(running); own && !locate(image, image_size, text_beg, text_end, own, anchors, units)) {
        *out = own;
        return nullptr;
    }
    for (const Contract* c : kContracts) {
        const char* why = locate(image, image_size, text_beg, text_end, c, anchors, units);
        if (!why) {
            *out = c;
            return nullptr;
        }
        if (stage(why) > best_stage) best = why, best_stage = stage(why);
    }
    return best;
}

inline uintptr_t follow_hook(const uint8_t* p)
{
    uintptr_t j;
    int32_t rel;
    if (p[0] == 0xE9) {
        memcpy(&rel, p + 1, 4);
        j = reinterpret_cast<uintptr_t>(p) + 5 + intptr_t(rel);
    } else if (p[0] == 0xEB && p[1] == 0xF9 && p[-5] == 0xE9) {
        memcpy(&rel, p - 4, 4);
        j = reinterpret_cast<uintptr_t>(p) + intptr_t(rel);
    } else {
        return 0;
    }
    for (int hop = 0; hop < 2; ++hop) {
        const uint8_t* r = reinterpret_cast<const uint8_t*>(j);
        int32_t d;
        memcpy(&d, r + 2, 4);
        if (r[0] != 0xFF || r[1] != 0x25 || !(d == 0 || (d == 2 && r[6] == 0xCC && r[7] == 0xCC))) break;
        memcpy(&j, r + 6 + d, 8);
    }
    return j;
}

// Address ranges whose current bytes are expected to differ from the copy (each already checked to hold its
// expected bytes by the caller).
struct Range { uintptr_t lo, hi; };
// The first byte of a unit (now / copy `was`, n bytes, at address `base`) that differs and isn't explained by the
// first `hooked` bytes or one of the ranges; n when there is none.
inline size_t first_unexplained(const uint8_t* now, const uint8_t* was, size_t n, uintptr_t base, size_t hooked, const Range* ok, size_t nok)
{
    for (size_t k = 0; k < n; ++k) {
        if (now[k] == was[k] || k < hooked) continue;
        bool inside = false;
        for (size_t r = 0; r < nok && !inside; ++r) inside = base + k >= ok[r].lo && base + k < ok[r].hi;
        if (!inside) return k;
    }
    return n;
}

inline std::array<uint8_t, 47> stub_code(uintptr_t active, uintptr_t check)
{
    std::array<uint8_t, 47> c = {
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0x83, 0x38, 0x00,
        0x74, 0x1A,                         // je fast (15 + 26 = 41)
        0x48, 0x83, 0xEC, 0x28,
        0x48, 0x8B, 0xCB,
        0x4C, 0x89, 0xF2,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x28,
        0x48, 0x8B, 0xCB,
        0x41, 0xFF, 0xE6,
    };
    memcpy(c.data() + 2, &active, 8);
    memcpy(c.data() + 27, &check, 8);
    return c;
}

inline std::array<uint8_t, 6> site_code(int32_t disp_to_slot)
{
    std::array<uint8_t, 6> c = {0xFF, 0x15};
    memcpy(c.data() + 2, &disp_to_slot, 4);
    return c;
}
}
