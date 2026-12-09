#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace overlay_cells {

struct Cell {
    int32_t x, y, z;
};
inline bool operator==(const Cell& a, const Cell& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

struct Pass {
    static constexpr size_t kMaxCells = 4096; // beyond this a request runs at once (the end rebuilds its cell again if recorded)

    bool defer = true;   // false: measure only (requests are counted and deduplicated, but every one runs at once)
    uintptr_t body = 0, mgr = 0;
    bool active = false; // inside a body pass
    int collecting = 0;  // inside a component rebuild of this pass
    std::vector<Cell> cells;
    // this pass's counts
    uint64_t components = 0, requests = 0, overflow = 0;
    // passes that began while another was still open on this thread (nested, or one an exception left open): the old
    // one's recorded cells are dropped (their overlay waits for the cells' next rebuild)
    uint64_t abandoned = 0;

    void begin(uintptr_t b, uintptr_t m)
    {
        if (active) abandoned++;
        active = true;
        body = b;
        mgr = m;
        collecting = 0;
        cells.clear();
        components = requests = overflow = 0;
    }

    // A component rebuild (body, manager): true = it belongs to this pass (call leave_component after it).
    bool enter_component(uintptr_t b, uintptr_t m)
    {
        if (!active || !b || b != body || m != mgr) return false;
        collecting++;
        components++;
        return true;
    }
    void leave_component()
    {
        if (collecting > 0) collecting--;
    }

    // A cell rebuild request: true = recorded, skip the game's rebuild now; false = run it now.
    bool request(uintptr_t b, uintptr_t m, const Cell& c)
    {
        if (!active || collecting <= 0 || b != body || m != mgr) return false;
        requests++;
        for (const Cell& d : cells)
            if (d == c) return defer;
        if (cells.size() >= kMaxCells) {
            overflow++;
            return false;
        }
        cells.push_back(c);
        return defer;
    }

    // The pass ends: true = rebuild `cells` now (in order), then call done(). False for an end without a begin.
    bool end()
    {
        if (!active) return false;
        active = false;
        collecting = 0;
        return defer;
    }
    void done() { cells.clear(); }
};

} // namespace overlay_cells
