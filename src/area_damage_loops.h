#pragma once

#include "area_damage.h"

#include <intrin.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace area_damage {

struct Voxels { // one kind of leaf: a bit per voxel of the cube around the hit, and what the octree holds there
    uint32_t bits[32][32];           // [x + 16][y + 16], bit z + 16
    const uint8_t* leaf[32][32][32]; // where the bit is set
};

struct PartHit {
    const uint8_t* part;
    int32_t distance; // squared, voxels
};
struct HitBlock {
    const uint8_t* leaf;
    int32_t dx, dy, dz; // from the block to the entry's voxel
};
struct HitEntry {
    int32_t id; // the compartment, -1 the outside
    std::vector<HitBlock> blocks;
};

// The voxels closer than n to the middle of the cube, row by row.
struct Sphere {
    uint32_t row[32][32];
    explicit Sphere(int n)
    {
        for (int x = -16; x < 16; x++)
            for (int y = -16; y < 16; y++) {
                uint32_t r = 0;
                for (int z = -16; z < 16; z++)
                    if (x >= -n && x < n && y >= -n && y < n && z >= -n && z < n && x * x + y * y + z * z < n * n) r |= 1u << (z + 16);
                row[x + 16][y + 16] = r;
            }
    }
};
inline const Sphere& sphere(int n) // 1 .. 16
{
    static const std::vector<Sphere> all = [] {
        std::vector<Sphere> v;
        for (int i = 0; i <= 16; i++) v.emplace_back(i);
        return v;
    }();
    return all[size_t(n)];
}

// Which of the keys seen so far this is.
class Numbers {
public:
    void begin()
    {
        if (slots_.empty()) slots_.assign(1024, {});
        if (++gen_ == 0) {
            for (Slot& s : slots_) s.gen = 0;
            gen_ = 1;
        }
        used_ = 0;
    }
    // The number of a (key, second) seen before, or -1: then it gets this one.
    int32_t find_or_add(const void* key, uint32_t second, int32_t number)
    {
        Slot* s = probe(uint64_t(reinterpret_cast<uintptr_t>(key)), second);
        if (s->gen == gen_) return s->number;
        *s = {uint64_t(reinterpret_cast<uintptr_t>(key)), second, gen_, number};
        if (++used_ * 2 > slots_.size()) grow();
        return -1;
    }

private:
    struct Slot {
        uint64_t key = 0;
        uint32_t second = 0, gen = 0;
        int32_t number = 0;
    };
    std::vector<Slot> slots_;
    uint32_t gen_ = 0;
    size_t used_ = 0;
    Slot* probe(uint64_t key, uint32_t second)
    {
        uint64_t h = (key ^ uint64_t(second) << 40) * 0x9e3779b97f4a7c15ull;
        const size_t mask = slots_.size() - 1;
        for (size_t i = size_t(h >> 32) & mask;; i = (i + 1) & mask)
            if (slots_[i].gen != gen_ || (slots_[i].key == key && slots_[i].second == second)) return &slots_[i];
    }
    void grow()
    {
        std::vector<Slot> old(slots_.size() * 2);
        old.swap(slots_);
        for (const Slot& s : old)
            if (s.gen == gen_) *probe(s.key, s.second) = s;
    }
};

class Around {
public:
    std::vector<PartHit> parts;   // loop 1
    int32_t low[3], high[3];      // the box around the voxels with a part (when there is one)
    std::vector<HitEntry> entries;   // loop 2; only the first `count` of them
    size_t count = 0;

    // Can the voxels closer than n to this one be worked out here? The octrees hold -256 .. 255 on each axis; the game's lookup takes
    // one outside of that for the nearest inside.
    static bool covers(const int32_t* middle, int n)
    {
        if (n < 1 || n > 16) return false;
        for (int a = 0; a < 3; a++)
            if (middle[a] < -256 + n || middle[a] > 256 - n) return false;
        return true;
    }

