
#include "small_pool.h"
#include "big_pool_core.h"
#include "cpus.h"
#include "microopt_ab.h"

#include "game.h"
#include "join_wait.h"
#include "render_mt_spin.h"
#include "render_code.h"
#include "stub_frame.h"
#include "hooks.h"
#include "log.h"
#include "mt_settings.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <intrin.h>
#include <malloc.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

bool rp_install_mesh_refs();
bool lab_draw_skip(uintptr_t body_ring);
void unseen_prep_begin(uintptr_t list);  // unseen_draw.cpp: [render] unseen_far (this tick's view, before any participant)
void unseen_prep_end(uintptr_t list);    // unseen_draw.cpp: the merged list's spot lights, for the next tick
bool scratch_free_hook(uintptr_t* detour, uintptr_t* next); // render_scratch.cpp: its _aligned_free hook, if made

namespace {

constexpr uintptr_t kLoopEntry = 0x1406c797c, kLoopEntryNext = 0x1406c7983;
constexpr uintptr_t kLoopExit = 0x1406c97a8, kLoopExitNext = 0x1406c97af;
constexpr uint8_t kEntryBytes[7] = {0x48, 0x8D, 0x95, 0x50, 0x03, 0x00, 0x00};
constexpr uint8_t kExitBytes[7] = {0x49, 0x8D, 0x8F, 0x78, 0x07, 0x00, 0x00};
constexpr uintptr_t kConstXmm10 = 0x140baf8f0, kConstXmm11 = 0x140bb0984;
constexpr uintptr_t kAlignedMalloc = 0x1409b2d6c, kAlignedRealloc = 0x1409b2dec;
constexpr uintptr_t kRenderPrep = 0x1406bb400, kGroupCheck = 0x140546af0, kGameFree = 0x1409b2d50, kEventResize = 0x1408de0b0;
constexpr size_t kRbpFromRsp = 0x120;
size_t g_frame_size = 0x8958 + 0x40 + 8 + 15 * 8;
constexpr size_t kListBytes = 0x988;
constexpr size_t kEventSlot = 0x38;
constexpr size_t kCallRoom = 256 * 1024;                           // stack below the copied frame for the loop's calls
constexpr uint32_t kMaxGroups = 1 << 15;

struct QueueDef {
    uint32_t off, rec;
    uintptr_t resize;
};
const QueueDef kQueues[] = {
    {0x60, 0x88, 0x1408e0a40},  {0x78, 0x88, 0x1408e0a40},  {0x90, 0x88, 0x1408e0a40},  {0xa8, 0x88, 0x1408e0a40},
    {0x1b0, 0xe8, 0x1408e0b50}, {0x1c8, 0xe8, 0x1408e0b50}, {0x1e0, 0x118, 0x1408e0610}, {0x1f8, 0x118, 0x1408e0610},
    {0x210, 0xe8, 0x1408e0b50}, {0x228, 0xe8, 0x1408e0b50}, {0x240, 0x118, 0x1408e0610}, {0x258, 0xe8, 0x1408e0b50},
    {0x318, 200, 0x1408e03f0},  {0x360, 200, 0x1408e03f0},  {0x378, 0xe0, 0x1408e02e0},  {0x3a8, 200, 0x1408e03f0},
    {0x3c0, 200, 0x1408e03f0},  {0x3d8, 200, 0x1408e03f0},  {0x468, 0xd8, 0x1408dffc0},  {0x510, 0x120, 0x1408e3c40},
    {0x558, 0x3c, 0x1408dfdb0}, {0x570, 0x3b8, 0x1408dfca0}, {0x5b8, 0x180, 0x1408e7510},
};
constexpr int kNQ = sizeof kQueues / sizeof kQueues[0];
constexpr int kEv = kNQ; // index of the event queue in snapshots

uintptr_t live(uintptr_t ghidra_address) { return game_live(ghidra_address); }

// the game's ring queue header {T* data, u32 capacity, u32 head, u32 count}
struct Ring {
    uintptr_t data;
    uint32_t cap, head, count, pad;
};
static_assert(sizeof(Ring) == 0x18, "ring header");

// --- registers / participants ---------------------------------------------------------------------------------
struct Ctx {
    uint64_t gpr[16];
    uint64_t xmm[32];
};
static_assert(offsetof(Ctx, xmm) == 0x80, "ctx layout");
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

struct Seg {
    uint32_t group;
    uintptr_t entry;      // the object-list entry (vehicle) drawn
    uint64_t t0, cycles;  // time spent drawing it (next tick's assignment)
    uint32_t start[kNQ + 1], end[kNQ + 1];
};
int rd_entry_type(uintptr_t entry)
{
    __try {
        return *reinterpret_cast<const int*>(entry + 0x10);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

struct Participant {
    uintptr_t host_rsp; // +0  (machine code)
    Ctx* clone;         // +8  (machine code)
    int index;
    alignas(16) uint8_t list[kListBytes];
    Ring ev;
    uint32_t group_counter;
    std::vector<Seg> segs;
    bool open;
    uint64_t cycles;
    uint64_t start_delay; // from the update thread's go to this participant starting
    // This run: generation << 2 | kPending until the participant starts (kRunning) or the update thread gives up on
    // it (kSkipped: it started too late; the update thread draws its vehicles). One compare-exchange on the whole
    // value decides, so a worker either runs the whole tick or none of it, and a worker woken for an older tick can
    // never take a newer one that is still being prepared.
    std::atomic<uint64_t> state{0};
    bool second_pass = false; // the update thread's pass over the vehicles of skipped participants
};
constexpr uint64_t kPending = 0, kRunning = 1, kSkipped = 2;
inline uint64_t run_state(uint64_t gen, uint64_t s) { return gen << 2 | s; }
static_assert(offsetof(Participant, host_rsp) == 0 && offsetof(Participant, clone) == 8, "participant layout");

using Resize_t = void(__fastcall*)(Ring* q, uint32_t capacity);
using Free_t = void(__cdecl*)(void* p);
using GroupCheck_t = bool(__fastcall*)(uintptr_t entry);
using SwitchIn_t = void(__fastcall*)(Participant* p);
Free_t g_free = nullptr;
Resize_t g_resize[kNQ], g_ev_resize = nullptr;
GroupCheck_t g_group_orig = nullptr;
SwitchIn_t g_switch_in = nullptr;
uint8_t* g_switch_out = nullptr;

enum Mode { kOff, kSingle, kParallel };
Mode g_mode = kOff;
std::atomic<bool> g_disabled{false};
int g_threads = 1; // participants, the update thread included
uint64_t g_direct_ab_ms = 0;
bool direct_phase() { return g_direct_ab_ms && g_threads == 1 && (GetTickCount64() / g_direct_ab_ms) % 2 == 0; }

thread_local Participant* tl_p = nullptr;
std::vector<Participant*> g_parts;
std::atomic<uint32_t> g_claim[kMaxGroups];
uint32_t g_stamp = 0;

// this tick's inputs (written by the update thread before the participants start)
Ctx g_main;
uintptr_t g_lo = 0, g_list = 0, g_evq = 0;
bool g_main_participates = true;

std::unordered_map<uintptr_t, double> g_cost;  // entry -> smoothed cycles
std::unordered_map<uintptr_t, int> g_owner;    // entry -> participant, this run
std::atomic<uint64_t> g_go_tsc{0};

// --- private heaps ------------------------------------------------------------------------------------------------
struct ArenaHdr {
    void* raw;
    HANDLE heap;
    size_t size;
    uint64_t tag; // kArenaTag ^ user pointer; at user-8
};
static_assert(sizeof(ArenaHdr) == 32, "arena header");
constexpr uint64_t kArenaTag = 0x53574D4C4152454Eull;
using AMalloc_t = void*(__cdecl*)(size_t size, size_t align);
using ARealloc_t = void*(__cdecl*)(void* p, size_t size, size_t align);
AMalloc_t g_amalloc_orig = nullptr;
ARealloc_t g_arealloc_orig = nullptr;
Free_t g_afree_orig = nullptr; // only when render_mt hooks _aligned_free itself (scratch_buffers=0)
HANDLE g_heaps[64];
int g_nheaps = 0;
bool g_heaps_wanted = false;   // the participants' heaps (parallel render prep)
HANDLE g_ser_heap = nullptr;   // the serializer's heap (serialize.cpp), also in g_heaps
std::atomic<bool> g_free_hook_live{false};
thread_local HANDLE tl_heap = nullptr; // set while a participant draws (parallel mode, free hook live)
std::atomic<uint64_t> g_arena_allocs{0};
bool g_upd_pool = false;
thread_local bool tl_upd = false; // set on the update thread by the loop callback once the free hook is live
std::atomic<uint64_t> g_upd_allocs{0}, g_upd_fallback{0};

constexpr size_t kBigMin = big_pool::kMin, kBigHdr = big_pool::kHdr;
constexpr int kBigClasses = big_pool::kClasses;
int g_big_mode = 0;
uint64_t g_big_period_ms = 60000;
thread_local bool tl_big = false; // the update thread, once the free hook is live
big_pool::Pool g_bigp;            // reused blocks of 1000 KB and up come back zeroed, as the heap's fresh pages did
std::atomic<uint64_t> g_big_seen{0}, g_big_bytes{0};
std::atomic<uint64_t> g_big_hist[kBigClasses + 1];
char g_big_marker_byte;
const HANDLE kBigMarker = reinterpret_cast<HANDLE>(&g_big_marker_byte);
int big_class(size_t size) { return big_pool::size_class(size); }
bool big_phase()
{
    return g_big_mode == 1 || (g_big_mode == 2 && (GetTickCount64() / g_big_period_ms) % 2 == 0);
}
void* big_alloc(size_t size, size_t align)
{
    void* raw = g_bigp.take(size, align);
    if (!raw) return nullptr;
    const uintptr_t user = reinterpret_cast<uintptr_t>(raw) + kBigHdr;
    ArenaHdr* hd = reinterpret_cast<ArenaHdr*>(user - sizeof(ArenaHdr));
    hd->raw = raw, hd->heap = kBigMarker, hd->size = size, hd->tag = kArenaTag ^ user;
    return reinterpret_cast<void*>(user);
}
void big_free(void* raw, size_t size) { g_bigp.give(raw, size); }

void* arena_alloc(HANDLE h, size_t size, size_t align)
{
    if (align < 16) align = 16;
    if (align & (align - 1)) return nullptr;
    uint8_t* raw = static_cast<uint8_t*>(HeapAlloc(h, 0, size + align + sizeof(ArenaHdr)));
    if (!raw) return nullptr;
    uintptr_t user = (reinterpret_cast<uintptr_t>(raw) + sizeof(ArenaHdr) + align - 1) & ~(align - 1);
    ArenaHdr* hd = reinterpret_cast<ArenaHdr*>(user - sizeof(ArenaHdr));
    hd->raw = raw, hd->heap = h, hd->size = size, hd->tag = kArenaTag ^ user;
    g_arena_allocs.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<void*>(user);
}

ArenaHdr* arena_hdr(const void* p)
{
    uintptr_t u = reinterpret_cast<uintptr_t>(p);
    if (!u || (u & 15) || !g_nheaps) return nullptr;
    if (*reinterpret_cast<const uint64_t*>(u - 8) != (kArenaTag ^ u)) return nullptr; // the CRT's own pointer slot otherwise
    ArenaHdr* hd = reinterpret_cast<ArenaHdr*>(u - sizeof(ArenaHdr));
    for (int i = 0; i < g_nheaps; i++)
        if (hd->heap == g_heaps[i]) return hd;
    return nullptr;
}

bool g_block_cache = true; // [serialize] block_cache
char g_pool_marker_byte;
const HANDLE kPoolMarker = reinterpret_cast<HANDLE>(&g_pool_marker_byte);
bool block_cache_here() { return g_block_cache && tl_heap && tl_heap == g_ser_heap; } // between enter and leave

void* pool_alloc(size_t size, size_t align)
{
    if (align > 16) return nullptr;
    auto* block = static_cast<uint8_t*>(small_pool::take(size + sizeof(ArenaHdr), block_cache_here()));
    if (!block) return nullptr;
    uintptr_t user = reinterpret_cast<uintptr_t>(block) + sizeof(ArenaHdr);
    ArenaHdr* hd = reinterpret_cast<ArenaHdr*>(block);
    hd->raw = block, hd->heap = kPoolMarker, hd->size = size, hd->tag = kArenaTag ^ user;
    return reinterpret_cast<void*>(user);
}

void arena_release(ArenaHdr* hd)
{
    HANDLE h = hd->heap;
    void* raw = hd->raw;
    hd->tag = 0;
    if (h == kPoolMarker) small_pool::give(raw, block_cache_here());
    else if (h == kBigMarker) big_free(raw, hd->size);
    else HeapFree(h, 0, raw);
}

void* __cdecl amalloc_detour(size_t size, size_t align)
{
    if (tl_big && size >= kBigMin) {
        if (g_big_mode == 3) {
            const int c = big_class(size);
            g_big_hist[c < 0 ? kBigClasses : c].fetch_add(1, std::memory_order_relaxed);
            g_big_seen.fetch_add(1, std::memory_order_relaxed);
            g_big_bytes.fetch_add(size, std::memory_order_relaxed);
        } else if (big_phase()) {
            if (void* p = big_alloc(size, align)) return p;
        }
    }
    if (HANDLE h = tl_heap) {
        if (h == g_ser_heap)
            if (void* p = pool_alloc(size, align)) return p;
        if (void* p = arena_alloc(h, size, align)) return p;
    } else if (tl_upd && microopt_on()) {
        if (void* p = pool_alloc(size, align)) {
            g_upd_allocs.fetch_add(1, std::memory_order_relaxed);
            return p;
        }
        g_upd_fallback.fetch_add(1, std::memory_order_relaxed);
    }
    return g_amalloc_orig(size, align);
}

void* __cdecl arealloc_detour(void* p, size_t size, size_t align)
{
    ArenaHdr* hd = arena_hdr(p);
    if (!hd) return p || !tl_heap ? g_arealloc_orig(p, size, align) : amalloc_detour(size, align);
    if (!size) {
        arena_release(hd);
        return nullptr;
    }
    void* n = amalloc_detour(size, align);
    if (!n) return nullptr;
    memcpy(n, p, std::min(size, hd->size));
    arena_release(hd);
    return n;
}

void __cdecl afree_detour(void* p) // only when render_scratch doesn't hook _aligned_free
{
    if (ArenaHdr* hd = arena_hdr(p)) arena_release(hd);
    else g_afree_orig(p);
}

} // namespace

// render_scratch.cpp's _aligned_free hook asks first; true = it was an arena block (freed)
bool rp_arena_free(void* p)
{
    if (ArenaHdr* hd = arena_hdr(p)) {
        arena_release(hd);
        return true;
    }
    return false;
}
void rp_free_hook_live() { g_free_hook_live.store(true); }
// vehicle_mt.cpp (unlocked Lua): this mod's _aligned_free detour and what it calls on, when it is this file's
// (scratch_buffers=0); false = not hooked here
bool rp_free_hook(uintptr_t* detour, uintptr_t* next)
{
    if (!g_afree_orig) return false;
    *detour = reinterpret_cast<uintptr_t>(&afree_detour);
    *next = reinterpret_cast<uintptr_t>(g_afree_orig);
    return true;
}

namespace {
// _aligned_free hooked (by render_scratch.cpp or here)? Hooks go live after every mod installed: look for the jump.
bool free_hook_live()
{
    if (g_free_hook_live.load(std::memory_order_relaxed)) return true;
    if (*reinterpret_cast<const uint8_t*>(live(kGameFree)) != 0xE9) return false;
    g_free_hook_live.store(true);
    return true;
}
} // namespace

// serialize.cpp: while the vehicle / world serializer runs, this thread's _aligned_malloc comes from the serializer's
// heap (its blocks are freed from any thread by the _aligned_free hook). Returns the previous heap for the leave call.
void* rp_serialize_heap_enter()
{
    void* prev = tl_heap;
    if (g_ser_heap && free_hook_live()) tl_heap = g_ser_heap;
    return prev;
}
void rp_serialize_heap_leave(void* prev)
{
    if (!prev && tl_heap) small_pool::flush();
    tl_heap = static_cast<HANDLE>(prev);
}
bool rp_serialize_heap_ready() { return g_ser_heap && free_hook_live(); }
void rp_serialize_pool_stats(uint32_t* slabs, uint64_t* blocks)
{
    small_pool::stats(*slabs, *blocks);
}

namespace {

// --- claiming vehicles ------------------------------------------------------------------------------------------
void snapshot(const Participant* p, uint32_t* out)
{
    for (int q = 0; q < kNQ; q++) out[q] = reinterpret_cast<const Ring*>(p->list + kQueues[q].off)->count;
    out[kEv] = p->ev.count;
}

void close_segment(Participant* p)
{
    if (!p->open) return;
    Seg& s = p->segs.back();
    snapshot(p, s.end);
    s.cycles = __rdtsc() - s.t0;
    p->open = false;
}

bool __fastcall group_detour(uintptr_t entry)
{
    bool r = g_group_orig(entry);
    Participant* p = tl_p;
    if (!p) return r;
    uint32_t g = p->group_counter++;
    if (!r) return false;
    if (lab_draw_skip(*reinterpret_cast<const uintptr_t*>(entry + 8))) return false; // counted like a refused vehicle
    bool mine;
    auto own = g_owner.find(entry);
    if (p->second_pass) {
        // only vehicles nobody drew: unassigned ones, and those of participants that were skipped
        if (g >= kMaxGroups) return false;
        if (own != g_owner.end() && own->second != p->index &&
            (g_parts[own->second]->state.load(std::memory_order_acquire) & 3) != kSkipped)
            return false;
        uint32_t old = g_claim[g].load(std::memory_order_relaxed);
        mine = old != g_stamp && g_claim[g].compare_exchange_strong(old, g_stamp, std::memory_order_acq_rel);
    } else if (own != g_owner.end()) {
        mine = own->second == p->index;
        if (mine && g < kMaxGroups) {
            // claimed like a first-come vehicle, so the update thread's second pass can never draw it again
            uint32_t old = g_claim[g].load(std::memory_order_relaxed);
            mine = old != g_stamp && g_claim[g].compare_exchange_strong(old, g_stamp, std::memory_order_acq_rel);
        }
    } else if (g < kMaxGroups) {
        uint32_t old = g_claim[g].load(std::memory_order_relaxed);
        mine = old != g_stamp && g_claim[g].compare_exchange_strong(old, g_stamp, std::memory_order_acq_rel);
    } else {
        mine = p->index == 0;
    }
    if (!mine) return false;
    close_segment(p);
    p->segs.emplace_back();
    Seg& s = p->segs.back();
    s.group = g;
    s.entry = entry;
    s.t0 = __rdtsc();
    snapshot(p, s.start);
    p->open = true;
    return true;
}

// called by the exit stub: the participant reaching the loop's end, or null (normal path)
extern "C" Participant* __fastcall rp_exit_participant() { return tl_p; }

// --- running one participant ------------------------------------------------------------------------------------
uint64_t rebase(uint64_t v, intptr_t delta, const Participant* p)
{
    if (v - g_lo < g_frame_size) return v + delta;
    if (v - g_list < kListBytes) return reinterpret_cast<uintptr_t>(p->list) + (v - g_list);
    if (v == g_evq) return reinterpret_cast<uintptr_t>(&p->ev);
    return v;
}

void prepare(Participant* p)
{
    // the shadow queues keep their arrays from run to run (no regrowing from empty, no heap traffic)
    Ring keep[kNQ];
    for (int q = 0; q < kNQ; q++) keep[q] = *reinterpret_cast<const Ring*>(p->list + kQueues[q].off);
    memcpy(p->list, reinterpret_cast<const void*>(g_list), kListBytes);
    for (int q = 0; q < kNQ; q++) {
        Ring* r = reinterpret_cast<Ring*>(p->list + kQueues[q].off);
        *r = Ring{keep[q].data, keep[q].cap, 0, 0, 0};
    }
    p->ev.head = p->ev.count = 0;
    p->group_counter = 0;
    p->segs.clear();
    p->open = false;
    p->cycles = p->start_delay = 0;
    p->second_pass = false;
}

__declspec(noinline) void run_participant(Participant* p)
{
    uint64_t t0 = __rdtsc();
    p->start_delay = t0 - g_go_tsc.load(std::memory_order_relaxed);
    uint8_t* raw = static_cast<uint8_t*>(_alloca(kCallRoom + g_frame_size + 64));
    uintptr_t clo = (reinterpret_cast<uintptr_t>(raw) + kCallRoom + 15) & ~uintptr_t(15);
    intptr_t delta = static_cast<intptr_t>(clo) - static_cast<intptr_t>(g_lo);
    memcpy(reinterpret_cast<void*>(clo), reinterpret_cast<const void*>(g_lo), g_frame_size);
    uint64_t* q = reinterpret_cast<uint64_t*>(clo);
    for (size_t i = 0; i < g_frame_size / 8; i++) q[i] = rebase(q[i], delta, p);
    Ctx c = g_main;
    for (int r = 0; r < 16; r++) c.gpr[r] = rebase(g_main.gpr[r], delta, p);
    p->clone = &c;
    tl_p = p;
    if (g_mode == kParallel && g_heaps_wanted && free_hook_live() && p->index < g_nheaps)
        tl_heap = g_heaps[p->index];
    g_switch_in(p); // runs the game's loop on the copied frame; returns when it reaches the loop's end
    tl_heap = nullptr;
    tl_p = nullptr;
    close_segment(p);
    p->cycles = __rdtsc() - t0;
}

std::mutex g_mu;
std::condition_variable g_cv;
std::atomic<uint64_t> g_gen{0}, g_wake{0};
std::atomic<int> g_done{0};
std::vector<HANDLE> g_workers;
uint64_t g_tsc_per_ms = 3000000;
constexpr uint64_t kSpinMs = 6;

DWORD WINAPI worker_main(void* arg)
{
    Participant* p = static_cast<Participant*>(arg);
    uint64_t seen = 0, seen_wake = 0;
    render_mt::SpinPolicy policy; // no spinning while wakes keep bringing no loop (render_mt_spin.h)
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(g_mu);
            g_cv.wait(lock, [&] { return g_gen.load() != seen || g_wake.load() != seen_wake; });
            seen_wake = g_wake.load();
        }
        // Waiting for the loop: pure spin for 50 us, then give the core to any ready thread (the physics pool runs at
        // the same time) between checks instead of holding it for up to kSpinMs.
        if (g_gen.load(std::memory_order_acquire) == seen && policy.spin()) {
            uint64_t start = __rdtsc(), deadline = start + kSpinMs * g_tsc_per_ms, hot = start + g_tsc_per_ms / 20;
            while (g_gen.load(std::memory_order_acquire) == seen) {
                uint64_t now = __rdtsc();
                if (now >= deadline) break;
                if (now < hot) _mm_pause();
                else SwitchToThread();
            }
        }
        if (g_gen.load(std::memory_order_acquire) == seen) { // no loop this time: sleep again
            policy.no_loop();
            continue;
        }
        policy.loop();
        seen = g_gen.load();
        // Too late for this run (the update thread already drew this participant's vehicles): nothing to do.
        uint64_t expected = run_state(seen, kPending);
        if (!p->state.compare_exchange_strong(expected, run_state(seen, kRunning), std::memory_order_acq_rel)) continue;
        run_participant(p);
        g_done.fetch_add(1, std::memory_order_acq_rel);
    }
}

extern "C" void __fastcall rp_prep_begins()
{
    if (g_mode != kParallel || g_disabled.load(std::memory_order_relaxed)) return;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_wake.fetch_add(1);
    }
    g_cv.notify_all();
}

