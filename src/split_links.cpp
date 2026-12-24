#include "game.h"
#include "hooks.h"
#include "log.h"
#include "patch_stub.h"
#include "resolve.h"
#include "sdk.h"
#include "standalone_fast_spawn.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace split_links {

constexpr uint32_t kNone = 0xffffffffu;
constexpr size_t kLink = 0x30;

using Lookup = uintptr_t(__fastcall*)(const void* body, const int32_t* voxel);
using Grow = void(__fastcall*)(void* ring, uint32_t capacity);
using Erase = void(__fastcall*)(void* ring, uint32_t index);

struct Game {
    Lookup lookup = nullptr; // the octree lookup the loop calls
    Grow grow = nullptr;
    Erase erase = nullptr;
    uint32_t root = 0;       // the body's octree root slots (body + 0x3b0 on every build so far)
};
Game g_game;
int g_mode = 1;
LARGE_INTEGER g_freq{};

struct Ring {
    uint8_t* at;
    uint8_t* data() const { return *reinterpret_cast<uint8_t* const*>(at); }
    uint32_t cap() const { return *reinterpret_cast<const uint32_t*>(at + 8); }
    uint32_t head() const { return *reinterpret_cast<const uint32_t*>(at + 0xc); }
    uint32_t count() const { return *reinterpret_cast<const uint32_t*>(at + 0x10); }
    void set_count(uint32_t n) const { *reinterpret_cast<uint32_t*>(at + 0x10) = n; }
    uint8_t* slot(uint32_t i, size_t size) const { return data() + size_t(uint32_t(head() + i) % cap()) * size; }
};

uint32_t axis(int32_t c) { return uint32_t(std::clamp(c, -256, 255) + 256); }
uint32_t voxel_key(const int32_t* v) { return axis(v[0]) | axis(v[1]) << 9 | axis(v[2]) << 18; }
// The node at depth d (0 = root slot, 8 = leaf) on the way to (x, y, z) holds bits 8..8-d of each coordinate.
uint32_t prefix_key(uint32_t depth, uint32_t px, uint32_t py, uint32_t pz) { return px | py << 9 | pz << 18 | depth << 27; }

// Open addressing, uint32 key -> uint32 value (key + 1 stored, 0 = empty).
struct FlatMap {
    std::vector<uint32_t> keys, values;
    uint32_t mask = 0;
    void reset(size_t n)
    {
        uint32_t cap = 16;
        while (cap < n * 2) cap <<= 1;
        keys.assign(cap, 0);
        values.assign(cap, kNone);
        mask = cap - 1;
    }
    uint32_t* find(uint32_t k)
    {
        for (uint32_t i = (k * 0x9E3779B1u) & mask;; i = (i + 1) & mask) {
            if (!keys[i]) return nullptr;
            if (keys[i] == k + 1) return &values[i];
        }
    }
    uint32_t* insert(uint32_t k)
    {
        for (uint32_t i = (k * 0x9E3779B1u) & mask;; i = (i + 1) & mask) {
            if (keys[i] == k + 1) return &values[i];
            if (!keys[i]) {
                keys[i] = k + 1;
                return &values[i];
            }
        }
    }
};

// ---- Per spawn ----
struct Plan {
    uint64_t split = 0;      // t_split when made
    bool native = true;      // the game's loop runs for the rest of this spawn
    bool reordered = false;  // the owner's link ring is in plan order
    bool logged = false;
    uint8_t* owner = nullptr;
    uint32_t bodies = 0, groups = 0, links = 0, ropes = 0;
    std::vector<const void*> order;    // bodies in the order the game processes them
    std::vector<uint32_t> block;       // links each processes
    std::vector<uint8_t> entries;      // the owner's links as laid out (plan order), kLink each
    std::vector<uint32_t> original;    // their original ring index
    uint32_t keep = 0;                 // links that stay (the layout's first `keep`)
    uint32_t left = 0;                 // links the owner should hold now
    size_t next = 0;                   // the next body to process (index into order)
    uint64_t moved = 0;
    uint32_t nodes = 0;                // tree nodes the map visited
    double plan_ms = 0, move_ms = 0;
    const char* fallback = nullptr;    // why the game's loop took over
    // verify mode
    bool pending = false;
    uint8_t* expect_vehicle = nullptr;
    uint32_t expect_before = 0, expect_src = 0;
    std::vector<uint32_t> expect;      // original indices of the links the body should move
    std::vector<uint8_t> snapshot;     // the links at the start, original order
    uint32_t checked = 0, differed = 0, owner_differed = 0;
};
thread_local uint64_t t_split = 0;
thread_local Plan t_plan;

