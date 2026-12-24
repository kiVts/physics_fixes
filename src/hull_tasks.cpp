
#include "native_patch.h"
#include "ab_turn.h"
#include "cpus.h"
#include "hull_at_once.h"
#include "hull_order.h"
#include "bullet_rtti.h"
#include "hull_rays.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "mt_settings.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

bool lightweight_client_hull_skip(uintptr_t body_ring); // vehicle_mt.cpp: frozen, or its pass thinned this tick

namespace {

constexpr uintptr_t kQueueLoop = 0x14017d800;    // mm job queue worker (queue*)
constexpr uintptr_t kQueuePush = 0x14017d720;    // mm job queue push (queue*, task*)
constexpr uintptr_t kTaskStart = 0x1404bab00;    // (vehicle, queue, 12 more): queues the vehicle's hull tasks
constexpr uintptr_t kMtxLock = 0x14095ab30;      // _Mtx_lock wrapper (mtx) -> 0 ok
constexpr uintptr_t kMtxUnlock = 0x14095ab54;    // _Mtx_unlock (mtx)
constexpr uintptr_t kCndWait = 0x14095ae98;      // _Cnd_wait (cnd, mtx)
constexpr uintptr_t kCndBroadcast = 0x14095ae24; // _Cnd_broadcast (cnd)
constexpr uintptr_t kSetThreadName = 0x14017cca0;
constexpr uintptr_t kFree = 0x1409b2d50;         // the game's _aligned_free
constexpr uintptr_t kResize = 0x1408de0b0;       // ring resize (ring, new capacity): copies, resets head
constexpr uintptr_t kHullTaskVftable = 0x140b3ff28;
struct RingPush {
    uint8_t lock[12];
    size_t lock_len, lock_cmp_len;
    uint8_t unlock[8];
    const char* builds;
};
constexpr RingPush kRingPushes[] = {
    {{0x8B, 0x4B, 0x10, 0x44, 0x8B, 0x43, 0x08, 0x41, 0x3B, 0xC8, 0x75}, 7, 11,
     {0xF2, 0x41, 0x0F, 0x11, 0x40, 0x18, 0xEB, 0x06}, "0x6a9a9e20 .. 0x6b0b0b98, server 0x6afb8253 .. 0x6b0b0094"},
    {{0x41, 0x8B, 0x4E, 0x10, 0x45, 0x8B, 0x46, 0x08, 0x41, 0x3B, 0xC8, 0x75}, 8, 12,
     {0xF3, 0x41, 0x0F, 0x11, 0x40, 0x28, 0xEB, 0x03}, "0x6b17ced0, server 0x6b17cf52"},
};
constexpr uintptr_t kRingFreeJump = 0x14048a817;
constexpr uint8_t kRingFreeBytes[] = {0x74, 0x1A};

using Loop_t = void (*)(uint8_t*);
using Start_t = void (*)(void*, void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t, uint64_t, uint64_t, uint64_t);
using Mtx_t = int (*)(void*);
using Unlock_t = void (*)(void*);
using CndWait_t = int (*)(void*, void*);
using Cnd_t = void (*)(void*);
using Name_t = void (*)(const char*);
using Free_t = void (*)(void*);
using Resize_t = void (*)(void*, uint32_t);

using Push_t = void (*)(uint8_t*, uint8_t*);
Push_t g_push_orig;
Loop_t g_loop_orig;
Start_t g_start_orig;
Mtx_t g_lock;
Unlock_t g_unlock;
CndWait_t g_wait;
Cnd_t g_broadcast;
Name_t g_set_name;
Free_t g_free;
Resize_t g_resize;
uintptr_t g_hull_vftable;
int g_threads = 4;
bool g_parallel = true;

uintptr_t live(uintptr_t a) { return game_live(a); }

// vehicle_tick queues whose worker is tick_queue_loop (a server makes another one, e.g. while saving, besides the
// world's, whose worker started before SWML)
std::mutex g_claim_mx;
std::vector<uint8_t*> g_claimed;
bool claimed(uint8_t* q)
{
    std::lock_guard<std::mutex> l(g_claim_mx);
    return std::find(g_claimed.begin(), g_claimed.end(), q) != g_claimed.end();
}
// Push mode: the one unclaimed queue hull tasks are first pushed onto (the world's; other unclaimed queues keep the
// game's push). Pushed from whichever thread runs the tick (the main thread while the world loads, then the update
// thread), one at a time.
bool g_push_mode = false, g_push_off = false, g_push_joins = false;
uint8_t* g_push_queue = nullptr;
// Once hull tasks may run outside run_task (push mode switched off: the game's worker runs them), hull_rays must not
// defer casts again for the rest of the session, whatever queue starts later.
std::atomic<bool> g_join_veto{false};

bool is_tick_queue(const uint8_t* q)
{
    __try {
        const char* name = *reinterpret_cast<const char* const*>(q + 0xe0);
        return name && strcmp(name, "vehicle_tick") == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int64_t qpc()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

using Push_t = void (*)(uint8_t* q, uint8_t* task);
Push_t g_game_push = nullptr;                          // set: at_once below is on, the game's call of its push is led to push_or_run
std::atomic<uint64_t> g_run_cycles{0}, g_run_tasks{0}; // for the choice below, on every thread
void run_task(uint8_t* task)
{
    auto vt = *reinterpret_cast<void (***)(uint8_t*)>(task);
    hull_rays_join(HullJoin::task); // the body's water rays may still be on hull_rays' pool (cheap when none are)
    const uint64_t t0 = __rdtsc();
    vt[1](task);
    if (g_game_push) {
        g_run_cycles.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
        g_run_tasks.fetch_add(1, std::memory_order_relaxed);
    }
    task[0xb0] = 0;
    g_lock(task + 0x10);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(task + 8), 1);
    g_broadcast(task + 0x68);
    g_unlock(task + 0x10);
}

std::mutex g_owner_mx;
std::unordered_map<uintptr_t, uintptr_t> g_owner; // body -> vehicle scene object

constexpr uint32_t kMaxBodies = 1024;

uint32_t read_bodies(uintptr_t ring_addr, uintptr_t* out)
{
    __try {
        auto* ring = reinterpret_cast<const uint8_t*>(ring_addr);
        auto* data = *reinterpret_cast<const uintptr_t* const*>(ring);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), head = *reinterpret_cast<const uint32_t*>(ring + 0xc),
                 count = *reinterpret_cast<const uint32_t*>(ring + 0x10);
        if (!data || !cap || count > cap || count > kMaxBodies) return 0;
        for (uint32_t i = 0; i < count; i++) out[i] = data[(head + i) % cap];
        return count;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void note_bodies(uintptr_t vehicle) // keyed by the vehicle's body ring: one per vehicle
{
    uintptr_t bodies[kMaxBodies];
    uint32_t n = read_bodies(vehicle, bodies);
    std::lock_guard<std::mutex> l(g_owner_mx);
    if (g_owner.size() > 65536) g_owner.clear(); // bodies come and go; the next tick fills it again
    for (uint32_t i = 0; i < n; i++) g_owner[bodies[i]] = vehicle;
}

// --- the game's order where vehicles share something (hull_order.h) ------------------------------------------------------------------
AbTurn g_exact_turn{"exact_hull"}; // [hull_tasks] exact_order (2: on and off in turns, for measuring)
hull_order::Doors g_doors;
hull_order::Vehicle g_vehicle; // the thread that starts the tasks
hull_order::Order g_order;
std::unordered_map<uintptr_t, std::vector<uintptr_t>> g_after; // vehicle -> those before it that have to be done first; under g_owner_mx
std::atomic<uint64_t> g_n_open{0}, g_n_docked{0}, g_n_after{0}, g_order_cycles{0};

bool read_doors(uintptr_t body)
{
    __try {
        if (body) g_vehicle.read(body, g_doors);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Before this vehicle's tasks are made: true when it has to follow others.
bool note_order(uintptr_t vehicle)
{
    const uint64_t t0 = __rdtsc();
    uintptr_t bodies[kMaxBodies];
    const uint32_t n = read_bodies(vehicle, bodies);
    g_vehicle.begin(vehicle);
    for (uint32_t i = 0; i < n; i++)
        if (!read_doors(bodies[i])) g_vehicle.open = true; // not readable: after the others, to be sure
    const std::vector<uintptr_t>& after = g_order.add(g_vehicle);
    g_n_open.fetch_add(g_vehicle.open, std::memory_order_relaxed);
    g_n_docked.fetch_add(!g_vehicle.docked.empty(), std::memory_order_relaxed);
    g_n_after.fetch_add(!after.empty(), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> l(g_owner_mx);
        if (after.empty()) g_after.erase(vehicle);
        else g_after[vehicle] = after;
    }
    g_order_cycles.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
    return !after.empty();
}

std::atomic<uint64_t> g_n_frozen{0}; // vehicles whose tasks weren't queued (lightweight client), since the last log

AbTurn g_at_once{"hull_at_once"};
hull_at_once::Choice g_choice;
bool g_run_here = false; // this vehicle's tasks (update thread, set at start_detour)
uintptr_t g_here_vehicle = 0;
uint64_t g_push_cycles = 0, g_pushes = 0, g_here = 0, g_rays_seen = 0; // update thread
ULONGLONG g_choice_at = 0, g_here_log_at = 0;
void add_vehicle_time(uintptr_t key, int64_t ticks);

void push_or_run(uint8_t* q, uint8_t* task)
{
    if (g_run_here && *reinterpret_cast<const uintptr_t*>(task) == g_hull_vftable) {
        const int64_t t0 = qpc();
        task[0xb0] = 1; // as the push; its state is 0 since it was made
        run_task(task);
        add_vehicle_time(g_here_vehicle, qpc() - t0);
        ++g_here;
        return;
    }
    const uint64_t t0 = __rdtsc();
    g_game_push(q, task);
    g_push_cycles += __rdtsc() - t0, ++g_pushes;
}

void choose(uintptr_t vehicle)
{
    const ULONGLONG now = GetTickCount64();
    if (now - g_choice_at >= 1000) {
        g_choice_at = now;
        const bool was = g_choice.at_once;
        const uint64_t rays = hull_rays_cycles(); // a body's water rays belong to its task: they come along to this thread
        const uint64_t cast = rays - g_rays_seen;
        g_rays_seen = rays;
        g_choice.window(g_run_cycles.exchange(0, std::memory_order_relaxed) + cast, g_run_tasks.exchange(0, std::memory_order_relaxed), g_push_cycles, g_pushes);
        g_push_cycles = g_pushes = 0;
        if (was != g_choice.at_once || now - g_here_log_at >= 60000) {
            swlog("hull tasks: %s: %.0f cycles a task, %.0f to hand one over; %llu run by the update thread since the last line",
                  g_choice.at_once ? "run where they are made" : "handed to the pool", g_choice.task, g_choice.handing,
                  static_cast<unsigned long long>(g_here));
            g_here_log_at = now, g_here = 0;
        }
    }
    g_run_here = g_choice.at_once && g_at_once.on(now);
    g_here_vehicle = vehicle;
}

void start_detour(void* vehicle, void* queue, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8, uint64_t a9,
                  uint64_t a10, uint64_t a11, uint64_t a12, uint64_t a13, uint64_t a14, uint64_t a15)
{
    if (vehicle && lightweight_client_hull_skip(reinterpret_cast<uintptr_t>(vehicle))) {
        g_n_frozen.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (g_game_push) choose(reinterpret_cast<uintptr_t>(vehicle));
    if (g_parallel && vehicle && g_exact_turn.mode) {
        if (g_exact_turn.on()) {
            if (note_order(reinterpret_cast<uintptr_t>(vehicle))) g_run_here = false; // the others may still be on the pool
        } else {
            std::lock_guard<std::mutex> l(g_owner_mx);
            g_after.clear();
        }
    }
    if (g_parallel && vehicle && !g_run_here) note_bodies(reinterpret_cast<uintptr_t>(vehicle));
    g_start_orig(vehicle, queue, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15);
}

// --- pool --------------------------------------------------------------------------------------------------------
// One group per vehicle with tasks queued or running; a group runs on one thread at a time, its tasks in order.
std::mutex g_pm;
std::condition_variable g_pcv, g_idle;
hull_order::Queue<uint8_t*> g_queue;
int g_pending = 0, g_started = 0, g_busy_threads = 0;

// stats (under g_pm)
uint64_t g_n_hull = 0, g_n_other = 0, g_n_untagged = 0, g_busy_ticks = 0, g_peak = 0;
int64_t g_window = 0;
LARGE_INTEGER g_freq{};
std::unordered_map<uintptr_t, int64_t> g_vtime;
bool g_vtime_on = false;

void add_vehicle_time(uintptr_t key, int64_t ticks)
{
    if (!g_vtime_on) return;
    std::lock_guard<std::mutex> l(g_pm);
    if (g_vtime.size() > 65536) g_vtime.clear();
    g_vtime[key] += ticks;
}

void pool_thread(int index)
{
    using SetDesc_t = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    if (auto set = reinterpret_cast<SetDesc_t>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))) {
        wchar_t name[32];
        swprintf(name, 32, L"hull_task_%d", index);
        set(GetCurrentThread(), name);
    }
    std::unique_lock<std::mutex> l(g_pm);
    for (;;) {
        g_pcv.wait(l, [] { return g_queue.ready(); });
        const uintptr_t key = g_queue.take();
        g_busy_threads++;
        g_peak = std::max<uint64_t>(g_peak, g_busy_threads);
        uint8_t* task = nullptr;
        int freed = 0;
        while (g_queue.next(key, &task, &freed)) {
            l.unlock();
            int64_t t0 = qpc();
            run_task(task); // task is gone after this
            int64_t dt = qpc() - t0;
            l.lock();
            g_busy_ticks += uint64_t(dt);
            if (g_vtime_on) {
                if (g_vtime.size() > 65536) g_vtime.clear();
                g_vtime[key] += dt;
            }
            g_pending--;
        }
        g_busy_threads--;
        for (; freed > 1; --freed) g_pcv.notify_one(); // this thread takes one of them itself
        if (g_pending == 0) g_idle.notify_all();
    }
}

void pool_submit(uintptr_t key, uint8_t* task)
{
    std::vector<uintptr_t> after;
    if (g_exact_turn.mode) {
        std::lock_guard<std::mutex> l(g_owner_mx);
        if (auto it = g_after.find(key); it != g_after.end()) after = it->second;
    }
    std::lock_guard<std::mutex> l(g_pm);
    while (g_started < g_threads) std::thread(pool_thread, g_started++).detach();
    g_pending++;
    if (g_queue.put(key, task, &after)) g_pcv.notify_one();
}

void pool_wait_idle()
{
    std::unique_lock<std::mutex> l(g_pm);
    g_idle.wait(l, [] { return g_pending == 0; });
}

void maybe_log_locked()
{
    int64_t now = qpc();
    if (!g_window) g_window = now;
    double secs = double(now - g_window) / double(g_freq.QuadPart);
    if (secs < 5) return;
    swlog("hull tasks 5s: %.0f/s on %d threads (%.0f/s untagged ran alone, %.0f/s other tasks alone), %.1f ms/s of task time, "
          "up to %llu threads at once; %.0f vehicles/s stopped or thinned (lightweight client)",
          g_n_hull / secs, g_threads, g_n_untagged / secs, g_n_other / secs, double(g_busy_ticks) * 1000.0 / double(g_freq.QuadPart) / secs,
          static_cast<unsigned long long>(g_peak), g_n_frozen.exchange(0) / secs);
    if (g_exact_turn.mode)
        swlog("hull tasks 5s: %.0f vehicles/s with an open door, %.0f/s docked; %.0f/s waited for one before them; finding that out took %.2f million cycles/s", g_n_open.exchange(0) / secs,
              g_n_docked.exchange(0) / secs, g_n_after.exchange(0) / secs, double(g_order_cycles.exchange(0)) / 1e6 / secs);
    g_n_hull = g_n_other = g_n_untagged = g_busy_ticks = g_peak = 0;
    g_window = now;
}

// --- the vehicle_tick queue's worker --------------------------------------------------------------------------
void tick_queue_loop(uint8_t* q)
{
    void* mtx = q + 0x38;
    void* cnd = q + 0x90;
    auto& data = *reinterpret_cast<uint8_t***>(q + 0x18);
    auto& cap = *reinterpret_cast<uint32_t*>(q + 0x20);
    auto& head = *reinterpret_cast<uint32_t*>(q + 0x24);
    auto& count = *reinterpret_cast<uint32_t*>(q + 0x28);
    volatile uint8_t& stop = q[0xd8];

    if (g_lock(mtx) != 0) return;
    for (;;) {
        while (count == 0 && !stop) g_wait(cnd, mtx);
        if (stop) break;
        uint8_t* task = data[head % cap];
        uint32_t old_cap = cap;
        head = head == cap - 1 ? 0 : head + 1;
        if (--count == 0) { // as the game's loop: an empty ring gives its buffer back (head reset: fast_spawn 1.7.1)
            if (old_cap) {
                g_free(data);
                data = nullptr;
                cap = 0;
            }
            head = 0;
        } else if (count < old_cap / 2 && old_cap > 32) {
            g_resize(q + 0x18, old_cap / 2);
        }
        *reinterpret_cast<uint8_t**>(q + 0x30) = task;
        g_unlock(mtx);

        uintptr_t vehicle = 0;
        bool hull = *reinterpret_cast<const uintptr_t*>(task) == g_hull_vftable;
        if (hull && g_parallel) {
            uintptr_t body = *reinterpret_cast<const uintptr_t*>(task + 0xb8);
            std::lock_guard<std::mutex> l(g_owner_mx);
            auto it = g_owner.find(body);
            if (it != g_owner.end()) vehicle = it->second;
        }
        if (vehicle) {
            pool_submit(vehicle, task);
            std::lock_guard<std::mutex> l(g_pm);
            g_n_hull++;
            maybe_log_locked();
        } else { // not a hull task, a body we don't know, or serial mode: after everything before it, alone
            pool_wait_idle();
            int64_t t0 = qpc();
            run_task(task);
            std::lock_guard<std::mutex> l(g_pm);
            g_busy_ticks += uint64_t(qpc() - t0);
            (hull ? (g_parallel ? g_n_untagged : g_n_hull) : g_n_other)++;
            maybe_log_locked();
        }
        *reinterpret_cast<uint8_t**>(q + 0x30) = nullptr;
        if (g_lock(mtx) != 0) return;
    }
    g_unlock(mtx);
    pool_wait_idle(); // the owner joins this thread and then frees the queue and its tasks
}

void loop_detour(uint8_t* q)
{
    if (!is_tick_queue(q)) return g_loop_orig(q);
    {
        std::lock_guard<std::mutex> l(g_claim_mx);
        g_claimed.push_back(q);
    }
    if (!g_join_veto) hull_rays_task_join_ready(); // every hull task now starts in run_task
    g_set_name("vehicle_tick");
    swlog("hull tasks: queue %p (\"vehicle_tick\") worker started, %s", q,
          g_parallel ? "hull tasks on the pool, grouped by vehicle" : "serial (this loop, one task at a time)");
    tick_queue_loop(q);
    std::lock_guard<std::mutex> l(g_claim_mx);
    g_claimed.erase(std::remove(g_claimed.begin(), g_claimed.end(), q), g_claimed.end());
}

// Push mode (the vehicle_tick worker started before the worker hook): hull tasks go to the pool from the push.
void push_detour(uint8_t* q, uint8_t* task)
{
    if (!g_push_mode || !task || !is_tick_queue(q) || claimed(q)) return g_push_orig(q, task);
    const bool hull = *reinterpret_cast<const uintptr_t*>(task) == g_hull_vftable;
    if (!g_push_queue) { // the first hull task pushed onto an unclaimed queue: that queue
        if (!hull) return g_push_orig(q, task);
        g_push_queue = q;
    }
    if (q != g_push_queue || g_push_off) {
        if (hull && !g_join_veto.exchange(true)) { // a hull task for the game's own worker: no deferred casts from now on
            hull_rays_task_join_off();
            swlog("hull tasks: a hull task went to an unclaimed vehicle_tick queue's own worker (queue %p, thread %lu); "
                  "hull rays no longer deferred", q, GetCurrentThreadId());
        }
        return g_push_orig(q, task);
    }
    if (!hull) {
        g_push_off = true;
        g_join_veto = true;
        hull_rays_task_join_off(); // first: a hull task on the pool can be waiting for casts nobody was woken for
        pool_wait_idle();
        swlog("hull tasks: a task of another kind (vtable %p) on the vehicle_tick queue; push mode off, every task to the "
              "game's worker from now on", *reinterpret_cast<void* const*>(task));
        return g_push_orig(q, task);
    }
    if (!g_push_joins) {
        g_push_joins = true;
        if (!g_join_veto) hull_rays_task_join_ready(); // from this task on, every hull task starts in run_task
        swlog("hull tasks: queue %p (\"vehicle_tick\") already had its worker; hull tasks taken at the push, on the pool", q);
    }
    uintptr_t body = *reinterpret_cast<const uintptr_t*>(task + 0xb8), vehicle = 0;
    {
        std::lock_guard<std::mutex> l(g_owner_mx);
        auto it = g_owner.find(body);
        if (it != g_owner.end()) vehicle = it->second;
    }
    task[0xb0] = 1;
    g_lock(task + 0x10);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(task + 8), 0);
    g_broadcast(task + 0x68);
    g_unlock(task + 0x10);
    // a body no vehicle noted: its own group (its only shared write, the vehicle's water-flow ring push, is locked)
    pool_submit(vehicle ? vehicle : body, task);
    std::lock_guard<std::mutex> l(g_pm);
    (vehicle ? g_n_hull : g_n_untagged)++;
    maybe_log_locked();
}

uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(gran - 1);
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
                return static_cast<uint8_t*>(p);
        }
    return nullptr;
}

void put32(uint8_t* at, int32_t v) { memcpy(at, &v, 4); }
void put64(uint8_t* at, uint64_t v) { memcpy(at, &v, 8); }

// rel32 from the end of the instruction at `ins` (length `len`) to `target`
int32_t rip_rel(const uint8_t* ins, size_t len, const void* target)
{
    return static_cast<int32_t>(reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(ins + len));
}

bool patch_jump(uintptr_t site, const uint8_t* stub, size_t len)
{
    int64_t rel = reinterpret_cast<intptr_t>(stub) - static_cast<intptr_t>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) return false;
    uint8_t code[8];
    memset(code, 0x90, sizeof code);
    code[0] = 0xE9;
    put32(code + 1, static_cast<int32_t>(rel));
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(site), len, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(reinterpret_cast<void*>(site), code, len); // mod init runs before the game loop starts
    VirtualProtect(reinterpret_cast<void*>(site), len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), len);
    return true;
}