void assign_owners(int n)
{
    g_owner.clear();
    if (n <= 1 || g_cost.empty()) return;
    std::vector<std::pair<double, uintptr_t>> v;
    v.reserve(g_cost.size());
    for (const auto& c : g_cost) v.emplace_back(c.second, c.first);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    double load[64] = {};
    for (const auto& c : v) {
        int k = 0;
        for (int i = 1; i < n; i++)
            if (load[i] < load[k]) k = i;
        g_owner[c.second] = k;
        load[k] += c.first;
    }
}

// --- merge ----------------------------------------------------------------------------------------------------------
struct SegRef {
    uint32_t group;
    const Participant* p;
    const Seg* s;
};
std::vector<SegRef> g_order;

void update_costs()
{
    std::unordered_map<uintptr_t, double> next;
    next.reserve(g_order.size() * 2);
    for (const auto& r : g_order) {
        auto it = g_cost.find(r.s->entry);
        double c = double(r.s->cycles);
        next[r.s->entry] = it == g_cost.end() ? c : 0.5 * it->second + 0.5 * c;
    }
    g_cost.swap(next);
}

void move_records(Ring* dst, Resize_t resize, uint32_t rec, int qi, bool events)
{
    uint64_t total = 0;
    for (const SegRef& r : g_order) total += r.s->end[qi] - r.s->start[qi];
    if (!total) return;
    if (dst->count + total > dst->cap) {
        uint64_t want = std::max<uint64_t>({uint64_t(dst->cap) * 2, dst->count + total, 0x20});
        resize(dst, static_cast<uint32_t>(want));
    }
    for (const SegRef& r : g_order) {
        const Ring* src = events ? &r.p->ev : reinterpret_cast<const Ring*>(r.p->list + kQueues[qi].off);
        for (uint32_t i = r.s->start[qi]; i < r.s->end[qi]; i++) {
            const uint8_t* from = reinterpret_cast<const uint8_t*>(src->data) + size_t((src->head + i) % src->cap) * rec;
            uint8_t* to = reinterpret_cast<uint8_t*>(dst->data) + size_t((dst->head + dst->count) % dst->cap) * rec;
            memcpy(to, from, rec);
            dst->count++;
        }
    }
}

