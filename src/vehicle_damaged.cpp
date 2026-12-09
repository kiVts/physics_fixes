
#include "damage_settings.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "vehicle_damaged_args.h"
#include "vehicle_damaged_shapes.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

constexpr uintptr_t kDispatch = 0x1405b9fc0, kLuaCall = 0x1401e2010, kClock = 0x140174f60, kLoop = 0x140724150;

using Dispatch_t = void(__fastcall*)(uintptr_t script, uint32_t vehicle, const int32_t* pos, int32_t damage, uint32_t body);
using LuaCall_t = bool(__fastcall*)(uintptr_t script, const char* const* name, vehicle_damaged::ArgRing* args);
using Clock_t = uint32_t(__fastcall*)();
using Aux_t = uint32_t(__fastcall*)(uintptr_t L, uintptr_t globals, const char* name); // auxgetstr: pushes the global

Dispatch_t o_dispatch = nullptr;
Dispatch_t o_loop = nullptr;
constexpr size_t kLoopDispatchCall = 0x71;
Dispatch_t g_dispatch = nullptr;
bool g_skipped_clock = false;      // store the clock for skipped scripts too
LuaCall_t g_lua = nullptr;
Clock_t g_clock = nullptr;
const char* g_name = nullptr; // the game's "onVehicleDamaged" literal
vehicle_damaged::Fields g_fields;
vehicle_damaged::LuaFns g_fns{};
Aux_t g_aux = nullptr;
std::atomic<bool> g_skip{false};
uint32_t g_verify = 4096;
std::atomic<uint32_t> g_until_check{1};

std::atomic<uint64_t> g_calls{0}, g_failed{0}, g_skipped{0}, g_checks{0};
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
            uint64_t calls = g_calls.exchange(0), failed = g_failed.exchange(0), skipped = g_skipped.exchange(0),
                     checks = g_checks.exchange(0);
            double s = double(now - g_last_log) / 1000.0;
            swlog("onVehicleDamaged 5s: %.1f script calls/s built on the stack, %.1f/s skipped (script has no "
                  "onVehicleDamaged; %llu self-checks passed%s), %llu failed in the script (reported to chat by the game)",
                  calls / s, skipped / s, static_cast<unsigned long long>(checks),
                  g_skip.load() ? "" : ", skip off", static_cast<unsigned long long>(failed));
        }
        g_last_log = now;
    }
    g_logging.store(false);
}

