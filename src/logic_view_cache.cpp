#include "logic_view_cache.h"
#include "mesh_cache.h"
#include "mesh_instancing.h"

#include "game.h"
#include "hooks.h"
#include "native_patch.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
using namespace logic_view_cache;
using U = uint64_t;
constexpr uintptr_t kRebuild = 0x1407e9240; // (editor, ?, scene, float): the logic view's per-frame component items
constexpr uintptr_t kFilter = 0x140811360;  // (editor, uint* mask): the logic view's type filter
constexpr uintptr_t kAppend = 0x14066ed90;  // (scene, mesh, first, count, ...): appends one scene item

using Rebuild_t = void(__fastcall*)(U, U, U, float);
struct Ring;
using Grow_t = void(__fastcall*)(Ring*, uint32_t);
Grow_t g_grow = nullptr; // the ring's grow function, the append's own call
using Filter_t = void(__fastcall*)(U, uint32_t*);
Rebuild_t g_orig = nullptr;
Filter_t g_filter = nullptr;
int g_mode = 0, g_period_s = 30, g_refresh = 4;
bool g_inject_on = false;
ULONGLONG g_t0 = 0;

constexpr int kItem = 0xe8;
int32_t g_ring = 0;

struct Ring {
    U base;
    uint32_t cap, start, count;
};
Ring* ring(U scene) { return reinterpret_cast<Ring*>(scene + U(g_ring)); }
uint8_t* ring_item(const Ring* r, uint32_t i) { return reinterpret_cast<uint8_t*>(r->base + U((r->start + i) % r->cap) * kItem); }

// fields, read from the rebuild's own instructions at install
int32_t g_hover = 0, g_select = 0, g_vehicle = 0, g_body_parts = 0, g_part_def = 0;

uint64_t fnv(uint64_t h, const void* p, size_t n)
{
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull + (h >> 29); }

template <class F> bool each(U ring_at, F&& f)
{
    const U base = *reinterpret_cast<const U*>(ring_at);
    const uint32_t cap = *reinterpret_cast<const uint32_t*>(ring_at + 8), start = *reinterpret_cast<const uint32_t*>(ring_at + 0xc),
                   count = *reinterpret_cast<const uint32_t*>(ring_at + 0x10);
    if (count && (!base || !cap || count > cap)) return false;
    for (uint32_t i = 0; i < count; ++i) f(*reinterpret_cast<const U*>(base + U((start + i) % cap) * 8));
    return true;
}

uint64_t g_part_last[8] = {}, g_part_changes[8] = {};
unsigned g_part_frame = 0; // the inputs that changed this frame (bit k = part k)
void part(int k, uint64_t v)
{
    if (v != g_part_last[k]) {
        ++g_part_changes[k];
        g_part_frame |= 1u << k;
    }
    g_part_last[k] = v;
}
const char* const kPartName[8] = {"filter", "arg2", "scene", "float", "origin", "hovered", "selected", "structure"};

// everything watched, one hash; 0 = can't tell (always rebuild)
uint64_t inputs(U editor, U a2, U scene, float f)
{
    g_part_frame = 0;
    uint32_t mask = 0;
    g_filter(editor, &mask);
    uint32_t fb;
    std::memcpy(&fb, &f, 4);
    const uint64_t origin = fnv(0xcbf29ce484222325ull, reinterpret_cast<const void*>(scene), 0x18); // added to every item's position
    const uint64_t hover = fnv(0xcbf29ce484222325ull, reinterpret_cast<const void*>(editor + g_hover), 0x20);
    const uint64_t select = fnv(0xcbf29ce484222325ull, reinterpret_cast<const void*>(editor + g_select), 0x20);
    part(0, mask);
    part(1, a2);
    part(2, scene);
    part(3, fb);
    part(4, origin);
    part(5, hover);
    part(6, select);
    uint64_t h = mix(0xcbf29ce484222325ull, mask);
    h = mix(h, a2);
    h = mix(h, fb); // not the scene pointer: render frames alternate between two scenes; the items only see its origin
    h = mix(h, origin);
    h = mix(h, hover);
    h = mix(h, select);
    const uint64_t watched = h;
    h = 0x84222325cbf29ce4ull; // the structure, hashed on its own
    const U vehicle = *reinterpret_cast<const U*>(editor + g_vehicle);
    h = mix(h, vehicle);
    if (!vehicle) return mix(watched, h);
    bool ok = true;
    if (!each(vehicle, [&](U body) {
            h = mix(h, body);
            if (!body || !each(body + g_body_parts, [&](U part) {
                    h = mix(h, part);
                    if (part) h = mix(h, *reinterpret_cast<const U*>(part + g_part_def));
                }))
                ok = false;
        }))
        ok = false;
    part(7, h);
    h = mix(watched, h);
    return ok ? (h ? h : 1) : 0;
}