// anything in a shadow outside the queue headers that differs from the real list = a write we didn't expect
bool shadow_clean(const Participant* p, size_t* where)
{
    const uint8_t* real = reinterpret_cast<const uint8_t*>(g_list);
    for (size_t i = 0; i < kListBytes; i++) {
        if (p->list[i] == real[i]) continue;
        bool header = false;
        for (const QueueDef& q : kQueues) header |= i >= q.off && i < q.off + sizeof(Ring);
        if (!header) {
            *where = i;
            return false;
        }
    }
    return true;
}

void reset_shadows(Participant* p)
{
    // records were moved (memcpy, ownership of their sub-arrays included): keep the arrays for the next run, empty
    for (const QueueDef& q : kQueues) {
        Ring* r = reinterpret_cast<Ring*>(p->list + q.off);
        r->head = r->count = 0;
    }
    p->ev.head = p->ev.count = 0;
}

// --- stats ------------------------------------------------------------------------------------------------------------
struct Stats {
    uint64_t runs = 0, original = 0, cycles = 0, merge_cycles = 0, groups = 0, records = 0, events = 0, busiest = 0;
    uint64_t work = 0, delay = 0, assigned = 0, claimed = 0;
    uint64_t skipped = 0, skipped_runs = 0; // workers that started too late, and the runs that had any
} g_st;
ULONGLONG g_window = 0;
uint64_t g_window_tsc = 0;
void census_log(double cyc_ms); // below

