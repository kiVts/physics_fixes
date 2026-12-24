#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace connector_query {

constexpr size_t kBox = 0x00, kChildren = 0x38, kItems = 0x78, kItemsCap = 0x80, kItemsHead = 0x84, kItemsCount = 0x88;
constexpr size_t kOutData = 0x00, kOutCap = 0x08, kOutHead = 0x0c, kOutCount = 0x10;
constexpr int kChildCount = 8;

template <typename T> inline T rd(const void* p, size_t off) { T v; memcpy(&v, static_cast<const uint8_t*>(p) + off, sizeof v); return v; }
template <typename T> inline void wr(void* p, size_t off, T v) { memcpy(static_cast<uint8_t*>(p) + off, &v, sizeof v); }

// a > b as comisd + ja: false when either is NaN
inline bool above(double a, double b) { return a > b; }

// The game's "outside" test between a box a (6 doubles) and the query q: a.min > q.max or q.min > a.max on any axis.
inline bool outside(const double* a, const double* q)
{
    return above(a[0], q[3]) || above(q[0], a[3]) || above(a[1], q[4]) || above(q[1], a[4]) || above(a[2], q[5]) || above(q[2], a[5]);
}
// The node is inside the query: node min >= query min and query max >= node max on every axis (comisd + jb on both:
// NaN makes it "not inside").
inline bool inside(const double* n, const double* q)
{
    return n[0] >= q[0] && q[3] >= n[3] && n[1] >= q[1] && q[4] >= n[4] && n[2] >= q[2] && q[5] >= n[5];
}

using Grow = void(__fastcall*)(void* out, uint32_t new_cap);

// Push one item as the game does (grow when full, then data[(head - 1 + count + 1) % cap]).
inline void push(void* out, void* item, Grow grow)
{
    uint32_t count = rd<uint32_t>(out, kOutCount), cap = rd<uint32_t>(out, kOutCap);
    if (count == cap) {
        grow(out, cap + cap < 32u ? 32u : cap + cap);
        count = rd<uint32_t>(out, kOutCount), cap = rd<uint32_t>(out, kOutCap);
    }
    count++;
    wr<uint32_t>(out, kOutCount, count);
    const uint32_t head = rd<uint32_t>(out, kOutHead);
    void** data = rd<void**>(out, kOutData);
    data[uint32_t(head - 1u + count) % cap] = item;
}

// The node's own items in ring order (two segments); false if the ring looks wrong (the caller then runs the game's
// code, which would read it the same way).
template <typename F> inline bool each_item(const void* node, F&& f)
{
    const uint32_t count = rd<uint32_t>(node, kItemsCount), cap = rd<uint32_t>(node, kItemsCap), head = rd<uint32_t>(node, kItemsHead);
    if (!count) return true;
    void* const* data = rd<void* const*>(node, kItems);
    if (!data || !cap || head >= cap || count > cap) return false;
    const uint32_t first = cap - head < count ? cap - head : count;
    for (uint32_t i = 0; i < first; i++) f(data[head + i]);
    for (uint32_t i = 0; i < count - first; i++) f(data[i]);
    return true;
}

// Whether this node can be walked here (its ring is sane); otherwise the game's own code walks it.
inline bool ring_ok(const void* node)
{
    const uint32_t count = rd<uint32_t>(node, kItemsCount), cap = rd<uint32_t>(node, kItemsCap), head = rd<uint32_t>(node, kItemsHead);
    return count == 0 || (rd<void* const*>(node, kItems) && cap && head < cap && count <= cap);
}

} // namespace connector_query
