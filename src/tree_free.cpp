
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"
#include "standalone_fast_spawn.h"

#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <new>

namespace {

using TreeFree_t = void(__fastcall*)(void* owner, void** slots, uint32_t depth);

struct Kind {
    uintptr_t at;
    const char* what;
    TreeFree_t orig;
    std::atomic<uint64_t> moved;
};

Kind g_kinds[] = {
    {0x1408ecb30, "loaded-vehicle trees", nullptr, {0}},
    {0x1408e4950, "body trees (4-byte leaves)", nullptr, {0}},
    {0x1408e49f0, "body trees (0x20 leaves)", nullptr, {0}},
    {0x1408e81c0, "body trees (0x18 leaves)", nullptr, {0}},
    {0x1408e53f0, "body octrees (0xa0)", nullptr, {0}},
    {0x1408e4fb0, "body octrees (0x438)", nullptr, {0}},
};
constexpr size_t kKinds = sizeof g_kinds / sizeof g_kinds[0];

struct AnimationTracks {
    void* data;
    uint32_t count;
};
using AnimationFree_t = void(__fastcall*)(AnimationTracks*, uint32_t);
AnimationFree_t g_animation_free = nullptr;
uintptr_t g_animation_callers[2]{};
constexpr uint32_t kAnimationQueueLimit = 64;
uint32_t g_animation_queued = 0;
std::atomic<uint64_t> g_animation_moved{0};
std::atomic<uint64_t> g_animation_us{0};

struct Job {
    uint32_t kind;
    uint32_t depth;
    union {
        void* children[8];
        AnimationTracks tracks;
    };
};

SRWLOCK g_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
std::deque<Job*> g_queue;
bool g_worker_up = false;
thread_local bool tl_worker = false;

std::atomic<uint64_t> g_inline{0}, g_worker_us{0};
std::atomic<uint32_t> g_peak{0};

DWORD WINAPI worker_main(void*)
{
    tl_worker = true;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    for (;;) {
        AcquireSRWLockExclusive(&g_lock);
        while (g_queue.empty()) SleepConditionVariableSRW(&g_cv, &g_lock, INFINITE, 0);
        Job* job = g_queue.front();
        g_queue.pop_front();
        if (job->kind == kKinds) --g_animation_queued;
        ReleaseSRWLockExclusive(&g_lock);
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        const bool animation = job->kind == kKinds;
        if (animation) g_animation_free(&job->tracks, 0);
        else g_kinds[job->kind].orig(nullptr, job->children, job->depth);
        QueryPerformanceCounter(&t1);
        (animation ? g_animation_us : g_worker_us)
            .fetch_add(static_cast<uint64_t>((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart), std::memory_order_relaxed);
        delete job;
    }
}

template <size_t K>
void __fastcall tree_free_detour(void* owner, void** slots, uint32_t depth)
{
    Kind& kind = g_kinds[K];
    if (tl_worker || !g_worker_up || !slots) {
        kind.orig(owner, slots, depth);
        return;
    }
    bool any = false;
    for (int i = 0; i < 8; i++) any |= slots[i] != nullptr;
    if (!any) return; // nothing to free: the game's function would only read the 8 slots
    Job* job = new (std::nothrow) Job;
    if (!job) {
        g_inline.fetch_add(1, std::memory_order_relaxed);
        kind.orig(owner, slots, depth);
        return;
    }
    job->kind = K;
    job->depth = depth;
    memcpy(job->children, slots, sizeof job->children);
    memset(slots, 0, sizeof job->children); // the game's function leaves every slot zero
    AcquireSRWLockExclusive(&g_lock);
    g_queue.push_back(job);
    uint32_t n = static_cast<uint32_t>(g_queue.size());
    ReleaseSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_cv);
    kind.moved.fetch_add(1, std::memory_order_relaxed);
    uint32_t peak = g_peak.load(std::memory_order_relaxed);
    while (n > peak && !g_peak.compare_exchange_weak(peak, n)) {}
}

bool retire_animation_tracks(AnimationTracks& tracks)
{
    if (!tracks.data || !tracks.count) return false;
    Job* job = new (std::nothrow) Job;
    if (!job) return false;
    job->kind = kKinds;
    job->tracks = tracks;
    bool queued = false;
    AcquireSRWLockExclusive(&g_lock);
    try {
        if (g_animation_queued < kAnimationQueueLimit) {
            g_queue.push_back(job);
            ++g_animation_queued;
            // Only the detached track allocations go to the worker. The caller keeps its own header.
            tracks.data = nullptr;
            tracks.count = 0;
            queued = true;
        }
    } catch (const std::bad_alloc&) {
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (queued) {
        g_animation_moved.fetch_add(1, std::memory_order_relaxed);
        WakeConditionVariable(&g_cv);
    } else delete job;
    return queued;
}

void __fastcall animation_free_detour(AnimationTracks* tracks, uint32_t count)
{
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (!tl_worker && g_worker_up && !count && tracks &&
        (caller == g_animation_callers[0] || caller == g_animation_callers[1]) &&
        retire_animation_tracks(*tracks)) return;
    g_animation_free(tracks, count);
}

bool install_animation_free()
{
    const uintptr_t destroy = native_find_pattern("48 89 7B 44 48 8D 4B 28 33 D2 E8 ?? ?? ?? ?? 90 48 8D 4B 18 33 D2 E8");
    const uintptr_t parse = native_find_pattern("90 33 D2 48 8D 4D 90 E8 ?? ?? ?? ?? 90 33 D2 48 8D 4D 80 E8");
    const auto call_at = [](uintptr_t match, size_t before, size_t size, size_t offset) -> uintptr_t {
        uintptr_t begin = 0, end = 0;
        if (!native_function_bounds(match, &begin, &end) || match - begin != before || end - begin != size) return 0;
        return match + offset;
    };
    const uintptr_t sites[] = {call_at(destroy, 0x50, 0x83, 10), call_at(parse, 0xd00, 0xd59, 7)};
    const auto target = [](uintptr_t site) -> uintptr_t {
        int32_t relative;
        memcpy(&relative, reinterpret_cast<const void*>(site + 1), sizeof relative);
        return site + 5 + relative;
    };
    uintptr_t begin = 0, end = 0;
    if (!sites[0] || !sites[1]) return false;
    const auto free = target(sites[0]);
    if (free != target(sites[1]) || !native_function_bounds(free, &begin, &end) || begin != free || end - begin != 0xe0)
        return false;
    const auto* code = reinterpret_cast<const uint8_t*>(free);
    if (memcmp(code + 0x12, "\x8b\xea\x48\x8b\xf9\x8b\x41\x08\x3b\xc2", 10)) return false;
    g_animation_callers[0] = sites[0] + 5;
    g_animation_callers[1] = sites[1] + 5;
    return hook_address(free, reinterpret_cast<void*>(&animation_free_detour), reinterpret_cast<void**>(&g_animation_free));
}

void* const kDetours[] = {
    reinterpret_cast<void*>(&tree_free_detour<0>), reinterpret_cast<void*>(&tree_free_detour<1>),
    reinterpret_cast<void*>(&tree_free_detour<2>), reinterpret_cast<void*>(&tree_free_detour<3>),
    reinterpret_cast<void*>(&tree_free_detour<4>), reinterpret_cast<void*>(&tree_free_detour<5>),
};
static_assert(sizeof kDetours / sizeof kDetours[0] == kKinds);

void log_window(void*)
{
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    if (!last) last = now;
    if (now - last < 60000) return;
    last = now;
    uint64_t moved[kKinds], total = 0;
    for (size_t i = 0; i < kKinds; i++) total += moved[i] = g_kinds[i].moved.exchange(0);
    uint64_t inl = g_inline.exchange(0), us = g_worker_us.exchange(0);
    const uint64_t animations = g_animation_moved.exchange(0);
    const uint64_t animation_us = g_animation_us.exchange(0);
    uint32_t peak = g_peak.exchange(0);
    if (animations || animation_us)
        swlog("animation frees 60s: %llu track arrays queued, %.1f ms of work on the worker",
              static_cast<unsigned long long>(animations), animation_us / 1000.0);
    if (!total && !inl) return;
    char parts[512] = "";
    size_t len = 0;
    for (size_t i = 0; i < kKinds && len < sizeof parts; i++)
        if (moved[i])
            len += static_cast<size_t>(snprintf(parts + len, sizeof parts - len, "%s%llu %s", len ? ", " : "",
                                                static_cast<unsigned long long>(moved[i]), g_kinds[i].what));
    swlog("tree frees 60s: %llu voxel trees freed on the background thread (%.1f ms of freeing taken off the game's "
          "threads): %s; %llu on the calling thread, queue peak %u",
          static_cast<unsigned long long>(total), us / 1000.0, parts, static_cast<unsigned long long>(inl), peak);
}

bool install()
{
    if (standalone_fast_spawn("background tree frees")) return true;
    if (!GetPrivateProfileIntW(L"spawn", L"free_in_background", 1, settings_ini())) {
        swlog("tree frees: off in settings");
        return true;
    }
    size_t hooked = 0;
    for (size_t i = 0; i < kKinds; i++) {
        if (hook_game(g_kinds[i].at, kDetours[i], reinterpret_cast<void**>(&g_kinds[i].orig)))
            hooked++;
        else
            swlog("tree frees: %s left to the game (function not found on this build)", g_kinds[i].what);
    }
    const bool animations = install_animation_free();
    if (!hooked && !animations) return false;
    HANDLE h = CreateThread(nullptr, 256 << 10, worker_main, nullptr, 0, nullptr);
    if (!h) {
        swlog("tree frees: no worker thread; the game frees them as before");
        return true; // the hooks pass everything through while g_worker_up is false
    }
    SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(h);
    g_worker_up = true;
    swml()->on_loop(swml_self(), &log_window, nullptr, nullptr, nullptr);
    swlog("background frees: %zu of %zu voxel tree kinds, character animation tracks %s",
          hooked, kKinds, animations ? "on the worker after load and destruction" : "on the game thread");
    return true;
}

HookRegistrar reg{{"background tree frees", /*needs_known_build=*/true, &install}};

} // namespace
