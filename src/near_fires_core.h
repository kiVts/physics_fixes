#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace near_fires {

constexpr uint32_t kRoom = 4096; // flames in one drawing
// The effects object's list of burning trees' emitters {data, capacity, first, count}, an emitter's list of flames in the same form, and what is read of both.
constexpr size_t kList = 0x11c0, kFlames = 0x18, kPlace = 0x38, kStrength = 0x50, kSize = 0x54;
constexpr size_t kFlameBytes = 0x38, kFlameLife = 0x24;

struct List {
    uint8_t* data;
    uint32_t capacity, first, count;
};

template <class T> T at(const uint8_t* p)
{
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

inline List list_at(const uint8_t* p) { return {at<uint8_t*>(p), at<uint32_t>(p + 8), at<uint32_t>(p + 12), at<uint32_t>(p + 16)}; }
inline bool sound(const List& l) { return l.count == 0 || (l.data && l.count <= l.capacity); }

// The flames of one emitter the game would draw with that much room left (its own conditions), counted up to `most`.
inline uint32_t flames(const uint8_t* emitter, uint32_t most)
{
    const List l = list_at(emitter + kFlames);
    if (!l.count || !sound(l) || !(at<float>(emitter + kSize) * at<float>(emitter + kStrength) > 0.0f)) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < l.count && n < most; ++i)
        n += at<uint32_t>(l.data + size_t((l.first + i) % l.capacity) * kFlameBytes + kFlameLife) != 0;
    return n;
}

struct Tree {
    double away; // from the camera, squared
    uint32_t place;
};

class Order {
public:
    // Puts the list in the order above when its flames don't all fit; false: nothing was touched. offset: what the drawing adds to a place in the world
    // (the camera's place with its sign turned).
    bool arrange(uint8_t* effects, const double* offset)
    {
        list_ = list_at(effects + kList);
        trees_ = left_out_ = 0, wanted_ = 0;
        if (list_.count < 2 || !sound(list_)) return false;
        // the common case first: as many entries as there is room for, alive or not
        uint64_t entries = 0;
        for (uint32_t i = 0; i < list_.count; ++i) entries += at<uint32_t>(entry(i) + kFlames + 16);
        if (entries <= kRoom) return false;
        uint32_t alive = 0;
        for (uint32_t i = 0; i < list_.count && alive <= kRoom; ++i) alive += flames(entry(i), kRoom + 1 - alive);
        if (alive <= kRoom) return false;

        was_.resize(list_.count);
        near_.clear();
        for (uint32_t i = 0; i < list_.count; ++i) {
            const uint8_t* e = was_[i] = entry(i);
            double d = 0;
            for (int k = 0; k < 3; ++k) {
                const double v = at<double>(e + kPlace + 8 * k) + offset[k];
                d += v * v;
            }
            near_.push_back({d == d ? d : 1e300, i}); // (a place that isn't a number: last)
        }
        std::sort(near_.begin(), near_.end(), [](const Tree& a, const Tree& b) { return a.away != b.away ? a.away < b.away : a.place < b.place; });
        first_.assign(list_.count, 0);
        uint32_t used = 0, next = list_.count;
        part_ = list_.count;
        for (const Tree& t : near_) {
            const uint32_t n = flames(was_[t.place], kRoom + 1);
            if (used + n > kRoom) {
                next = t.place;
                if (used < kRoom) part_ = next;
                break;
            }
            used += n, first_[t.place] = 1;
        }
        uint32_t to = 0;
        for (uint32_t i = 0; i < list_.count; ++i)
            if (first_[i]) put(to++, was_[i]);
        if (next < list_.count) put(to++, was_[next]);
        for (uint32_t i = 0; i < list_.count; ++i)
            if (!first_[i] && i != next) put(to++, was_[i]);
        return true;
    }

    // The game's own order back, after the drawing. False: the list isn't the one that was arranged any more (left alone).
    bool restore(uint8_t* effects)
    {
        const List now = list_at(effects + kList);
        if (now.data != list_.data || now.capacity != list_.capacity || now.first != list_.first || now.count != list_.count) return false;
        for (uint32_t i = 0; i < list_.count; ++i) put(i, was_[i]);
        return true;
    }

    // For the log, right after arrange(): trees with flames, all their flames, trees that get none and how far the nearest of them is.
    void count()
    {
        uint32_t used = 0;
        nearest_out_ = 0;
        for (uint32_t i = 0; i < list_.count; ++i) {
            const uint32_t n = flames(entry(i), ~0u);
            if (!n) continue;
            ++trees_, wanted_ += n;
            if (used >= kRoom) ++left_out_;
            used += n;
        }
        for (const Tree& t : near_)
            if (!first_[t.place] && t.place != part_ && flames(was_[t.place], 1)) {
                nearest_out_ = t.away;
                break;
            }
    }
    uint32_t trees() const { return trees_; }
    uint32_t left_out() const { return left_out_; }
    uint64_t wanted() const { return wanted_; }
    double nearest_out() const { return nearest_out_; } // squared

private:
    uint8_t* slot(uint32_t i) const { return list_.data + size_t((list_.first + i) % list_.capacity) * 8; }
    uint8_t* entry(uint32_t i) const { return at<uint8_t*>(slot(i)); }
    void put(uint32_t i, uint8_t* e) { std::memcpy(slot(i), &e, 8); }

    List list_{};
    std::vector<uint8_t*> was_;
    std::vector<Tree> near_;
    std::vector<uint8_t> first_;
    uint32_t trees_ = 0, left_out_ = 0, part_ = 0; // part_: the tree that gets only some of its flames
    uint64_t wanted_ = 0;
    double nearest_out_ = 0;
};

// The drawing's own code, as patterns: the list's place and an emitter's fields; the room, the flames' form and life; and, in the code that feeds an
// emitter, its place in the world. All must be there, each in one place of the game only.
constexpr uint8_t kCodeStart[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x18, 0x48, 0x89, 0x78, 0x20, 0x55, 0x41, 0x54,
                                  0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x68, 0x98, 0x48, 0x81, 0xEC, 0x40, 0x01, 0x00, 0x00};
inline bool starts_as_expected(const uint8_t* p) { return std::memcmp(p, kCodeStart, sizeof kCodeStart) == 0; }
constexpr const char* kCodeEntry = "48 89 54 24 50 4C 8B E9 48 8B B5 A0 00 00 00 45 33 FF 44 89 7E 38 44 39 B9 D0 11 00 00 0F 84";
constexpr const char* kCodeList = "41 8B 85 CC 11 00 00 03 C1 33 D2 41 F7 B5 C8 11 00 00 49 8B 85 C0 11 00 00 48 8B 3C D0 83 7F 28 00 0F 84 ?? ?? ?? ?? "
                                  "F3 44 0F 10 47 54 F3 44 0F 59 47 50 45 0F 2F C2 0F 86";
constexpr const char* kCodeFlames = "44 39 7F 28 0F 86 ?? ?? ?? ?? 44 8B 46 38 41 81 F8 00 10 00 00 0F 83 ?? ?? ?? ?? 8B 47 24 41 03 C1 33 D2 F7 77 20 8B C2 "
                                    "48 6B C8 38 48 8B 47 18 8B 54 01 24 85 D2 0F 84";
constexpr const char* kCodePlace = "48 89 41 38 4D 8B F8 48 8B 42 08 4C 8B F2 48 89 41 40 48 8B 42 10 48 89 41 48 F3 0F 11 49 50 F3 0F 59 0D ?? ?? ?? ?? "
                                   "F3 0F 11 59 54";

} // namespace near_fires
