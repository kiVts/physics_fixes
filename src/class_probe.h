#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace class_probe {

constexpr uint64_t kEvery = 16; // one tick in 16 is timed
constexpr int kCells = 256;     // distinct classes per thread (the game has ~70 component classes)

struct Cell {
    uintptr_t key = 0;
    uint64_t cycles = 0, calls = 0;
};

struct Acc {
    Cell cells[kCells];
    uint64_t overflow_cycles = 0, overflow_calls = 0; // classes that found no free cell
    uint64_t body_cycles = 0, bodies = 0, ticked = 0;
    uint64_t z33_body = 0, z33_water = 0, z33_push = 0, z33_vehicles = 0, z33_pushes = 0;
    uint64_t ticks = 0; // sampled ticks this window (update thread's Acc only)

    void add(uintptr_t key, uint64_t cycles)
    {
        if (!key) return;
        uint32_t h = static_cast<uint32_t>((key >> 3) * 0x9E3779B1u) % kCells;
        for (int i = 0; i < kCells; i++) {
            Cell& c = cells[(h + i) % kCells];
            if (c.key == key || !c.key) {
                c.key = key;
                c.cycles += cycles;
                c.calls++;
                return;
            }
        }
        overflow_cycles += cycles;
        overflow_calls++;
    }

    // other into this (other is left as it was)
    void merge(const Acc& o)
    {
        for (const Cell& c : o.cells) {
            if (!c.key) continue;
            uint32_t h = static_cast<uint32_t>((c.key >> 3) * 0x9E3779B1u) % kCells;
            bool placed = false;
            for (int i = 0; i < kCells && !placed; i++) {
                Cell& d = cells[(h + i) % kCells];
                if (d.key == c.key || !d.key) {
                    d.key = c.key;
                    d.cycles += c.cycles;
                    d.calls += c.calls;
                    placed = true;
                }
            }
            if (!placed) overflow_cycles += c.cycles, overflow_calls += c.calls;
        }
        overflow_cycles += o.overflow_cycles, overflow_calls += o.overflow_calls;
        body_cycles += o.body_cycles, bodies += o.bodies, ticked += o.ticked;
        z33_body += o.z33_body, z33_water += o.z33_water, z33_push += o.z33_push;
        z33_vehicles += o.z33_vehicles, z33_pushes += o.z33_pushes;
        ticks += o.ticks;
    }

    uint64_t class_cycles() const
    {
        uint64_t s = overflow_cycles;
        for (const Cell& c : cells) s += c.cycles;
        return s;
    }

    // classes by cycles, most first
    std::vector<Cell> top(size_t n) const
    {
        std::vector<Cell> v;
        for (const Cell& c : cells)
            if (c.key) v.push_back(c);
        std::sort(v.begin(), v.end(), [](const Cell& a, const Cell& b) { return a.cycles != b.cycles ? a.cycles > b.cycles : a.key < b.key; });
        if (v.size() > n) v.resize(n);
        return v;
    }
};

// Sampled tick? t counts the loops that could be sampled (1, 2, ...).
inline bool sampled(uint64_t t) { return t % kEvery == 0; }

} // namespace class_probe