// true: the script has no onVehicleDamaged function, so the game's call would call nothing.
bool skip(uintptr_t script)
{
    using vehicle_damaged::Global;
    uintptr_t L = 0, globals = 0;
    if (vehicle_damaged::global_kind(script, g_name, g_fns, &L, &globals) != Global::none) return false;
    if (g_verify && g_until_check.fetch_sub(1, std::memory_order_relaxed) == 1) {
        g_until_check.store(g_verify, std::memory_order_relaxed);
        // the game's own lookup: push the global (as its call does), read its type, pop
        g_aux(L, globals, g_name);
        const uintptr_t top = vehicle_damaged::load<uintptr_t>(L + vehicle_damaged::kLuaTop) - 0x10;
        const uint32_t type = vehicle_damaged::load<uint32_t>(top + vehicle_damaged::kValueType);
        *reinterpret_cast<uintptr_t*>(L + vehicle_damaged::kLuaTop) = top;
        if ((type & 0xf) == vehicle_damaged::kTypeFunction) {
            g_skip.store(false);
            swlog("onVehicleDamaged: SELF-CHECK FAILED (a script skipped as having no onVehicleDamaged has one); "
                  "every script is called from now on");
            return false;
        }
        g_checks.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

// The event for every script: the game's loop (vehicle_damaged_args.h for_each_script), the per-script call only for
// scripts whose lookup finds a function (or that it can't decide), in the same order.
void __fastcall loop_detour(uintptr_t ops, uint32_t vehicle, const int32_t* pos, int32_t damage, uint32_t body)
{
    if (!g_skip.load(std::memory_order_relaxed)) return o_loop(ops, vehicle, pos, damage, body);
    uint64_t skipped = 0;
    vehicle_damaged::for_each_script(
        ops, damage, [](uintptr_t script) { return !skip(script); },
        [&](uintptr_t script) { g_dispatch(script, vehicle, pos, damage, body); },
        [&](uintptr_t script) {
            if (g_skipped_clock) *reinterpret_cast<uint32_t*>(script + g_fields.clock) = g_clock();
            skipped++;
        });
    if (skipped) g_skipped.fetch_add(skipped, std::memory_order_relaxed);
    maybe_log();
}

void __fastcall dispatch_detour(uintptr_t script, uint32_t vehicle, const int32_t* pos, int32_t damage, uint32_t body)
{
    *reinterpret_cast<uint32_t*>(script + g_fields.clock) = g_clock(); // the watchdog's start
    if (g_skip.load(std::memory_order_relaxed) && skip(script)) {
        g_skipped.fetch_add(1, std::memory_order_relaxed);
        maybe_log();
        return;
    }
    vehicle_damaged::Arg args[vehicle_damaged::kArgs];
    vehicle_damaged::build(args, vehicle, pos, damage, body);
    vehicle_damaged::ArgRing ring{args, vehicle_damaged::kArgs, 0, vehicle_damaged::kArgs};
    if (!g_lua(script, &g_name, &ring)) {
        *reinterpret_cast<uint32_t*>(script + g_fields.state) = 5;
        g_failed.fetch_add(1, std::memory_order_relaxed);
    }
    g_calls.fetch_add(1, std::memory_order_relaxed);
    maybe_log();
}

bool install()
{
    if (!damage_faster_on()) {
        swlog("onVehicleDamaged: off ([damage] faster=0: the game's own code)");
        return true;
    }
    if (!GetPrivateProfileIntW(L"vehicle_damaged", L"fast", 1, settings_ini())) {
        swlog("onVehicleDamaged: off in settings.ini ([vehicle_damaged] fast=1 builds its arguments on the stack)");
        return true;
    }
    uintptr_t dispatch = game_live(kDispatch), lua = game_live(kLuaCall), clock = game_live(kClock);
    if (!dispatch || !lua || !clock) return false;
    const auto* p = reinterpret_cast<const uint8_t*>(dispatch);
    if (!vehicle_damaged::match(p) || vehicle_damaged::call_target(p, dispatch, vehicle_damaged::kClockCall) != clock ||
        vehicle_damaged::call_target(p, dispatch, vehicle_damaged::kLuaCall) != lua) {
        game_code_missing("onVehicleDamaged's dispatch (FUN_1405b9fc0) isn't the expected code");
        return false;
    }
    const char* name = reinterpret_cast<const char*>(vehicle_damaged::lea_target(p, dispatch, vehicle_damaged::kNameLea));
    if (strcmp(name, "onVehicleDamaged") != 0) {
        game_code_missing("onVehicleDamaged's dispatch (FUN_1405b9fc0) names another callback");
        return false;
    }
    g_fields = vehicle_damaged::fields(p);
    g_name = name;
    g_lua = reinterpret_cast<LuaCall_t>(lua);
    g_clock = reinterpret_cast<Clock_t>(clock);

    // scripts without the function: the Lua call's lookup, auxgetstr and luaV_finishget as checked
    const char* skip_state = "off in settings.ini";
    if (GetPrivateProfileIntW(L"vehicle_damaged", L"skip_missing", 1, settings_ini())) {
        g_verify = GetPrivateProfileIntW(L"vehicle_damaged", L"verify_every", 4096, settings_ini());
        const auto* lp = reinterpret_cast<const uint8_t*>(lua);
        const uintptr_t aux = vehicle_damaged::call_target(lp, lua, vehicle_damaged::kLuaCallAux);
        const auto* ap = reinterpret_cast<const uint8_t*>(aux);
        if (lp[vehicle_damaged::kLuaCallAux] == 0xE8 && code_shape::match(lp, code_shape::kLuacallShapes) &&
            code_shape::match(ap, code_shape::kAuxgetstrShapes) &&
            code_shape::match(reinterpret_cast<const uint8_t*>(vehicle_damaged::call_target(ap, aux, vehicle_damaged::kAuxFinishGet)),
                              code_shape::kFinishgetShapes)) {
            g_fns.new_string = reinterpret_cast<decltype(g_fns.new_string)>(vehicle_damaged::call_target(ap, aux, vehicle_damaged::kAuxNewString));
            g_fns.get_string = reinterpret_cast<decltype(g_fns.get_string)>(vehicle_damaged::call_target(ap, aux, vehicle_damaged::kAuxGetString));
            g_aux = reinterpret_cast<Aux_t>(aux);
            g_fns.string_cache =
                code_shape::match(reinterpret_cast<const uint8_t*>(g_fns.new_string), code_shape::kLuasnewShapes) != nullptr;
            g_until_check.store(1);
            g_skip.store(true);
            skip_state = "on";
        } else {
            skip_state = "off (the Lua call's global lookup isn't the known code)";
        }
    }
    // the event loop: only with the skip, on its known code, calling this dispatch
    const char* loop_state = "off";
    uintptr_t loop = 0;
    if (g_skip.load() && GetPrivateProfileIntW(L"vehicle_damaged", L"event_loop", 1, settings_ini())) {
        loop = game_live(kLoop);
        const auto* q = reinterpret_cast<const uint8_t*>(loop);
        if (loop && code_shape::match(q, code_shape::kScriptloopShapes) && q[kLoopDispatchCall] == 0xE8 &&
            vehicle_damaged::call_target(q, loop, kLoopDispatchCall) == dispatch) {
            g_skipped_clock = GetPrivateProfileIntW(L"vehicle_damaged", L"skipped_clock", 0, settings_ini()) != 0;
            loop_state = g_skipped_clock ? "on (clock stored for skipped scripts)" : "on";
        } else {
            loop = 0;
            loop_state = "off (the all-scripts loop isn't the known code)";
        }
    }
    g_dispatch = reinterpret_cast<Dispatch_t>(dispatch);
    if (!hook_address(dispatch, reinterpret_cast<void*>(&dispatch_detour), reinterpret_cast<void**>(&o_dispatch))) return false;
    if (loop && !hook_address(loop, reinterpret_cast<void*>(&loop_detour), reinterpret_cast<void**>(&o_loop))) return false;
    swlog("onVehicleDamaged: arguments built on the stack (script clock +0x%x, state +0x%x); scripts without the function "
          "skipped: %s (self-check every %u, string cache %s); event loop %s; \"onVehicleDamaged 5s\" lines",
          g_fields.clock, g_fields.state, skip_state, g_verify, g_fns.string_cache ? "read" : "not read", loop_state);
    return true;
}

HookRegistrar reg{{"vehicle_damaged", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