    // Loop 1: parts and compartments: the octrees (a slot for each of the eight 256-cubes around 0,0,0).
    void look(const uint8_t* parts_at, const uint8_t* compartments_at, const int32_t* middle, int n)
    {
        n_ = n, round_ = &sphere(n);
        for (int a = 0; a < 3; a++) at_[a] = middle[a];
        fill(part_, parts_at);
        fill(inside_, compartments_at);
        list_parts();
    }
    // Loop 2, once the parts have their damage. The layout of a leaf: part, part + damage (not 0: damaged), part + definition ->
    // definition + type (0: a plain block).
    void breach(uint32_t damage_at, uint32_t definition_at, uint32_t type_at)
    {
        std::memset(open_, 0, sizeof open_);
        for (int x = 16 - n_; x < 16 + n_; x++)
            for (int y = 16 - n_; y < 16 + n_; y++) {
                uint32_t open = 0;
                for (uint32_t b = part_.bits[x][y]; b; b &= b - 1) {
                    const int z = low_bit(b);
                    const uint8_t* part = read<const uint8_t*>(part_.leaf[x][y][z]);
                    if (part != last_part_) {
                        last_part_ = part;
                        last_open_ = read<uint32_t>(part + damage_at) != 0 && read<uint32_t>(read<const uint8_t*>(part + definition_at) + type_at) == 0;
                    }
                    open |= uint32_t(last_open_) << z;
                }
                open_[x + 1][y + 1] = open;
            }
        last_part_ = nullptr;
        count = 0;
        numbers_.begin();
        last_id_ = -2, last_leaf_ = nullptr;
        for (int x = 16 - n_; x < 16 + n_; x++)
            for (int y = 16 - n_; y < 16 + n_; y++) {
                const uint32_t in = inside_.bits[x][y], all = round_->row[x][y] & (in | ~part_.bits[x][y]);
                const uint32_t* o = &open_[x + 1][y + 1];
                const uint32_t near_ = o[34] | o[1] | o[0] >> 1 | o[-34] | o[-1] | o[0] << 1;
                for (uint32_t b = all; b; b &= b - 1) {
                    const int z = low_bit(b);
                    const uint8_t* leaf = in >> z & 1 ? inside_.leaf[x][y][z] : nullptr;
                    if (leaf != last_leaf_ || last_id_ == -2) last_leaf_ = leaf, enter(leaf ? read<int32_t>(leaf) : -1);
                    if (near_ >> z & 1) neighbours(x, y, z);
                }
            }
    }

private:
    int n_ = 0;
    int32_t at_[3] = {};
    const Sphere* round_ = nullptr;
    Voxels part_, inside_;
    uint32_t open_[34][34] = {}; // the damaged plain blocks, with an empty row all around
    Numbers numbers_;
    const uint8_t *last_part_ = nullptr, *last_leaf_ = nullptr;
    bool last_open_ = false;
    int32_t last_id_ = -2;
    uint32_t entry_ = 0;

