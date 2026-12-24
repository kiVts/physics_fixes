#pragma once
// The contact lists of a collision pass on several threads, in the order the game's one thread would leave them in.
//
// Bullet keeps every contact list (manifold) in one array. A new one goes to the end; one that is given back changes places with the
// last one, which is then cut off. The solver takes the contacts in the order of that array, and its result depends on the order. On
// several threads the pairs make and give back their lists in whatever order the threads get there.
//
// So in a parallel pass nothing is taken out of the array while the threads run: new lists go to the end, one that is given back is
// only written down, both with the pair they belong to. Places in the array don't change during the pass and are what a list is known by.
// Afterwards the same is done once more on paper, pair by pair in the order of the pair list, and the array is put into the order that
// gives. The lists that were given back end up behind the others, for the game's own function to free. Pure, for manifold_order_test.
#include <algorithm>
#include <cstddef>
#include <vector>

namespace manifold_order {

struct Op {
    int pair;  // place of its pair in the pair list
    int place; // place of the contact list in the array during the pass
    bool gone; // given back (else: new)
    void* list = nullptr; // the contact list itself, for when the notes don't fit
};

class Settler {
public:
    // `list`: the array after the pass, `before` its length at the start, `now` with the new ones. `ops`: all threads' notes, those of one
    // pair in the order they were made. On return the first `now` minus (given back) entries are the game's array and the rest are the
    // ones given back. moved(entry, place) for every entry that has another place now. false: the notes don't fit the array, nothing done.
    template <class T, class Moved> bool settle(T* list, int before, int now, std::vector<Op>& ops, Moved&& moved)
    {
        if (before < 0 || now < before || !fits(before, now, ops)) return false;
        std::stable_sort(ops.begin(), ops.end(), [](const Op& a, const Op& b) { return a.pair < b.pair; });
        for (int i = static_cast<int>(at_.size()); i < now; ++i) at_.push_back(i), where_.push_back(i);
        touched_.clear();
        int size = before;
        for (const Op& o : ops) {
            if (!o.gone) {
                put(size++, o.place);
            } else {
                const int p = where_[size_t(o.place)];
                put(p, at_[size_t(--size)]);
            }
        }
        // the places behind the array: whoever was given back
        int behind = size;
        for (const Op& o : ops)
            if (o.gone) put(behind++, o.place);
        std::sort(touched_.begin(), touched_.end());
        touched_.erase(std::unique(touched_.begin(), touched_.end()), touched_.end());
        kept_.clear();
        for (int p : touched_)
            if (p < now) kept_.push_back(reinterpret_cast<void*>(list[at_[size_t(p)]]));
        size_t k = 0;
        for (int p : touched_)
            if (p < now) {
                T entry = reinterpret_cast<T>(kept_[k++]);
                if (at_[size_t(p)] != p) list[p] = entry, moved(entry, p);
            }
        for (int p : touched_) at_[size_t(p)] = p;
        for (const Op& o : ops) where_[size_t(o.place)] = o.place;
        for (int p : touched_) where_[size_t(p)] = p;
        return true;
    }

private:
    // The list `id` is at place p now.
    void put(int p, int id)
    {
        touched_.push_back(p);
        at_[size_t(p)] = id, where_[size_t(id)] = p;
    }
    // Every new list noted once, nothing given back that isn't there.
    bool fits(int before, int now, const std::vector<Op>& ops)
    {
        int made = 0, gone = 0;
        for (const Op& o : ops) {
            if (o.place < 0 || o.place >= now || (!o.gone && o.place < before)) return false;
            (o.gone ? gone : made)++;
        }
        if (made != now - before || gone > now) return false;
        seen_.assign(size_t(now), 0);
        for (const Op& o : ops) {
            unsigned char& s = seen_[size_t(o.place)];
            const unsigned char bit = o.gone ? 2 : 1;
            if (s & bit) return false;
            s |= bit;
        }
        return true;
    }

    std::vector<int> at_, where_; // which list is at a place, and where a list is; between passes at_[i] = where_[i] = i
    std::vector<int> touched_;
    std::vector<void*> kept_;
    std::vector<unsigned char> seen_;
};

} // namespace manifold_order
