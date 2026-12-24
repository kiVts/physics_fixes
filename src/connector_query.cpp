
#include "connector_query_core.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>

namespace {

using namespace connector_query;

constexpr uintptr_t kQuery = 0x1408e2c70, kCollectAll = 0x1408ec7b0, kGrow = 0x1408de0b0;
using Query_t = void(__fastcall*)(void* ctx, void* out, const double* q, const void* node);
using Collect_t = void(__fastcall*)(void* ctx, void* out, const void* node);

Query_t g_orig = nullptr;
Collect_t g_collect = nullptr;
Grow g_grow = nullptr;
std::atomic<bool> g_on{false};
int g_mode = 0;
uint64_t g_period_ms = 60000;
bool phase_on() { return g_mode == 1 || (GetTickCount64() / g_period_ms) % 2 == 0; }
thread_local int t_depth = 0;
uint64_t g_top = 0;                 // outermost queries (one thread: the world update)
std::atomic<uint64_t> g_calls{0}, g_items{0}, g_pushed{0}, g_checked{0}, g_game{0};
struct Scratch {                     // the self-check's output ring (layout of the game's)
    void* data = nullptr;
    uint32_t cap = 0, head = 0, count = 0, pad = 0;
} g_scratch;
ULONGLONG g_last_log = 0;

void walk(void* ctx, void* out, const double* q, const void* node);

void __fastcall query_detour(void* ctx, void* out, const double* q, const void* node)
{
    if (!g_on.load(std::memory_order_relaxed) || !node || !out || !q || (t_depth == 0 && g_mode == 2 && !phase_on())) {
        g_orig(ctx, out, q, node);
        return;
    }
    const bool top = t_depth == 0;
    uint32_t before = 0;
    if (top) before = rd<uint32_t>(out, kOutCount);
    t_depth++;
    __try {
        walk(ctx, out, q, node);
    } __finally {
        t_depth--;
    }
    if (!top || (++g_top & 255)) return;
    // self-check: the game's code into the scratch ring, the same list in the same order
    const uint32_t ours = rd<uint32_t>(out, kOutCount) - before;
    g_scratch.head = 0, g_scratch.count = 0;
    t_depth++;
    g_on.store(false, std::memory_order_relaxed); // the game's recursion must run the game's code throughout
    g_orig(ctx, &g_scratch, q, node);
    g_on.store(true, std::memory_order_relaxed);
    t_depth--;
    bool same = g_scratch.count == ours;
    const uint32_t ocap = rd<uint32_t>(out, kOutCap), ohead = rd<uint32_t>(out, kOutHead);
    void** odata = rd<void**>(out, kOutData);
    void** sdata = static_cast<void**>(g_scratch.data);
    for (uint32_t i = 0; same && i < ours; i++) {
        const uint32_t oi = uint32_t(ohead + before + i) % ocap, si = uint32_t(g_scratch.head + i) % g_scratch.cap;
        same = odata[oi] == sdata[si];
    }
    g_checked.fetch_add(1, std::memory_order_relaxed);
    if (!same) {
        g_on.store(false, std::memory_order_relaxed);
        swlog("connector query: self-check FAILED (%u items here, %u from the game's code): off for the session", ours, g_scratch.count);
    }
}

void walk(void* ctx, void* out, const double* q, const void* node)
{
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const double* n = static_cast<const double*>(node);
    if (outside(n, q)) return;
    if (!ring_ok(node)) { // the game's code reads it its own way
        g_game.fetch_add(1, std::memory_order_relaxed);
        g_orig(ctx, out, q, node);
        return;
    }
    uint64_t items = 0, pushed = 0;
    if (inside(n, q)) {
        for (int c = 0; c < kChildCount; c++) {
            const void* child = rd<const void*>(node, kChildren + 8 * size_t(c));
            if (child) g_collect(ctx, out, child);
        }
        each_item(node, [&](void* item) {
            items++, pushed++;
            push(out, item, g_grow);
        });
    } else {
        for (int c = 0; c < kChildCount; c++) {
            const void* child = rd<const void*>(node, kChildren + 8 * size_t(c));
            if (child) query_detour(ctx, out, q, child);
        }
        each_item(node, [&](void* item) {
            items++;
            if (outside(static_cast<const double*>(item), q)) return;
            pushed++;
            push(out, item, g_grow);
        });
    }
    g_items.fetch_add(items, std::memory_order_relaxed);
    g_pushed.fetch_add(pushed, std::memory_order_relaxed);
}

bool install()
{
    g_mode = int(GetPrivateProfileIntW(L"physics", L"connector_query", 0, settings_ini()));
    g_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"physics", L"connector_query_period_s", 60, settings_ini()));
    if (g_mode != 1 && g_mode != 2) {
        swlog("connector query: off in settings");
        return true;
    }
    g_collect = reinterpret_cast<Collect_t>(game_live(kCollectAll));
    g_grow = reinterpret_cast<Grow>(game_live(kGrow));
    if (!g_collect || !g_grow) {
        game_code_missing("connector query: the connector pass's collect / ring growth functions");
        return false;
    }
    if (!hook_game(kQuery, reinterpret_cast<void*>(&query_detour), reinterpret_cast<void**>(&g_orig))) return false;
    g_on.store(true);
    swlog("connector query: on (the connector pass's octree query without a DIV per item; self-checked; \"connector query 5s\" lines)");
    return true;
}

HookRegistrar reg{{"connector query", /*needs_known_build=*/true, &install}};

} // namespace

void connector_query_log()
{
    const ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    if (g_last_log) {
        const uint64_t calls = g_calls.exchange(0);
        if (calls || g_mode == 2)
            swlog("connector query 5s: %s, phase %s; %llu node visits, %llu items tested, %llu pushed, %llu to the game's code; %llu self-checks ok%s",
                  g_mode == 2 ? "A/B" : "on", phase_on() ? "ON" : "off", static_cast<unsigned long long>(calls),
                  static_cast<unsigned long long>(g_items.exchange(0)),
                  static_cast<unsigned long long>(g_pushed.exchange(0)), static_cast<unsigned long long>(g_game.exchange(0)),
                  static_cast<unsigned long long>(g_checked.exchange(0)), g_on.load() ? "" : " [off]");
    }
    g_last_log = now;
}