void maybe_log()
{
    if (g_direct_ab_ms) {
        static uint64_t last = 0;
        const uint64_t now = GetTickCount64();
        if (now - last >= 5000) {
            last = now;
            swlog("prep direct 5s: A/B, phase %s (ON = the game's own render prep loop with one participant)",
                  direct_phase() ? "ON" : "off");
        }
    }
    ULONGLONG now = GetTickCount64();
    if (!g_window) {
        g_window = now;
        g_window_tsc = __rdtsc();
        return;
    }
    if (now - g_window < 5000) return;
    double secs = (now - g_window) / 1000.0, cyc_ms = double(__rdtsc() - g_window_tsc) / (secs * 1000.0);
    uint64_t n = g_st.runs ? g_st.runs : 1;
    swlog("render prep loop 5s: %s on %d threads, %.0f runs/s (%.0f/s original loop), %.3f ms/run (merge %.3f ms, busiest thread %.3f ms), "
          "%.0f vehicles, %.0f records, %.0f events per run",
          g_mode == kParallel ? "parallel" : "single", g_mode == kParallel ? g_threads : 1, g_st.runs / secs, g_st.original / secs,
          g_st.cycles / cyc_ms / n, g_st.merge_cycles / cyc_ms / n, g_st.busiest / cyc_ms / n, double(g_st.groups) / n, double(g_st.records) / n,
          double(g_st.events) / n);
    if (g_mode == kParallel)
        swlog("  balance: busiest thread %.0f%% of the average, slowest start %.3f ms after go; %.0f vehicles assigned from last tick's times, %.0f "
              "claimed first-come",
              g_st.work ? 100.0 * g_st.busiest * g_threads / g_st.work : 0.0, g_st.delay / cyc_ms / n, double(g_st.assigned) / n, double(g_st.claimed) / n);
    if (g_mode == kParallel && g_st.skipped)
        swlog("  late workers: %.0f run(s) of %.0f had workers that hadn't started 1 ms after go (no free core); %.0f skipped, "
              "their vehicles drawn by the update thread instead of waited for",
              double(g_st.skipped_runs), double(n), double(g_st.skipped));
    census_log(cyc_ms);
    if (g_mode == kParallel)
        swlog("  heaps: %s, %.0f allocations/run from the threads' own heaps", g_heaps_wanted ? (free_hook_live() ? "own heap per thread" : "WAITING for the _aligned_free hook") : "off (prep_heaps=0)",
              double(g_arena_allocs.exchange(0)) / n);
    g_st = Stats{};
    g_window = now;
    g_window_tsc = __rdtsc();
}

struct CenTier {
    uint64_t vehicles = 0, records = 0, events = 0, cycles = 0, q[kNQ] = {};
};
CenTier g_cen[3]; // 0 Tier I, 1 Tier P, 2 not running / unknown
uint64_t g_cen_runs = 0;

constexpr int kReuseWords = 0x3c0 / 4; // the largest record's 4-byte words
struct ReuseAcc {
    uint64_t records = 0, same = 0, same_loose = 0, vehicles = 0, veh_same = 0, cyc = 0, cyc_same = 0;
    uint64_t q_rec[kNQ] = {}, q_same[kNQ] = {};
    // which words of a differing record differ (count), and the last differing pair seen (previous, current)
    uint32_t w_diff[kNQ][kReuseWords] = {}, w_prev[kNQ][kReuseWords] = {}, w_cur[kNQ][kReuseWords] = {};
};
ReuseAcc g_reuse[3];
bool g_reuse_census = false;
std::unordered_map<uintptr_t, std::vector<uint8_t>> g_reuse_prev, g_reuse_next;

void census_reuse(const SegRef& r, int t)
{
    const Seg& s = *r.s;
    std::vector<uint8_t> cur;
    size_t bytes = 0;
    for (int q = 0; q < kNQ; q++) bytes += size_t(s.end[q] - s.start[q]) * kQueues[q].rec;
    cur.reserve(bytes + kNQ * 4);
    for (int q = 0; q < kNQ; q++) { // layout: per queue a u32 count, then the records
        const uint32_t n = s.end[q] - s.start[q];
        cur.insert(cur.end(), reinterpret_cast<const uint8_t*>(&n), reinterpret_cast<const uint8_t*>(&n) + 4);
        const Ring* src = reinterpret_cast<const Ring*>(r.p->list + kQueues[q].off);
        for (uint32_t i = s.start[q]; i < s.end[q]; i++) {
            const uint8_t* rec = reinterpret_cast<const uint8_t*>(src->data) + size_t(i % src->cap) * kQueues[q].rec;
            cur.insert(cur.end(), rec, rec + kQueues[q].rec);
        }
    }
    ReuseAcc& a = g_reuse[t];
    a.vehicles++;
    a.cyc += s.cycles;
    auto it = g_reuse_prev.find(s.entry);
    bool all = it != g_reuse_prev.end() && it->second.size() == cur.size();
    size_t po = 0, co = 0;
    for (int q = 0; q < kNQ; q++) {
        uint32_t n = 0, pn = 0;
        memcpy(&n, cur.data() + co, 4);
        co += 4;
        const bool have = it != g_reuse_prev.end() && po + 4 <= it->second.size();
        if (have) memcpy(&pn, it->second.data() + po, 4), po += 4;
        const uint32_t rec = kQueues[q].rec;
        for (uint32_t i = 0; i < n; i++) {
            a.records++, a.q_rec[q]++;
            const uint8_t* c = cur.data() + co + size_t(i) * rec;
            const bool cmp = have && i < pn && po + size_t(i + 1) * rec <= it->second.size();
            const uint8_t* pr = cmp ? it->second.data() + po + size_t(i) * rec : nullptr;
            const bool eq = cmp && memcmp(c, pr, rec) == 0;
            const bool eql = cmp && memcmp(c, pr, rec - 8) == 0;
            if (eq) a.same++, a.q_same[q]++;
            else if (cmp)
                for (uint32_t w = 0; w < rec / 4 && w < uint32_t(kReuseWords); w++) {
                    uint32_t x, y;
                    memcpy(&x, pr + 4 * w, 4), memcpy(&y, c + 4 * w, 4);
                    if (x != y) a.w_diff[q][w]++, a.w_prev[q][w] = x, a.w_cur[q][w] = y;
                }
            if (eql) a.same_loose++;
            all = all && eql;
        }
        all = all && n == pn;
        co += size_t(n) * rec;
        if (have) po += size_t(pn) * rec;
    }
    if (all) a.veh_same++, a.cyc_same += s.cycles;
    g_reuse_next[s.entry] = std::move(cur);
}

