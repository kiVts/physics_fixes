#include "fall_guard_core.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>

namespace {

constexpr uintptr_t kIsHost = 0x140ceb6ff;
constexpr size_t kWorldObjCount = 0x0c, kWorldObjData = 0x18;
constexpr int kEvery = 8; // held bodies are looked at this often too (a release waits at most kEvery steps)

bool g_on = false;
int g_mode = 0;
uint64_t g_period_ms = 60000;
bool phase_on() { return g_mode == 1 || (GetTickCount64() / g_period_ms) % 2 == 0; }
const volatile uint8_t* g_is_host = nullptr;
fall_guard::Guard g_guard;
int g_steps = 0;
ULONGLONG g_last_log = 0;
uint64_t g_faults = 0;

bool scan_safe(const void* world_ptr, bool active)
{
    __try {
        const uint8_t* world = static_cast<const uint8_t*>(world_ptr);
        const int n = *reinterpret_cast<const int*>(world + kWorldObjCount);
        const uint8_t* const* objs = *reinterpret_cast<const uint8_t* const* const*>(world + kWorldObjData);
        if (n <= 0 || n > 1000000 || !objs) return true;
        g_guard.scan(world_ptr, objs, n, active);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_faults++; // the records stay: the next scan checks each body again before any write
        return false;
    }
}

bool install()
{
    g_mode = int(GetPrivateProfileIntW(L"client", L"fall_guard", 1, settings_ini()));
    g_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"fall_guard_period_s", 60, settings_ini()));
    // detached vehicle parts (fall_guard_core.h): on with the guard unless [client] fall_guard_parts=0
    g_guard.set_parts(GetPrivateProfileIntW(L"client", L"fall_guard_parts", 1, settings_ini()) != 0);
    g_on = g_mode == 1 || g_mode == 2;
    if (!g_on) {
        swlog("fall guard: off in settings");
        return true;
    }
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    if (!g_is_host) {
        g_on = false;
        swlog("fall guard: game data not found on this build; off");
        return true;
    }
    swlog("fall guard: on (a loose object below %.0f m falling faster than %.0f m/s on a multiplayer client stops where it is; "
          "a vehicle part falling out of its vehicle stops %.0f m under it: %s; \"fall guard 5s\" lines)", fall_guard::kDeepM,
          -fall_guard::kFallMps, fall_guard::kPartBelowM,
          GetPrivateProfileIntW(L"client", L"fall_guard_parts", 1, settings_ini()) ? "on" : "off");
    return true;
}

HookRegistrar reg{{"fall guard", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

void fall_guard_after_step(const void* world)
{
    if (!g_on || !world) return;
    if (*g_is_host) { // hosting: the host's objects are the world itself; whatever is held is handed back
        if (g_guard.held()) scan_safe(world, false);
        return;
    }
    if (++g_steps % kEvery) return;
    if (!scan_safe(world, phase_on()) && g_faults == 1) swlog("fall guard: a fault reading the world (its holds are checked again)");
    const ULONGLONG now = GetTickCount64();
    if (now - g_last_log >= 5000) {
        if (g_last_log)
            swlog("fall guard 5s: %s, phase %s; %llu objects stopped falling through the world (%llu of them vehicle parts fallen out of"
                  " their vehicle), %llu released (moved by the game), %llu changed by the game, %llu left the world; %zu held now; %llu faults",
                  g_mode == 2 ? "A/B" : "on", phase_on() ? "ON" : "off", static_cast<unsigned long long>(g_guard.take_stopped()),
                  static_cast<unsigned long long>(g_guard.take_parts()), static_cast<unsigned long long>(g_guard.take_released()),
                  static_cast<unsigned long long>(g_guard.take_lost()), static_cast<unsigned long long>(g_guard.take_gone()),
                  g_guard.held(), static_cast<unsigned long long>(g_faults));
        g_last_log = now;
    }
}
