
#include "damage_settings.h"
#include "area_damage.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

using namespace area_damage;

constexpr uintptr_t kAreaDamage = 0x14049f2b0;
constexpr uint32_t kServerKeyBuild = 0x6afb8253;
constexpr uintptr_t kServerAreaDamage = 0x1403b03c0;

using Octree_t = uint64_t(__fastcall*)(uintptr_t tree, const int32_t* key, const uint8_t* slot, const int32_t* origin, int32_t size);
using Entry_t = const uint8_t*(__fastcall*)(const Ring* group, int32_t id);

Octree_t g_octree = nullptr; // the game's lookup (self-check only)
Entry_t g_entry = nullptr;   // the game's entry lookup (creates missing entries)
uint32_t g_verify = 4096;
std::atomic<bool> g_exact{false}; // a self-check failed: the game's way from then on
std::atomic<bool> g_reported{false};

enum Counter { kCalls, kParts, kBlocks, kEntries, kOctree, kChecks, kFallback, kCount };
std::atomic<uint64_t> g_total[kCount];

struct Thread {
    Index index;
    Finger finger[2];
    uintptr_t tree[2] = {};
    uint64_t n[kCount] = {};
    uint32_t until_check = 1;
};
thread_local Thread t_state;

bool due_check(Thread& t)
{
    if (!g_verify) return false;
    if (--t.until_check) return false;
    t.until_check = g_verify;
    t.n[kChecks]++;
    return true;
}

void report(const char* what, long long ours, long long game)
{
    g_exact.store(true);
    if (!g_reported.exchange(true))
        swlog("area damage: SELF-CHECK FAILED (%s: %lld, the game's way %lld); answering the game's way from now on",
              what, ours, game);
}

ULONGLONG g_last_log = 0;
std::atomic<bool> g_logging{false};
void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    bool expected = false;
    if (!g_logging.compare_exchange_strong(expected, true)) return;
    if (now - g_last_log >= 5000) {
        if (g_last_log) {
            uint64_t v[kCount];
            for (int i = 0; i < kCount; i++) v[i] = g_total[i].exchange(0);
            const double s = double(now - g_last_log) / 1000.0;
            swlog("area damage 5s: %.1f calls/s; per call %.0f part searches, %.0f block searches, %.0f entry lookups, "
                  "%.0f octree lookups answered without scans/DIVs; %llu self-checks passed, %llu answered the game's "
                  "way (lists it can't index)%s",
                  v[kCalls] / s, v[kCalls] ? double(v[kParts]) / v[kCalls] : 0.0, v[kCalls] ? double(v[kBlocks]) / v[kCalls] : 0.0,
                  v[kCalls] ? double(v[kEntries]) / v[kCalls] : 0.0, v[kCalls] ? double(v[kOctree]) / v[kCalls] : 0.0,
                  static_cast<unsigned long long>(v[kChecks]), static_cast<unsigned long long>(v[kFallback]),
                  g_exact.load() ? "; SELF-CHECK FAILED earlier: all answers the game's way" : "");
        }
        g_last_log = now;
    }
    g_logging.store(false);
}

// --- called from the game's code ----------------------------------------------------------------------------------
// The call's start (in place of the cell initialisation).
void __fastcall scope_begin()
{
    Thread& t = t_state;
    for (int i = 0; i < kCount; i++)
        if (t.n[i]) g_total[i].fetch_add(t.n[i], std::memory_order_relaxed), t.n[i] = 0;
    t.n[kCalls] = 1;
    t.index.begin();
    t.finger[0].reset(), t.finger[1].reset();
    t.tree[0] = t.tree[1] = 0;
    maybe_log();
}

int64_t list_find(Thread& t, uintptr_t list, const Ring& r, uint32_t first, uint32_t count, uint64_t key, size_t stride,
                  const char* what)
{
    if (g_exact.load(std::memory_order_relaxed)) return search_exact(r.data, r.cap, first, count, key, stride);
    if (!steppable(r.cap, first, count)) t.n[kFallback]++;
    const int64_t i = t.index.find(list, r.data, r.cap, first, count, key, stride);
    if (due_check(t)) {
        const int64_t want = search_exact(r.data, r.cap, first, count, key, stride);
        if (want != i) {
            report(what, i, want);
            return want;
        }
    }
    return i;
}