double ms_since(LONGLONG start)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart - start) * 1000.0 / double(g_freq.QuadPart);
}
LONGLONG ticks()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

void finish(Plan& s)
{
    if (s.logged || !s.owner) return;
    s.logged = true;
    // Spawns without links or with one body are the game's loop by design: never logged (a line per small spawn).
    const bool expected = !s.fallback || !strcmp(s.fallback, "no links") || !strcmp(s.fallback, "one body");
    if (s.bodies < 8 && s.links < 64 && expected && !s.differed && !s.owner_differed) return;
    if (expected && s.fallback) return;
    if (g_mode == 2) {
        swlog("spawn split (verify): %u bodies in %u groups, %u links (%u rope links): %u bodies' links compared with the "
              "game's loop, %u differed; owners from the map vs the game's lookup: %u differed%s%s; map %.1f ms",
              s.bodies, s.groups, s.links, s.ropes, s.checked, s.differed, s.owner_differed,
              s.fallback ? "; stopped: " : "", s.fallback ? s.fallback : "", s.plan_ms);
        return;
    }
    if (s.fallback && !s.moved && s.next == 0) {
        swlog("spawn split: %u bodies in %u groups, %u links: the game's own loop ran (%s)", s.bodies, s.groups, s.links,
              s.fallback);
        return;
    }
    swlog("spawn split: %u bodies in %u groups, %u links (%u rope links): %llu moved to their vehicles, %u stay; %.1f ms "
          "(map %.1f ms, %u tree nodes)%s%s",
          s.bodies, s.groups, s.links, s.ropes, static_cast<unsigned long long>(s.moved), s.keep, s.plan_ms + s.move_ms,
          s.plan_ms, s.nodes, s.fallback ? "; the game's own loop took over: " : "", s.fallback ? s.fallback : "");
}

// The owner's links back in their original order (from the plan layout), so the game's loop can take over.
void restore(Plan& s)
{
    if (!s.reordered) return;
    s.reordered = false;
    Ring src{s.owner + 0x50};
    if (src.count() != s.left || !src.data() || !src.cap()) return;
    std::vector<uint32_t> pos(s.left);
    for (uint32_t i = 0; i < s.left; ++i) {
        if (memcmp(src.slot(i, kLink), &s.entries[size_t(i) * kLink], kLink) != 0) return; // not as we left it: leave it
        pos[i] = i;
    }
    std::stable_sort(pos.begin(), pos.end(), [&](uint32_t a, uint32_t b) { return s.original[a] < s.original[b]; });
    for (uint32_t i = 0; i < s.left; ++i) memcpy(src.slot(i, kLink), &s.entries[size_t(pos[i]) * kLink], kLink);
}

void fall_back(Plan& s, const char* why)
{
    if (s.native) return;
    restore(s);
    s.native = true;
    s.fallback = why;
}

// Walks one body's octree down the branches that hold a link end; assigns the body to the ends it holds that have no
// holder yet.
struct MapWalk {
    FlatMap* owners;
    FlatMap* prefixes;
    uint32_t body;
    uint32_t* unassigned;
    uint32_t* nodes;
    void walk(const uintptr_t* slots, uint32_t depth, uint32_t px, uint32_t py, uint32_t pz)
    {
        for (uint32_t k = 0; k < 8 && *unassigned; ++k) {
            const auto* child = reinterpret_cast<const uintptr_t*>(slots[k]);
            if (!child) continue;
            const uint32_t cx = px << 1 | (k & 1), cy = py << 1 | (k >> 1 & 1), cz = pz << 1 | (k >> 2 & 1);
            ++*nodes;
            if (depth == 8) {
                if (!child[0]) continue;
                uint32_t* holder = owners->find(cx | cy << 9 | cz << 18);
                if (holder && *holder == kNone) {
                    *holder = body;
                    --*unassigned;
                }
            } else if (prefixes->find(prefix_key(depth, cx, cy, cz))) {
                walk(child, depth + 1, cx, cy, cz);
            }
        }
    }
};

