#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace z33 {

struct Ring32 {
    uint8_t* data;
    uint32_t cap, head, count, pad;
};
static_assert(sizeof(Ring32) == 0x18 && offsetof(Ring32, cap) == 8 && offsetof(Ring32, head) == 0xc &&
                  offsetof(Ring32, count) == 0x10,
              "the game's ring layout");

constexpr size_t kEntry = 0x20;
constexpr uint32_t kMinCapacity = 32;

// The capacity the game's push asks for when a ring is full.
constexpr uint32_t grown_capacity(uint32_t cap) { return std::max(cap * 2u, kMinCapacity); }

// Appends src's entries to dst in order. resize(Ring32*, uint32_t new_capacity) is the game's resize. Returns how many
// entries could not be appended: 0 normally; a source ring that isn't plain, or a resize that left no room, stops the
// append there instead of dividing by a zero capacity.
template <typename Resize> uint32_t append(Ring32& dst, const Ring32& src, Resize&& resize)
{
    if (!src.count) return 0;
    if (!src.data || !src.cap || src.count > src.cap) return src.count;
    for (uint32_t k = 0; k < src.count; k++) {
        if (dst.count >= dst.cap) {
            resize(&dst, grown_capacity(dst.cap));
            if (!dst.data || dst.count >= dst.cap) return src.count - k;
        }
        const uint8_t* e = src.data + size_t((src.head + k) % src.cap) * kEntry;
        memcpy(dst.data + size_t((dst.head + dst.count) % dst.cap) * kEntry, e, kEntry);
        dst.count++;
    }
    return 0;
}

} // namespace z33
