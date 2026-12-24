#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <vector>

namespace text_index {

struct Str { // the game's string
    const char* ptr;
    uint32_t size, cap;
};
struct Entry {
    Str key, text, translated; // text: English; translated: empty when there is none
};
static_assert(sizeof(Entry) == 0x30);
struct Table { // the game's ring of them: row i at data[(head + i) % cap]
    const Entry* data;
    uint32_t cap, head, count;
};
inline const Entry& row(const Table& t, uint32_t i) { return t.data[(uint64_t(t.head) + i) % t.cap]; }

// Where the table is, read from the start of the game's search: call <the texts>, then its count, head, capacity and rows.
struct Place {
    const uint8_t* texts = nullptr; // the function that hands out the object
    uint32_t table = 0;             // in it
};
inline Place read_search(const uint8_t* fn, size_t size)
{
    constexpr uint16_t W = 0x100;
    static const uint16_t code[] = {0xE8, W, W, W, W, 0x39, 0xA8, W, W, W, W, 0x76, W, 0xE8, W, W, W, W, 0x4C, 0x8B, 0xC0, 0x8B, 0x80, W, W, W, W,
                                    0x03, 0xC3, 0x33, 0xD2, 0x41, 0xF7, 0xB0, W, W, W, W, 0x48, 0x8D, 0x0C, 0x52, 0x48, 0xC1, 0xE1, 0x04, 0x49, 0x03, 0x88,
                                    W, W, W, W, 0x8B, 0x41, 0x08, 0x3B, 0x46, 0x08};
    constexpr size_t n = sizeof code / sizeof *code;
    const auto at = [](const uint8_t* p) {
        int32_t v;
        memcpy(&v, p, 4);
        return v;
    };
    for (size_t k = 0; k + n <= size; k++) {
        const uint8_t* p = fn + k;
        size_t i = 0;
        while (i < n && (code[i] == W || p[i] == code[i])) i++;
        if (i < n) continue;
        const uint8_t *a = p + 5 + at(p + 1), *b = p + 18 + at(p + 14);
        const int32_t count = at(p + 7), head = at(p + 23), cap = at(p + 34), rows = at(p + 49);
        if (a != b || rows <= 0 || rows > 0x100000 || cap != rows + 8 || head != rows + 12 || count != rows + 16) return {};
        return {a, uint32_t(rows)};
    }
    return {};
}

class Index {
public:
    // The first row with this key, as a search from the top finds it. Null: none, or not known now; the game's own search answers.
    const Entry* find(const Table& t, const char* key, uint32_t size)
    {
        if (!t.data || !t.count || t.count > t.cap || t.count > (1u << 20) || !key) return nullptr;
        if (!TryAcquireSRWLockShared(&lock_)) return nullptr; // never waits: the game's search is right, only slower
        const bool now = known(t);
        const Entry* e = now ? look(t, key, size) : nullptr;
        ReleaseSRWLockShared(&lock_);
        if (now) return e;
        if (!TryAcquireSRWLockExclusive(&lock_)) return nullptr;
        if (!known(t)) build(t);
        e = look(t, key, size);
        ReleaseSRWLockExclusive(&lock_);
        return e;
    }
    // The table is being filled anew.
    void forget() { InterlockedIncrement(&filled_); }
    uint32_t built() const { return built_; }

private:
    bool known(const Table& t) const
    {
        return !slots_.empty() && of_ == filled_ && t.data == table_.data && t.cap == table_.cap && t.head == table_.head && t.count == table_.count;
    }
    static uint32_t hash(const char* p, uint32_t n)
    {
        uint64_t h = 0xcbf29ce484222325;
        for (uint32_t i = 0; i < n; i++) h = (h ^ uint8_t(p[i])) * 0x100000001b3;
        return uint32_t(h ^ (h >> 32));
    }
    static bool same(const Str& s, const char* key, uint32_t size) { return s.size == size && !memcmp(s.ptr, key, size); }
    void build(const Table& t)
    {
        const LONG of = filled_;
        size_t n = 1024;
        while (n < size_t(t.count) * 2) n *= 2;
        slots_.assign(n, 0);
        for (uint32_t i = 0; i < t.count; i++) {
            const Str& k = row(t, i).key;
            if (!k.ptr) continue;
            size_t s = hash(k.ptr, k.size) & (n - 1);
            while (slots_[s] && !same(row(t, slots_[s] - 1).key, k.ptr, k.size)) s = (s + 1) & (n - 1);
            if (!slots_[s]) slots_[s] = i + 1; // a key that is there twice: the first one counts
        }
        table_ = t, of_ = of, built_++;
    }
    const Entry* look(const Table& t, const char* key, uint32_t size) const
    {
        const size_t n = slots_.size();
        for (size_t s = hash(key, size) & (n - 1); slots_[s]; s = (s + 1) & (n - 1))
            if (const Entry& e = row(t, slots_[s] - 1); e.key.ptr && same(e.key, key, size)) return &e;
        return nullptr;
    }
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<uint32_t> slots_; // row + 1, open addressing, never more than half full
    Table table_{};
    volatile LONG filled_ = 0; // how often it was filled anew
    LONG of_ = -1;
    uint32_t built_ = 0;
};

} // namespace text_index
