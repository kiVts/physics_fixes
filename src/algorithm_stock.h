#pragma once
// A thread's own blocks for Bullet's collision algorithms during the parallel collision pass.
//
// For every triangle a vehicle part comes near, Bullet takes a block from the dispatcher's pool, makes the algorithm for the
// two in it, runs it and gives the block back. The pool is one list for all threads, behind a lock: with 6 threads they spent
// 0.8 ms of a tick at it, with 12 threads 4.1 ms. A thread now keeps the block it gives back and takes it for the next
// triangle. What it kept goes back to the pool at the end of the pass.
//
// Nothing is assumed about the pool: every block comes from the game's own function and goes back through it, and a block is
// only used again for the size it was taken for. Only blocks this thread took in this pass are kept.
#include <cstddef>

namespace algorithm_stock {

class Stock {
public:
    static constexpr int kKeep = 8, kOut = 32;
    // A kept block of this size, or null.
    void* take(int size)
    {
        for (int i = kept_ - 1; i >= 0; --i)
            if (keep_[i].size == size) {
                const Block b = keep_[i];
                keep_[i] = keep_[--kept_];
                taken(b.at, size);
                return b.at;
            }
        return nullptr;
    }
    // A block the game's function gave this thread. Too many at once: the oldest is forgotten, it goes back the game's way.
    void taken(void* at, int size)
    {
        if (!at) return;
        if (out_n_ == kOut) {
            for (int i = 1; i < kOut; ++i) out_[i - 1] = out_[i];
            --out_n_;
        }
        out_[out_n_++] = {at, size};
    }
    // The thread gives a block back. True: kept here, the game's function must not get it now.
    bool give(void* at)
    {
        for (int i = out_n_ - 1; i >= 0; --i)
            if (out_[i].at == at) {
                const Block b = out_[i];
                for (int k = i + 1; k < out_n_; ++k) out_[k - 1] = out_[k];
                --out_n_;
                if (kept_ == kKeep) return false;
                keep_[kept_++] = b;
                return true;
            }
        return false;
    }
    int kept() const { return kept_; }
    // The end of the pass: back(at) gives each kept block back. Blocks still in use belong to algorithms that stay.
    template <class Back> void end(Back&& back)
    {
        while (kept_) back(keep_[--kept_].at);
        out_n_ = 0;
    }

private:
    struct Block {
        void* at;
        int size;
    };
    Block keep_[kKeep]{}, out_[kOut]{};
    int kept_ = 0, out_n_ = 0;
};

} // namespace algorithm_stock