bool find_ring_push(const RingPush& rp, uintptr_t* lock_site, uintptr_t* unlock_site)
{
    char pat[8 * 3 + 1] = {};
    for (size_t i = 0; i < sizeof rp.unlock; i++) snprintf(pat + 3 * i, 4, i + 1 < sizeof rp.unlock ? "%02X " : "%02X", rp.unlock[i]);
    const uintptr_t u = native_find_pattern(pat);
    if (!u) return false;
    const uint8_t* hit = nullptr;
    for (const uint8_t* q = reinterpret_cast<const uint8_t*>(u - 0x200); q < reinterpret_cast<const uint8_t*>(u); q++)
        if (!memcmp(q, rp.lock, rp.lock_cmp_len)) {
            if (hit) return false;
            hit = q;
        }
    uintptr_t fb = 0, fe = 0, gb = 0, ge = 0; // same function (fragment)
    if (!hit || !native_function_bounds(u, &fb, &fe) || !native_function_bounds(reinterpret_cast<uintptr_t>(hit), &gb, &ge) || fb != gb)
        return false;
    *lock_site = reinterpret_cast<uintptr_t>(hit), *unlock_site = u;
    return true;
}

bool patch_ring_lock()
{
    uintptr_t lock_site = 0, unlock_site = 0;
    const RingPush* rp = nullptr;
    for (const RingPush& r : kRingPushes)
        if (!rp && find_ring_push(r, &lock_site, &unlock_site)) rp = &r;
    if (!rp) {
        game_code_missing("the hull pass's water-flow ring push (not the expected code)");
        return false;
    }
    const uintptr_t lock_resume = lock_site + rp->lock_len;
    const uintptr_t unlock_resume = unlock_site + sizeof rp->unlock + static_cast<int8_t>(rp->unlock[7]); // the jmp's target
    uint8_t* mem = alloc_near(lock_site, 4096);
    if (!mem) {
        swlog("hull tasks: no memory near the game for the ring lock; off");
        return false;
    }
    uint8_t* lockb = mem;
    uint8_t* a = mem + 0x100; // code from 0x100 (unwind::Table::in_game_frame), unwind data from 0x200
    size_t lock_copy = 0;     // where the lock stub's copy of the replaced reads starts
    {
        const uint8_t spin[] = {
            0x50,
            0xB0, 0x01,                         // spin: mov al, 1
            0x86, 0x05, 0, 0, 0, 0,
            0x84, 0xC0,                         // test al, al
            0x74, 0x04,                         // jz got
            0xF3, 0x90,                         // pause
            0xEB, 0xF2,                         // jmp spin
            0x58,
        };
        static const uint8_t jmp[] = {0xFF, 0x25, 0, 0, 0, 0};
        size_t n = 0;
        memcpy(a, spin, sizeof spin), n += sizeof spin;
        lock_copy = n;
        memcpy(a + n, rp->lock, rp->lock_len), n += rp->lock_len; // the ring's count / capacity reads (replaced)
        memcpy(a + n, jmp, sizeof jmp), n += sizeof jmp;
        put32(a + 5, rip_rel(a + 3, 6, lockb));
        put64(a + n, lock_resume);
    }
    uint8_t* b = mem + 0x180;
    {
        uint8_t c[] = {
            0, 0, 0, 0, 0, 0,                   // the entry's last store (replaced)
            0xC6, 0x05, 0, 0, 0, 0, 0x00,
            0xFF, 0x25, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0,             // the replaced jmp's target
        };
        memcpy(c, rp->unlock, 6);
        memcpy(b, c, sizeof c);
        put32(b + 8, rip_rel(b + 6, 7, lockb));
        put64(b + 19, unlock_resume);
    }
    FlushInstructionCache(GetCurrentProcess(), mem, 4096);
    {
        swml4::patch::unwind::Table unwind(mem, mem + 0x200, mem + 4096, 2);
        unwind.add(a + lock_copy, a + lock_copy + rp->lock_len, unwind.in_game_frame(lock_site, a + lock_copy, true));
        unwind.add(b, b + 13, unwind.in_game_frame(unlock_site, b, true));
        if (!unwind.commit()) swlog("hull tasks: the ring lock's unwind data couldn't be registered");
    }
    // unlock first: it only clears a byte nobody has set yet
    if (!patch_jump(unlock_site, b, sizeof rp->unlock) || !patch_jump(lock_site, a, rp->lock_len)) {
        swlog("hull tasks: ring lock patch FAILED");
        return false;
    }
    return true;
}