// The part search: the position of `key` in the part list (header at rbp + list; count = edi, first = r12d as the
// game's loop uses them), or -1.
int32_t __fastcall find_part(const Ring* list, uint64_t key, uint32_t count, uint32_t first)
{
    Thread& t = t_state;
    t.n[kParts]++;
    return static_cast<int32_t>(list_find(t, reinterpret_cast<uintptr_t>(list), *list, first, count, key, 16, "part search"));
}

// A block search: is the cell in the entry's block list.
bool __fastcall find_block(const Ring* entry, uint64_t cell)
{
    Thread& t = t_state;
    t.n[kBlocks]++;
    return list_find(t, reinterpret_cast<uintptr_t>(entry), *entry, entry->first, entry->count, cell, 0x18, "block search") >= 0;
}

const uint8_t* __fastcall find_entry(const Ring* group, int32_t id)
{
    Thread& t = t_state;
    t.n[kEntries]++;
    if (g_exact.load(std::memory_order_relaxed)) return g_entry(group, id);
    bool exact = false;
    const uint8_t* e = entry_scan(*group, id, &exact);
    if (due_check(t) && !exact && group->cap) {
        const uint8_t* want = entry_exact(*group, id);
        if (want != e) {
            report("breach entry lookup", static_cast<long long>(reinterpret_cast<uintptr_t>(e)),
                   static_cast<long long>(reinterpret_cast<uintptr_t>(want)));
            return g_entry(group, id);
        }
    }
    if (e) return e;
    if (exact) t.n[kFallback]++;
    return g_entry(group, id); // a new entry: the game's function (searches again, creates it)
}

uint64_t __fastcall octree(uintptr_t tree, const int32_t* key, const uint8_t* slot, const int32_t* origin, int32_t size)
{
    Thread& t = t_state;
    t.n[kOctree]++;
    if (g_exact.load(std::memory_order_relaxed)) return g_octree(tree, key, slot, origin, size);
    int f = t.tree[0] == tree ? 0 : t.tree[1] == tree ? 1 : -1;
    if (f < 0) {
        if (!t.tree[0]) f = 0;
        else if (!t.tree[1]) f = 1;
    }
    uint64_t v;
    if (f < 0) {
        t.n[kFallback]++;
        v = octree_exact(key, slot, origin, size);
    } else {
        t.tree[f] = tree;
        v = t.finger[f].lookup(key, slot, origin, size);
    }
    if (due_check(t)) {
        const uint64_t want = g_octree(tree, key, slot, origin, size);
        if (want != v) {
            report("octree lookup", static_cast<long long>(v), static_cast<long long>(want));
            return want;
        }
    }
    return v;
}

// --- install ------------------------------------------------------------------------------------------------------
bool rel32_to(uintptr_t insn_end, uintptr_t target, int32_t* out)
{
    const int64_t rel = static_cast<int64_t>(target) - static_cast<int64_t>(insn_end);
    if (rel < INT32_MIN || rel > INT32_MAX) return false;
    *out = static_cast<int32_t>(rel);
    return true;
}

