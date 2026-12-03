// swml.physics_fixes.* for addon scripts on the host (addon_lua.h): run vehicle logic or collision dispatch on the
// game's own path for a while (to isolate a repeatable issue), and what runs where now. vehicle_mt.cpp and
// mt_dispatch.cpp check addon_parallel_suspended() where they pick their path: once per tick / per dispatch, after the
// previous one's workers are done.
#include "addon_lua.h"
#include "addon_suspend.h"
#include "hooks.h"
#include "log.h"

#include <windows.h>
#include <atomic>
#include <cmath>

const char* vehicle_logic_mode_name(); // vehicle_mt.cpp: "parallel", "grouped", "serial" or "off" (settings)
bool mt_dispatch_enabled();            // mt_dispatch.cpp: collision pairs may run on several threads

namespace {
using namespace addon_suspend;
using addon_lua::TV;

SRWLOCK g_lock = SRWLOCK_INIT;
Registry g_reg;
std::atomic<uint64_t> g_until[kPhases] = {};
const char* const kNames[kPhases] = {"vehicle_logic", "collision_dispatch"};

// Under the lock.
void publish_locked()
{
    for (const Item& i : g_reg.expire(GetTickCount64()))
        swlog("addon: parallel work suspension %llu ended (time up)", static_cast<unsigned long long>(i.handle));
    for (int p = 0; p < kPhases; ++p) g_until[p].store(g_reg.until(Phase(p)), std::memory_order_release);
}

bool suspended(Phase p) { return GetTickCount64() < g_until[p].load(std::memory_order_acquire); }

int __cdecl get_parallel_work(uintptr_t L)
{
    AcquireSRWLockExclusive(&g_lock);
    publish_locked();
    ReleaseSRWLockExclusive(&g_lock);
    addon_lua::log_call("getParallelWork", "vehicle logic %s%s, collision dispatch %s%s", vehicle_logic_mode_name(),
                        suspended(vehicle_logic) ? " (suspended)" : "", mt_dispatch_enabled() ? "parallel" : "serial",
                        suspended(collision_dispatch) ? " (suspended)" : "");
    addon_lua::push_table(L);
    addon_lua::push_string(L, vehicle_logic_mode_name());
    addon_lua::set_field(L, "vehicle_logic");
    addon_lua::push_bool(L, mt_dispatch_enabled());
    addon_lua::set_field(L, "collision_dispatch");
    addon_lua::push_bool(L, suspended(vehicle_logic));
    addon_lua::set_field(L, "vehicle_logic_suspended");
    addon_lua::push_bool(L, suspended(collision_dispatch));
    addon_lua::set_field(L, "collision_dispatch_suspended");
    return 1;
}

int __cdecl suspend_parallel_work(uintptr_t L)
{
    const TV* t = addon_lua::arg(L, 1);
    const TV* s = addon_lua::arg(L, 2);
    double seconds = 60;
    if (!addon_lua::is_table(t) || (!addon_lua::is_nil(s) && (!addon_lua::to_number(s, seconds) || !std::isfinite(seconds))))
        return addon_lua::fail_logged(L, "suspendParallelWork", "bad_argument");
    bool phases[kPhases] = {};
    for (int p = 0; p < kPhases; ++p) {
        const TV* v = addon_lua::field(L, t, kNames[p]);
        if (!addon_lua::is_nil(v) && !addon_lua::to_bool(v, phases[p])) return addon_lua::fail_logged(L, "suspendParallelWork", "bad_argument");
    }
    AcquireSRWLockExclusive(&g_lock);
    publish_locked();
    const uint64_t h = g_reg.add(phases, seconds, GetTickCount64());
    publish_locked();
    ReleaseSRWLockExclusive(&g_lock);
    if (!h) return addon_lua::fail_logged(L, "suspendParallelWork", "bad_argument"); // nothing named
    addon_lua::log_call("suspendParallelWork", "change %llu for %.0f s:%s%s run on the game's own path from the next tick",
          static_cast<unsigned long long>(h), std::clamp(seconds, double(kMinSeconds), double(kMaxSeconds)),
          phases[vehicle_logic] ? " vehicle logic" : "", phases[collision_dispatch] ? " collision dispatch" : "");
    addon_lua::push_integer(L, static_cast<int64_t>(h));
    return 1;
}

int __cdecl release(uintptr_t L)
{
    double d;
    if (!addon_lua::to_number(addon_lua::arg(L, 1), d) || d < 1) return addon_lua::fail_logged(L, "releaseOverride", "unknown_handle");
    AcquireSRWLockExclusive(&g_lock);
    const bool ok = g_reg.release(static_cast<uint64_t>(d));
    publish_locked();
    ReleaseSRWLockExclusive(&g_lock);
    if (!ok) return addon_lua::fail_logged(L, "releaseOverride", "unknown_handle");
    addon_lua::log_call("releaseOverride", "change %llu released", static_cast<unsigned long long>(d));
    addon_lua::push_bool(L, true);
    return 1;
}

const addon_lua::Entry kFunctions[] = {
    {"getParallelWork", &get_parallel_work},
    {"suspendParallelWork", &suspend_parallel_work},
    {"releaseOverride", &release},
};

bool install()
{
    return addon_lua::install("physics_fixes", kFunctions, sizeof kFunctions / sizeof kFunctions[0]);
}

HookRegistrar reg{{"addon Lua", false, &install}};
} // namespace

// 0 vehicle logic, 1 collision dispatch. Lock-free; any thread.
bool addon_parallel_suspended(int phase)
{
    return phase >= 0 && phase < kPhases && suspended(Phase(phase));
}
