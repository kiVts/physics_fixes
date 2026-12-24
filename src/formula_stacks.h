#pragma once
// A formula stack for every thread (formula_stacks.cpp): the pure part, separate for the test.
//
// The game works out every formula (numeric and boolean function blocks and logic gates) on one stack for the whole program: an object
// with the last error's text, 32 entries and the index of the top one. A function hands it out, the evaluator starts by
// setting the index to "empty". Two threads at once spoil each other's values. The object keeps nothing from one formula to the next, so
// a thread can as well have one of its own.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace formula_stacks {

struct Text { // the game's string: _aligned_malloc'd
    uint8_t* at;
    uint32_t size, cap;
};
struct Entry {
    int32_t type, pad;
    Text text;
    uint8_t value[8];
};
struct Object {
    Text error;
    Entry* entries;
    uint32_t cap, pad;
    int32_t top, pad2;
};
static_assert(sizeof(Entry) == 0x20 && offsetof(Entry, text) == 8 && offsetof(Entry, value) == 0x18);
static_assert(sizeof(Object) == 0x28 && offsetof(Object, entries) == 0x10 && offsetof(Object, cap) == 0x18 && offsetof(Object, top) == 0x20);
constexpr uint32_t kEntries = 0x20;

inline bool text_new(const Text& t) { return t.at && !t.size && t.cap && t.cap <= 0x1000; }

// The object as the game has just made it?
inline bool is_new(const Object& o)
{
    if (!text_new(o.error) || !o.entries || o.cap != kEntries || o.top != 0) return false;
    for (uint32_t i = 0; i < kEntries; ++i)
        if (!text_new(o.entries[i].text) || o.entries[i].type != o.entries[0].type) return false;
    return true;
}

// Another one like it. alloc(size, alignment): the game's own _aligned_malloc, for the game grows and frees these texts itself. False: no
// memory (what was got stays with `to`, nothing is freed).
template <class Alloc> bool copy(const Object& from, Object& to, Alloc&& alloc)
{
    const auto text = [&](const Text& a, Text& b) {
        b = a;
        b.at = static_cast<uint8_t*>(alloc(a.cap, 0x10));
        if (b.at) std::memcpy(b.at, a.at, a.cap);
        return b.at != nullptr;
    };
    to = from;
    if (!text(from.error, to.error)) return false;
    to.entries = static_cast<Entry*>(alloc(sizeof(Entry) * from.cap, 0x10));
    if (!to.entries) return false;
    std::memcpy(to.entries, from.entries, sizeof(Entry) * from.cap);
    for (uint32_t i = 0; i < from.cap; ++i)
        if (!text(from.entries[i].text, to.entries[i].text)) return false;
    return true;
}

// The function that hands the object out and the evaluator, read from a function block's load (it works its formula out once): of its direct
// calls, in order, the first hand-out is followed by the reading of the text, its sorting, a second hand-out, the
// evaluator, a third, the evaluator again. starts(address): a function starts there.
struct Found {
    uint64_t hand_out = 0, evaluator = 0;
    uint64_t read = 0, sort = 0; // text -> tokens, tokens -> the order they are worked out in (for the test)
};
template <class Starts> bool find(const uint8_t* code, size_t n, uint64_t address, Starts&& starts, Found& out)
{
    uint64_t calls[24];
    size_t k = 0;
    for (size_t i = 0; i + 5 <= n; ++i) {
        if (code[i] != 0xE8) continue;
        int32_t rel;
        std::memcpy(&rel, code + i + 1, 4);
        const uint64_t to = address + i + 5 + int64_t(rel);
        if (!starts(to)) continue;
        if (k == sizeof calls / sizeof *calls) return false;
        calls[k++] = to;
        i += 4;
    }
    int found = 0;
    for (size_t i = 0; i + 7 <= k; ++i) {
        const uint64_t *c = calls + i, get = c[0], eval = c[4];
        if (c[3] != get || c[5] != get || c[6] != eval || eval == get || c[1] == get || c[2] == get || c[1] == c[2] || c[1] == eval || c[2] == eval) continue;
        out = {get, eval, c[1], c[2]};
        ++found;
    }
    return found == 1;
}

// The function that hands it out, as a whole: makes the object once behind the compiler's guard and returns its address.
inline constexpr uint16_t W = 0x100;
inline constexpr uint16_t kHandOut[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0xBA, W, W, W, W, 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0, 0, 0, 0x48, 0x8B, 0x08,
    0x8B, 0x04, 0x0A, 0x39, 0x05, W, W, W, W, 0x7E, W, 0x48, 0x8D, 0x0D, W, W, W, W, 0xE8, W, W, W, W, 0x83, 0x3D, W, W, W, W, 0xFF, 0x75, W,
    0x33, 0xFF, 0x48, 0x89, 0x3D, W, W, W, W, 0x48, 0x89, 0x3D, W, W, W, W, 0x48, 0x8D, 0x1D, W, W, W, W, 0x48, 0x8B, 0xCB, 0xE8, W, W, W, W, 0x90,
    0x48, 0x89, 0x3D, W, W, W, W, 0x89, 0x3D, W, W, W, W, 0x89, 0x3D, W, W, W, W, 0x8D, 0x57, 0x20, 0x48, 0x8D, 0x0D, W, W, W, W, 0xE8, W, W, W, W, 0x90,
    0x48, 0x8D, 0x0D, W, W, W, W, 0xE8, W, W, W, W, 0x90, 0x48, 0x8D, 0x0D, W, W, W, W, 0xE8, W, W, W, W, 0x48, 0x8B, 0xC3, 0x48, 0x8B, 0x5C, 0x24, 0x30,
    0x48, 0x83, 0xC4, 0x20, 0x5F, 0xC3, 0x48, 0x8D, 0x05, W, W, W, W, 0x48, 0x8B, 0x5C, 0x24, 0x30, 0x48, 0x83, 0xC4, 0x20, 0x5F, 0xC3};
inline bool hands_out(const uint8_t* code, size_t n)
{
    if (n < sizeof kHandOut / sizeof *kHandOut) return false;
    for (size_t i = 0; i < sizeof kHandOut / sizeof *kHandOut; ++i)
        if (kHandOut[i] < 0x100 && code[i] != kHandOut[i]) return false;
    // both ways out give the same object, the one it makes
    const auto target = [&](size_t disp) {
        int32_t d;
        std::memcpy(&d, code + disp, 4);
        return int64_t(disp) + 4 + d;
    };
    constexpr size_t kMade = 78, kGiven = 168;
    return target(kMade) == target(kGiven);
}

} // namespace formula_stacks

// vehicle_mt.cpp: the evaluators need no lock, every thread has its own stacks. Hooks them when that isn't done yet; any mod start-up order.
bool formula_stacks_on();
// Whether this is one of the two evaluators.
bool formula_evaluator(uintptr_t function);