// The scenes whose replayed items weren't appended (the scene loop's run gets the kept instances instead): render frames
// alternate between two scenes, so a mark per scene, set by a replay and cleared by the next rebuild into that scene.
// A mark is used once, by the scene loop's draw of that scene, and only shortly after the rebuild that set it: the
// editor makes a new scene object each frame (the freed one's address comes back), so a mark left behind by a logic view
// that has since closed must never reach another view's scene.
U g_inject[2] = {};
ULONGLONG g_inject_ms[2] = {};
uint64_t g_skipped = 0, g_fallback_appends = 0, g_stale_marks = 0;
void mark(U scene, bool on)
{
    for (U& m : g_inject)
        if (m == scene) m = 0;
    if (!on) return;
    const int k = !g_inject[0] ? 0 : !g_inject[1] ? 1 : 0;
    g_inject[k] = scene;
    g_inject_ms[k] = GetTickCount64();
}
// true once for a marked scene (the mark is gone after); a mark older than 100 ms is dropped unused
bool take_mark(U scene)
{
    for (int k = 0; k < 2; ++k)
        if (scene && g_inject[k] == scene) {
            g_inject[k] = 0;
            if (GetTickCount64() - g_inject_ms[k] <= 100) return true;
            ++g_stale_marks;
            return false;
        }
    return false;
}

// the kept output
std::vector<uint8_t> g_kept;
uint32_t g_kept_n = 0;
uint64_t g_kept_key = 0;
// its meshes (record_meshes): each distinct one's dependency, each item's index into them, the items the loop draws
mesh_instancing::MeshDeps g_deps;
std::vector<uint32_t> g_kept_dep;
uint32_t g_kept_drawn = 0;
int g_since_full = 0;
uint64_t g_last_frame_ms = 0;
LARGE_INTEGER g_freq{};

// counters
uint64_t g_frames = 0, g_replays = 0, g_full_changed = 0, g_full_refresh = 0, g_full_other = 0, g_stale = 0, g_items = 0;
double g_ms = 0, g_ms_replay = 0, g_ms_inputs = 0;
// the kept meshes: checks (before a replay, at its draw) and records (when an output is kept)
uint64_t g_mesh_checks = 0, g_mesh_records = 0, g_full_mesh = 0, g_mesh_drops = 0, g_mesh_unreadable = 0;
double g_ms_mesh_check = 0, g_ms_mesh_record = 0;
// sliced checks (see slice_call)
int g_slices = 8;
bool g_slices_on = false;
uint32_t g_slice_q = 0;
std::vector<uint8_t> g_covered;
int g_slice_bad = 0;
uint64_t g_slice_checks = 0, g_slice_cycles = 0, g_slice_found = 0, g_slice_false = 0;
double g_ms_slice = 0;
uint64_t g_last_out = 0;
ULONGLONG g_log_at = 0;

// the rebuild's new items are exactly the kept ones
bool same_as_kept(const Ring* r, uint32_t from, uint32_t to)
{
    if (to - from != g_kept_n) return false;
    for (uint32_t i = from; i < to; ++i)
        if (!same_item(ring_item(r, i), &g_kept[size_t(i - from) * kItem])) return false;
    return true;
}

uint64_t output_hash(const Ring* r, uint32_t from, uint32_t to)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = from; i < to; ++i) {
        const uint8_t* it = ring_item(r, i);
        h = fnv(h, it, 0x10);
        h = fnv(h, it + 0x10, 0xb0);
        h = fnv(h, it + 0xc4, 0x10);
        h = fnv(h, it + 0xd4, 3);
        h = fnv(h, it + 0xdc, 2);
        h = fnv(h, it + 0xe4, 1);
    }
    return mix(h, to - from);
}

