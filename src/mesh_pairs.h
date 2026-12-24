#pragma once
// Pairs of two triangle meshes (the ground's pieces, buildings) in Bullet's list of overlapping pairs, and the filter that
// keeps them out of it (mesh_pairs.cpp). Raw reads: the callers guard them.
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mesh_pairs {

// btCollisionWorld, btDbvtBroadphase, btHashedOverlappingPairCache, btBroadphasePair, btBroadphaseProxy, btCollisionObject
constexpr size_t kWorldDispatcher = 0x28, kWorldBroadphase = 0x78, kBpPairCache = 0xa0, kCacheCount = 0xc, kCacheData = 0x18,
                 kCacheFilter = 0x28, kPairSize = 0x20, kProxyObject = 0x00, kProxyGroup = 0x08, kProxyMask = 0x0c,
                 kObjShape = 0x188, kShapeType = 0x08;
// btCollisionDispatcher's table of what collides a shape of one type with one of another: [36][36] makers of algorithms.
constexpr size_t kDispatcherTable = 0x48;
constexpr int kTypes = 36, kLastConvex = 19, kFirstConcave = 20, kCompound = 31;

template <class T> T at(const void* p, size_t offset) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(p) + offset); }

// The classes this is about, by their vtables in the running game. 0: not found, the part stays off.
struct Classes {
    uintptr_t broadphase = 0, cache = 0, mesh_shape = 0, dispatcher = 0, makes_nothing = 0;
    bool all() const { return broadphase && cache && mesh_shape && dispatcher && makes_nothing; }
};

inline bool is_mesh(const uint8_t* proxy, const Classes& c)
{
    const auto* object = proxy ? at<const uint8_t*>(proxy, kProxyObject) : nullptr;
    const auto* shape = object ? at<const uint8_t*>(object, kObjShape) : nullptr;
    return shape && at<uintptr_t>(shape, 0) == c.mesh_shape;
}

inline bool stock_answer(const uint8_t* a, const uint8_t* b)
{
    return (at<int>(a, kProxyGroup) & at<int>(b, kProxyMask)) && (at<int>(b, kProxyGroup) & at<int>(a, kProxyMask));
}

struct Filter {
    using Need_t = bool(__fastcall*)(const void*, const uint8_t*, const uint8_t*);
    virtual ~Filter() = default;
    virtual bool need_broadphase_collision(const uint8_t* a, const uint8_t* b) const
    {
        if (is_mesh(a, classes) && is_mesh(b, classes)) {
            refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const void* n = next.load(std::memory_order_acquire);
        return n ? reinterpret_cast<Need_t>((*static_cast<void* const* const*>(n))[1])(n, a, b) : stock_answer(a, b);
    }
    Classes classes;
    std::atomic<const void*> next{nullptr};
    mutable std::atomic<uint64_t> refused{0};
};

// The pair cache of a world if it is the kind this knows, else null.
inline uint8_t* cache_of(const uint8_t* world, const Classes& c)
{
    const auto* bp = at<const uint8_t*>(world, kWorldBroadphase);
    if (!bp || at<uintptr_t>(bp, 0) != c.broadphase) return nullptr;
    auto* cache = at<uint8_t*>(bp, kBpPairCache);
    return cache && at<uintptr_t>(cache, 0) == c.cache ? cache : nullptr;
}

// What the game's Bullet does with a pair of two meshes, by its own table: the entry for the type of a mesh in the list. The
// entries next to it show that the table is where it is thought to be: a mesh with the last convex type and with a compound is
// collided, with the first concave type it isn't.
enum class Seen { no_pair, nothing, something };
inline Seen look(const uint8_t* cache, const uint8_t* dispatcher, const Classes& c)
{
    const int n = at<int>(cache, kCacheCount);
    const auto* data = at<const uint8_t*>(cache, kCacheData);
    for (int i = 0; data && i < n; ++i) {
        const uint8_t* pair = data + size_t(i) * kPairSize;
        const auto *a = at<const uint8_t*>(pair, 0), *b = at<const uint8_t*>(pair, 8);
        if (!is_mesh(a, c) || !is_mesh(b, c)) continue;
        const int type = at<int>(at<const uint8_t*>(at<const uint8_t*>(a, kProxyObject), kObjShape), kShapeType);
        if (type <= kFirstConcave || type >= kCompound || !dispatcher || at<uintptr_t>(dispatcher, 0) != c.dispatcher) return Seen::something;
        auto nothing = [&](int first, int second) {
            const auto* maker = at<const uint8_t*>(dispatcher, kDispatcherTable + size_t(first * kTypes + second) * 8);
            return maker && at<uintptr_t>(maker, 0) == c.makes_nothing;
        };
        const bool in_place = !nothing(type, kLastConvex) && !nothing(kLastConvex, type) && !nothing(type, kCompound) && !nothing(kCompound, type) &&
                              nothing(type, kFirstConcave) && nothing(kFirstConcave, type);
        return in_place && nothing(type, type) ? Seen::nothing : Seen::something;
    }
    return Seen::no_pair;
}

inline int take_out(uint8_t* cache, void* dispatcher, const Classes& c, int most)
{
    using Remove_t = void*(__fastcall*)(void*, void*, void*, void*);
    const auto remove = reinterpret_cast<Remove_t>(at<void* const*>(cache, 0)[2]);
    int out = 0;
    for (int i = at<int>(cache, kCacheCount) - 1; i >= 0 && out < most; --i) {
        const int before = at<int>(cache, kCacheCount);
        if (i >= before) continue;
        const uint8_t* pair = at<const uint8_t*>(cache, kCacheData) + size_t(i) * kPairSize;
        auto *a = at<uint8_t*>(pair, 0), *b = at<uint8_t*>(pair, 8);
        if (!is_mesh(a, c) || !is_mesh(b, c)) continue;
        remove(cache, a, b, dispatcher);
        if (at<int>(cache, kCacheCount) != before - 1) return -1;
        ++out;
    }
    return out;
}

Filter* filter(); // mesh_pairs.cpp; null: off

} // namespace mesh_pairs