// The first entry of a spawn: the plan. false = the game's loop runs for this spawn (s.fallback says why).
bool make_plan(Plan& s, uint8_t* owner, uint32_t p)
{
    const LONGLONG start = ticks();
    s.owner = owner;
    Ring bodies{owner}, groups{owner + 0x18}, src{owner + 0x50};
    s.bodies = bodies.count();
    s.groups = *reinterpret_cast<const uint32_t*>(owner + 0x48);
    s.links = src.count();
    if (!s.links) {
        s.fallback = "no links";
        return false;
    }
    if (s.bodies < 2) {
        s.fallback = "one body";
        return false;
    }
    if (groups.count() != s.bodies || !bodies.cap() || !groups.cap() || !src.cap() || p >= s.bodies) {
        s.fallback = "rings not as expected";
        return false;
    }
    std::vector<const void*> body(s.bodies);
    std::vector<uint32_t> group(s.bodies);
    for (uint32_t i = 0; i < s.bodies; ++i) {
        body[i] = *reinterpret_cast<const void* const*>(bodies.slot(i, 8));
        group[i] = *reinterpret_cast<const uint32_t*>(groups.slot(i, 4));
        if (!body[i]) {
            s.fallback = "a null body";
            return false;
        }
    }
    // The game processes groups from 0 up, each group's bodies in ring order. This is the spawn's first body, so no
    // body has a lower group and none of its group comes before it.
    const uint32_t g0 = group[p];
    if (g0 >= s.groups) {
        s.fallback = "first body's group out of range";
        return false;
    }
    for (uint32_t i = 0; i < s.bodies; ++i) {
        if (group[i] < g0 || (group[i] == g0 && i < p)) {
            s.fallback = "not the spawn's first body";
            return false;
        }
    }
    std::vector<uint32_t> by_group;
    for (uint32_t i = 0; i < s.bodies; ++i)
        if (group[i] < s.groups) by_group.push_back(i);
    std::stable_sort(by_group.begin(), by_group.end(), [&](uint32_t a, uint32_t b) { return group[a] < group[b]; });
    std::vector<uint32_t> rank(s.bodies, kNone);
    s.order.clear();
    for (uint32_t i : by_group) {
        rank[i] = uint32_t(s.order.size());
        s.order.push_back(body[i]);
    }

    // The links and their first ends.
    s.snapshot.resize(size_t(s.links) * kLink);
    for (uint32_t i = 0; i < s.links; ++i) {
        const uint8_t* e = src.slot(i, kLink);
        memcpy(&s.snapshot[size_t(i) * kLink], e, kLink);
        if (*reinterpret_cast<const uint32_t*>(e + 0x28) == 8) s.ropes++;
    }
    auto end_of = [&](uint32_t i) { return reinterpret_cast<const int32_t*>(&s.snapshot[size_t(i) * kLink]); };
    FlatMap owners, prefixes;
    owners.reset(s.links);
    prefixes.reset(size_t(s.links) * 8);
    uint32_t unassigned = 0;
    for (uint32_t i = 0; i < s.links; ++i) {
        owners.insert(voxel_key(end_of(i))); // holder kNone until a body is found
        const uint32_t x = axis(end_of(i)[0]), y = axis(end_of(i)[1]), z = axis(end_of(i)[2]);
        for (uint32_t d = 0; d < 8; ++d) *prefixes.insert(prefix_key(d, x >> (8 - d), y >> (8 - d), z >> (8 - d))) = 1;
    }
    for (uint32_t k = 0; k <= owners.mask; ++k) unassigned += owners.keys[k] != 0;
    s.nodes = 0;
    for (uint32_t i = 0; i < s.bodies && unassigned; ++i) {
        MapWalk w{&owners, &prefixes, i, &unassigned, &s.nodes};
        w.walk(reinterpret_cast<const uintptr_t*>(static_cast<const uint8_t*>(body[i]) + g_game.root), 0, 0, 0, 0);
    }
    std::vector<uint32_t> holder(s.links);
    for (uint32_t i = 0; i < s.links; ++i) holder[i] = *owners.find(voxel_key(end_of(i)));

    // Confirm with the game's lookup: the holder has the end; an end with no holder is in no body.
    for (uint32_t i = 0; i < s.links; ++i) {
        if (holder[i] != kNone) {
            if (!g_game.lookup(body[holder[i]], end_of(i))) {
                s.fallback = "the map found an end the game's lookup doesn't";
                return false;
            }
        } else {
            for (uint32_t b = 0; b < s.bodies; ++b) {
                if (g_game.lookup(body[b], end_of(i))) {
                    s.fallback = "the game's lookup found an end the map missed";
                    return false;
                }
            }
        }
    }
    if (g_mode == 2) {
        // Verify: the first holder by the game's own lookups, body by body.
        for (uint32_t i = 0; i < s.links; ++i) {
            uint32_t first = kNone;
            for (uint32_t b = 0; b < s.bodies && first == kNone; ++b)
                if (g_game.lookup(body[b], end_of(i))) first = b;
            if (first != holder[i]) {
                if (s.owner_differed++ < 8)
                    swlog("spawn split (verify): link %u end (%d, %d, %d): map says body %d, the game's lookup body %d", i,
                          end_of(i)[0], end_of(i)[1], end_of(i)[2], int(holder[i]), int(first));
            }
        }
    }

    // Per link: the position in the processing order of the body it moves with (kNone = stays).
    std::vector<uint32_t> step(s.links);
    s.block.assign(s.order.size(), 0);
    s.keep = 0;
    for (uint32_t i = 0; i < s.links; ++i) {
        step[i] = holder[i] == kNone ? kNone : rank[holder[i]];
        if (step[i] == kNone)
            s.keep++;
        else
            s.block[step[i]]++;
    }
    s.left = s.links;
    s.next = 0;
    if (g_mode == 2) {
        // The game's loop runs on the ring as it is; expectations come from the plan.
        s.original.resize(s.links);
        for (uint32_t i = 0; i < s.links; ++i) s.original[i] = step[i]; // reused: the step of each original link
        s.plan_ms = ms_since(start);
        return true;
    }
    // Plan layout: links that stay (original order), then blocks from the last body processed to the first.
    std::vector<uint32_t> layout(s.links);
    for (uint32_t i = 0; i < s.links; ++i) layout[i] = i;
    std::stable_sort(layout.begin(), layout.end(), [&](uint32_t a, uint32_t b) {
        const uint64_t ka = step[a] == kNone ? ~0ull : uint64_t(step[a]);
        const uint64_t kb = step[b] == kNone ? ~0ull : uint64_t(step[b]);
        return ka > kb;
    });
    s.entries.resize(size_t(s.links) * kLink);
    s.original.resize(s.links);
    for (uint32_t i = 0; i < s.links; ++i) {
        memcpy(&s.entries[size_t(i) * kLink], &s.snapshot[size_t(layout[i]) * kLink], kLink);
        s.original[i] = layout[i];
    }
    for (uint32_t i = 0; i < s.links; ++i) memcpy(src.slot(i, kLink), &s.entries[size_t(i) * kLink], kLink);
    s.reordered = true;
    s.plan_ms = ms_since(start);
    return true;
}