// Check mode (3): the game rebuilds every frame; each frame whose output differs from the frame before is reported, as
// seen (a watched input changed with it: the cache would have rebuilt) or MISSED (no watched input changed: only the
// refresh would have caught it, up to `logic_view_cache_refresh` frames late), with what differs. Timestamped, for
// matching against a list of edits made in the game.
std::vector<uint8_t> g_prev;
uint32_t g_prev_n = 0;
uint64_t g_prev_key = 0;
bool g_prev_ok = false;
uint64_t g_seen_events = 0, g_seen_by[8] = {}, g_missed_events = 0, g_missed_quiet = 0, g_unknown_events = 0;
ULONGLONG g_check_log_at = 0, g_miss_log_s = 0;
int g_miss_lines = 0;

void check_flush(ULONGLONG now, bool force)
{
    if (!g_check_log_at) g_check_log_at = now;
    if (!force && now - g_check_log_at < 1000) return;
    if (g_seen_events || g_missed_quiet || g_unknown_events) {
        char by[160] = "";
        size_t n = 0;
        for (int k = 0; k < 8; ++k)
            if (g_seen_by[k] && n < sizeof by - 24)
                n += size_t(std::snprintf(by + n, sizeof by - n, "%s%s %llu", n ? ", " : "", kPartName[k], (unsigned long long)g_seen_by[k]));
        swlog("logic view check 1s: %llu changes seen by the inputs (%s); %llu missed not listed above; %llu with no input key",
              (unsigned long long)g_seen_events, n ? by : "-", (unsigned long long)g_missed_quiet, (unsigned long long)g_unknown_events);
    }
    g_seen_events = g_missed_quiet = g_unknown_events = 0;
    std::memset(g_seen_by, 0, sizeof g_seen_by);
    g_check_log_at = now;
}

void check_frame(const Ring* r, uint32_t from, uint32_t to, uint64_t key, bool changed, bool continuous, ULONGLONG now)
{
    const uint32_t n = to - from;
    if (g_prev_ok && continuous && changed) {
        if (!key || !g_prev_key) {
            ++g_unknown_events;
        } else if (key != g_prev_key) {
            ++g_seen_events;
            for (int k = 0; k < 8; ++k)
                if (k != 2 && (g_part_frame >> k & 1)) ++g_seen_by[k]; // the scene pointer alternates; not in the key
        } else {
            ++g_missed_events;
            if (now / 1000 != g_miss_log_s) {
                g_miss_log_s = now / 1000;
                g_miss_lines = 0;
            }
            if (g_miss_lines++ < 3) {
                uint64_t words = 0;
                uint32_t differ = 0, first = UINT32_MAX;
                const uint32_t common = n < g_prev_n ? n : g_prev_n;
                for (uint32_t i = 0; i < common; ++i) {
                    const uint64_t m = diff_words(ring_item(r, from + i), &g_prev[size_t(i) * kItem]);
                    if (m) {
                        words |= m;
                        ++differ;
                        if (first == UINT32_MAX) first = i;
                    }
                }
                char at[200] = "";
                size_t k = 0;
                for (int w = 0; w < 58 && k < sizeof at - 12; ++w)
                    if (words >> w & 1) k += size_t(std::snprintf(at + k, sizeof at - k, "%s+0x%x", k ? " " : "", w * 4));
                U mesh_now = 0, mesh_before = 0;
                if (first != UINT32_MAX) {
                    std::memcpy(&mesh_now, ring_item(r, from + first), 8);
                    std::memcpy(&mesh_before, &g_prev[size_t(first) * kItem], 8);
                }
                swlog("logic view check: MISSED: output changed with no watched input changed: items %u -> %u, %u differ "
                      "(first #%u, mesh %llx -> %llx); bytes differ at %s", g_prev_n, n, differ, first == UINT32_MAX ? 0 : first,
                      (unsigned long long)mesh_before, (unsigned long long)mesh_now, k ? at : "-");
            } else {
                ++g_missed_quiet;
            }
        }
    }
    if (!g_prev_ok || changed || !continuous) {
        g_prev.resize(size_t(n) * kItem);
        for (uint32_t i = 0; i < n; ++i) std::memcpy(&g_prev[size_t(i) * kItem], ring_item(r, from + i), kItem);
        g_prev_n = n;
    }
    g_prev_ok = true;
    g_prev_key = key;
    check_flush(now, false);
}

