// Part icons kept: whether the vehicle editor's icon pass would draw the very pictures its targets already hold. No hooking and no OpenGL here
// (icon_guard.cpp), so the tests run it on archived EXEs and on a model.
//
// Entering and leaving a workbench both clear the editor's flag, and the pass then draws every component definition's icon again: 20-30 ms of
// the drawing thread each time. A picture depends on its definition and on the editor's paint colour, nothing else.
#pragma once
#include "icon_guard.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace icon_keep {

// What the pass reads, found in its own code.
struct Offsets {
    bool found = false;
    uint32_t colour = 0; // editor state: the paint colour the icons are drawn in
    uint32_t target = 0; // component definition: its icon's picture (a holder, the render target at +8)
};

inline Offsets find(const uint8_t* f, size_t n)
{
    Offsets out;
    int colours = 0, targets = 0;
    for (size_t i = 0; i + 7 <= n; i++) {
        if ((f[i] & 0xFB) == 0x41 && f[i + 1] == 0x8B && (f[i + 2] & 0xC7) == 0x86) {
            const uint32_t d = icon_guard::rd32(f + i + 3);
            if (d != out.colour) out.colour = d, colours++;
        }
        if (f[i] == 0x48 && f[i + 1] == 0x8B && (f[i + 2] & 0xF8) == 0x90 && f[i + 2] != 0x94) {
            for (size_t j = i + 7; j + 7 <= n && j <= i + 24; j++) {
                static constexpr uint8_t kResolve[] = {0x48, 0x8B, 0x52, 0x08, 0xFF, 0x50, 0x20};
                if (memcmp(f + j, kResolve, sizeof kResolve) != 0) continue;
                const uint32_t d = icon_guard::rd32(f + i + 3);
                if (d != out.target) out.target = d, targets++;
                break;
            }
        }
    }
    out.found = colours == 1 && targets == 1 && out.colour >= 0x100 && out.colour < 0x4000 && out.target >= 0x40 && out.target < 0x4000;
    return out;
}

constexpr uint32_t kMaxIcons = 8192, kMaxDefinitions = 65536;
// Pictures count as complete only when the definition list has been unchanged this long: a vehicle load puts a new definition into the list
// before its mesh is on the graphics card, and the game's pass leaves such a part out without a word.
constexpr uint64_t kSettledMs = 10000;

// What a pass would draw now.
struct Look {
    bool known = false;
    uint64_t sig = 0;
    uint32_t count = 0; // pictures
    uintptr_t targets[kMaxIcons];
};

inline uint64_t mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

template <class T>
T rd(uintptr_t p)
{
    return *reinterpret_cast<const volatile T*>(p);
}

// Reads the editor state's list. Seven of eight definitions are mirrored ones without a picture (no holder), which the pass leaves out. A target that
// isn't made yet or of another class: not known. The caller guards against faults.
inline void look(uintptr_t editor, const icon_guard::ListAt& list, const Offsets& at, uintptr_t target_class, Look& out)
{
    out.known = false;
    out.count = 0;
    const uintptr_t world = rd<uintptr_t>(editor + list.world);
    if (!world) return;
    const uintptr_t c = world + list.count;
    const uintptr_t data = rd<uintptr_t>(c - 0x10);
    const uint32_t cap = rd<uint32_t>(c - 8), head = rd<uint32_t>(c - 4), n = rd<uint32_t>(c);
    if (!data || !n || !cap || n > cap || n > kMaxDefinitions) return;
    uint64_t h = mix(mix(mix(mix(editor, world), data), uint64_t(cap) << 32 | n), uint64_t(head) << 32 | rd<uint32_t>(editor + at.colour));
    for (uint32_t i = 0; i < n; i++) {
        const uintptr_t def = rd<uintptr_t>(data + uint64_t((head + i) % cap) * 8);
        if (!def) return;
        h = mix(h, def);
        const uintptr_t holder = rd<uintptr_t>(def + at.target);
        if (!holder) continue;
        const uintptr_t target = rd<uintptr_t>(holder + 8);
        if (!target || rd<uintptr_t>(target) != target_class || out.count == kMaxIcons) return;
        out.targets[out.count++] = target;
        h = mix(h, target);
    }
    out.sig = h;
    out.known = out.count != 0;
}

struct Kept {
    bool valid = false;
    uint64_t sig = 0;
    uint32_t count = 0;
    uintptr_t targets[kMaxIcons]; // sorted
    uint64_t passes = 0, skipped = 0, remade = 0;
};

inline bool can_skip(const Kept& k, const Look& now) { return k.valid && now.known && now.sig == k.sig; }

// After a pass that ran: `before` was read before it, `after` after it; `complete` = no icon was left out and the list is settled.
inline void drew(Kept& k, const Look& before, const Look& after, bool complete)
{
    k.passes++;
    k.valid = complete && before.known && after.known && before.sig == after.sig;
    if (!k.valid) return;
    k.sig = after.sig;
    k.count = after.count;
    std::copy(after.targets, after.targets + after.count, k.targets);
    std::sort(k.targets, k.targets + k.count);
}

// The game makes a render target (again): its picture is empty.
inline void made(Kept& k, uintptr_t target)
{
    if (!k.valid || !std::binary_search(k.targets, k.targets + k.count, target)) return;
    k.valid = false;
    k.remade++;
}

} // namespace icon_keep