bool entry(uint8_t* owner, uint8_t* vehicle, uint32_t p, const uint8_t* frame)
{
    Plan& s = t_plan;
    if (s.split != t_split || !t_split) {
        finish(s);
        s = Plan{};
        s.split = t_split;
        s.native = true;
        if (t_split) {
            try {
                s.native = !make_plan(s, owner, p);
            } catch (...) { // out of memory before the owner's ring was touched
                s.fallback = "out of memory";
                s.native = true;
            }
        }
    }
    if (s.native) return false;
    if (g_mode == 2 && s.pending) { // the last body had no links: the game skipped its loop and our check after it
        if (!s.expect.empty()) s.differed++;
        s.checked++;
        s.pending = false;
        s.next++;
    }
    Ring bodies{owner}, src{owner + 0x50};
    if (owner != s.owner) { // a plan for another owner: never touch that one (it may be gone)
        s.reordered = false;
        s.native = true;
        s.fallback = "another owner";
        return false;
    }
    if (s.next >= s.order.size()) {
        fall_back(s, "a body the plan doesn't have");
        return false;
    }
    if (bodies.count() != s.bodies - s.next || p >= bodies.count() ||
        *reinterpret_cast<const void* const*>(bodies.slot(p, 8)) != s.order[s.next]) {
        fall_back(s, "bodies not in the planned order");
        return false;
    }
    if (*reinterpret_cast<uint8_t* const*>(frame + 0x48) != vehicle || src.count() != s.left) {
        fall_back(s, "rings not as left");
        return false;
    }
    const uint32_t m = s.block[s.next];
    if (g_mode == 2) {
        s.pending = true;
        s.expect.clear();
        for (uint32_t i = 0; i < s.links; ++i)
            if (s.original[i] == s.next) s.expect.push_back(i);
        s.expect_vehicle = vehicle;
        s.expect_before = Ring{vehicle + 0x50}.count();
        s.expect_src = src.count();
        return false;
    }
    const LONGLONG start = ticks();
    // Its links are the ring's last m, in their original order.
    for (uint32_t i = 0; i < m; ++i) {
        if (memcmp(src.slot(s.left - m + i, kLink), &s.entries[size_t(s.left - m + i) * kLink], kLink) != 0) {
            fall_back(s, "a link not where the plan put it");
            return false;
        }
    }
    Ring dst{vehicle + 0x50};
    for (uint32_t i = 0; i < m; ++i) {
        const uint8_t* e = src.slot(s.left - m + i, kLink);
        if (dst.count() == dst.cap()) {
            uint32_t grown = dst.cap() * 2;
            if (grown < 0x20) grown = 0x20;
            g_game.grow(dst.at, grown);
        }
        const uint32_t n = dst.count() + 1;
        dst.set_count(n);
        memcpy(dst.data() + size_t(uint32_t(dst.head() - 1 + n) % dst.cap()) * kLink, e, kLink);
    }
    for (uint32_t i = 0; i < m; ++i) g_game.erase(src.at, src.count() - 1);
    s.left -= m;
    s.moved += m;
    s.next++;
    s.move_ms += ms_since(start);
    if (s.next == s.order.size()) {
        s.reordered = false; // only the links that stay are left, in their original order
        s.native = true;     // nothing left to plan; a further body (none expected) gets the game's loop
    }
    return true;
}

