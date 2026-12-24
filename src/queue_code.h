#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace queue_code {

enum class Shape : uint8_t { kRcxCall, kRingReg };
enum class Owner : uint8_t { kArg11, kArg12 };

struct Anchor {
    uintptr_t fn;     // original-build address of a function that appends to the ring
    Shape shape;
    uintptr_t target; // kRcxCall: original-build address of the push / resize function it calls with the ring
};
struct Queue {
    const char* name;
    Owner owner;
    uint32_t original;
    Anchor anchors[2];
};

inline constexpr Queue kQueues[] = {
    {"engine events (arg11)", Owner::kArg11, 0x1178,
     {{0x140350f40, Shape::kRcxCall, 0x1408c95e0},    // jet engine tick
      {0x14041dc40, Shape::kRcxCall, 0x1408c95e0}}},  // nuclear reactor tick
    {"weapon events (arg11)", Owner::kArg11, 0x11f0, {{0x140306350, Shape::kRingReg, 0}}},
    {"exhaust records (arg11)", Owner::kArg11, 0x1208,
     {{0x140350f40, Shape::kRingReg, 0},              // jet engine tick
      {0x140437570, Shape::kRingReg, 0}}},            // solid rocket tick
    {"effects 0x20 (arg12)", Owner::kArg12, 0x20, {{0x14030dc30, Shape::kRcxCall, 0x1408de0b0}}},
    {"effects 0x38 (arg12)", Owner::kArg12, 0x38, {{0x14030dde0, Shape::kRcxCall, 0x1408de0b0}}},
    {"effects 0x68 (arg12)", Owner::kArg12, 0x68, {{0x14030d3b0, Shape::kRcxCall, 0x1408de0b0}}},
    {"effects 0x80 (arg12)", Owner::kArg12, 0x80, {{0x14030d490, Shape::kRingReg, 0}}},
    {"effects 0xc8 (arg12)", Owner::kArg12, 0xc8, {{0x14030e000, Shape::kRingReg, 0}}},
    {"tool effects (arg12)", Owner::kArg12, 0x318, {{0x14044cb00, Shape::kRingReg, 0}}}, // tool tick
    {"particles (arg12)", Owner::kArg12, 0x378,
     {{0x14030e550, Shape::kRcxCall, 0x1408c6ca0},    // water / steam particle push
      {0x14041dc40, Shape::kRcxCall, 0x1408c6ca0}}},  // nuclear reactor tick
};
inline constexpr int kNumQueues = sizeof kQueues / sizeof kQueues[0];

inline int32_t s8(uint8_t b) { return static_cast<int8_t>(b); }
inline int32_t s32(const uint8_t* p)
{
    int32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

inline bool reg_set_at(const uint8_t* code, size_t i, int r, int32_t* off)
{
    int found = 0;
    int32_t v = 0;
    for (int sib = 0; sib < 2; sib++)
        for (int mod = 1; mod <= 2; mod++) {
            const size_t dl = mod == 1 ? 1 : 4, n = 3 + sib + dl;
            if (i < n) continue;
            const uint8_t* p = code + i - n;
            if ((p[0] & 0xFA) != 0x48 || ((p[0] & 4) != 0) != (r >= 8) || p[1] != 0x8D) continue; // REX.W [R] [B], lea
            const uint8_t m = p[2];
            if ((m >> 6) != mod || ((m >> 3) & 7) != (r & 7) || ((m & 7) == 4) != (sib == 1)) continue;
            if (sib && p[3] != 0x24) continue;
            v = dl == 1 ? s8(p[3 + sib]) : s32(p + 3 + sib);
            found++;
        }
    const uint8_t rex = r >= 8 ? 0x49 : 0x48;
    struct Form {
        uint8_t op, ext;
        size_t n;
        int sign;
    };
    for (const Form& f : {Form{0x81, 0, 7, 1}, Form{0x83, 0, 4, 1}, Form{0x81, 5, 7, -1}, Form{0x83, 5, 4, -1}}) {
        if (i < f.n) continue;
        const uint8_t* p = code + i - f.n;
        if (p[0] != rex || p[1] != f.op || p[2] != (0xC0 | f.ext << 3 | (r & 7))) continue;
        v = f.sign * (f.n == 7 ? s32(p + 3) : s8(p[3]));
        found++;
    }
    if (found != 1) return false;
    *off = v;
    return true;
}

inline bool decode(const uint8_t* code, size_t n, uintptr_t at, Shape shape, uintptr_t target, uint32_t* out)
{
    int sites = 0;
    int32_t first = 0;
    auto take = [&](int32_t v) {
        if (sites++ == 0) first = v;
        return v == first;
    };
    if (shape == Shape::kRcxCall) {
        for (size_t i = 0; i + 5 <= n; i++) {
            if (code[i] != 0xE8 || at + i + 5 + s32(code + i + 1) != target) continue;
            int32_t v;
            if (!reg_set_at(code, i, 1, &v) || !take(v)) return false;
        }
    } else {
        for (size_t i = 0; i + 4 <= n; i++) {
            int r;
            if (code[i] == 0x41 && code[i + 1] == 0x8B && (code[i + 2] & 0xF8) == 0x48 && (code[i + 2] & 7) != 4 && code[i + 3] == 0x10)
                r = 8 + (code[i + 2] & 7);
            else if (code[i] == 0x8B && (code[i + 1] & 0xF8) == 0x48 && (code[i + 1] & 7) != 4 && code[i + 2] == 0x10 &&
                     (i == 0 || (code[i - 1] & 0xF0) != 0x40))
                r = code[i + 1] & 7;
            else
                continue;
            int32_t v;
            if (reg_set_at(code, i, r, &v) && !take(v)) return false;
        }
    }
    if (sites == 0 || first <= 0) return false;
    *out = static_cast<uint32_t>(first);
    return true;
}

// The queue's offset on the running build. code_of(original, &code, &n, &at): the anchor function's code there (false:
// the build doesn't have it, the anchor is skipped; n = 0 when it is there but its code can't be read); target_of(original):
// the live push / resize function, 0 if missing. false (why set) when no anchor is there or one of them doesn't decode
// or they disagree.
template <class CodeOf, class TargetOf>
bool decode_queue(const Queue& q, CodeOf code_of, TargetOf target_of, uint32_t* out, const char** why)
{
    int found = 0;
    uint32_t value = 0;
    for (const Anchor& a : q.anchors) {
        if (!a.fn) continue;
        const uint8_t* code = nullptr;
        size_t n = 0;
        uintptr_t at = 0;
        if (!code_of(a.fn, &code, &n, &at)) continue;
        const uintptr_t target = a.shape == Shape::kRcxCall ? target_of(a.target) : 0;
        uint32_t v = 0;
        if (!code || !n || (a.shape == Shape::kRcxCall && !target) || !decode(code, n, at, a.shape, target, &v)) {
            *why = "a function that appends to it isn't the expected code";
            return false;
        }
        if (found++ && v != value) {
            *why = "the functions that append to it disagree";
            return false;
        }
        value = v;
    }
    if (!found) {
        *why = "no function that appends to it is on this build";
        return false;
    }
    *out = value;
    return true;
}

} // namespace queue_code
