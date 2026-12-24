#pragma once
// The contact lists of a physics step by island, in the game's own order.
//
// Before it solves, Bullet sorts the step's contact lists by the island they belong to, with a quicksort that doesn't keep equal ones in
// their order: two lists of one island can come out either way round, and the solver's result depends on it. The sort asks both bodies of
// two lists for their island at every comparison, which makes it dear. Here the islands are looked up once and the same quicksort runs
// on the numbers alone: it makes the same choices, so every list ends up in the same place.
//
// The game's sort (btAlignedObjectArray::quickSort): the middle entry's value splits a range, entries that aren't on the right side change
// places from both ends inwards, then both halves the same way. What it does in a range depends only on the values in it. A range
// with one value only (its lists are one island's) is turned round, then each half the same way: its order depends on its length alone
// and is worked out from half the length's (alike()). Those are most of the work.
// Pure, for island_order_test, which also runs the game's own function.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace island_order {

class Sorter {
public:
    // An entry: a contact list's island (0 .. ids_end - 1) and which one it is.
    static uint64_t entry(int island, int which) { return uint64_t(uint32_t(island)) << 32 | uint32_t(which); }
    static int which(uint64_t entry) { return int(uint32_t(entry)); }
    // The n entries into the places the game's sort by island gives them. `starts`: ids_end + 1 numbers, how many entries have a smaller
    // island (a counting sort's).
    void sort(uint64_t* entries, int n, const int* starts)
    {
        entries_ = entries, starts_ = starts;
        if (n > 1) range(0, n - 1);
    }

    // The game's sort of entries value << 32 | whatever, by value.
    static void quick(uint64_t* e, int lo, int hi)
    {
        for (;;) {
            int i = lo, j = hi;
            split(e, i, j);
            if (lo < j) quick(e, lo, j);
            if (i >= hi) return;
            lo = i;
        }
    }

private:
    // The game's loop, two ends inwards: the next entry from the left that isn't smaller and the next from the right that isn't greater
    // change places. In a long range which ones those are is written down a block at a time, without a guess for the processor to get
    // wrong at every entry; the exchanges are the same, and the last bit is done as the game does it, from where the last exchange was.
    static void split(uint64_t* e, int& i, int& j)
    {
        const uint64_t value = e[(i + j) / 2] >> 32, least = value << 32, above = (value + 1) << 32;
        constexpr int kBlock = 128;
        if (j - i >= 4 * kBlock) {
            uint8_t left[kBlock], right[kBlock];
            int l = 0, nl = 0, r = 0, nr = 0, from_l = 0, from_r = 0, next = i, last = j; // [next, last]: not looked at yet
            for (;;) {
                if (l == nl) {
                    if (last - next + 1 < kBlock) break;
                    for (int t = l = nl = 0; t < kBlock; ++t) left[nl] = uint8_t(t), nl += e[next + t] >= least;
                    from_l = next, next += kBlock;
                }
                if (r == nr) {
                    if (last - next + 1 < kBlock) break;
                    for (int t = r = nr = 0; t < kBlock; ++t) right[nr] = uint8_t(t), nr += e[last - t] < above;
                    from_r = last, last -= kBlock;
                }
                for (int n = std::min(nl - l, nr - r); n > 0; --n) {
                    i = from_l + left[l++], j = from_r - right[r++];
                    std::swap(e[i++], e[j--]);
                }
            }
            if (i > j) return;
        }
        do {
            while (e[i] < least) ++i;
            while (e[j] >= above) --j;
            if (i <= j) std::swap(e[i++], e[j--]);
        } while (i <= j);
    }
    // A range holds exactly the entries that end up in it, so its first and last place tell which ids it has.
    bool one_id(int lo, int hi) const
    {
        const uint32_t some = uint32_t(entries_[lo] >> 32);
        return starts_[some] <= lo && hi < starts_[size_t(some) + 1];
    }
    void range(int lo, int hi)
    {
        while (lo < hi) {
            if (one_id(lo, hi)) return alike(lo, hi - lo + 1);
            int i = lo, j = hi;
            split(entries_, i, j);
            if (lo < j) range(lo, j);
            lo = i;
        }
    }
    // Entries of one value: all of them change places, first with last and so on inwards; one left in the middle stays. Then the first
    // n / 2 and the last n / 2 likewise. from[k]: which entry comes to place k.
    void alike(int at, int n)
    {
        if (n < 2) return;
        from_.resize(size_t(n));
        uint32_t* from = from_.data();
        int up = 0;
        while (n >> (up + 1)) ++up;
        from[0] = 0;
        for (; up > 0; --up) {
            const uint32_t size = uint32_t(n) >> (up - 1), half = size / 2, second = size - half;
            for (uint32_t k = 0; k < half; ++k) from[second + k] = half - 1 - from[k];
            if (size & 1) from[half] = half;
            for (uint32_t k = 0; k < half; ++k) from[k] = size - 1 - from[k];
        }
        uint64_t* e = entries_ + at;
        copy_.assign(e, e + n);
        for (int k = 0; k < n; ++k) e[k] = copy_[from[k]];
    }

    uint64_t* entries_ = nullptr;
    const int* starts_ = nullptr;
    std::vector<uint64_t> copy_;
    std::vector<uint32_t> from_;
};

} // namespace island_order