bool install()
{
    if (!damage_faster_on()) {
        swlog("area damage: off ([damage] faster=0: the game's own code)");
        return true;
    }
    if (!GetPrivateProfileIntW(L"area_damage", L"fast", 1, settings_ini())) {
        swlog("area damage: off in settings.ini ([area_damage] fast=1 answers its searches without scanning)");
        return true;
    }
    g_verify = GetPrivateProfileIntW(L"area_damage", L"verify_every", 4096, settings_ini());
    const uintptr_t fn = dedicated_server() ? game_live_server_native(kServerKeyBuild, kServerAreaDamage) : game_live(kAreaDamage);
    if (!fn) return false;
    const auto* p = reinterpret_cast<const uint8_t*>(fn);
    const Shape* shape = code_shape::match(p, kAreaShapes);
    if (!shape) {
        game_code_missing("area damage (FUN_14049f2b0) isn't code area_damage knows");
        return false;
    }
    Sites s;
    if (!find_sites(p, shape->size, &s)) {
        game_code_missing("area damage (FUN_14049f2b0): the patched code wasn't found");
        return false;
    }
    const uintptr_t oct = fn + s.octree_target, ent = fn + s.entry_target;
    const uintptr_t ctor = fn + rel32_target(p, s.ctor_call + 5);
    if (!code_shape::match(reinterpret_cast<const uint8_t*>(oct), kOctreeShapes) ||
        !code_shape::match(reinterpret_cast<const uint8_t*>(ent), kEntryShapes) ||
        memcmp(reinterpret_cast<const void*>(ctor), kCellCtor, sizeof kCellCtor) != 0) {
        game_code_missing("area damage (FUN_14049f2b0): its octree / entry lookup or cell constructor isn't the known code");
        return false;
    }
    g_octree = reinterpret_cast<Octree_t>(oct);
    g_entry = reinterpret_cast<Entry_t>(ent);

    uint8_t* mem = swml4::patch::allocate_near(fn, 4096);
    if (!mem) {
        swlog("area damage: no memory near the game for the stubs; off");
        return false;
    }
    uint8_t* init_stub = mem;
    uint8_t* part_stub = mem + 64;
    uint8_t* block_stub[2] = {mem + 160, mem + 224};
    uint8_t* oct_thunk = mem + 288;
    uint8_t* ent_thunk = mem + 336;
    build_init_stub(init_stub, reinterpret_cast<uint64_t>(&scope_begin), fn + s.init_resume);
    build_part_stub(part_stub, reinterpret_cast<uint64_t>(&find_part), s.part_list, fn + s.parts_found, fn + s.parts_missing);
    for (int k = 0; k < 2; k++)
        build_block_stub(block_stub[k], reinterpret_cast<uint64_t>(&find_block), fn + s.blocks_found[k], fn + s.blocks_missing[k]);
    build_octree_thunk(oct_thunk, reinterpret_cast<uint64_t>(&octree));
    build_jump_thunk(ent_thunk, reinterpret_cast<uint64_t>(&find_entry));
    FlushInstructionCache(GetCurrentProcess(), mem, 4096);

    struct Write {
        size_t at;
        uint8_t bytes[5];
    } w[8];
    auto jump = [&](Write& x, size_t at, const uint8_t* to) {
        x.at = at, x.bytes[0] = 0xE9;
        int32_t rel;
        if (!rel32_to(fn + at + 5, reinterpret_cast<uintptr_t>(to), &rel)) return false;
        memcpy(x.bytes + 1, &rel, 4);
        return true;
    };
    auto call = [&](Write& x, size_t at, const uint8_t* to) { return jump(x, at, to) && (x.bytes[0] = 0xE8, true); };
    if (!jump(w[0], s.init, init_stub) || !jump(w[1], s.parts, part_stub) || !jump(w[2], s.blocks[0], block_stub[0]) ||
        !jump(w[3], s.blocks[1], block_stub[1]) || !call(w[4], s.octree_calls[0], oct_thunk) ||
        !call(w[5], s.octree_calls[1], oct_thunk) || !call(w[6], s.entry_calls[0], ent_thunk) ||
        !call(w[7], s.entry_calls[1], ent_thunk)) {
        swlog("area damage: stubs out of reach; off");
        return false;
    }
    for (const Write& x : w) // mod init: the game isn't running this code yet
        if (!swml4::patch::write_code(reinterpret_cast<void*>(fn + x.at), x.bytes, 5)) return false;
    swlog("area damage: searches answered without scans (%s code; cells, part search +0x%zx, block searches +0x%zx / "
          "+0x%zx, octree and entry lookups; self-check every %u; \"area damage 5s\" lines)",
          shape->builds, s.parts, s.blocks[0], s.blocks[1], g_verify);
    return true;
}

HookRegistrar reg{{"area_damage", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