// Verify mode, after the game's loop for body p: what it moved vs the plan.
void after(uint8_t* owner, const uint8_t* frame)
{
    Plan& s = t_plan;
    if (s.native || !s.pending || s.split != t_split || owner != s.owner) return;
    s.pending = false;
    uint8_t* vehicle = *reinterpret_cast<uint8_t* const*>(frame + 0x48);
    Ring dst{vehicle + 0x50}, src{owner + 0x50};
    bool same = vehicle == s.expect_vehicle && dst.count() == s.expect_before + s.expect.size() &&
                src.count() == s.expect_src - s.expect.size();
    for (size_t i = 0; same && i < s.expect.size(); ++i)
        same = memcmp(dst.slot(s.expect_before + uint32_t(i), kLink), &s.snapshot[size_t(s.expect[i]) * kLink], kLink) == 0;
    s.checked++;
    if (!same && s.differed++ < 8)
        swlog("spawn split (verify): body %zu of the plan: the game moved %u links (vehicle %u -> %u), the plan %zu%s",
              s.next, s.expect_src - src.count(), s.expect_before, dst.count(), s.expect.size(),
              vehicle != s.expect_vehicle ? " (another vehicle)" : "");
    s.left = src.count();
    s.next++;
    if (s.next == s.order.size()) s.native = true;
}

// ---- The split's entry: one plan per spawn ----
using Split_t = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
Split_t g_split = nullptr;
uint64_t __fastcall split_detour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                                 uint64_t a7, uint64_t a8)
{
    const uint64_t mine = ++t_split;
    const uint64_t r = g_split(a1, a2, a3, a4, a5, a6, a7, a8);
    if (t_plan.split == mine) {
        if (g_mode == 2 && t_plan.pending && !t_plan.native) { // the last body had no links
            if (!t_plan.expect.empty()) t_plan.differed++;
            t_plan.checked++;
        }
        finish(t_plan);
        t_plan = Plan{};
    }
    return r;
}

