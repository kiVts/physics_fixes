// The part of server_meshes.cpp that needs no game: what the upload of one mesh leaves behind in the body's record.
#pragma once
#include <cstdint>
#include <emmintrin.h>
#include <limits>

namespace server_meshes {

template <class T> struct Ring {
    T* data;
    uint32_t cap, head, count, _pad;
    const T* first() const { return data + head % cap; }
};
struct Vertex {
    float at[3];
    float rest[4]; // colour, normal
};
static_assert(sizeof(Vertex) == 0x1c);
struct Mesh { // as the builder left it: plain, glass, additive
    Ring<Vertex> vertices[3];
    Ring<uint16_t> indices[3];
};
static_assert(sizeof(Mesh) == 0x90);
struct Geometry {
    void* object;  // the renderer's
    void* manager; // whose list it is told to
};
struct Record {
    Geometry geometry[3];
    double box[6]; // of the plain one: lowest, highest
};
static_assert(sizeof(Record) == 0x60);

// The game takes minimum and maximum one vertex after another, in double; of two that are equal, and of anything beside a NaN, the later one.
inline void box_of(const Vertex* v, uint32_t count, double (&box)[6])
{
    constexpr double most = std::numeric_limits<double>::max();
    __m128d low_xy = _mm_set1_pd(most), low_z = low_xy, high_xy = _mm_set1_pd(-most), high_z = high_xy;
    for (uint32_t i = 0; i < count; i++) {
        const __m128 p = _mm_loadu_ps(v[i].at);
        const __m128d xy = _mm_cvtps_pd(p), z = _mm_cvtps_pd(_mm_movehl_ps(p, p));
        low_xy = _mm_min_pd(low_xy, xy), low_z = _mm_min_sd(low_z, z);
        high_xy = _mm_max_pd(high_xy, xy), high_z = _mm_max_sd(high_z, z);
    }
    _mm_storeu_pd(box, low_xy), _mm_store_sd(box + 2, low_z);
    _mm_storeu_pd(box + 3, high_xy), _mm_store_sd(box + 5, high_z);
}

// All the upload does but the copies for the renderer. -> bytes that weren't copied
template <class Create> uint64_t keep_record(Record& r, const Mesh& m, Create&& create)
{
    uint64_t bytes = 0;
    for (int k = 0; k < 3; k++) {
        const auto &v = m.vertices[k];
        const auto &x = m.indices[k];
        if (!x.count || !v.count) {
            if (!k) return 0; // no plain part: the game leaves the others too
            continue;
        }
        create(r.geometry[k]);
        if (!k) box_of(v.first(), v.count, r.box);
        bytes += v.count * sizeof(Vertex) + x.count * sizeof(uint16_t);
    }
    return bytes;
}

} // namespace server_meshes
