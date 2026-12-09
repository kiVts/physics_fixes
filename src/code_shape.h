#pragma once

#include <cstddef>
#include <cstdint>

namespace code_shape {

struct Shape {
    const char* builds;
    uint32_t size, head;
    uint64_t hash;             // FNV-1a over size bytes, masked ones zeroed
    const uint16_t* fields;    // masked 4-byte fields (sorted offsets)
    size_t num_fields;
};

inline uint64_t masked_hash(const uint8_t* p, const Shape& s)
{
    uint64_t h = 14695981039346656037ull;
    size_t f = 0;
    for (size_t i = 0; i < s.size; i++) {
        while (f < s.num_fields && s.fields[f] + 4u <= i) f++;
        const bool masked = i < s.head || (f < s.num_fields && i >= s.fields[f]);
        h = (h ^ (masked ? 0 : p[i])) * 1099511628211ull;
    }
    return h;
}

// The shape p's code has (p readable for the longest shape's size), or nullptr.
template <size_t N> inline const Shape* match(const uint8_t* p, const Shape (&shapes)[N])
{
    for (const Shape& s : shapes)
        if (masked_hash(p, s) == s.hash) return &s;
    return nullptr;
}

} // namespace code_shape