    template <class T> static T read(const uint8_t* p)
    {
        T v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    static int low_bit(uint32_t b)
    {
        unsigned long i;
        _BitScanForward(&i, b);
        return int(i);
    }

    // A node of the octree that is there, `S` voxels wide, its low corner at x, y, z of the cube.
    template <int S> void walk(Voxels& v, const uint8_t* node, int x, int y, int z) const
    {
        constexpr int half = S / 2;
        const int from = 16 - n_, to = 16 + n_;
        for (int k = 0; k < 8; k++) {
            const int cx = x + (k & 1 ? half : 0), cy = y + (k & 2 ? half : 0), cz = z + (k & 4 ? half : 0);
            if (cx >= to || cy >= to || cz >= to || cx + half <= from || cy + half <= from || cz + half <= from) continue;
            const uint8_t* child = read<const uint8_t*>(node + 8 * k);
            if (!child) continue;
            if constexpr (half == 1) {
                if (!(round_->row[cx][cy] >> cz & 1)) continue;
                const uint8_t* leaf = read<const uint8_t*>(child);
                if (leaf) v.bits[cx][cy] |= 1u << cz, v.leaf[cx][cy][cz] = leaf;
            } else {
                walk<half>(v, child, cx, cy, cz);
            }
        }
    }
    void fill(Voxels& v, const uint8_t* slots) const
    {
        std::memset(v.bits, 0, sizeof v.bits);
        for (int k = 0; k < 8; k++) {
            int o[3];
            bool apart = false;
            for (int a = 0; a < 3; a++) {
                o[a] = (k >> a & 1 ? 0 : -256) - at_[a] + 16;
                apart |= o[a] >= 16 + n_ || o[a] + 256 <= 16 - n_;
            }
            const uint8_t* node = apart ? nullptr : read<const uint8_t*>(slots + 8 * k);
            if (node) walk<256>(v, node, o[0], o[1], o[2]);
        }
    }
    void list_parts()
    {
        parts.clear();
        numbers_.begin();
        const uint8_t* last = nullptr;
        size_t number = 0;
        int lo[3] = {99, 99, 99}, hi[3] = {-99, -99, -99};
        for (int x = 16 - n_; x < 16 + n_; x++)
            for (int y = 16 - n_; y < 16 + n_; y++) {
                const uint32_t row = part_.bits[x][y];
                if (!row) continue;
                unsigned long top;
                _BitScanReverse(&top, row);
                const int from = low_bit(row);
                lo[0] = lo[0] < x ? lo[0] : x, hi[0] = x;
                lo[1] = lo[1] < y ? lo[1] : y, hi[1] = hi[1] > y ? hi[1] : y;
                lo[2] = lo[2] < from ? lo[2] : from, hi[2] = hi[2] > int(top) ? hi[2] : int(top);
                const int32_t flat = (x - 16) * (x - 16) + (y - 16) * (y - 16);
                for (uint32_t b = row; b; b &= b - 1) {
                    const int z = low_bit(b);
                    const uint8_t* part = read<const uint8_t*>(part_.leaf[x][y][z]);
                    const int32_t distance = flat + (z - 16) * (z - 16);
                    if (part != last || parts.empty()) {
                        last = part;
                        const int32_t known = numbers_.find_or_add(part, 0, int32_t(parts.size()));
                        if (known < 0) {
                            number = parts.size();
                            parts.push_back({part, distance});
                            continue;
                        }
                        number = size_t(known);
                    }
                    if (distance < parts[number].distance) parts[number].distance = distance;
                }
            }
        for (int a = 0; a < 3; a++) low[a] = lo[a] - 16 + at_[a], high[a] = hi[a] - 16 + at_[a];
    }

    void enter(int32_t id) // the entry for this compartment, made when there is none
    {
        if (id == last_id_) return;
        last_id_ = id;
        for (entry_ = 0; entry_ < count; entry_++)
            if (entries[entry_].id == id) return;
        if (entries.size() == count) entries.emplace_back();
        entries[count].id = id, entries[count].blocks.clear();
        count++;
    }
    void neighbours(int x, int y, int z)
    {
        static constexpr int way[6][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {-1, 0, 0}, {0, -1, 0}, {0, 0, -1}}; // the game's order
        for (const auto& w : way) {
            const int nx = x + w[0], ny = y + w[1], nz = z + w[2];
            if (nz < 0 || nz > 31 || !(open_[nx + 1][ny + 1] >> nz & 1)) continue;
            const uint8_t* leaf = part_.leaf[nx][ny][nz];
            if (numbers_.find_or_add(leaf, entry_, 0) < 0) entries[entry_].blocks.push_back({leaf, -w[0], -w[1], -w[2]});
        }
    }
};

// What the loops need of the game.
struct LoopGame {
    using Grow = void(__fastcall*)(Ring* list, uint32_t cap);
    Loops at;
    const uint8_t*(__fastcall* entry)(const Ring* group, int32_t id) = nullptr; // a group's entry for a compartment, made if it has none
    Grow grow_parts = nullptr, grow_blocks = nullptr;
};

// The function's calls on one thread, from the beginning of their first loop to the end of the second.
class LoopRun {
public:
    // Loop 1 begins: true when it is done here. on = false: the game's loops; check: the game's loops, compared with ours in over().
    bool one(const LoopGame& g, uint8_t* frame, uint8_t* sp, bool on, bool check)
    {
        while (depth_ && open_[depth_ - 1]->frame <= frame) depth_--; // calls that never came to their end
        if (depth_ == open_.size()) open_.push_back(std::make_unique<Open>());
        Open& o = *open_[depth_++]; // (a call inside a call: a part's damage could set one off)
        o.frame = frame, o.ours = o.check = false, o.same = true;
        if (!on) return false;
        const int32_t n = slot<int32_t>(sp, Loops::kSize);
        int32_t middle[3];
        for (int a = 0; a < 3; a++) middle[a] = slot<int32_t>(frame, g.at.middle[a]);
        Ring* list = &slot<Ring>(frame, g.at.list);
        if (!Around::covers(middle, n) || list->count || list->cap) return false;
        const uint8_t* body = slot<const uint8_t*>(frame, g.at.body);
        o.around.look(body + g.at.parts_at, body + g.at.inside_at, middle, n);
        o.ours = true, o.check = check;
        if (check) return false;
        room_for(list, g.grow_parts, o.around.parts.size());
        for (const PartHit& p : o.around.parts) {
            uint8_t* e = one_more(list, 16);
            std::memcpy(e, &p.part, 8), std::memcpy(e + 8, &p.distance, 4);
        }
        if (!o.around.parts.empty()) {
            uint8_t* group = slot<uint8_t*>(frame, g.at.group);
            std::memcpy(group + 0x24, o.around.low, 12), std::memcpy(group + 0x30, o.around.high, 12);
        }
        return true;
    }
    // Loop 2 begins: true when it is done here.
    bool two(const LoopGame& g, uint8_t* frame)
    {
        Open* o = open(frame);
        if (!o || !o->ours) return false;
        o->around.breach(g.at.damage, g.at.definition, g.at.type);
        uint8_t* group = slot<uint8_t*>(frame, g.at.group);
        if (o->check) { // the game did loop 1: the same list and box?
            const Ring& list = slot<Ring>(frame, g.at.list);
            const std::vector<PartHit>& parts = o->around.parts;
            o->same = list.count == parts.size();
            for (uint32_t i = 0; o->same && i < list.count; i++) {
                const uint8_t* e = list.data + size_t((list.first + i) % list.cap) * 16;
                o->same = load<const uint8_t*>(e) == parts[i].part && load<int32_t>(e + 8) == parts[i].distance;
            }
            if (o->same && list.count) o->same = !std::memcmp(group + 0x24, o->around.low, 12) && !std::memcmp(group + 0x30, o->around.high, 12);
            return false;
        }
        for (size_t i = 0; i < o->around.count; i++) {
            const HitEntry& e = o->around.entries[i];
            Ring* made = const_cast<Ring*>(reinterpret_cast<const Ring*>(g.entry(reinterpret_cast<const Ring*>(group), e.id)));
            room_for(made, g.grow_blocks, e.blocks.size());
            for (const HitBlock& b : e.blocks) {
                uint8_t* p = one_more(made, 0x18);
                std::memcpy(p, &b.leaf, 8), std::memcpy(p + 8, &b.dx, 4), std::memcpy(p + 0xc, &b.dy, 4), std::memcpy(p + 0x10, &b.dz, 4);
            }
        }
        return true;
    }
    // Loop 2 is over (the game's or ours). false: a check found a difference.
    bool over(const LoopGame& g, uint8_t* frame, bool* checked)
    {
        Open* p = open(frame);
        if (!p) return true;
        depth_--;
        const Open& o = *p;
        if (!o.check) return true;
        *checked = true;
        const Ring& made = *reinterpret_cast<const Ring*>(slot<const uint8_t*>(frame, g.at.group));
        bool same = o.same && made.count == o.around.count;
        for (uint32_t i = 0; same && i < made.count; i++) {
            const uint8_t* entry = load<const uint8_t*>(made.data + size_t((made.first + i) % made.cap) * 8);
            const Ring& blocks = *reinterpret_cast<const Ring*>(entry);
            const HitEntry& e = o.around.entries[i];
            same = load<int32_t>(entry + kEntryId) == e.id && blocks.count == e.blocks.size();
            for (uint32_t k = 0; same && k < blocks.count; k++) {
                const uint8_t* b = blocks.data + size_t((blocks.first + k) % blocks.cap) * 0x18;
                same = load<const uint8_t*>(b) == e.blocks[k].leaf && !std::memcmp(b + 8, &e.blocks[k].dx, 12);
            }
        }
        return same;
    }

private:
    struct Open {
        Around around;
        uint8_t* frame = nullptr;
        bool ours = false, check = false, same = true;
    };
    std::vector<std::unique_ptr<Open>> open_; // the first depth_ of them are under way
    size_t depth_ = 0;

    template <class T> static T& slot(uint8_t* frame, int32_t at) { return *reinterpret_cast<T*>(frame + at); }
    Open* open(uint8_t* frame)
    {
        while (depth_ && open_[depth_ - 1]->frame < frame) depth_--;
        return depth_ && open_[depth_ - 1]->frame == frame ? open_[depth_ - 1].get() : nullptr;
    }
    // Room for so many more elements, in one step: the capacity the game's code comes to, doubling it (from 32 on) whenever the list is full.
    static void room_for(Ring* r, LoopGame::Grow grow, size_t more)
    {
        uint32_t cap = r->cap;
        while (cap < r->count + more) cap = cap * 2 < 0x20 ? 0x20 : cap * 2;
        if (cap != r->cap) grow(r, cap);
    }
    // The place for one more element at a list's end.
    static uint8_t* one_more(Ring* r, size_t stride)
    {
        r->count++;
        return const_cast<uint8_t*>(r->data) + size_t((r->first - 1 + r->count) % r->cap) * stride;
    }
};

} // namespace area_damage