void log_10s(ULONGLONG now)
{
    if (!g_log_at) g_log_at = now;
    if (now - g_log_at < 10000) return;
    if (g_frames)
        swlog("logic view cache 10s: %llu frames, %.0f items; %llu replayed (%.2f ms), full rebuilds %llu after a change, "
              "%llu refresh, %llu other (%.2f ms avg); inputs %.3f ms; %llu refreshes found a change the inputs missed; %llu replays "
              "left to the instanced run (%llu appended there instead)",
              (unsigned long long)g_frames, double(g_items) / double(g_frames), (unsigned long long)g_replays,
              g_replays ? g_ms_replay / double(g_replays) : 0.0, (unsigned long long)g_full_changed,
              (unsigned long long)g_full_refresh, (unsigned long long)g_full_other,
              (g_frames - g_replays) ? g_ms / double(g_frames - g_replays) : 0.0, g_ms_inputs / double(g_frames),
              (unsigned long long)g_stale, (unsigned long long)g_skipped, (unsigned long long)g_fallback_appends);
    if (g_mesh_checks || g_mesh_records)
        swlog("logic view cache meshes 10s: %zu kept meshes, checked %llu times (%.3f ms avg, %.3f ms a frame), recorded %llu "
              "times (%.2f ms avg); full rebuilds %llu after a kept mesh changed, %llu replays dropped at their draw, %llu "
              "outputs not kept (a mesh unreadable)", g_deps.size(), (unsigned long long)g_mesh_checks,
              g_mesh_checks ? g_ms_mesh_check / double(g_mesh_checks) : 0.0, g_frames ? g_ms_mesh_check / double(g_frames) : 0.0,
              (unsigned long long)g_mesh_records,
              g_mesh_records ? g_ms_mesh_record / double(g_mesh_records) : 0.0, (unsigned long long)g_full_mesh,
              (unsigned long long)g_mesh_drops, (unsigned long long)g_mesh_unreadable);
    g_mesh_checks = g_mesh_records = g_full_mesh = g_mesh_drops = g_mesh_unreadable = 0;
    g_ms_mesh_check = g_ms_mesh_record = 0;
    if (g_slices_on && g_slice_checks)
        swlog("logic view cache slices 10s: %llu checks (%.2f ms avg), %llu full cycles, %llu changes found by a slice, "
              "%llu slice differences the full rebuild didn't confirm", (unsigned long long)g_slice_checks,
              g_ms_slice / double(g_slice_checks), (unsigned long long)g_slice_cycles, (unsigned long long)g_slice_found,
              (unsigned long long)g_slice_false);
    g_slice_checks = g_slice_cycles = g_slice_found = g_slice_false = 0;
    g_ms_slice = 0;
    if (g_stale_marks) swlog("logic view cache 10s: %llu marks dropped unused (older than 100 ms)", (unsigned long long)g_stale_marks);
    g_skipped = g_fallback_appends = g_stale_marks = 0;
    if (g_frames)
        swlog("logic view cache inputs 10s: changes in filter %llu, arg2 %llu, scene %llu, float %llu, origin %llu, hovered %llu, "
              "selected %llu, structure %llu", (unsigned long long)g_part_changes[0], (unsigned long long)g_part_changes[1],
              (unsigned long long)g_part_changes[2], (unsigned long long)g_part_changes[3], (unsigned long long)g_part_changes[4],
              (unsigned long long)g_part_changes[5], (unsigned long long)g_part_changes[6], (unsigned long long)g_part_changes[7]);
    std::memset(g_part_changes, 0, sizeof g_part_changes);
    if (g_mode == 3 && g_frames)
        swlog("logic view check 10s: %llu changes the inputs missed (only the refresh would have caught them)",
              (unsigned long long)g_missed_events);
    g_missed_events = 0;
    g_frames = g_replays = g_full_changed = g_full_refresh = g_full_other = g_stale = g_items = 0;
    g_ms = g_ms_replay = g_ms_inputs = 0;
    g_log_at = now;
}

