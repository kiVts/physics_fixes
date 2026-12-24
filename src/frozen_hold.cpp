#include "frozen_hold_core.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "world.h"
#include <windows.h>

// vehicle_mt.cpp: this tick's frozen vehicles' wheel spheres, and a hash of the list
const frozen_hold::Want* rel_hold_wants(size_t& n, uint64_t& hash);

namespace {

constexpr uintptr_t kIsHost = 0x140ceb6ff;
constexpr size_t kWorldObjCount = 0x0c, kWorldObjData = 0x18;
constexpr int kEvery = 16; // with an unchanged list the world is walked one step in kEvery (held bodies need nothing)

bool g_on = false;
int g_mode = 0;
const volatile uint8_t* g_is_host = nullptr;
frozen_hold::Hold g_hold;
uint64_t g_faults = 0, g_scans = 0, g_listed = 0, g_last_hash = 0;
int g_since = 0;
int64_t g_qpc = 0;
ULONGLONG g_last_log = 0;

bool phase_on() { return g_mode == 1 || (GetTickCount64() / 45000) % 2 == 0; }

bool scan_safe(const void* world_ptr, const frozen_hold::Want* want, size_t n)
{
    __try {
        const uint8_t* world = static_cast<const uint8_t*>(world_ptr);
        const int count = *reinterpret_cast<const int*>(world + kWorldObjCount);
        const uint8_t* const* objs = *reinterpret_cast<const uint8_t* const* const*>(world + kWorldObjData);
        if (count <= 0 || count > 1000000 || !objs) return true;
        g_hold.scan(world_ptr, objs, count, want, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_faults++; // the records stay: the next scan checks each body again before any write
        return false;
    }
}

void log_window()
{
    const ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    if (g_last_log) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        swlog("frozen wheels 5s: %s, phase %s; %.0f wheel spheres of frozen vehicles listed per scan, %zu held now; %llu taken, %llu"
              " handed back, %llu changed by the game, %llu left the world, %llu not taken (not simulating); %.3f ms per scan"
              " (%llu scans); %llu faults",
              g_mode == 2 ? "A/B" : "on", phase_on() ? "ON" : "off", g_scans ? double(g_listed) / g_scans : 0.0, g_hold.held(),
              (unsigned long long)g_hold.take_taken(), (unsigned long long)g_hold.take_released(),
              (unsigned long long)g_hold.take_lost(), (unsigned long long)g_hold.take_gone(),
              (unsigned long long)g_hold.take_skipped(), g_scans ? 1000.0 * double(g_qpc) / double(f.QuadPart) / g_scans : 0.0,
              (unsigned long long)g_scans, (unsigned long long)g_faults);
    }
    g_scans = g_listed = 0;
    g_qpc = 0;
    g_last_log = now;
}

bool install()
{
    g_mode = int(GetPrivateProfileIntW(L"client", L"hold_frozen_wheels", 1, settings_ini()));
    g_on = g_mode == 1 || g_mode == 2;
    if (!g_on) {
        swlog("frozen wheels: off in settings (a frozen far vehicle's wheel spheres fall)");
        return true;
    }
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    if (!g_is_host) {
        g_on = false;
        swlog("frozen wheels: game data not found on this build; off");
        return true;
    }
    swlog("frozen wheels: on (a frozen far vehicle's wheel spheres are held where they are until it runs again; \"frozen wheels"
          " 5s\" lines)");
    return true;
}

HookRegistrar reg{{"frozen wheels hold", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

// vehicle_mt.cpp: list the frozen vehicles' wheel spheres this tick?
bool frozen_hold_publish() { return g_on && phase_on(); }

void frozen_hold_before_step(const void* world)
{
    if (!g_on || !world) return;
    size_t n = 0;
    uint64_t hash = 0;
    const frozen_hold::Want* want = *g_is_host ? nullptr : rel_hold_wants(n, hash); // hosting: everything held goes back
    if (!want) n = 0, hash = 1;
    // the list changed (a vehicle stopped or runs again): now; otherwise one step in kEvery (a check, nothing to do)
    if ((n || g_hold.held()) && (hash != g_last_hash || ++g_since >= kEvery)) {
        g_last_hash = hash;
        g_since = 0;
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        if (!scan_safe(world, want, n) && g_faults == 1) swlog("frozen wheels: a fault reading the world (its holds are checked again)");
        QueryPerformanceCounter(&b);
        g_qpc += b.QuadPart - a.QuadPart;
        g_scans++;
        g_listed += n;
    }
    log_window();
}