void census_fold()
{
    g_cen_runs++;
    for (const SegRef& r : g_order) {
        const Seg& s = *r.s;
        int t = 2;
        if (rd_entry_type(s.entry) == 5) {
            const int vt = census_vehicle_tier(*reinterpret_cast<const uintptr_t*>(s.entry + 8));
            if (vt == 0 || vt == 1) t = vt;
        }
        if (g_reuse_census) census_reuse(r, t);
        CenTier& c = g_cen[t];
        c.vehicles++;
        c.cycles += s.cycles;
        c.events += s.end[kEv] - s.start[kEv];
        for (int q = 0; q < kNQ; q++) {
            c.q[q] += s.end[q] - s.start[q];
            c.records += s.end[q] - s.start[q];
        }
    }
    g_reuse_prev.swap(g_reuse_next);
    g_reuse_next.clear();
}

void census_log(double cyc_ms)
{
    if (!g_cen_runs) return;
    const double n = double(g_cen_runs);
    uint64_t rec = 0, cyc = 0;
    for (const CenTier& c : g_cen) rec += c.records, cyc += c.cycles;
    static const char* const kName[3] = {"Tier I", "Tier P", "not running (F) / unknown"};
    for (int t = 0; t < 3; t++) {
        const CenTier& c = g_cen[t];
        std::string qs;
        for (int q = 0; q < kNQ; q++) {
            if (!c.q[q]) continue;
            char buf[48];
            snprintf(buf, sizeof buf, "%s+0x%x:%.0f", qs.empty() ? "" : " ", kQueues[q].off, c.q[q] / n);
            qs += buf;
        }
        swlog("render census 5s: %-26s %5.1f vehicles, %6.0f records (%4.1f%%), %4.0f events, draw %.3f thread-ms (%4.1f%%) per run; "
              "records by queue: %s",
              kName[t], c.vehicles / n, c.records / n, rec ? 100.0 * c.records / rec : 0.0, c.events / n, c.cycles / cyc_ms / n,
              cyc ? 100.0 * c.cycles / cyc : 0.0, qs.empty() ? "none" : qs.c_str());
    }
    swlog("render census 5s: G-C4 upper bound (Tier P + F, %llu runs): %.0f%% of records, %.0f%% of draw time",
          static_cast<unsigned long long>(g_cen_runs), rec ? 100.0 * (g_cen[1].records + g_cen[2].records) / rec : 0.0,
          cyc ? 100.0 * (g_cen[1].cycles + g_cen[2].cycles) / cyc : 0.0);
    for (int t = 0; t < 3; t++) {
        const ReuseAcc& a = g_reuse[t];
        if (!a.records) continue;
        std::string qs;
        for (int q = 0; q < kNQ; q++) {
            if (a.q_rec[q] < n) continue; // under one record per run
            char buf[40];
            snprintf(buf, sizeof buf, "%s+0x%x:%.0f%%", qs.empty() ? "" : " ", kQueues[q].off, 100.0 * a.q_same[q] / a.q_rec[q]);
            qs += buf;
        }
        swlog("render reuse 5s: %-26s records identical to the previous prep %.1f%% (%.1f%% without their last 8 bytes); whole "
              "vehicles identical %.1f%% of %.1f, their draw %.3f of %.3f thread-ms per run; by queue %s",
              kName[t], 100.0 * a.same / a.records, 100.0 * a.same_loose / a.records, a.vehicles ? 100.0 * a.veh_same / a.vehicles : 0.0,
              a.vehicles / n, a.cyc_same / cyc_ms / n, a.cyc / cyc_ms / n, qs.empty() ? "-" : qs.c_str());
        for (int q = 0; q < kNQ; q++) { // the queues with many differing records: which words differ
            const uint64_t differ = a.q_rec[q] - a.q_same[q];
            if (differ < 20 * n) continue;
            int order[kReuseWords];
            const int words = int(std::min<uint32_t>(kQueues[q].rec / 4, kReuseWords));
            for (int w = 0; w < words; w++) order[w] = w;
            std::sort(order, order + words, [&](int x, int y) { return a.w_diff[q][x] > a.w_diff[q][y]; });
            std::string ws;
            for (int k = 0; k < words && k < 12 && a.w_diff[q][order[k]]; k++) {
                const int w = order[k];
                float fp, fc;
                memcpy(&fp, &a.w_prev[q][w], 4), memcpy(&fc, &a.w_cur[q][w], 4);
                char buf[96];
                snprintf(buf, sizeof buf, " +0x%x %.0f%% (%08x %g -> %08x %g)", 4 * w, 100.0 * a.w_diff[q][w] / differ, a.w_prev[q][w], fp,
                         a.w_cur[q][w], fc);
                ws += buf;
            }
            swlog("render reuse 5s: %-26s queue +0x%x (%u-byte records, %.0f differ per run): words differing%s", kName[t], kQueues[q].off,
                  kQueues[q].rec, double(differ) / n, ws.c_str());
        }
    }
    for (ReuseAcc& a : g_reuse) a = ReuseAcc{};
    for (CenTier& c : g_cen) c = CenTier{};
    g_cen_runs = 0;
}

// --- the loop -------------------------------------------------------------------------------------------------------
bool g_frame_bad_logged = false;