constexpr const char* kLoop =
    "41 8B 44 24 0C 03 C7 33 D2 41 F7 74 24 08 49 8B 04 24 39 34 90 0F 85 ?? ?? ?? ?? "
    "45 33 FF 45 39 7E 60 0F 86 ?? ?? ?? ?? 0F 1F 84 00 00 00 00 00 "
    "41 8B 46 5C 41 03 C7 33 D2 41 F7 76 58 48 8D 0C 52 48 C1 E1 04 49 03 4E 50 33 DB 41 8B 7E 10 85 FF 74 4D "
    "45 8B 66 0C 45 8B 6E 08 4D 8B 06 F2 0F 10 01 F2 0F 11 85 B0 00 00 00 8B 41 08 89 85 B8 00 00 00 "
    "42 8D 04 23 33 D2 41 F7 F5 8B C2 48 8D 95 B0 00 00 00 49 8B 0C C0 E8 ?? ?? ?? ?? 48 85 C0 0F 85 ?? ?? ?? ?? "
    "FF C3 3B DF 4D 8B 06 72 D3 8B 7C 24 48 41 FF C7 45 3B 7E 60 72 83 "
    "48 8B 5D 48 4D 8D 66 18 8B D7 49 8B CE E8 ?? ?? ?? ?? 48 8B F0 8B 4B 10 44 8B 43 08 41 3B C8 75 1E "
    "43 8D 14 00 83 FA 20 B8 20 00 00 00 0F 42 D0 48 8B CB E8 ?? ?? ?? ?? 8B 4B 10 44 8B 43 08 FF C1 89 4B 10 "
    "8B 43 0C FF C9 03 C1 33 D2 41 F7 F0 48 8B 03 48 89 34 D0 8B D7 49 8B CC E8 ?? ?? ?? ?? 49 8D 4E 30 8B D7 "
    "E8 ?? ?? ?? ?? 8B 74 24 44 E9 ?? ?? ?? ?? 8B 7C 24 48 3B DF 0F 85 ?? ?? ?? ?? "
    "41 8B 46 5C 41 03 C7 33 D2 41 F7 76 58 48 8D 0C 52 48 03 C9 49 8B 46 50 0F 10 04 C8 0F 11 45 A0 "
    "0F 10 4C C8 10 0F 11 4D D0 0F 10 54 C8 20 0F 11 95 A0 00 00 00 48 8B 5D 48 8B 4B 60 44 8B 43 58 41 3B C8 75 2E "
    "43 8D 14 00 83 FA 20 B8 20 00 00 00 0F 42 D0 48 8D 4B 50 E8 ?? ?? ?? ?? 8B 4B 60 44 8B 43 58 "
    "0F 10 45 A0 0F 10 4D D0 0F 10 95 A0 00 00 00 FF C1 89 4B 60 8B 43 5C FF C8 03 C1 33 D2 41 F7 F0 "
    "48 8D 0C 52 48 C1 E1 04 48 03 4B 50 48 C7 41 10 00 00 00 00 0F 11 01 0F 11 49 10 0F 11 51 20 "
    "41 8B D7 49 8D 4E 50 E8 ?? ?? ?? ?? E9 ?? ?? ?? ?? FF C7 89 7C 24 48 41 3B 7E 28 0F 82 ?? ?? ?? ?? "
    "41 BF 20 00 00 00 FF C6 89 74 24 44 41 3B 76 48";
constexpr size_t kLoopSize = 0x202;
constexpr size_t kLoopExit = 0x1f8; // the body loop's exit (the group loop's step)
// Offsets in kLoop.
constexpr size_t kSite = 0x1b;
constexpr size_t kSiteSize = 13;
constexpr size_t kLinkLoop = 0x30;   // the link loop's head
constexpr size_t kAfterLoop = 0xad;
constexpr size_t kAfterLoopSize = 8;
constexpr size_t kAfterLinks = 0xb5;
constexpr size_t kCallLookup = 0x89, kCallPop = 0xba, kCallBodyGrow = 0xe0, kCallErase4a = 0x109, kCallErase4b = 0x114,
                 kCallGrow = 0x186, kCallErase = 0x1d8;
// rel32 branches inside: (instruction offset, length, target offset)
constexpr struct { size_t at, len, to; } kBranches[] = {
    {0x15, 6, 0x1e2}, {0x22, 6, kAfterLinks}, {0x91, 6, 0x122}, {0x11d, 5, 0x1e8},
    {0x128, 6, 0xa4}, {0x1dd, 5, 0xa7}, {0x1ec, 6, 0x0},
};

using patch_stub::parse;
using patch_stub::rel_target;
// The one place in [lo, hi) kLoop matches, or nullptr.
const uint8_t* find_loop(const uint8_t* lo, const uint8_t* hi)
{
    static const std::vector<int> pat = parse(kLoop);
    return patch_stub::find_unique(lo, hi, pat);
}
// Checks the branches and returns the call targets.
struct LoopCode {
    const uint8_t* at = nullptr;
    const uint8_t *lookup = nullptr, *pop = nullptr, *body_grow = nullptr, *erase4 = nullptr, *grow = nullptr,
                  *erase = nullptr;
};
bool read_loop(const uint8_t* at, LoopCode& out)
{
    for (const auto& b : kBranches)
        if (rel_target(at + b.at, b.len) != at + b.to) return false;
    out.at = at;
    out.lookup = rel_target(at + kCallLookup, 5);
    out.pop = rel_target(at + kCallPop, 5);
    out.body_grow = rel_target(at + kCallBodyGrow, 5);
    out.erase4 = rel_target(at + kCallErase4a, 5);
    out.grow = rel_target(at + kCallGrow, 5);
    out.erase = rel_target(at + kCallErase, 5);
    return rel_target(at + kCallErase4b, 5) == out.erase4;
}

