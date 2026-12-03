#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace physics {

template <class T>
std::array<std::span<T>, 2> ring_segments(T* data, uint32_t capacity, uint32_t head, uint32_t count)
{
    if (!count) return {};
    const auto first = std::min(count, capacity - head);
    return {std::span<T>(data + head, first), std::span<T>(data, count - first)};
}

} // namespace physics
