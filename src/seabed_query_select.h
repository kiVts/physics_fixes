#pragma once
#include "gate_closures.h"
#include "seabed_query_bindings.h"
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace seabed_query::native {
inline uint64_t fnv(const uint8_t* p, uint32_t n)
{
    uint64_t h = 14695981039346656037ull;
    for (uint32_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// every row of `build` inside [base, base + size) and the same bytes, with one query and one cleanup row
inline bool rows_match(uint32_t build, const uint8_t* base, size_t size)
{
    int rows = 0, query = 0, cleanup = 0;
    for (const auto& b : bindings) {
        if (b.build != build) continue;
        ++rows;
        if (b.rva > size || b.size > size - b.rva || fnv(base + b.rva, b.size) != b.hash) return false;
        query += b.kind == Kind::query;
        cleanup += b.kind == Kind::cleanup;
    }
    return rows && query == 1 && cleanup == 1;
}

// the first audited build whose rows all hold on this image (running: the game's build number; rows of another build
// also need their closure), 0 if none (reads the image: callers guard faults)
inline uint32_t matching_build(const uint8_t* base, size_t size, uint32_t running)
{
    if (rows_match(running, base, size)) return running; // the build's own rows first
    for (size_t i = 0; i < std::size(bindings); ++i) {
        bool first = true;
        for (size_t j = 0; j < i && first; ++j) first = bindings[j].build != bindings[i].build;
        const uint32_t build = bindings[i].build;
        if (first && rows_match(build, base, size) &&
            (build == running || gate_closure::first_changed("seabed", build, base, size) == 0))
            return build;
    }
    return 0;
}

inline uint32_t rva_of(uint32_t build, Kind kind)
{
    for (const auto& b : bindings)
        if (b.build == build && b.kind == kind) return b.rva;
    return 0;
}
}