// ---- Stubs ----
// Where the stubs continue: the link loop's exit (moved), a copy of the replaced instructions then the game's own
// section (not moved), verify mode's copy of the 8 bytes replaced at the loop's exit.
const uint8_t* g_moved_to = nullptr;
const uint8_t* g_native_to = nullptr;
const uint8_t* g_after_to = nullptr;

extern "C" const uint8_t* __cdecl split_links_entry(uint8_t* owner, uint8_t* vehicle, uint32_t p, const uint8_t* frame)
{
    bool moved = false;
    try {
        moved = entry(owner, vehicle, p, frame);
    } catch (...) { // out of memory putting the links back: the game's loop gives the same result on the plan's order
        t_plan.native = true;
        t_plan.fallback = "out of memory";
    }
    return moved ? g_moved_to : g_native_to;
}
extern "C" const uint8_t* __cdecl split_links_after(uint8_t* owner, uint32_t, const uint8_t* frame)
{
    after(owner, frame);
    return g_after_to;
}

// Writes the stubs into mem (a page within +-2 GB of the loop, writable; made read+execute) and the calls into the
// loop. Verify mode also patches the link loop's exit.
bool patch(uint8_t* loop, uint8_t* mem, bool verify)
{
    patch_stub::Emit e{mem};
    patch_stub::stub(e, "4C 89 F1 48 89 DA 41 89 F8 4C 8B 4D 00", reinterpret_cast<const void*>(&split_links_entry));
    const size_t entry_end = e.n;
    size_t after_at = 0, after_end = 0;
    if (verify) {
        e.align();
        after_at = e.n;
        patch_stub::stub(e, "4C 89 F1 89 FA 4C 8B 45 00", reinterpret_cast<const void*>(&split_links_after));
        after_end = e.n;
    }
    e.align();
    g_native_to = mem + e.n;
    e.hex("45 33 FF 45 39 7E 60 0F 86");
    e.rel32(loop + kAfterLinks);
    e.hex("E9");                          // jmp link loop
    e.rel32(loop + kLinkLoop);
    if (verify) {
        e.align();
        g_after_to = mem + e.n;
        e.hex("48 8B 5D 48 4D 8D 66 18 E9");
        e.rel32(loop + kAfterLoop + kAfterLoopSize);
    }
    g_moved_to = loop + kAfterLoop;
    if (!e.range) return false;
    const bool ok = verify ? patch_stub::finish(mem, e.n, {{0, entry_end}, {after_at, after_end}})
                           : patch_stub::finish(mem, e.n, {{0, entry_end}});
    if (!ok) return false;
    if (verify && !patch_stub::write_call(loop + kAfterLoop, kAfterLoopSize, mem + after_at)) return false;
    return patch_stub::write_call(loop + kSite, kSiteSize, mem);
}

bool function_start(const uint8_t* p)
{
    uintptr_t b = 0, e = 0;
    return native_function_bounds(reinterpret_cast<uintptr_t>(p), &b, &e) && b == reinterpret_cast<uintptr_t>(p);
}

uint32_t root_offset(const uint8_t* lookup)
{
    static const std::vector<int> pat = parse("F2 0F 10 02 48 8D 99 ?? ?? ?? ?? 44 8B 5A 08 48 8D 4B 08");
    for (size_t k = 0; k < pat.size(); ++k)
        if (pat[k] >= 0 && lookup[6 + k] != pat[k]) return 0;
    int32_t d;
    memcpy(&d, lookup + 13, 4);
    return d > 0 && d < 0x10000 ? uint32_t(d) + 8 : 0;
}