extern "C" int __fastcall rp_run(Ctx* c)
{
    unseen_prep_begin(c->gpr[R13]); // nothing unless [render] unseen_far is set; the original loop below uses it too
    if (g_mode == kOff || g_disabled.load(std::memory_order_relaxed)) return 0;
    if (direct_phase()) {
        g_st.original++;
        maybe_log();
        return 0;
    }
    uint64_t t0 = __rdtsc();
    g_main = *c;
    g_lo = c->gpr[RSP];
    g_list = c->gpr[R13];
    bool ok = c->gpr[RBP] == g_lo + kRbpFromRsp;
    if (ok) g_evq = *reinterpret_cast<const uint64_t*>(c->gpr[RBP] + kEventSlot);
    ok = ok && g_list && g_evq && !(g_evq - g_lo < g_frame_size);
    if (!ok) {
        if (!g_frame_bad_logged) {
            g_frame_bad_logged = true;
            swlog("render prep loop: the frame isn't laid out as expected (rbp %llx rsp %llx list %llx events %llx); running the original loop",
                  static_cast<unsigned long long>(c->gpr[RBP]), static_cast<unsigned long long>(g_lo), static_cast<unsigned long long>(g_list),
                  static_cast<unsigned long long>(g_evq));
        }
        g_st.original++;
        maybe_log();
        return 0;
    }
    // the update thread runs participant 0 on its own stack: the copied frame plus room for the loop's calls
    ULONG_PTR stack_lo = 0, stack_hi = 0;
    GetCurrentThreadStackLimits(&stack_lo, &stack_hi);
    if (reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()) - stack_lo < kCallRoom + g_frame_size + 128 * 1024) {
        if (!g_frame_bad_logged) {
            g_frame_bad_logged = true;
            swlog("render prep loop: only %llu KB of stack left on the update thread; running the original loop",
                  static_cast<unsigned long long>((reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()) - stack_lo) / 1024));
        }
        g_st.original++;
        maybe_log();
        return 0;
    }
    g_stamp++;
    if (g_stamp == 0) g_stamp = 1; // 0 = never claimed
    int n = g_mode == kParallel ? g_threads : 1;
    for (int i = 0; i < n; i++) prepare(g_parts[i]);
    assign_owners(n);
    // this run's generation (only this thread advances g_gen); workers take it with a compare-exchange
    const uint64_t gen = g_gen.load(std::memory_order_relaxed) + 1;
    g_parts[0]->state.store(run_state(gen, kRunning), std::memory_order_relaxed);
    for (int i = 1; i < n; i++) g_parts[i]->state.store(run_state(gen, kPending), std::memory_order_release);

    g_go_tsc.store(__rdtsc(), std::memory_order_relaxed);
    if (n > 1) {
        g_done.store(0);
        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_gen.fetch_add(1, std::memory_order_release); // spinning workers start at once; sleeping ones are woken
        }
        g_cv.notify_all();
    }
    run_participant(g_parts[0]); // the update thread is participant 0
    if (n > 1) {
        // A worker that hasn't started 1 ms after the go found no free core (Windows can leave a woken thread waiting
        // a whole scheduler quantum, ~16 ms, while other programs use every core). It is skipped instead of waited
        // for, and the update thread draws its vehicles in a second pass. Workers start ~0.02 ms after the go
        // normally, so ordinary ticks never get here.
        Participant* p0 = g_parts[0];
        auto pending = [n, gen] {
            for (int i = 1; i < n; i++)
                if (g_parts[i]->state.load(std::memory_order_acquire) == run_state(gen, kPending)) return true;
            return false;
        };
        while (pending() && __rdtsc() - g_go_tsc.load(std::memory_order_relaxed) < g_tsc_per_ms) _mm_pause();
        int skipped = 0;
        if (p0->group_counter < kMaxGroups) // every vehicle has a claim slot, so none can be drawn twice
            for (int i = 1; i < n; i++) {
                uint64_t expected = run_state(gen, kPending);
                if (g_parts[i]->state.compare_exchange_strong(expected, run_state(gen, kSkipped), std::memory_order_acq_rel))
                    skipped++;
            }
        if (skipped) {
            const uint64_t first_cycles = p0->cycles, first_delay = p0->start_delay;
            p0->group_counter = 0;
            p0->second_pass = true;
            run_participant(p0);
            p0->second_pass = false;
            p0->cycles += first_cycles;
            p0->start_delay = first_delay;
            g_st.skipped += skipped;
            g_st.skipped_runs++;
        }
        int running = 0;
        for (int i = 1; i < n; i++)
            if (g_parts[i]->state.load(std::memory_order_acquire) == run_state(gen, kRunning)) running++;
        wait_for_workers("render prep", [running] { return g_done.load(std::memory_order_acquire) == running; });
    }

    uint64_t tm = __rdtsc();
    g_order.clear();
    uint64_t busiest = 0, work = 0, delay = 0;
    for (int i = 0; i < n; i++) {
        busiest = std::max(busiest, g_parts[i]->cycles);
        work += g_parts[i]->cycles;
        if (i) delay = std::max(delay, g_parts[i]->start_delay);
        for (const Seg& s : g_parts[i]->segs) g_order.push_back(SegRef{s.group, g_parts[i], &s});
    }
    std::sort(g_order.begin(), g_order.end(), [](const SegRef& a, const SegRef& b) { return a.group < b.group; });
    for (int i = 0; i < n; i++) {
        size_t where = 0;
        if (!shadow_clean(g_parts[i], &where) && !g_disabled.exchange(true))
            swlog("render prep loop: participant %d changed the render list at +0x%zx outside the known queues; switching off after this tick", i, where);
    }
    uint64_t records = 0;
    for (int q = 0; q < kNQ; q++) {
        Ring* dst = reinterpret_cast<Ring*>(g_list + kQueues[q].off);
        uint32_t before = dst->count;
        move_records(dst, g_resize[q], kQueues[q].rec, q, false);
        records += dst->count - before;
    }
    Ring* evq = reinterpret_cast<Ring*>(g_evq);
    uint32_t ev_before = evq->count;
    move_records(evq, g_ev_resize, 8, kEv, true);
    for (int i = 0; i < n; i++) reset_shadows(g_parts[i]);
    uint64_t assigned = 0;
    for (const SegRef& r : g_order) assigned += g_owner.count(r.s->entry);
    if (lab_census()) census_fold();
    update_costs();
    unseen_prep_end(g_list);

    g_st.runs++;
    g_st.cycles += __rdtsc() - t0;
    g_st.merge_cycles += __rdtsc() - tm;
    g_st.busiest += busiest;
    g_st.work += work;
    g_st.delay += delay;
    g_st.assigned += assigned;
    g_st.claimed += g_order.size() - assigned;
    g_st.groups += g_order.size();
    g_st.records += records;
    g_st.events += evq->count - ev_before;
    maybe_log();
    return 1;
}

// --- machine code ------------------------------------------------------------------------------------------------------
struct Asm {
    uint8_t* p;
    void b(std::initializer_list<uint8_t> v)
    {
        for (uint8_t x : v) *p++ = x;
    }
    void d32(uint32_t v)
    {
        memcpy(p, &v, 4);
        p += 4;
    }
    void d64(uint64_t v)
    {
        memcpy(p, &v, 8);
        p += 8;
    }
    void mem(int r, int base, int32_t disp)
    {
        *p++ = uint8_t(0x80 | ((r & 7) << 3) | (base & 7));
        if ((base & 7) == 4) *p++ = 0x24;
        d32(static_cast<uint32_t>(disp));
    }
    void mov_store(int base, int32_t disp, int reg) // mov [base+disp], reg64
    {
        *p++ = uint8_t(0x48 | (reg >= 8 ? 4 : 0) | (base >= 8 ? 1 : 0));
        *p++ = 0x89;
        mem(reg, base, disp);
    }
    void mov_load(int reg, int base, int32_t disp) // mov reg64, [base+disp]
    {
        *p++ = uint8_t(0x48 | (reg >= 8 ? 4 : 0) | (base >= 8 ? 1 : 0));
        *p++ = 0x8B;
        mem(reg, base, disp);
    }
    void movdqu(bool store, int x, int base, int32_t disp) // movdqu [base+disp], xmm / xmm, [base+disp]
    {
        *p++ = 0xF3;
        if (x >= 8 || base >= 8) *p++ = uint8_t(0x40 | (x >= 8 ? 4 : 0) | (base >= 8 ? 1 : 0));
        *p++ = 0x0F;
        *p++ = store ? 0x7F : 0x6F;
        mem(x, base, disp);
    }
    void mov_rax(uint64_t v) { b({0x48, 0xB8}), d64(v); }
    void jmp_abs(uint64_t v) { b({0xFF, 0x25, 0, 0, 0, 0}), d64(v); }
    uint8_t* align()
    {
        while (reinterpret_cast<uintptr_t>(p) & 15) *p++ = 0xCC;
        return p;
    }
};

constexpr int32_t kCtxAt = 0x20, kStubFrame = 0x200;

uint8_t* make_entry_stub(Asm& a)
{
    uint8_t* start = a.align();
    a.b({0x48, 0x81, 0xEC}), a.d32(kStubFrame);
    for (int r = 0; r < 16; r++)
        if (r != RSP) a.mov_store(RSP, kCtxAt + 8 * r, r);
    a.b({0x48, 0x8D, 0x84, 0x24}), a.d32(kStubFrame);
    a.mov_store(RSP, kCtxAt + 8 * RSP, RAX);
    for (int x = 0; x < 16; x++) a.movdqu(true, x, RSP, kCtxAt + 0x80 + 16 * x);
    a.b({0x48, 0x8D, 0x8C, 0x24}), a.d32(kCtxAt);
    a.mov_rax(reinterpret_cast<uint64_t>(&rp_run));
    a.b({0xFF, 0xD0});
    a.b({0x85, 0xC0});
    a.b({0x0F, 0x85}); uint8_t* jdone = a.p; a.d32(0); // jnz done
    // original loop: every register back, replay the patched instruction
    for (int x = 0; x < 16; x++) a.movdqu(false, x, RSP, kCtxAt + 0x80 + 16 * x);
    for (int r = 1; r < 16; r++)
        if (r != RSP) a.mov_load(r, RSP, kCtxAt + 8 * r);
    a.mov_load(RAX, RSP, kCtxAt);
    a.b({0x48, 0x81, 0xC4}), a.d32(kStubFrame);
    a.b({0x48, 0x8D, 0x95, 0x50, 0x03, 0x00, 0x00});
    a.jmp_abs(live(kLoopEntryNext));
    // done: callee-saved registers are still the entry's (rp_run keeps them); reload the loop's constants
    uint8_t* done = a.p;
    int32_t rel = static_cast<int32_t>(done - (jdone + 4));
    memcpy(jdone, &rel, 4);
    a.b({0x48, 0x81, 0xC4}), a.d32(kStubFrame);
    a.mov_rax(live(kConstXmm10));
    a.b({0xF3, 0x44, 0x0F, 0x10, 0x10});
    a.mov_rax(live(kConstXmm11));
    a.b({0xF3, 0x44, 0x0F, 0x10, 0x18});
    a.b({0x49, 0x8D, 0x8F, 0x78, 0x07, 0x00, 0x00});
    a.jmp_abs(live(kLoopExitNext));
    return start;
}