bool on_half(ULONGLONG now) { return g_mode == 1 || (g_mode == 2 && ((now - g_t0) / (ULONGLONG(g_period_s) * 1000)) % 2 == 0); }

// the kept items appended where the rebuild would have appended them; the ring grown first as the append grows it
// (doubling from 0x20, the game's own grow function: reallocates, keeps the order)
void append_kept(Ring* r)
{
    const uint32_t need = r->count + g_kept_n;
    if (need > r->cap) {
        uint32_t cap = r->cap < 0x20 ? 0x20 : r->cap;
        while (cap < need) cap *= 2;
        g_grow(r, cap);
    }
    for (uint32_t i = 0; i < g_kept_n; ++i) std::memcpy(ring_item(r, r->count + i), &g_kept[size_t(i) * kItem], kItem);
    r->count += g_kept_n;
}

bool read_game(uint64_t address, void* out, size_t bytes) { return mesh_instancing::read_memory(address, out, bytes); }

double ms_since(const LARGE_INTEGER& t0)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - t0.QuadPart) * 1000.0 / double(g_freq.QuadPart);
}

// the kept output may stand: its inputs (key) and every kept item's mesh as they were when it was kept
bool kept_holds(uint64_t key)
{
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const bool ok = may_replay(key, g_kept_key, g_kept_n, g_deps, read_game);
    g_ms_mesh_check += ms_since(t0);
    ++g_mesh_checks;
    return ok;
}

// nothing kept: the instanced run's capture first (it reads the kept items and their meshes while it's active), then
// the items and their meshes. A scene's mark stays: its draw finds what is kept by then (prologue_hook).
void drop_kept()
{
    if (g_inject_on) mesh_instancing::forget_kept();
    g_kept_n = 0;
    g_kept_key = 0;
    g_deps.clear();
    g_kept_dep.clear();
    g_kept_drawn = 0;
}

mesh_instancing::KeptSource kept_source() { return {g_kept.data(), g_kept_dep.data(), &g_deps, g_kept_n, g_kept_drawn}; }

void prologue_hook(swml4::patch::Registers& regs)
{
    const U scene = regs.r15;
    if (!take_mark(scene)) return;
    if (!g_kept_n) return; // dropped since the replay: nothing kept to draw
    if (!kept_holds(g_kept_key)) {
        ++g_mesh_drops;
        drop_kept();
        return;
    }
    if (!mesh_instancing::inject_kept()) {
        append_kept(ring(scene));
        ++g_fallback_appends;
    }
}

// Sliced checks (logic_view_cache_slices = n > 1): instead of the full rebuild every `refresh` frames, each replayed
// frame runs the game's rebuild on 1/n of every body's components (the body's component list narrowed for that one call,
// on this thread, restored before anything else runs) and matches its items to the kept ones. A changed slice means a
// full rebuild at once; a full cycle must cover every kept item once. When the full rebuild then reproduces the kept
// items (slicing, not the vehicle, differed) three cycles running, slicing switches itself off for this game and the
// refresh every `refresh` frames takes over.
struct Saved {
    uint32_t* start;
    uint32_t* count;
    uint32_t s, c;
};
std::vector<Saved> g_saved;

void slice_reset()
{
    g_slice_q = 0;
    g_covered.assign(g_kept_n, 0);
}