// The game's link ring functions do what the plan relies on, checked on a scratch ring of our own (the game's
// allocator): grow puts the entries in order at head 0; erase keeps the order, halves the capacity when the count drops
// under half (capacity over 32) and frees at 0. Any difference: the part stays off.
bool ring_selftest()
{
    struct R {
        uint8_t* data;
        uint32_t cap, head, count;
    } r{nullptr, 0, 0, 0};
    auto id = [&](uint32_t i) {
        uint32_t v;
        memcpy(&v, r.data + size_t(uint32_t(r.head + i) % r.cap) * kLink, 4);
        return v;
    };
    bool ok = true;
    for (uint32_t i = 0; ok && i < 40; ++i) {
        if (r.count == r.cap) g_game.grow(&r, r.cap * 2 < 0x20 ? 0x20 : r.cap * 2);
        ok = r.data && r.cap > r.count;
        if (!ok) break;
        r.count++;
        uint8_t e[kLink] = {};
        memcpy(e, &i, 4);
        memcpy(r.data + size_t(uint32_t(r.head - 1 + r.count) % r.cap) * kLink, e, kLink);
    }
    ok = ok && r.cap == 64 && r.count == 40 && r.head == 0;
    for (uint32_t i = 0; ok && i < 40; ++i) ok = id(i) == i;
    if (ok) g_game.erase(&r, 5); // a middle one
    ok = ok && r.count == 39 && r.cap == 64;
    for (uint32_t i = 0; ok && i < 39; ++i) ok = id(i) == (i < 5 ? i : i + 1);
    for (int guard = 0; ok && r.count > 31 && guard < 64; ++guard) g_game.erase(&r, r.count - 1);
    ok = ok && r.count == 31 && r.cap == 32 && r.head == 0;
    for (uint32_t i = 0; ok && i < 31; ++i) ok = id(i) == (i < 5 ? i : i + 1);
    for (int guard = 0; r.data && r.cap && r.count && guard < 64; ++guard) g_game.erase(&r, r.count - 1); // drain
    return ok && r.count == 0 && !r.data && r.cap == 0;
}

bool install()
{
    if (standalone_fast_spawn("spawn split links")) return true;
    g_mode = static_cast<int>(GetPrivateProfileIntW(L"load", L"split_links", 1, settings_ini()));
    if (g_mode <= 0) {
        swlog("spawn split: off in settings.ini");
        return true;
    }
    if (g_mode > 2) g_mode = 1;
    QueryPerformanceFrequency(&g_freq);
    const uintptr_t inner = native_find_pattern("89 74 24 68 89 74 24 70 48 89 75 30 48 89 75 38 8B DE 89 5D 40 4C 8B B5");
    uintptr_t split = 0, split_end = 0;
    if (!inner || !native_function_bounds(inner, &split, &split_end) || inner - split != 0x40 ||
        split_end - split != 0x1d69) {
        swlog("spawn split: the game's split routine wasn't found (game update?), left as it is");
        return true;
    }
    auto* loop = const_cast<uint8_t*>(
        find_loop(reinterpret_cast<const uint8_t*>(split), reinterpret_cast<const uint8_t*>(split_end)));
    LoopCode code;
    if (!loop || !read_loop(loop, code) || !function_start(code.lookup) || !function_start(code.grow) ||
        !function_start(code.erase) || !(g_game.root = root_offset(code.lookup))) {
        swlog("spawn split: the split's link loop differs from the known builds, left as it is");
        return true;
    }
    g_game.lookup = reinterpret_cast<Lookup>(code.lookup);
    g_game.grow = reinterpret_cast<Grow>(code.grow);
    g_game.erase = reinterpret_cast<Erase>(code.erase);
    if (!ring_selftest()) {
        swlog("spawn split: the game's link ring functions don't behave as expected (game update?), left as it is");
        return true;
    }
    uint8_t* mem = patch_stub::alloc_near(reinterpret_cast<uintptr_t>(loop), 0x1000);
    if (!mem) {
        swlog("spawn split: no memory near the game's code, left as it is");
        return true;
    }
    // The entry first: a plan must never outlive its spawn.
    if (!hook_address(split, reinterpret_cast<void*>(&split_detour), reinterpret_cast<void**>(&g_split))) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return false;
    }
    if (!patch(loop, mem, g_mode == 2)) {
        swlog("spawn split: couldn't write the jump into the split, left as it is");
        return true;
    }
    swlog("spawn split: %s (each link's vehicle from a voxel map made once per spawn; game+%#llx)",
          g_mode == 2 ? "VERIFY mode, the game's own loop runs and is compared with the plan" : "on",
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(loop) - game_base()));
    return true;
}

HookRegistrar reg{{"spawn split links", /*needs_known_build=*/false, &install}};

} // namespace split_links