// The door pass's two calls on the world's radiation spots go through a lock.
SRWLOCK g_radiation = SRWLOCK_INIT;
using RadiationAdd_t = void (*)(const double* place, float amount, void* world);
using RadiationRead_t = float (*)(const double* place, void* world, void* source);
RadiationAdd_t g_radiation_add = nullptr;
RadiationRead_t g_radiation_read = nullptr;
void radiation_add(const double* place, float amount, void* world)
{
    AcquireSRWLockExclusive(&g_radiation);
    g_radiation_add(place, amount, world);
    ReleaseSRWLockExclusive(&g_radiation);
}
float radiation_read(const double* place, void* world, void* source)
{
    AcquireSRWLockShared(&g_radiation);
    const float r = g_radiation_read(place, world, source);
    ReleaseSRWLockShared(&g_radiation);
    return r;
}

// null: the doors' fields are known and the two calls are locked. Else what isn't as expected (nothing changed then).
const char* prepare_order()
{
    using namespace bullet_rtti;
    const uintptr_t run = *reinterpret_cast<const uintptr_t*>(g_hull_vftable + 8);
    if (!function_start(run)) return "the hull task's function isn't there";
    const uintptr_t pass = next_call(run, function_end(run)), end = pass ? function_end(pass) : 0;
    if (!end || end - pass > 0x8000) return "the hull pass isn't there";
    if (const char* wrong = hull_order::find_doors(reinterpret_cast<const uint8_t*>(run), reinterpret_cast<const uint8_t*>(pass), size_t(end - pass), g_doors)) return wrong;
    static const hull_order::Shape add("4D 8B C5 48 8D 4D E0 E8 ?? ?? ?? ?? F3 0F 10 54 24 78"),
        read("66 45 0F 5A FE 0F 29 8D E0 00 00 00 E8 ?? ?? ?? ?? 48 C7 45 C8 00 00 00 00");
    const uint8_t *a = add.only(reinterpret_cast<const uint8_t*>(pass), size_t(end - pass)), *r = read.only(reinterpret_cast<const uint8_t*>(pass), size_t(end - pass));
    if (!a || !r) return "the door pass doesn't use the radiation spots as expected";
    const uintptr_t sites[2] = {reinterpret_cast<uintptr_t>(a) + 7, reinterpret_cast<uintptr_t>(r) + 12};
    const uintptr_t to[2] = {rel32_target(sites[0]), rel32_target(sites[1])};
    if (!function_start(to[0]) || !function_start(to[1])) return "the radiation functions aren't there";
    uint8_t* mem = alloc_near(pass, 4096);
    if (!mem) return "no memory near the game";
    g_radiation_add = reinterpret_cast<RadiationAdd_t>(to[0]), g_radiation_read = reinterpret_cast<RadiationRead_t>(to[1]);
    const uint64_t ours[2] = {reinterpret_cast<uint64_t>(&radiation_add), reinterpret_cast<uint64_t>(&radiation_read)};
    const uint8_t jump[6] = {0xFF, 0x25, 0, 0, 0, 0};
    for (int i = 0; i < 2; ++i) memcpy(mem + 32 * i, jump, 6), memcpy(mem + 32 * i + 6, &ours[i], 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 64);
    for (int i = 0; i < 2; ++i) {
        const int32_t rel = rip_rel(reinterpret_cast<const uint8_t*>(sites[i]), 5, mem + 32 * i);
        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(sites[i]), 5, PAGE_EXECUTE_READWRITE, &old)) return "the calls can't be changed";
        memcpy(reinterpret_cast<void*>(sites[i] + 1), &rel, 4); // mod init runs before the game loop starts
        VirtualProtect(reinterpret_cast<void*>(sites[i]), 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(sites[i]), 5);
    }
    return nullptr;
}