// the rebuild on slice q of every body's components; its items are [before, after) of the ring. false = the vehicle's
// rings aren't readable (nothing was called)
bool slice_call(U editor, U a2, U scene, float f, uint32_t q)
{
    const U vehicle = *reinterpret_cast<const U*>(editor + g_vehicle);
    if (!vehicle) return false;
    g_saved.clear();
    bool ok = true;
    if (!each(vehicle, [&](U body) {
        if (!body) {
            ok = false;
            return;
        }
        const U at = body + U(g_body_parts);
        auto* start = reinterpret_cast<uint32_t*>(at + 0xc);
        auto* count = reinterpret_cast<uint32_t*>(at + 0x10);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(at + 8);
        if (!*count) return;
        if (!cap || *count > cap) {
            ok = false;
            return;
        }
        g_saved.push_back({start, count, *start, *count});
    }))
        ok = false;
    if (!ok) return false;
    for (const Saved& s : g_saved) {
        uint32_t lo, hi;
        slice_range(s.c, q, uint32_t(g_slices), lo, hi);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(s.start) - 4);
        // count first, then start (and the other way back): any pair a reader could see in between covers only live
        // slots, never ones past the ring's live range
        *reinterpret_cast<volatile uint32_t*>(s.count) = hi - lo;
        *reinterpret_cast<volatile uint32_t*>(s.start) = (s.s + lo) % cap;
    }
    g_orig(editor, a2, scene, f);
    for (const Saved& s : g_saved) {
        *reinterpret_cast<volatile uint32_t*>(s.start) = s.s;
        *reinterpret_cast<volatile uint32_t*>(s.count) = s.c;
    }
    return true;
}

