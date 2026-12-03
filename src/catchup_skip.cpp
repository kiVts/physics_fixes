
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace {

constexpr uintptr_t kCatchUp = 0x1408686c0, kIsHost = 0x140ceb6ff;
constexpr uint32_t kQueueCount = 0xce300;
constexpr uint32_t kFrontState = 0x350, kSimulation = 0xce190;

using U = uint64_t;
using CatchUp_t = void(__fastcall*)(U, U, U, U, U);
CatchUp_t g_orig = nullptr;

bool g_on = false;
size_t g_queue_off = 0;
size_t g_front_off = 0, g_sim_off = 0;
int g_refine_max = 6;   // finer push steps only while at most this many ticks are queued (0 = always allowed)
bool g_refine_held = false;
uint64_t g_refine_held_steps = 0;
int g_hi = 60, g_lo = 30, g_max_run = 2;
int g_emergency_skip_ticks = 100;
const volatile uint8_t* g_is_host = nullptr;
std::atomic<const uint8_t*> g_game{nullptr};
std::atomic<bool> g_in_catchup{false};

// The velocity change a skip run may give the local character (m/s): half the game's 12 m/s vertical damage threshold.
constexpr float kSafeJump = 6.0f;

// physics thread (the update thread waits for it while the catch-up runs)
// decide() ran puppet_cull's scan for this step: the step itself (census.cpp) uses it instead of scanning again, which
// moved puppet_cull's step number twice and so never culled a puppet on the steps that ran while behind.
thread_local bool tl_scanned = false;
bool g_behind = false;
int g_run = 0;
uint64_t g_skipped = 0, g_stepped = 0, g_walking = 0, g_unknown = 0, g_moving = 0;
float g_speed_max = -1; // the fastest your character was read moving while behind (the log shows the scan works)
DWORD g_last_log = 0;

void __fastcall catchup_detour(U g, U a2, U a3, U a4, U a5)
{
    g_game.store(reinterpret_cast<const uint8_t*>(g), std::memory_order_relaxed);
    g_in_catchup.store(true, std::memory_order_release);
    g_orig(g, a2, a3, a4, a5);
    g_in_catchup.store(false, std::memory_order_release);
}

void maybe_log()
{
    DWORD now = GetTickCount();
    if (now - g_last_log < 10000) return;
    if (g_skipped || g_walking || g_unknown || g_moving || g_refine_held_steps)
        swlog("catch-up physics 10s: %llu steps skipped, %llu run while behind (every %d), %llu not skipped because your "
              "character was walking, %llu because it was moving (riding: a skip would jolt it; fastest read %.1f m/s), "
              "%llu because the character scan wasn't available; %llu run at the game's 60 Hz instead of finer push "
              "steps (more than %d ticks queued)",
              static_cast<unsigned long long>(g_skipped), static_cast<unsigned long long>(g_stepped), g_max_run + 1,
              static_cast<unsigned long long>(g_walking), static_cast<unsigned long long>(g_moving), double(g_speed_max),
              static_cast<unsigned long long>(g_unknown), static_cast<unsigned long long>(g_refine_held_steps),
              g_refine_max);
    g_last_log = now;
    g_skipped = g_stepped = g_walking = g_unknown = g_moving = g_refine_held_steps = 0;
    g_speed_max = -1;
}

bool decide(const void* world)
{
    if (!g_on || !g_is_host || *g_is_host || !g_in_catchup.load(std::memory_order_acquire)) {
        g_run = 0;
        return false;
    }
    const uint8_t* game = g_game.load(std::memory_order_relaxed);
    if (!game) return false;
    uint32_t queued = *reinterpret_cast<const volatile uint32_t*>(game + g_queue_off);
    if (queued > uint32_t(g_hi)) g_behind = true;
    else if (queued < uint32_t(g_lo)) g_behind = false;
    if (!g_behind) {
        g_run = 0;
        return false;
    }
    if (queued == 0 || g_run >= g_max_run) {
        g_stepped++;
        g_run = 0;
        maybe_log();
        return false;
    }
    puppet_step_begin(world); // fresh: is there a local character, and is it seated
    tl_scanned = true;          // census.cpp's step uses this scan (catchup_scanned_this_step)
    int local = puppet_local_state();
    const uintptr_t front = g_front_off ? *reinterpret_cast<const uintptr_t*>(game + g_front_off) : 0;
    const uintptr_t sim = g_sim_off ? *reinterpret_cast<const uintptr_t*>(game + g_sim_off) : 0;
    bool in_ui = (front != 0 && sim != 0 && front != sim);
    bool emergency = (g_emergency_skip_ticks > 0 && queued > uint32_t(g_emergency_skip_ticks));
    if (local < 0 || (local == 2 && !in_ui && !emergency)) {
        (local < 0 ? g_unknown : g_walking)++;
        g_run = 0;
        maybe_log();
        return false;
    }
    // Riding something that moves (any rule above, the emergency and UI ones included): see the header.
    const float speed = local == 0 ? 0.0f : puppet_own_speed();
    g_speed_max = std::max(g_speed_max, speed);
    if (speed < 0 || speed * float(g_max_run) > kSafeJump) {
        (speed < 0 ? g_unknown : g_moving)++;
        g_run = 0;
        maybe_log();
        return false;
    }
    g_run++;
    g_skipped++;
    maybe_log();
    return true;
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_on = GetPrivateProfileIntW(L"catchup", L"skip_physics", 1, ini) != 0;
    g_hi = std::clamp(int(GetPrivateProfileIntW(L"catchup", L"behind_ticks", 60, ini)), 15, 10000);
    g_lo = g_hi / 2;
    g_max_run = std::clamp(int(GetPrivateProfileIntW(L"catchup", L"max_skip_in_row", 2, ini)), 1, 9);
    g_emergency_skip_ticks = std::clamp(int(GetPrivateProfileIntW(L"catchup", L"emergency_skip_ticks", 100, ini)), 0, 10000);
    g_refine_max = std::clamp(int(GetPrivateProfileIntW(L"catchup", L"refine_max_ticks", 6, ini)), 0, 10000);
    g_queue_off = game_field("game", kQueueCount);
    g_front_off = game_field("game", kFrontState);
    g_sim_off = game_field("game", kSimulation);
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    if (!g_queue_off || !g_is_host) {
        g_on = false;
        swlog("catch-up physics: off (the queued-tick count isn't known on this build); finer push steps unchanged");
        return true;
    }
    if (!g_on && !g_refine_max) {
        swlog("catch-up physics: off in settings.ini");
        return true;
    }
    bool ok = hook_game(kCatchUp, reinterpret_cast<void*>(&catchup_detour), reinterpret_cast<void**>(&g_orig));
    if (!ok) g_on = false, g_refine_max = 0;
    if (!g_on) swlog("catch-up physics: skipping steps %s", ok ? "off in settings.ini" : "FAILED");
    else
        swlog("catch-up physics: on (joining player more than %d ticks behind: skips up to %d of every %d physics steps "
              "while your character is seated, in UI, or not spawned yet; emergency skip over %d ticks)",
              g_hi, g_max_run, g_max_run + 1, g_emergency_skip_ticks);
    if (g_refine_max)
        swlog("catch-up physics: finer push steps only while at most %d host ticks are queued (the game's 60 Hz above)",
              g_refine_max);
    return true;
}

HookRegistrar reg{{"catch-up physics skip", /*needs_known_build=*/true, &install, HookSide::client}}; // the client catch-up

} // namespace

// Physics thread, before network_fixes' finer push step: false while the client has more than refine_max_ticks host
// ticks queued (true again at a third of it). Host, single player, unknown queue: true (the game's choice stands).
bool catchup_refine_ok()
{
    if (!g_refine_max || !g_is_host || *g_is_host) return true;
    const uint8_t* game = g_game.load(std::memory_order_relaxed);
    if (!game) return true;
    __try {
        const uint32_t queued = *reinterpret_cast<const volatile uint32_t*>(game + g_queue_off);
        if (queued > uint32_t(g_refine_max)) g_refine_held = true;
        else if (queued <= uint32_t(g_refine_max / 3)) g_refine_held = false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_refine_max = 0; // never again this session
        g_refine_held = false;
    }
    if (g_refine_held) {
        g_refine_held_steps++;
        maybe_log();
    }
    return !g_refine_held;
}

bool catchup_scanned_this_step()
{
    const bool scanned = tl_scanned;
    tl_scanned = false;
    return scanned;
}

bool catchup_skip_step(const void* world)
{
    tl_scanned = false;
    __try {
        return decide(world);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_on = false; // never again this session
        return false;
    }
}