bool patch_keep_ring()
{
    uintptr_t site = live(kRingFreeJump);
    if (memcmp(reinterpret_cast<const void*>(site), kRingFreeBytes, sizeof kRingFreeBytes) != 0) {
        swlog("hull tasks: FUN_14048a610 differs from the expected build at the ring free; rings freed every tick as before");
        return false;
    }
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(site), 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<uint8_t*>(site) = 0xEB;
    VirtualProtect(reinterpret_cast<void*>(site), 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 1);
    return true;
}

void lead_push()
{
    g_at_once.read(L"hull_tasks", L"at_once", L"at_once_period_s", 0);
    if (!g_at_once.mode) return;
    const uintptr_t start = live(kTaskStart), push = live(kQueuePush);
    uintptr_t begin = 0, end = 0;
    if (!start || !push || !native_function_bounds(start, &begin, &end) || begin != start || end - begin > 0x1000)
        return swlog("hull tasks: always to the pool (the place that hands them over isn't known on this build)");
    uintptr_t site = 0;
    int calls = 0;
    for (uintptr_t p = begin + 16; p + 5 <= end; ++p) {
        int32_t rel;
        memcpy(&rel, reinterpret_cast<const void*>(p + 1), 4);
        if (*reinterpret_cast<const uint8_t*>(p) == 0xE8 && p + 5 + intptr_t(rel) == push) site = p, ++calls;
    }
    uint8_t* mem = calls == 1 ? alloc_near(site, 4096) : nullptr;
    if (!mem) return swlog("hull tasks: always to the pool (%d calls of the push where one was expected)", calls);
    const uint64_t to = reinterpret_cast<uint64_t>(&push_or_run);
    const uint8_t jump[6] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(mem, jump, 6), memcpy(mem + 6, &to, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 14);
    const intptr_t d = reinterpret_cast<intptr_t>(mem) - intptr_t(site + 5);
    DWORD old = 0;
    if (d != int32_t(d) || !VirtualProtect(reinterpret_cast<void*>(site), 5, PAGE_EXECUTE_READWRITE, &old))
        return swlog("hull tasks: always to the pool (the call can't be changed)");
    g_game_push = reinterpret_cast<Push_t>(push);
    const int32_t rel = int32_t(d);
    memcpy(reinterpret_cast<void*>(site + 1), &rel, 4);
    VirtualProtect(reinterpret_cast<void*>(site), 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);
    swlog("hull tasks: at_once %s: tasks that cost less than handing them over are run where they are made", g_at_once.state());
}