void __fastcall rebuild_detour(U editor, U a2, U scene, float f)
{
    if (g_inject_on && mesh_instancing::capture_pending()) mesh_instancing::forget_kept();
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    const ULONGLONG now = GetTickCount64();
    const bool continuous = g_last_frame_ms && now - g_last_frame_ms <= 250;
    g_last_frame_ms = now;
    const uint64_t key = inputs(editor, a2, scene, f); // read-only; the check mode reports against it too
    QueryPerformanceCounter(&t1);
    g_ms_inputs += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_freq.QuadPart);
    ++g_frames;
    Ring* r = ring(scene);
    const bool use = g_mode != 3 && on_half(now);
    bool from_slice = false, mesh_changed = false;
    if (use && key && key == g_kept_key && continuous && g_kept_n && !kept_holds(key)) {
        // the inputs hold but a kept item's mesh doesn't read as it did: nothing kept may be drawn, the game rebuilds
        mesh_changed = true;
        ++g_full_mesh;
        drop_kept();
    }
    QueryPerformanceCounter(&t1); // the replay and slice timings start after the mesh check (it has its own)
    if (use && key && key == g_kept_key && continuous && (g_slices_on || g_since_full + 1 < g_refresh) && g_kept_n &&
        uint64_t(r->count) + g_kept_n < 0x10000000ull) {
        bool ok = true;
        if (g_slices_on) {
            const uint32_t before = r->count;
            ok = slice_call(editor, a2, scene, f, g_slice_q);
            const uint32_t after = r->count;
            if (ok && after >= before && g_covered.size() == g_kept_n) {
                ok = match_slice(g_kept_n, [&](uint32_t i) { return &g_kept[size_t(i) * kItem]; }, after - before,
                                 [&](uint32_t j) { return static_cast<const uint8_t*>(ring_item(r, before + j)); }, g_covered.data(),
                                 [](const uint8_t* a, const uint8_t* b) { return same_item(a, b); });
                if (ok && ++g_slice_q == uint32_t(g_slices)) {
                    ok = all_covered(g_covered.data(), g_kept_n);
                    if (ok) {
                        ++g_slice_cycles;
                        g_slice_bad = 0;
                    }
                    slice_reset();
                }
            } else {
                ok = false;
            }
            r->count = before; // the slice's items go again: the kept ones stand for this frame
            ++g_slice_checks;
            QueryPerformanceCounter(&t2);
            g_ms_slice += double(t2.QuadPart - t1.QuadPart) * 1000.0 / double(g_freq.QuadPart);
            QueryPerformanceCounter(&t1);
            from_slice = !ok;
        }
        if (ok) {
            if (g_inject_on && mesh_instancing::kept_ready()) {
                mark(scene, true);
                ++g_skipped;
            } else {
                mark(scene, false);
                append_kept(r);
            }
            ++g_since_full;
            ++g_replays;
            g_items += g_kept_n;
            QueryPerformanceCounter(&t2);
            g_ms_replay += double(t2.QuadPart - t1.QuadPart) * 1000.0 / double(g_freq.QuadPart);
            log_10s(now);
            return;
        }
        // a slice differed: the full rebuild now, which tells a real change from slicing gone wrong
    }
    mark(scene, false);
    const uint32_t before = r->count;
    g_orig(editor, a2, scene, f);
    QueryPerformanceCounter(&t2);
    g_ms += double(t2.QuadPart - t1.QuadPart) * 1000.0 / double(g_freq.QuadPart);
    const uint32_t after = r->count;
    g_items += after - before;
    if (use) {
        if (key && key == g_kept_key && continuous && g_kept_n) {
            ++g_full_refresh;
            const bool same = same_as_kept(r, before, after);
            if (from_slice) {
                if (same) {
                    ++g_slice_false;
                    if (++g_slice_bad >= 3) {
                        g_slices_on = false;
                        swlog("logic view cache: sliced checks off for this game (three times running a slice differed while "
                              "the full rebuild matched); a full rebuild every %d frames instead", g_refresh);
                    }
                } else {
                    ++g_slice_found;
                    g_slice_bad = 0;
                }
                slice_reset();
            }
            if (same) {
                // the refresh reproduced the kept items exactly: the kept instances stand (the loop needn't walk the
                // new ones); nothing to keep again
                if (g_inject_on && mesh_instancing::kept_ready()) {
                    r->count = before;
                    mark(scene, true);
                } else if (g_inject_on) {
                    mesh_instancing::capture(r->base, r->cap, r->start, before, after, kept_source()); // this frame's run keeps them
                }
                g_since_full = 0;
                log_10s(now);
                return;
            }
            ++g_stale; // the inputs didn't change but the output did: what the refresh is for
        } else if (mesh_changed) {
            // counted in g_full_mesh
        } else if (key != g_kept_key) {
            ++g_full_changed;
        } else {
            ++g_full_other;
        }
    } else if (g_mode == 3) {
        const uint64_t out = output_hash(r, before, after);
        if (out == g_last_out) ++g_full_refresh; else ++g_full_changed;
        if (after >= before) check_frame(r, before, after, key, out != g_last_out, continuous, now);
        g_last_out = out;
    }
    drop_kept();
    if (use && key && after >= before) {
        g_kept.resize(size_t(after - before) * kItem);
        for (uint32_t i = before; i < after; ++i) std::memcpy(&g_kept[size_t(i - before) * kItem], ring_item(r, i), kItem);
        LARGE_INTEGER m0;
        QueryPerformanceCounter(&m0);
        const bool readable = record_meshes(g_kept.data(), after - before, read_game, g_deps, g_kept_dep, g_kept_drawn);
        g_ms_mesh_record += ms_since(m0);
        ++g_mesh_records;
        if (readable) {
            g_kept_n = after - before;
            g_kept_key = key;
            if (g_inject_on) mesh_instancing::capture(r->base, r->cap, r->start, before, after, kept_source());
        } else {
            ++g_mesh_unreadable;
            drop_kept();
        }
    }
    slice_reset();
    g_since_full = 0;
    log_10s(now);
}

bool off(const char* why)
{
    swlog("logic view cache: off, %s", why);
    return false;
}

