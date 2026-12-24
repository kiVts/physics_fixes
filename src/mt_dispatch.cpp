
#include "ab_turn.h"
#include "algorithm_stock.h"
#include "cpus.h"
#include "manifold_order.h"
#include "mesh_parts.h"
#include "mt_dispatch.h"
#include "mt_settings.h"
#include "pair_order.h"
#include "phys_pool.h"

#include "bullet_rtti.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <vector>

bool addon_parallel_suspended(int phase); // addon_api.cpp

namespace {

constexpr uintptr_t kDispatchAll = 0x1400d8450, kGetNewManifold = 0x1400d7f40, kReleaseManifold = 0x1400d81e0,
                    kAllocAlgorithm = 0x1400d8630, kFreeAlgorithm = 0x1400d8660;
constexpr size_t kDispatcherNearCallback = 0x30;               // btCollisionDispatcher::m_nearCallback
constexpr size_t kPairCacheCount = 0xc, kPairCacheData = 0x18; // btHashedOverlappingPairCache::m_overlappingPairArray
constexpr size_t kPairSize = 0x20;                              // btBroadphasePair
constexpr size_t kManifoldCount = 0x14, kManifolds = 0x20;      // btCollisionDispatcher::m_manifoldsPtr
constexpr size_t kManifoldPlace = 0x600;                        // btPersistentManifold::m_index1a: its place there
constexpr size_t kObjInternalType = 0x1f0, kObjFlags = 0x1a0, kObjActivation = 0x1b0, kPairAlgorithm = 0x10;
constexpr int kCoSoftBody = 8, kCfStatic = 1;

using DispatchAll_t = void(__fastcall*)(void* dispatcher, void* pair_cache, const void* info, void* dispatcher2);
using Near_t = void(__fastcall*)(void* pair, void* dispatcher, const void* info);
using GetNewManifold_t = void*(__fastcall*)(void* dispatcher, const void* b0, const void* b1);
using ReleaseManifold_t = void(__fastcall*)(void* dispatcher, void* manifold);
using AllocAlgorithm_t = void*(__fastcall*)(void* dispatcher, int size);
using FreeAlgorithm_t = void(__fastcall*)(void* dispatcher, void* ptr);
DispatchAll_t g_dispatch_all = nullptr;
GetNewManifold_t g_get_new_manifold = nullptr;
ReleaseManifold_t g_release_manifold = nullptr;
AllocAlgorithm_t g_alloc_algorithm = nullptr;
FreeAlgorithm_t g_free_algorithm = nullptr;

std::atomic<bool> g_parallel{false}; // a parallel phase is running
thread_local bool tl_worker = false;  // this thread is processing pairs of a parallel phase
SRWLOCK g_pool_lock = SRWLOCK_INIT;
int g_threads = 0, g_min_pairs = 256;

// --- locked dispatcher pools ---------------------------------------------------------------------------
struct PoolGuard {
    bool locked;
    PoolGuard() : locked(g_parallel.load(std::memory_order_acquire))
    {
        if (locked) AcquireSRWLockExclusive(&g_pool_lock);
    }
    ~PoolGuard()
    {
        if (locked) ReleaseSRWLockExclusive(&g_pool_lock);
    }
};
// In a pass that keeps the game's order: what each of its threads did to the list of contact lists, and which pair it is running.
struct alignas(64) Notes {
    std::vector<manifold_order::Op> ops;
};
constexpr int kNoteSlots = 33;
Notes g_notes[kNoteSlots];
bool g_exact = false;                  // this pass; written before its threads start and after they are done
void* g_exact_dispatcher = nullptr;
std::atomic<int> g_unknown_pair{0};    // notes of threads that ran no pair of their own
thread_local Notes* tl_notes = nullptr;
thread_local int tl_pair = -1;
int& place_of(void* manifold) { return *reinterpret_cast<int*>(static_cast<uint8_t*>(manifold) + kManifoldPlace); }
bool noted(void* d) { return g_exact && tl_notes && d == g_exact_dispatcher; }
void note(void* list, bool gone)
{
    if (tl_pair < 0) g_unknown_pair.fetch_add(1, std::memory_order_relaxed);
    tl_notes->ops.push_back({tl_pair, place_of(list), gone, list});
}

// exact_check: the game's own pass is running, and what it does to the list is written down.
struct Watched {
    void* dispatcher = nullptr;
    Near_t near_cb = nullptr;
    const uint8_t* pairs = nullptr;
    int pair = -1;
    struct Change { int pair, list; bool gone; }; // list: its number, first those there were, then the new ones
    std::vector<Change> changes;
    std::vector<void*> lists;                  // by number
    std::unordered_map<void*, int> number;     // of those there are now (the game hands blocks out again)
    void made(void* m)
    {
        const int n = static_cast<int>(lists.size());
        lists.push_back(m), number[m] = n;
        changes.push_back({pair, n, false});
    }
    void gone(void* m)
    {
        auto it = number.find(m);
        changes.push_back({pair, it == number.end() ? -1 : it->second, true});
        if (it != number.end()) number.erase(it);
    }
};
Watched g_watched;
void __fastcall watched_near(void* pair, void* dispatcher, const void* info)
{
    g_watched.pair = static_cast<int>((static_cast<const uint8_t*>(pair) - g_watched.pairs) / ptrdiff_t(kPairSize));
    g_watched.near_cb(pair, dispatcher, info);
}
bool watched(void* d) { return d == g_watched.dispatcher && GetCurrentThreadId() == world_physics_thread(); }

void* __fastcall get_new_manifold_detour(void* d, const void* b0, const void* b1)
{
    if (g_watched.dispatcher && watched(d)) {
        void* m = g_get_new_manifold(d, b0, b1);
        if (m) g_watched.made(m);
        return m;
    }
    PoolGuard g;
    void* m = g_get_new_manifold(d, b0, b1);
    if (m && noted(d)) note(m, false);
    return m;
}
void __fastcall release_manifold_detour(void* d, void* m)
{
    if (noted(d)) return note(m, true); // it stays where it is until the threads are done
    if (g_watched.dispatcher && watched(d)) g_watched.gone(m);
    PoolGuard g;
    g_release_manifold(d, m);
}
// This thread's own blocks in the pass that is running, for its dispatcher.
thread_local algorithm_stock::Stock tl_stock;
void* g_pass_dispatcher = nullptr; // written before the pass's threads start and after they are done
bool g_own_blocks = true;
bool own_blocks(const void* d) { return tl_worker && g_own_blocks && d == g_pass_dispatcher; }
void* __fastcall alloc_algorithm_detour(void* d, int size)
{
    const bool own = own_blocks(d);
    if (own)
        if (void* kept = tl_stock.take(size)) return kept;
    PoolGuard g;
    void* p = g_alloc_algorithm(d, size);
    if (own) tl_stock.taken(p, size);
    return p;
}
void __fastcall free_algorithm_detour(void* d, void* p)
{
    if (own_blocks(d) && tl_stock.give(p)) return;
    PoolGuard g;
    g_free_algorithm(d, p);
}
void give_blocks_back() // each thread of a pass, before it ends
{
    if (!tl_stock.kept()) return tl_stock.end([](void*) {});
    PoolGuard g;
    tl_stock.end([](void* p) { g_free_algorithm(g_pass_dispatcher, p); });
}

// --- worker pool -----------------------------------------------------------------------------------------
struct Job {
    uint8_t* pairs = nullptr;
    void* dispatcher = nullptr;
    const void* info = nullptr;
    Near_t near_cb = nullptr;
};
Job g_job;
pair_order::Sharing g_sharing; // which thread runs which pair

void run_shares()
{
    uint64_t t = __rdtsc();
    while (g_sharing.take([&t](int i) {
        uint8_t* pair = g_job.pairs + size_t(i) * kPairSize;
        const auto *a = *reinterpret_cast<const void* const*>(pair), *b = *reinterpret_cast<const void* const*>(pair + 8);
        tl_pair = i;
        g_job.near_cb(pair, g_job.dispatcher, g_job.info);
        const uint64_t now = __rdtsc();
        g_sharing.note(i, a, b, now - t + mesh_parts_others());
        t = now;
    })) {}
}

std::vector<int> g_ser;

// Threads of the pass that still have pairs. One without helps them: their big vehicles' parts are open to it. It stays while
// there are such parts or some are coming, and a moment longer: at the start of a pass with few pairs nobody has got to one yet.
// It doesn't wait for the pass to end: on a PC with few processors others need this one.
alignas(64) std::atomic<int> g_with_pairs{0};
constexpr uint64_t kPatience = 80'000; // cycles, ~0.02 ms
uint64_t help_others()
{
    uint64_t spent = 0;
    for (uint64_t idle = __rdtsc(); g_with_pairs.load(std::memory_order_acquire) > 0;) {
        if (const uint64_t c = mesh_parts_help()) {
            spent += c;
            idle = __rdtsc();
        } else if (mesh_parts_coming()) { // before the clock: this thread may have been off its processor meanwhile
            idle = __rdtsc();
            _mm_pause();
        } else if (__rdtsc() - idle < kPatience) {
            _mm_pause();
        } else {
            break;
        }
    }
    return spent;
}

constexpr int kSlots = 17;
AbTurn g_long_turn{"long_first"}; // [parallel] long_first (2: on and off in turns, for measuring)
uint64_t g_busy[kSlots] = {}, g_busy_sum[kSlots] = {}, g_busy_max = 0, g_split_cycles = 0, g_job_cycles = 0, g_long = 0, g_longest = 0;

void pairs_job(int slot, void*)
{
    tl_worker = true;
    tl_notes = slot >= 0 && slot < kNoteSlots ? &g_notes[slot] : nullptr;
    mesh_parts_thread(slot);
    uint64_t t0 = __rdtsc();
    if (slot == 0)
        for (int i : g_ser) tl_pair = i, g_job.near_cb(g_job.pairs + size_t(i) * kPairSize, g_job.dispatcher, g_job.info);
    run_shares();
    tl_pair = -1; // from here on it only helps with parts of others' pairs, which make and give back nothing
    g_with_pairs.fetch_sub(1, std::memory_order_release);
    uint64_t busy = __rdtsc() - t0;
    busy += help_others();
    mesh_parts_thread_end();
    give_blocks_back();
    if (slot >= 0 && slot < kSlots) g_busy[slot] = busy; // each slot writes its own entry
    tl_notes = nullptr;
    tl_worker = false;
}

// --- the list of contact lists after a pass, in the game's order ------------------------------------------------------------------
AbTurn g_exact_turn{"exact_order"}; // [parallel] exact_order (2: on and off in turns, for measuring)
bool g_exact_broken = false;
manifold_order::Settler g_settler;
std::vector<manifold_order::Op> g_ops;
uint64_t g_exact_passes = 0, g_exact_ops = 0, g_exact_cycles = 0;

int manifold_count(const void* d) { return *reinterpret_cast<const int*>(static_cast<const uint8_t*>(d) + kManifoldCount); }
void** manifold_list(void* d) { return *reinterpret_cast<void***>(static_cast<uint8_t*>(d) + kManifolds); }

void exact_off(const char* why)
{
    if (!g_exact_broken) swlog("parallel: exact_order off: %s", why);
    g_exact_broken = true;
}

// The array is where it is expected, and each contact list knows its place in it (a few are looked at).
bool list_as_expected(void* d)
{
    __try {
        const int n = manifold_count(d);
        void** list = manifold_list(d);
        if (n < 0 || n > 50000000 || (n && !list)) return false;
        for (int i = 0, step = std::max(n / 8, 1); i < n; i += step)
            if (place_of(list[i]) != i) return false;
        return !n || place_of(list[n - 1]) == n - 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void settle_manifolds(void* d, int before)
{
    const uint64_t t0 = __rdtsc();
    g_ops.clear();
    int gone = 0;
    for (Notes& n : g_notes) {
        g_ops.insert(g_ops.end(), n.ops.begin(), n.ops.end());
        n.ops.clear();
    }
    for (const auto& o : g_ops) gone += o.gone;
    ++g_exact_passes, g_exact_ops += g_ops.size();
    if (g_unknown_pair.exchange(0)) exact_off("a contact list was made or given back outside a pair");
    if (!g_ops.empty()) {
        const int now = manifold_count(d);
        void** list = manifold_list(d);
        std::vector<void*> left;
        if (!g_settler.settle(list, before, now, g_ops, [](void* m, int place) { place_of(m) = place; })) {
            exact_off("the threads' notes don't fit the list");
            for (const auto& o : g_ops) // in any order, but none stays (and none that only stands where a given back one was goes)
                if (o.gone && std::find(left.begin(), left.end(), o.list) == left.end()) left.push_back(o.list);
        }
        for (int i = now - 1; left.empty() && i >= now - gone; --i) g_release_manifold(d, list[i]); // each is the last one: it is only cut off
        for (void* m : left) g_release_manifold(d, m);
    }
    g_exact_cycles += __rdtsc() - t0;
}

// exact_check: the game's own pass on this input, then our ordering of its changes, made in another order, against the list it left.
int g_check_every = 0;
uint64_t g_check_passes = 0, g_checked = 0, g_checked_changes = 0;
void checked_dispatch(void* dispatcher, void* pair_cache, const void* info, void* dispatcher2, const uint8_t* pairs)
{
    const int before = manifold_count(dispatcher);
    void** list = manifold_list(dispatcher);
    Watched& w = g_watched;
    w.lists.assign(list, list + before), w.changes.clear(), w.number.clear();
    for (int i = 0; i < before; ++i) w.number[list[i]] = i;
    auto& slot = *reinterpret_cast<Near_t*>(static_cast<uint8_t*>(dispatcher) + kDispatcherNearCallback);
    w.near_cb = slot, w.pairs = pairs, w.pair = -1, w.dispatcher = dispatcher;
    slot = &watched_near;
    g_dispatch_all(dispatcher, pair_cache, info, dispatcher2);
    slot = w.near_cb;
    w.dispatcher = nullptr;
    // the pairs in another order, as threads come to them
    std::vector<std::pair<uint32_t, size_t>> turn;
    for (size_t i = 0; i < w.changes.size(); ++i) turn.emplace_back(uint32_t(w.changes[i].pair) * 2654435761u, i);
    std::stable_sort(turn.begin(), turn.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<manifold_order::Op> ops;
    std::vector<void*> array(w.lists.begin(), w.lists.begin() + before);
    std::vector<int> place(w.lists.size());
    for (int i = 0; i < before; ++i) place[size_t(i)] = i;
    int gone = 0;
    for (const auto& [key, i] : turn) {
        const auto& c = w.changes[i];
        if (c.list < 0) return exact_off("the game's own pass gave back a contact list that wasn't in the list");
        if (!c.gone) place[size_t(c.list)] = static_cast<int>(array.size()), array.push_back(w.lists[size_t(c.list)]);
        ops.push_back({c.pair, place[size_t(c.list)], c.gone}), gone += c.gone;
    }
    const int now = static_cast<int>(array.size());
    manifold_order::Settler settler;
    const bool taken = settler.settle(array.data(), before, now, ops, [](void*, int) {});
    list = manifold_list(dispatcher);
    if (!taken || manifold_count(dispatcher) != now - gone || (now > gone && std::memcmp(list, array.data(), size_t(now - gone) * sizeof(void*))))
        return exact_off("the game's own pass left the contact lists in another order than ours would");
    ++g_checked, g_checked_changes += ops.size();
}

// --- stats ------------------------------------------------------------------------------------------------------
uint64_t g_dispatches = 0, g_parallel_dispatches = 0, g_pairs_total = 0, g_listed = 0, g_serial_pairs = 0, g_cycles = 0;
ULONGLONG g_window = 0;
uint64_t g_window_tsc = 0;

void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (!g_window) {
        g_window = now;
        g_window_tsc = __rdtsc();
        return;
    }
    if (now - g_window < 5000) return;
    double secs = (now - g_window) / 1000.0;
    double cyc_per_ms = double(__rdtsc() - g_window_tsc) / (secs * 1000.0);
    swlog("parallel 5s: %.0f dispatches/s (%.0f%% parallel on %d threads), %.0f pairs per dispatch, %.0f on the physics thread only"
          " (soft bodies), %.3f ms per dispatch, %.1f ms/s",
          g_dispatches / secs, g_dispatches ? 100.0 * g_parallel_dispatches / g_dispatches : 0.0, g_threads + 1,
          g_dispatches ? double(g_pairs_total) / g_dispatches : 0.0, g_dispatches ? double(g_serial_pairs) / g_dispatches : 0.0,
          g_dispatches ? g_cycles / cyc_per_ms / g_dispatches : 0.0, g_cycles / cyc_per_ms / secs);
    if (g_parallel_dispatches && g_listed != g_pairs_total)
        swlog("parallel 5s: %.0f pairs in the list, those of sleeping ground left out", double(g_listed) / double(g_parallel_dispatches));
    if (g_parallel_dispatches) {
        // Where a parallel dispatch's wall time goes: sorting out soft-body pairs (serial, before the workers start),
        // the pool run (wake, pairs, last thread finishing), and per thread the time actually on pairs.
        double pd = double(g_parallel_dispatches), busy = 0;
        for (int i = 0; i <= g_threads && i < kSlots; i++) busy += double(g_busy_sum[i]);
        swlog("parallel 5s: per parallel dispatch ms: split %.3f, pool run %.3f, on pairs per thread avg %.3f, busiest %.3f "
              "(threads busy %.0f%% of the pool run); %.0f long pairs first, the longest %.3f",
              g_split_cycles / cyc_per_ms / pd, g_job_cycles / cyc_per_ms / pd, busy / (g_threads + 1) / cyc_per_ms / pd,
              g_busy_max / cyc_per_ms / pd, g_job_cycles ? 100.0 * busy / (g_threads + 1) / double(g_job_cycles) : 0.0,
              double(g_long) / pd, g_longest / cyc_per_ms / pd);
        if (g_exact_passes)
            swlog("parallel 5s: contact lists in the game's order after %llu passes: %.1f made or given back each, %.4f ms",
                  static_cast<unsigned long long>(g_exact_passes), double(g_exact_ops) / double(g_exact_passes), g_exact_cycles / cyc_per_ms / double(g_exact_passes));
        g_exact_passes = g_exact_ops = g_exact_cycles = 0;
        if (g_checked)
            swlog("parallel 5s: %llu passes of the game's own compared with our order so far (%llu lists made or given back): all alike", static_cast<unsigned long long>(g_checked),
                  static_cast<unsigned long long>(g_checked_changes));
    }
    for (auto& b : g_busy_sum) b = 0;
    g_busy_max = g_split_cycles = g_job_cycles = g_long = g_longest = 0;
    g_dispatches = g_parallel_dispatches = g_pairs_total = g_listed = g_serial_pairs = g_cycles = 0;
    g_window = now;
    g_window_tsc = __rdtsc();
}

void (*g_after_parallel[4])() = {};

bool read_pairs_raw(void* cache, int& n, uint8_t*& data)
{
    __try {
        n = *reinterpret_cast<const int*>(static_cast<uint8_t*>(cache) + kPairCacheCount);
        data = *reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(cache) + kPairCacheData);
        return n >= 0 && n < 50000000 && (n == 0 || data);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_soft(const uint8_t* pair)
{
    const uint8_t* p0 = *reinterpret_cast<const uint8_t* const*>(pair);
    const uint8_t* p1 = *reinterpret_cast<const uint8_t* const*>(pair + 8);
    const uint8_t* o0 = *reinterpret_cast<const uint8_t* const*>(p0);
    const uint8_t* o1 = *reinterpret_cast<const uint8_t* const*>(p1);
    return *reinterpret_cast<const int*>(o0 + kObjInternalType) == kCoSoftBody ||
           *reinterpret_cast<const int*>(o1 + kObjInternalType) == kCoSoftBody;
}

// Two pieces of ground at rest, never collided: the near callback asks needsCollision first, which says no while both are asleep
// (activation 2 or 5), and leaves. Most pairs of a list with the ground's own pairs in it.
bool nothing_to_do(const uint8_t* pair)
{
    if (*reinterpret_cast<const void* const*>(pair + kPairAlgorithm)) return false;
    for (size_t side : {size_t(0), size_t(8)}) {
        const uint8_t* object = **reinterpret_cast<const uint8_t* const* const*>(pair + side);
        const int a = *reinterpret_cast<const int*>(object + kObjActivation);
        if (!(*reinterpret_cast<const int*>(object + kObjFlags) & kCfStatic) || (a != 2 && a != 5)) return false;
    }
    return true;
}

// Sorts the pairs: how many there is something to do for, or -1.
int split_raw(uint8_t* data, int n)
{
    __try {
        g_ser.clear();
        g_sharing.begin(n, g_threads + 1);
        int todo = 0;
        for (int i = 0; i < n; i++) {
            const uint8_t* pair = data + size_t(i) * kPairSize;
            if (nothing_to_do(pair)) continue;
            ++todo;
            if (is_soft(pair)) g_ser.push_back(i);
            else g_sharing.add(i, *reinterpret_cast<const void* const*>(pair), *reinterpret_cast<const void* const*>(pair + 8));
        }
        g_sharing.ready();
        return todo;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

std::atomic<void*> g_last_pair_cache{nullptr};

void __fastcall dispatch_all_detour(void* dispatcher, void* pair_cache, const void* info, void* dispatcher2)
{
    if (GetCurrentThreadId() == world_physics_thread()) g_last_pair_cache.store(pair_cache, std::memory_order_relaxed);
    // addon_parallel_suspended: an addon script asked for the game's own path for a while (addon_api.cpp)
    if (g_threads <= 0 || GetCurrentThreadId() != world_physics_thread() || g_parallel.load() || addon_parallel_suspended(1)) {
        g_dispatch_all(dispatcher, pair_cache, info, dispatcher2);
        return;
    }
    uint64_t t0 = __rdtsc();
    if (g_long_turn.mode == 2) g_sharing.long_first(g_long_turn.on());
    int n = 0;
    uint8_t* data = nullptr;
    Near_t near_cb = *reinterpret_cast<Near_t*>(static_cast<uint8_t*>(dispatcher) + kDispatcherNearCallback);
    g_dispatches++;
    const int todo = near_cb && read_pairs_raw(pair_cache, n, data) && g_sharing.worth(n, g_min_pairs) ? split_raw(data, n) : -1;
    const bool split = todo >= 0 && g_sharing.worth(todo, g_min_pairs);
    uint64_t t_split = __rdtsc();
    if (split && g_check_every > 0 && g_exact_turn.on() && !g_exact_broken && ++g_check_passes % uint64_t(g_check_every) == 0 && list_as_expected(dispatcher)) {
        checked_dispatch(dispatcher, pair_cache, info, dispatcher2, data);
        for (auto fn : g_after_parallel)
            if (fn) fn();
        return;
    }
    if (!split) {
        g_dispatch_all(dispatcher, pair_cache, info, dispatcher2);
        g_sharing.end(__rdtsc() - t_split);
        g_cycles += __rdtsc() - t0;
        maybe_log();
        return;
    }
    g_parallel_dispatches++;
    g_pairs_total += todo, g_listed += n;
    g_serial_pairs += g_ser.size();

    g_job.pairs = data;
    g_job.dispatcher = dispatcher;
    g_job.info = info;
    g_job.near_cb = near_cb;
    for (auto& b : g_busy) b = 0;
    g_with_pairs.store(g_threads + 1, std::memory_order_relaxed);
    const int manifolds_before = manifold_count(dispatcher);
    if (g_exact_turn.on() && !g_exact_broken && g_threads < kNoteSlots) {
        if (list_as_expected(dispatcher)) g_exact = true, g_exact_dispatcher = dispatcher;
        else exact_off("the contact lists aren't kept as expected");
    }
    g_pass_dispatcher = dispatcher;
    mesh_parts_begin(dispatcher, g_threads + 1);
    g_parallel.store(true, std::memory_order_release);
    uint64_t t_run = __rdtsc();
    phys_pool_run(g_threads, &pairs_job, nullptr);
    uint64_t t_done = __rdtsc();
    g_parallel.store(false, std::memory_order_release);
    g_pass_dispatcher = nullptr;
    if (g_exact) {
        g_exact = false, g_exact_dispatcher = nullptr;
        settle_manifolds(dispatcher, manifolds_before);
    }
    mesh_parts_end();
    g_split_cycles += t_split - t0, g_job_cycles += t_done - t_run;
    uint64_t most = 0, all = 0;
    for (int i = 0; i <= g_threads && i < kSlots; i++) g_busy_sum[i] += g_busy[i], most = std::max(most, g_busy[i]), all += g_busy[i];
    g_sharing.end(all);
    g_long += g_sharing.long_ones(), g_longest += g_sharing.longest();
    g_busy_max += most;
    for (auto fn : g_after_parallel)
        if (fn) fn();
    g_cycles += __rdtsc() - t0;
    maybe_log();
}

} // namespace

bool mt_dispatch_active() { return g_parallel.load(std::memory_order_relaxed); }
bool mt_dispatch_enabled() { return g_threads > 0; } // addon_api.cpp
bool mt_is_worker() { return tl_worker; }
void* mt_last_pair_cache() { return g_last_pair_cache.load(std::memory_order_relaxed); }

void mt_set_after_parallel(void (*fn)())
{
    for (auto& slot : g_after_parallel)
        if (!slot) {
            slot = fn;
            return;
        }
}

namespace {

bool install()
{
    std::wstring ini = settings_ini();
    int threads = static_cast<int>(GetPrivateProfileIntW(L"parallel", L"threads", 0, ini.c_str()));
    g_min_pairs = static_cast<int>(GetPrivateProfileIntW(L"parallel", L"min_pairs", 256, ini.c_str()));
    g_long_turn.read(L"parallel", L"long_first", L"long_first_period_s", 1);
    const bool long_first = g_long_turn.mode != 0;
    g_sharing.long_first(long_first);
    g_own_blocks = GetPrivateProfileIntW(L"parallel", L"own_blocks", 1, ini.c_str()) != 0;
    g_exact_turn.read(L"parallel", L"exact_order", L"exact_order_period_s", mt_area(L"exact_order"));
    g_check_every = static_cast<int>(GetPrivateProfileIntW(L"parallel", L"exact_check", 0, ini.c_str()));
    int hw = usable_processors();
    if (!mt_area(L"physics")) threads = 1; // [multithreading] physics=0: the game's one thread
    if (threads <= 0) threads = auto_threads(6);
    g_threads = std::min(threads, phys_pool_threads()) - 1; // worker threads besides the physics thread
    if (g_threads <= 0) {
        g_threads = 0;
        swlog("parallel: off (threads=%d, %d logical processors)", threads, hw);
        return true;
    }
    constexpr const char* kDispatcher = "btCollisionDispatcher";
    if (!bullet_all_found({{kGetNewManifold, kDispatcher, 2}, {kReleaseManifold, kDispatcher, 3}, {kAllocAlgorithm, kDispatcher, 13},
                           {kFreeAlgorithm, kDispatcher, 14}, {kDispatchAll, kDispatcher, 7}}))
        return false;
    if (!hook_bullet(kGetNewManifold, "btCollisionDispatcher", 2, reinterpret_cast<void*>(&get_new_manifold_detour), reinterpret_cast<void**>(&g_get_new_manifold)) ||
        !hook_bullet(kReleaseManifold, "btCollisionDispatcher", 3, reinterpret_cast<void*>(&release_manifold_detour), reinterpret_cast<void**>(&g_release_manifold)) ||
        !hook_bullet(kAllocAlgorithm, "btCollisionDispatcher", 13, reinterpret_cast<void*>(&alloc_algorithm_detour), reinterpret_cast<void**>(&g_alloc_algorithm)) ||
        !hook_bullet(kFreeAlgorithm, "btCollisionDispatcher", 14, reinterpret_cast<void*>(&free_algorithm_detour), reinterpret_cast<void**>(&g_free_algorithm)) ||
        !hook_bullet(kDispatchAll, "btCollisionDispatcher", 7, reinterpret_cast<void*>(&dispatch_all_detour), reinterpret_cast<void**>(&g_dispatch_all)))
        return false;
    swlog("parallel: collision pairs on %d threads (%d logical processors), min %d pairs per dispatch, %s; the contact lists' game order: %s"
          " (\"parallel 5s\" lines)",
          g_threads + 1, hw, g_min_pairs, long_first ? "those that took long in the last step first" : "in the list's order", g_exact_turn.state());
    return true;
}

HookRegistrar reg{{"parallel_narrowphase", /*needs_known_build=*/true, &install}};

} // namespace