uint8_t* make_exit_stub(Asm& a)
{
    uint8_t* start = a.align();
    a.b({0x48, 0x83, 0xEC, 0x20});
    a.mov_rax(reinterpret_cast<uint64_t>(&rp_exit_participant));
    a.b({0xFF, 0xD0});
    a.b({0x48, 0x83, 0xC4, 0x20});
    a.b({0x48, 0x85, 0xC0});
    a.b({0x74, 0x0F});
    a.b({0x48, 0x89, 0xC1});
    a.mov_rax(reinterpret_cast<uint64_t>(g_switch_out)); // 10 bytes
    a.b({0xFF, 0xE0});
    a.b({0x49, 0x8D, 0x8F, 0x78, 0x07, 0x00, 0x00});
    a.jmp_abs(live(kLoopExitNext));
    return start;
}

uint8_t* make_switch_in(Asm& a)
{
    uint8_t* start = a.align();
    a.b({0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57});
    a.b({0x48, 0x81, 0xEC}), a.d32(0xA8);
    for (int x = 6; x < 16; x++) a.movdqu(true, x, RSP, 16 * (x - 6));
    a.mov_store(RCX, 0, RSP);
    a.mov_load(RAX, RCX, 8);
    for (int x = 0; x < 16; x++) a.movdqu(false, x, RAX, 0x80 + 16 * x);
    for (int r = 1; r < 16; r++)
        if (r != RSP) a.mov_load(r, RAX, 8 * r);
    a.mov_load(RSP, RAX, 8 * RSP);
    a.mov_load(RAX, RAX, 0);
    a.b({0x48, 0x8D, 0x95, 0x50, 0x03, 0x00, 0x00});
    a.jmp_abs(live(kLoopEntryNext));
    return start;
}

uint8_t* make_switch_out(Asm& a)
{
    uint8_t* start = a.align();
    a.mov_load(RSP, RCX, 0);
    for (int x = 6; x < 16; x++) a.movdqu(false, x, RSP, 16 * (x - 6));
    a.b({0x48, 0x81, 0xC4}), a.d32(0xA8);
    a.b({0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5F, 0x5E, 0x5D, 0x5B});
    a.b({0xC3});                                      // ret
    return start;
}

void* g_prep_tramp = nullptr;
uint8_t* make_prep_stub(Asm& a, uint8_t** end)
{
    uint8_t* start = a.align();
    a.b({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});
    a.b({0x48, 0x83, 0xEC, 0x68});
    for (int x = 0; x < 4; x++) a.movdqu(true, x, RSP, 0x20 + 16 * x);
    a.mov_rax(reinterpret_cast<uint64_t>(&rp_prep_begins));
    a.b({0xFF, 0xD0});
    for (int x = 0; x < 4; x++) a.movdqu(false, x, RSP, 0x20 + 16 * x);
    a.mov_rax(reinterpret_cast<uint64_t>(&g_prep_tramp));
    a.b({0x48, 0x83, 0xC4, 0x68});
    a.b({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});
    a.b({0x48, 0xFF, 0x20});
    *end = a.p;
    return start;
}
const uint8_t* prep_stub_info(stub_frame::Table& t)
{
    namespace u = swml4::patch::unwind;
    return t.info(stub_frame::Codes{}.alloc(10, 0x68).push(6, u::r9).push(4, u::r8).push(2, u::rdx).push(1, u::rcx), 10);
}

uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(gran - 1);
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return static_cast<uint8_t*>(p);
        }
    return nullptr;
}

bool patch_jump(uintptr_t at, const uint8_t* expect, uint8_t* to)
{
    uint8_t* site = reinterpret_cast<uint8_t*>(live(at));
    int64_t rel = reinterpret_cast<intptr_t>(to) - static_cast<intptr_t>(live(at) + 5);
    if (memcmp(site, expect, 7) != 0 || rel < INT32_MIN || rel > INT32_MAX) return false;
    uint8_t code[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
    int32_t r = static_cast<int32_t>(rel);
    memcpy(code + 1, &r, 4);
    DWORD old;
    if (!VirtualProtect(site, 7, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(site, code, 7); // mod init: before the game's loop runs
    VirtualProtect(site, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 7);
    return true;
}

// The private heaps and the _aligned_malloc / _aligned_realloc (/ _aligned_free) hooks: one heap per render prep
// participant (prep = parallel render prep with prep_heaps=1), plus one for the vehicle / world serializer
// (serialize.cpp, [serialize] private_heap=1), which runs whatever the render prep mode.
bool setup_heaps(const std::wstring& ini, bool prep, bool own_free = false)
{
    bool ser = GetPrivateProfileIntW(L"serialize", L"private_heap", 1, ini.c_str()) != 0;
    g_upd_pool = GetPrivateProfileIntW(L"heap", L"update_pool", 0, ini.c_str()) != 0;
    g_big_mode = std::min(3, int(GetPrivateProfileIntW(L"render", L"big_pool", 1, ini.c_str())));
    g_big_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"render", L"big_pool_period_s", 60, ini.c_str()));
    if (dedicated_server()) g_big_mode = 0; // nothing rendered there: render prep's blocks are what it's for
    if (!prep && !ser && !g_upd_pool && !g_big_mode) return false;
    if (prep)
        for (int i = 0; i < g_threads && i < 62; i++)
            if (HANDLE h = HeapCreate(0, 1 << 20, 0)) g_heaps[g_nheaps++] = h;
    if (prep && g_nheaps != g_threads) return false;
    if (ser) {
        g_block_cache = GetPrivateProfileIntW(L"serialize", L"block_cache", 1, settings_ini()) != 0;
        if ((g_ser_heap = HeapCreate(0, 1 << 20, 0))) {
            g_heaps[g_nheaps++] = g_ser_heap; // blocks too big for the pool
            g_heaps[g_nheaps++] = kPoolMarker;
        }
    }
    if (g_upd_pool && (!g_nheaps || g_heaps[g_nheaps - 1] != kPoolMarker)) g_heaps[g_nheaps++] = kPoolMarker;
    if (g_big_mode && g_nheaps < int(std::size(g_heaps))) g_heaps[g_nheaps++] = kBigMarker;
    else if (g_big_mode) g_big_mode = 0; // no room to recognise its blocks: off
    bool ok = hook_game(kAlignedMalloc, reinterpret_cast<void*>(&amalloc_detour), reinterpret_cast<void**>(&g_amalloc_orig)) &&
              hook_game(kAlignedRealloc, reinterpret_cast<void*>(&arealloc_detour), reinterpret_cast<void**>(&g_arealloc_orig));
    // render_scratch.cpp installs before this file (link order) and hooks _aligned_free only when it runs; it stays off on
    // some builds (1.15.28 changed its call sites) or when its sites don't match: then the private heaps' blocks must
    // still come back through our own free hook, never the CRT's
    uintptr_t scratch_detour = 0, scratch_next = 0;
    const bool scratch_frees = GetPrivateProfileIntW(L"render", L"scratch_buffers", 1, ini.c_str()) != 0 &&
                               scratch_free_hook(&scratch_detour, &scratch_next);
    if (ok && (own_free || !scratch_frees)) {
        // render_scratch.cpp doesn't hook _aligned_free (scratch_buffers=0, off on this build, or a dedicated server):
        // do it here
        ok = hook_game(kGameFree, reinterpret_cast<void*>(&afree_detour), reinterpret_cast<void**>(&g_afree_orig));
        if (ok) rp_free_hook_live();
    }
    if (!ok) {
        swlog("private heaps: hooking _aligned_malloc / _aligned_realloc FAILED; shared heap");
        g_ser_heap = nullptr;
        g_upd_pool = false;
        g_big_mode = 0;
        return false;
    }
    if (g_big_mode) {
        const bool big_ok = swml()->on_loop(swml_self(), [](void*) {
                if (!tl_big && free_hook_live()) tl_big = true;
                static uint64_t last = 0;
                const uint64_t now = GetTickCount64();
                if (!last) last = now;
                if (now - last < 5000) return;
                last = now;
                if (g_big_mode == 3) {
                    char h[256];
                    int o = 0;
                    for (int c = 0; c <= kBigClasses; c++)
                        o += snprintf(h + o, sizeof h - o, " %s%lluK:%llu", c == kBigClasses ? ">" : "<=",
                                      (unsigned long long)((kBigMin << std::min(c, kBigClasses - 1)) >> 10),
                                      (unsigned long long)g_big_hist[c].exchange(0));
                    swlog("big pool 5s: count only, %llu update-thread blocks >= 64 KB (%.1f MB),%s",
                          (unsigned long long)g_big_seen.exchange(0), g_big_bytes.exchange(0) / 1048576.0, h);
                    return;
                }
                swlog("big pool 5s: %s, phase %s, %llu from the cache, %llu new, %llu kept on free, %llu released; %.1f MB cached",
                      g_big_mode == 2 ? "A/B" : "on", big_phase() ? "ON" : "off", (unsigned long long)g_bigp.hits.exchange(0),
                      (unsigned long long)g_bigp.fresh.exchange(0), (unsigned long long)g_bigp.kept.exchange(0),
                      (unsigned long long)g_bigp.released.exchange(0), g_bigp.cached.load() / 1048576.0);
            }, nullptr, nullptr, nullptr);
        if (!big_ok) g_big_mode = 0;
        swlog(g_big_mode ? "big pool: %s (the update thread's blocks >= 64 KB recycled by size class; \"big pool 5s\" lines)"
                         : "big pool: no game loop events; off", g_big_mode == 3 ? "count only" : g_big_mode == 2 ? "A/B" : "on");
    }
    if (g_upd_pool) {
        // the update thread's flag: set once the _aligned_free hook (render_scratch's or ours) is in place
        bool loop_ok = swml()->on_loop(swml_self(), [](void*) {
                if (!tl_upd && free_hook_live()) tl_upd = true;
                static uint64_t last = 0;
                uint64_t now = GetTickCount64();
                if (!last) last = now;
                if (now - last < 30000) return;
                last = now;
                uint32_t slabs;
                uint64_t blocks;
                rp_serialize_pool_stats(&slabs, &blocks);
                swlog("update pool 30s: %llu blocks from the pool (%.0f/s), %llu too big (to the CRT); pools now %u slabs, %llu live blocks",
                      (unsigned long long)g_upd_allocs.load(), g_upd_allocs.load() / 30.0,
                      (unsigned long long)g_upd_fallback.load(), slabs, (unsigned long long)blocks);
                g_upd_allocs.store(0);
                g_upd_fallback.store(0);
            }, nullptr, nullptr, nullptr);
        if (!loop_ok) g_upd_pool = false;
        swlog(g_upd_pool ? "update pool: the update thread's small _aligned_malloc blocks from its slab pool (\"update pool 30s\" lines)"
                         : "update pool: no game loop events; off");
    }
    return prep;
}

bool frame_from_prologue()
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(live(kRenderPrep));
    uint32_t locals = 0;
    if (!p || !render_code::frame_locals(p, kRbpFromRsp, &locals)) return false;
    g_frame_size = size_t(locals) + 0x40 + 8 + 15 * 8;
    return true;
}