bool install()
{
    g_mode = std::clamp(int(GetPrivateProfileIntW(L"render", L"logic_view_cache", GetPrivateProfileIntW(L"render", L"logic_view_speedups", 1, settings_ini()) != 0, settings_ini())), 0, 3);
    g_period_s = std::clamp(int(GetPrivateProfileIntW(L"render", L"logic_view_cache_period_s", 30, settings_ini())), 5, 3600);
    g_refresh = std::clamp(int(GetPrivateProfileIntW(L"render", L"logic_view_cache_refresh", 4, settings_ini())), 1, 600);
    g_slices = std::clamp(int(GetPrivateProfileIntW(L"render", L"logic_view_cache_slices", 8, settings_ini())), 0, 64);
    g_slices_on = g_slices > 1 && g_mode != 3;
    if (!g_mode) {
        swlog("logic view cache: off ([render] logic_view_cache=0)");
        return true;
    }
    const auto* append = game_ptr<const uint8_t*>(kAppend);
    g_filter = game_ptr<Filter_t>(kFilter);
    if (!append || !g_filter || !game_ptr<void*>(kRebuild)) return off("the logic view's rebuild isn't known on this build");
    // the append function: the whole start through the item address, its ring offset read from its lea
    {
        if (!pattern_at(append, append_pattern, append_size)) return off("the scene's item append differs from the supported version");
        std::memcpy(&g_ring, append + append_ring_disp, 4);
        int32_t rel;
        std::memcpy(&rel, append + append_grow_call + 1, 4);
        g_grow = reinterpret_cast<Grow_t>(reinterpret_cast<uintptr_t>(append) + append_grow_call + 5 + rel);
        if (g_ring <= 0 || g_ring > 0x10000) return off("the scene's item ring isn't where the supported version has it");
    }
    {
        const auto* rb = game_ptr<const uint8_t*>(kRebuild);
        if (!pattern_at(rb, rebuild_pattern, rebuild_size)) return off("the logic view's rebuild differs from the supported version");
        int32_t rel;
        std::memcpy(&rel, rb + rb_filter_call + 1, 4);
        if (rb[rb_filter_call] != 0xE8 || reinterpret_cast<uintptr_t>(rb) + rb_filter_call + 5 + rel != reinterpret_cast<uintptr_t>(g_filter))
            return off("the rebuild gets its filter elsewhere than the supported version");
        Fields fl;
        if (!read_fields(rb, fl)) return off("the rebuild's fields aren't laid out as the supported version's");
        g_hover = fl.hover;
        g_select = fl.select;
        g_vehicle = fl.vehicle;
        g_body_parts = fl.body_parts;
        g_part_def = fl.part_def;
    }
    QueryPerformanceFrequency(&g_freq);
    g_t0 = GetTickCount64();
    if (!hook_game(kRebuild, reinterpret_cast<void*>(&rebuild_detour), reinterpret_cast<void**>(&g_orig)))
        return off("could not hook the logic view's rebuild");
    if (GetPrivateProfileIntW(L"render", L"mesh_instancing", GetPrivateProfileIntW(L"render", L"logic_view_speedups", 1, settings_ini()) != 0, settings_ini()) && g_mode != 3) {
        const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
        const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        const uint8_t* text = nullptr;
        size_t text_size = 0;
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
            if (!std::memcmp(sec[i].Name, ".text", 6)) text = image + sec[i].VirtualAddress, text_size = sec[i].Misc.VirtualSize;
        size_t hits[2] = {};
        uint8_t expected[11] = {0x48, 0x8D, 0x55, 0x80, 0x49, 0x8D, 0x8F, 0, 0, 0, 0};
        std::memcpy(expected + 7, &g_ring, 4);
        const char* why = nullptr;
        if (!text || mesh_cache::pattern_all(text, text_size, mesh_cache::loop_pattern, hits, 2) != 1) why = "the scene loop differs from the supported version";
        else if (std::memcmp(text + hits[0] + mesh_cache::loop_setup_call + 5, expected, sizeof expected))
            why = "the scene loop's prologue differs from the supported version";
        else if (!swml4::patch::mid_hook(const_cast<uint8_t*>(text + hits[0] + mesh_cache::loop_setup_call + 5), expected, sizeof expected, &prologue_hook))
            why = "could not patch the scene loop's prologue";
        if (why) swlog("logic view cache: replays append to the ring (%s)", why);
        else g_inject_on = true;
    }
    if (g_slices_on)
        swlog("logic view cache: %s (sliced checks: 1/%d of the components a frame; ring +0x%x%s)", g_mode == 2 ? "A/B" : "on",
              g_slices, g_ring, g_inject_on ? "; replays go to the instanced run" : "");
    else
        swlog("logic view cache: %s (refresh every %d frames; ring +0x%x%s)", g_mode == 3 ? "statistics" : g_mode == 2 ? "A/B" : "on",
              g_refresh, g_ring, g_inject_on ? "; replays go to the instanced run" : "");
    return true;
}

HookRegistrar reg{{"logic view cache", /*needs_known_build=*/true, &install, HookSide::client}};
} // namespace
