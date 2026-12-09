
#include "damage_settings.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "overlay_pool.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

using overlay_pool::Chunk;
using overlay_pool::Counts;
using overlay_pool::Ring;

constexpr uintptr_t kReset = 0x1408b8a50, kAppend = 0x1408b8ae0, kBuild = 0x1404a30d0, kCellRebuild = 0x1404a2ad0;

using Reset_t = void(__fastcall*)(Ring* scratch);
using Append_t = Chunk*(__fastcall*)(Ring* scratch);
Reset_t o_reset = nullptr;
Append_t o_append = nullptr;

// return addresses of the overlay calls
uintptr_t g_reset_ret[overlay_pool::kBuildResets + overlay_pool::kCellResets] = {};
uintptr_t g_append_ret[overlay_pool::kBuildAppends] = {};
uint64_t g_limit = 32ull << 20;

thread_local overlay_pool::Pool tl_pool;

std::atomic<uint64_t> g_lent{0}, g_kept{0}, g_left{0}, g_fresh{0};
std::atomic<int64_t> g_held{0};
std::atomic<bool> g_logging{false};
ULONGLONG g_last_log = 0;

void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    bool expected = false;
    if (!g_logging.compare_exchange_strong(expected, true)) return;
    if (now - g_last_log >= 5000) {
        if (g_last_log) {
            uint64_t lent = g_lent.exchange(0), kept = g_kept.exchange(0), left = g_left.exchange(0), fresh = g_fresh.exchange(0);
            double s = double(now - g_last_log) / 1000.0;
            swlog("overlay pool 5s: %.1f buffers/s reused, %.1f/s allocated by the game (grew past a pooled one or none pooled), "
                  "%.1f/s kept, %.1f/s freed by the game (pool full); %.1f MB held",
                  lent / s, fresh / s, kept / s, left / s, double(g_held.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
        }
        g_last_log = now;
    }
    g_logging.store(false);
}

void count(const Counts& c, uint64_t held_before, uint64_t held_after)
{
    if (c.lent) g_lent.fetch_add(c.lent, std::memory_order_relaxed);
    if (c.kept) g_kept.fetch_add(c.kept, std::memory_order_relaxed);
    if (c.left) g_left.fetch_add(c.left, std::memory_order_relaxed);
    if (c.fresh) g_fresh.fetch_add(c.fresh, std::memory_order_relaxed);
    if (held_after != held_before)
        g_held.fetch_add(static_cast<int64_t>(held_after) - static_cast<int64_t>(held_before), std::memory_order_relaxed);
}

bool on_this_stack(const void* p, uintptr_t sp)
{
    const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const uintptr_t lo = reinterpret_cast<uintptr_t>(tib->StackLimit), hi = reinterpret_cast<uintptr_t>(tib->StackBase);
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return sp >= lo && sp < hi && a >= sp && a + sizeof(Ring) <= hi && a - sp < 0x4000;
}

void __fastcall reset_detour(Ring* scratch)
{
    const uintptr_t ra = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (scratch && (ra == g_reset_ret[0] || ra == g_reset_ret[1] || ra == g_reset_ret[2])) {
        overlay_pool::Pool& p = tl_pool;
        const uint64_t before = p.held;
        Counts c;
        overlay_pool::reclaim(p, *scratch, g_limit, c);
        count(c, before, p.held);
        o_reset(scratch);
        maybe_log();
        return;
    }
    o_reset(scratch);
}

Chunk* __fastcall append_detour(Ring* scratch)
{
    const uintptr_t ra = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t sp = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
    if (!scratch || (ra != g_append_ret[0] && ra != g_append_ret[1] && ra != g_append_ret[2] && ra != g_append_ret[3]) ||
        !on_this_stack(scratch, sp))
        return o_append(scratch);
    overlay_pool::Pool& p = tl_pool;
    const uint64_t before = p.held;
    Counts c;
    overlay_pool::prime(p, *scratch, c);
    Chunk* ch = o_append(scratch);
    if (ch) overlay_pool::lend(p, *ch, c);
    count(c, before, p.held);
    return ch;
}

// Return addresses of the calls to `target` in fn's own unwind range; the count of them.
int find_returns(uintptr_t fn, uintptr_t target, uintptr_t* out, int max)
{
    uintptr_t begin = 0, end = 0;
    if (!native_function_bounds(fn, &begin, &end) || begin != fn || end <= begin) return -1;
    return overlay_pool::call_returns(reinterpret_cast<const uint8_t*>(begin), end - begin, begin, target, out, max);
}

bool install()
{
    if (!damage_faster_on()) {
        swlog("overlay pool: off ([damage] faster=0: the game's own code)");
        return true;
    }
    const int mode = static_cast<int>(GetPrivateProfileIntW(L"overlay_pool", L"mode", 1, settings_ini()));
    if (mode != 1) {
        swlog("overlay pool: off in settings.ini ([overlay_pool] mode=1 keeps the damage overlay rebuild's vertex / index "
              "buffers between rebuilds)");
        return true;
    }
    int mb = static_cast<int>(GetPrivateProfileIntW(L"overlay_pool", L"max_mb", 32, settings_ini()));
    if (mb < 1) mb = 1;
    if (mb > 1024) mb = 1024;
    g_limit = static_cast<uint64_t>(mb) << 20;

    const uintptr_t reset = game_live(kReset), append = game_live(kAppend), build = game_live(kBuild), cell = game_live(kCellRebuild);
    if (!reset || !append || !build || !cell) return false;
    const auto* r = reinterpret_cast<const uint8_t*>(reset);
    const auto* a = reinterpret_cast<const uint8_t*>(append);
    if (!overlay_pool::match(r, overlay_pool::kResetPattern, overlay_pool::kResetLen) ||
        !overlay_pool::match(a, overlay_pool::kAppendPattern, overlay_pool::kAppendLen)) {
        game_code_missing("the damage overlay scratch's reset / append (FUN_1408b8a50 / FUN_1408b8ae0) aren't the expected code");
        return false;
    }
    const uintptr_t chunk_free = overlay_pool::call_target(r, reset, overlay_pool::kResetChunkCall);
    const uintptr_t free_fn = overlay_pool::call_target(r, reset, overlay_pool::kResetFreeCall);
    const auto* f = reinterpret_cast<const uint8_t*>(chunk_free);
    bool same_free = overlay_pool::match(f, overlay_pool::kChunkFreePattern, overlay_pool::kChunkFreeLen);
    for (size_t off : overlay_pool::kChunkFreeCalls)
        if (same_free && overlay_pool::call_target(f, chunk_free, off) != free_fn) same_free = false;
    if (!same_free) {
        game_code_missing("the damage overlay chunk free (FUN_1408dadd0) isn't the expected code");
        return false;
    }

    uintptr_t build_resets[4], build_appends[8], cell_resets[4], cell_appends[4];
    const int nbr = find_returns(build, reset, build_resets, 4), nba = find_returns(build, append, build_appends, 8);
    const int ncr = find_returns(cell, reset, cell_resets, 4), nca = find_returns(cell, append, cell_appends, 4);
    if (nbr != overlay_pool::kBuildResets || nba != overlay_pool::kBuildAppends || ncr != overlay_pool::kCellResets ||
        nca != overlay_pool::kCellAppends) {
        swlog("overlay pool: FUN_1404a30d0 calls reset %d / append %d times, FUN_1404a2ad0 %d / %d (expected 1 / 4, 2 / 0)", nbr,
              nba, ncr, nca);
        game_code_missing("the damage overlay rebuild's scratch calls (FUN_1404a30d0 / FUN_1404a2ad0) aren't the expected code");
        return false;
    }
    g_reset_ret[0] = build_resets[0];
    g_reset_ret[1] = cell_resets[0];
    g_reset_ret[2] = cell_resets[1];
    for (int i = 0; i < overlay_pool::kBuildAppends; i++) g_append_ret[i] = build_appends[i];

    // The append first: until the reset hook fills the pool there is nothing to lend.
    if (!hook_address(append, reinterpret_cast<void*>(&append_detour), reinterpret_cast<void**>(&o_append)) ||
        !hook_address(reset, reinterpret_cast<void*>(&reset_detour), reinterpret_cast<void**>(&o_reset)))
        return false;
    swlog("overlay pool: the damage overlay rebuild's buffers kept between rebuilds (up to %d MB per thread; \"overlay pool 5s\" "
          "lines)",
          mb);
    return true;
}

HookRegistrar reg{{"overlay_pool", /*needs_known_build=*/true, &install, HookSide::client}};

// The depot (overlay_cells.cpp's parallel cell builds): the buffers a pass's builds may take on any thread. The scratch
// a worker fills is handed to the update thread, whose rebuild then resets it into the update thread's pool; so before
// the builds the update thread puts its pool into the depot, and each build takes a few buffers from it and puts back
// what it didn't use.
overlay_pool::Pool g_depot; // zero-initialized
SRWLOCK g_depot_lock = SRWLOCK_INIT;

} // namespace

void overlay_pool_deposit()
{
    overlay_pool::Pool& p = tl_pool;
    if (!p.held) return;
    AcquireSRWLockExclusive(&g_depot_lock);
    overlay_pool::move(p, g_depot, overlay_pool::Pool::kMax, g_limit); // (the "MB held" count includes the depot)
    ReleaseSRWLockExclusive(&g_depot_lock);
}

void overlay_pool_withdraw(int per_class)
{
    AcquireSRWLockExclusive(&g_depot_lock);
    if (g_depot.held) overlay_pool::move(g_depot, tl_pool, per_class, g_limit);
    ReleaseSRWLockExclusive(&g_depot_lock);
}