bool install()
{
    std::wstring ini = settings_ini();
    wchar_t mode[32];
    GetPrivateProfileStringW(L"render", L"parallel_prep", L"parallel", mode, 32, ini.c_str());
    g_mode = !_wcsicmp(mode, L"single") ? kSingle : !_wcsicmp(mode, L"parallel") ? kParallel : kOff;
    if (!mt_area(L"rendering")) g_mode = kOff; // [multithreading] rendering=0
    if (lab_census()) g_direct_ab_ms = 1000ull * GetPrivateProfileIntW(L"render", L"prep_direct_ab_s", 0, ini.c_str());
    if (lab_census()) g_reuse_census = GetPrivateProfileIntW(L"lab", L"render_reuse_census", 0, ini.c_str()) != 0;
    if (g_mode == kOff) {
        setup_heaps(ini, false);
        swlog("render prep loop: off (multithreaded rendering off, or [render] parallel_prep=off)");
        return true;
    }
    if (!frame_from_prologue()) {
        g_mode = kOff;
        setup_heaps(ini, false);
        game_code_missing("render prep: FUN_1406bb400's frame prologue isn't the expected code");
        return false;
    }
    int threads = static_cast<int>(GetPrivateProfileIntW(L"render", L"prep_threads", 0, ini.c_str()));
    if (threads <= 0) threads = auto_threads(6);
    g_threads = g_mode == kParallel ? std::max(1, threads) : 1;

    // Install before patching the loop or starting any worker. Shared mesh ownership is not
    // covered by vehicle claims or the shadow-list check, even with prep_heaps disabled.
    if (g_mode == kParallel && !rp_install_mesh_refs()) {
        g_mode = kOff;
        return true;
    }

    g_free = reinterpret_cast<Free_t>(live(kGameFree));
    g_ev_resize = reinterpret_cast<Resize_t>(live(kEventResize));
    for (int q = 0; q < kNQ; q++) g_resize[q] = reinterpret_cast<Resize_t>(live(kQueues[q].resize));

    uint8_t* mem = alloc_near(game_base(), 4096);
    if (!mem) {
        swlog("render prep loop: no memory within 2 GB of the game; off");
        return true;
    }
    Asm a{mem};
    g_switch_out = make_switch_out(a);
    g_switch_in = reinterpret_cast<SwitchIn_t>(make_switch_in(a));
    uint8_t* exit_stub = make_exit_stub(a);
    uint8_t* entry_stub = make_entry_stub(a);
    uint8_t* prep_end = nullptr;
    uint8_t* prep_stub = make_prep_stub(a, &prep_end);
    FlushInstructionCache(GetCurrentProcess(), mem, a.p - mem);
    if (a.p <= mem + 2048) { // the prep stub's frame (the fiber switch stubs have none: they change stacks)
        stub_frame::Table unwind(mem, mem + 2048, mem + 4096, 1);
        unwind.add(prep_stub, prep_end, prep_stub_info(unwind));
        if (!unwind.commit()) swlog("render prep loop: the entry stub's unwind data couldn't be registered");
    }

    for (int i = 0; i < g_threads; i++) {
        auto* p = static_cast<Participant*>(_aligned_malloc(sizeof(Participant), 64));
        new (p) Participant();
        p->index = i;
        p->segs.reserve(512);
        g_parts.push_back(p);
    }
    if (!hook_game(kGroupCheck, reinterpret_cast<void*>(&group_detour), reinterpret_cast<void**>(&g_group_orig))) {
        swlog("render prep loop: hooking FUN_140546af0 FAILED; off");
        return false;
    }
    bool prep_heaps = g_mode == kParallel && GetPrivateProfileIntW(L"render", L"prep_heaps", 1, ini.c_str()) != 0;
    g_heaps_wanted = setup_heaps(ini, prep_heaps);
    if (prep_heaps && !g_heaps_wanted) swlog("render prep loop: per-thread heaps FAILED to set up; shared heap");
    if (g_mode == kParallel && !hook_game(kRenderPrep, prep_stub, &g_prep_tramp))
        swlog("render prep loop: hooking FUN_1406bb400 (early worker wake-up) FAILED; workers wake at the loop");
    {
        // cycle counter rate, for the workers' spin limit
        LARGE_INTEGER f, q0, q1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&q0);
        uint64_t t0 = __rdtsc();
        Sleep(20);
        QueryPerformanceCounter(&q1);
        double ms = double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(f.QuadPart);
        if (ms > 0) g_tsc_per_ms = static_cast<uint64_t>(double(__rdtsc() - t0) / ms);
    }
    // exit first: once the entry jump exists, a participant must find its way out
    if (!patch_jump(kLoopExit, kExitBytes, exit_stub) || !patch_jump(kLoopEntry, kEntryBytes, entry_stub)) {
        swlog("render prep loop: the loop isn't the expected code; off");
        g_mode = kOff;
        return true;
    }
    for (int i = 1; i < g_threads; i++) {
        HANDLE h = CreateThread(nullptr, 8 << 20, worker_main, g_parts[i], STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!h) {
            swlog("render prep loop: worker thread FAILED; %d threads", i);
            g_threads = i;
            break;
        }
        g_workers.push_back(h);
    }
    swlog("render prep loop: %s, %d threads (\"render prep loop 5s\" lines)", g_mode == kParallel ? "parallel" : "single (machinery check, one thread)",
          g_mode == kParallel ? g_threads : 1);
    return true;
}

HookRegistrar reg{{"render_prep_loop", /*needs_known_build=*/true, &install, HookSide::client}}; // render prep

bool install_server_heaps()
{
    std::wstring ini = settings_ini();
    setup_heaps(ini, false, /*own_free=*/true);
    swlog("serializer heap (server): %s", g_ser_heap && g_free_hook_live.load() ? "private pool for vehicle / world writes"
                                                                                : "off (shared heap)");
    return true;
}
HookRegistrar reg_server_heaps{{"serialize_heap", /*needs_known_build=*/true, &install_server_heaps, HookSide::server}};

} // namespace
