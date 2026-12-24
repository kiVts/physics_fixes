#pragma once
// Which bodies reach into which cell of space, built anew every tick (body_contain.h, contain_walk.cpp): a hash table of cells, each with a
// list of numbers in the order they were added. Its memory stays from tick to tick and is never cleared (an entry of an older tick has an
// older stamp); the containers of the standard library it stands in for spent most of a build on giving memory back and asking for it again.
#include <cstdint>
#include <vector>

class CellLists {
public:
    void start() // a new tick: all cells empty
    {
        if (slots_.empty()) resize(4096);
        if (++stamp_ == 0) { // after 2^32 ticks
            for (Slot& s : slots_) s.stamp = 0;
            stamp_ = 1;
        }
        links_.clear();
        used_ = 0;
    }
    void add(uint64_t cell, uint32_t number)
    {
        Slot& s = slot(cell);
        const auto at = static_cast<uint32_t>(links_.size());
        links_.push_back({number, kEnd});
        if (s.stamp == stamp_) {
            links_[s.last].next = at;
            s.last = at;
            return;
        }
        s = {cell, stamp_, at, at};
        if (++used_ * 2 > slots_.size()) grow();
    }
    // f(number) for each of the cell's, in the order they were added
    template <class F> void each(uint64_t cell, F&& f) const
    {
        if (slots_.empty()) return;
        const Slot& s = const_cast<CellLists*>(this)->slot(cell);
        if (s.stamp != stamp_) return;
        for (uint32_t i = s.first; i != kEnd; i = links_[i].next) f(links_[i].number);
    }

private:
    static constexpr uint32_t kEnd = ~0u;
    struct Slot {
        uint64_t cell = 0;
        uint32_t stamp = 0, first = 0, last = 0;
    };
    struct Link {
        uint32_t number, next;
    };
    // the cell's slot, or the free one it would take
    Slot& slot(uint64_t cell)
    {
        size_t i = size_t(cell * 0x9E3779B97F4A7C15ull >> shift_);
        while (slots_[i].stamp == stamp_ && slots_[i].cell != cell) i = (i + 1) & (slots_.size() - 1);
        return slots_[i];
    }
    void resize(size_t n)
    {
        slots_.assign(n, {});
        shift_ = 64;
        for (size_t k = n; k > 1; k /= 2) --shift_;
    }
    void grow()
    {
        std::vector<Slot> old;
        old.swap(slots_);
        resize(old.size() * 2);
        for (const Slot& s : old)
            if (s.stamp == stamp_) slot(s.cell) = s;
    }

    std::vector<Slot> slots_; // a power of two, at most half full
    std::vector<Link> links_;
    uint32_t stamp_ = 0;
    size_t used_ = 0;
    int shift_ = 52;
};