bool install()
{
    const wchar_t* ini = settings_ini();
    if (GetPrivateProfileIntW(L"hull_tasks", L"keep_ring", 1, ini) && patch_keep_ring())
        swlog("hull tasks: bodies keep their hull force ring's buffer between ticks (keep_ring=1)");
    wchar_t mode[32] = {};
    GetPrivateProfileStringW(L"hull_tasks", L"mode", L"parallel", mode, 32, ini);
    if (_wcsicmp(mode, L"off") == 0 || !mt_area(L"physics")) {
        swlog("hull tasks: off (mode=off or multithreaded physics off), the game's one worker thread");
        return true;
    }
    g_parallel = _wcsicmp(mode, L"serial") != 0;
    int threads = static_cast<int>(GetPrivateProfileIntW(L"hull_tasks", L"threads", 0, ini));
    g_threads = std::clamp(threads > 0 ? threads : auto_threads(4), 1, 16);
    QueryPerformanceFrequency(&g_freq);
    g_lock = game_ptr<Mtx_t>(kMtxLock);
    g_unlock = game_ptr<Unlock_t>(kMtxUnlock);
    g_wait = game_ptr<CndWait_t>(kCndWait);
    g_broadcast = game_ptr<Cnd_t>(kCndBroadcast);
    g_set_name = game_ptr<Name_t>(kSetThreadName);
    g_free = game_ptr<Free_t>(kFree);
    g_resize = game_ptr<Resize_t>(kResize);
    g_hull_vftable = bullet_vtable(kHullTaskVftable, "threaded_tick_task@c_scene_vehicle_body");
    if (!g_hull_vftable) return false;
    if (g_parallel && !patch_ring_lock()) g_parallel = false; // without the lock only the serial loop is safe
    g_exact_turn.read(L"hull_tasks", L"exact_order", L"exact_order_period_s", mt_area(L"exact_order"));
    if (g_parallel && g_exact_turn.mode)
        if (const char* wrong = prepare_order()) {
            swlog("hull tasks: %s: which vehicles share compartments isn't known; one task at a time, as in the game", wrong);
            game_code_missing("the hull pass over a vehicle's doors (hull_order.h)");
            g_parallel = false;
        }
    if (!hook_game(kTaskStart, reinterpret_cast<void*>(&start_detour), reinterpret_cast<void**>(&g_start_orig)) ||
        !hook_game(kQueueLoop, reinterpret_cast<void*>(&loop_detour), reinterpret_cast<void**>(&g_loop_orig)))
        return false;
    // a server's vehicle_tick worker is running before this hook (logged when it is taken at the push instead)
    if (g_parallel && dedicated_server()) {
        if (!hook_game(kQueuePush, reinterpret_cast<void*>(&push_detour), reinterpret_cast<void**>(&g_push_orig))) return false;
        g_push_mode = true;
    }
    if (g_parallel) lead_push();
    swlog("hull tasks: %s (\"hull tasks 5s\" lines)",
          g_parallel ? "vehicle bodies' air / water tasks on a pool, one vehicle per thread at a time" : "serial check mode");
    if (g_parallel) swlog("hull tasks: %d threads; the shared water-flow ring push in FUN_14048ad30 is locked; docked vehicles and open doors in the game's order: %s", g_threads, g_exact_turn.state());
    return true;
}

HookRegistrar reg{{"hull tasks", /*needs_known_build=*/true, &install}};

} // namespace

bool hull_tasks_run_here() { return g_run_here; }

// vehicle_mt.cpp (relevance client, update thread): hull task time per vehicle body ring since the last call, in QPC
// ticks; returns QPC ticks per second (0: not known yet). Only tasks that ran on the pool are attributed.
int64_t hull_tasks_vehicle_times(std::unordered_map<uintptr_t, int64_t>& out)
{
    std::lock_guard<std::mutex> l(g_pm);
    g_vtime_on = true;
    out.clear();
    out.swap(g_vtime);
    return g_freq.QuadPart;
}

bool hull_tasks_push_hook(uintptr_t unit,uintptr_t* detour,uintptr_t* next)
{
    if(!g_push_orig||unit!=game_live_if_mapped(kQueuePush)) return false;
    *detour=reinterpret_cast<uintptr_t>(&push_detour);
    *next=reinterpret_cast<uintptr_t>(g_push_orig);
    return true;
}
