
#include "damage_settings.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "resolve.h"
#include "script_events.h"
#include "sdk.h"
#include "vehicle_damaged_args.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>

namespace {

constexpr uintptr_t kLuaCall = 0x1401e2010, kClock = 0x140174f60, kScriptLoop = 0x140724150;
constexpr size_t kClockStore = 0x80; // script field (fixed by the per-script functions' shapes)

using Clock_t = uint32_t(__fastcall*)();
using Aux_t = uint32_t(__fastcall*)(uintptr_t L, uintptr_t globals, const char* name);

struct Event {
    const char* name;
    const wchar_t* key;
    int slot;
    const code_shape::Shape* op_shapes;
    size_t num_op_shapes;
    const code_shape::Shape* fn_shapes;
    size_t num_fn_shapes;
    const char* literal = nullptr; // the game's name literal (the lookup's string)
    void* trampoline = nullptr;
    std::atomic<bool> on{false};
    std::atomic<uint64_t> called{0}, skipped{0}, checks{0};
    std::atomic<uint32_t> until_check{1};
};

Event g_events[] = {
    {"onOilSpill", L"onOilSpill", 76, code_shape::kOilspillOpShapes, std::size(code_shape::kOilspillOpShapes),
     code_shape::kOilspillDispShapes, std::size(code_shape::kOilspillDispShapes)},
};

vehicle_damaged::LuaFns g_fns{};
Aux_t g_aux = nullptr;
Clock_t g_clock = nullptr;
bool g_skipped_clock = false;
uint32_t g_verify = 4096;

ULONGLONG g_last_log = 0;
std::atomic<bool> g_logging{false};
void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    bool expected = false;
    if (!g_logging.compare_exchange_strong(expected, true)) return;
    if (now - g_last_log >= 5000) {
        if (g_last_log) {
            const double s = double(now - g_last_log) / 1000.0;
            for (Event& e : g_events) {
                const uint64_t c = e.called.exchange(0), k = e.skipped.exchange(0), v = e.checks.exchange(0);
                if (c || k)
                    swlog("script events 5s: %s %.1f script calls/s, %.1f/s skipped (no %s function; %llu self-checks "
                          "passed%s)",
                          e.name, c / s, k / s, e.name, static_cast<unsigned long long>(v), e.on.load() ? "" : ", skip off");
            }
        }
        g_last_log = now;
    }
    g_logging.store(false);
}

// At the per-script function's entry: true = run it.
bool __fastcall decide(uintptr_t script, Event* e)
{
    using vehicle_damaged::Global;
    if (!e->on.load(std::memory_order_relaxed)) return true;
    uintptr_t L = 0, globals = 0;
    if (vehicle_damaged::global_kind(script, e->literal, g_fns, &L, &globals) != Global::none) {
        e->called.fetch_add(1, std::memory_order_relaxed);
        maybe_log();
        return true;
    }
    if (g_verify && e->until_check.fetch_sub(1, std::memory_order_relaxed) == 1) {
        e->until_check.store(g_verify, std::memory_order_relaxed);
        g_aux(L, globals, e->literal); // the game's lookup: push, read the type, pop
        const uintptr_t top = vehicle_damaged::load<uintptr_t>(L + vehicle_damaged::kLuaTop) - 0x10;
        const uint32_t type = vehicle_damaged::load<uint32_t>(top + vehicle_damaged::kValueType);
        *reinterpret_cast<uintptr_t*>(L + vehicle_damaged::kLuaTop) = top;
        if ((type & 0xf) == vehicle_damaged::kTypeFunction) {
            e->on.store(false);
            swlog("script events: SELF-CHECK FAILED (%s: a script skipped as having no function has one); every script "
                  "gets it from now on",
                  e->name);
            return true;
        }
        e->checks.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_skipped_clock) *reinterpret_cast<uint32_t*>(script + kClockStore) = g_clock();
    e->skipped.fetch_add(1, std::memory_order_relaxed);
    maybe_log();
    return false;
}

// E8 rel32 calls in [p, p + n) to target.
int calls_to(const uint8_t* p, size_t n, uintptr_t at, uintptr_t target)
{
    int c = 0;
    for (size_t i = 0; i + 5 <= n; i++)
        if (p[i] == 0xE8 && vehicle_damaged::call_target(p, at, i) == target) c++;
    return c;
}

bool install()
{
    if (!damage_faster_on()) {
        swlog("script events: off ([damage] faster=0: the game's own code)");
        return true;
    }
    const wchar_t* ini = settings_ini();
    g_verify = GetPrivateProfileIntW(L"script_events", L"verify_every", 4096, ini);
    g_skipped_clock = GetPrivateProfileIntW(L"script_events", L"skipped_clock", 0, ini) != 0;
    bool any = false;
    for (Event& e : g_events) any |= GetPrivateProfileIntW(L"script_events", e.key, 1, ini) != 0;
    if (!any) {
        swlog("script events: off in settings.ini ([script_events] onOilSpill=1 skips scripts without the function)");
        return true;
    }
    const uintptr_t lua = game_live(kLuaCall), clock = game_live(kClock), loop = game_live(kScriptLoop);
    if (!lua || !clock || !loop) return false;
    uintptr_t aux = 0;
    if (!vehicle_damaged::resolve_lookup(lua, &g_fns, &aux)) {
        game_code_missing("script events: the Lua call's global lookup (FUN_1401e2010) isn't the known code");
        return false;
    }
    g_aux = reinterpret_cast<Aux_t>(aux);
    g_clock = reinterpret_cast<Clock_t>(clock);
    const uintptr_t vt = native_find_vtable("c_script_operators");
    if (!vt || *reinterpret_cast<const uintptr_t*>(vt + 2 * 8) != loop) {
        game_code_missing("script events: c_script_operators' vtable (RTTI) isn't the known one");
        return false;
    }
    uint8_t* mem = swml4::patch::allocate_near(loop, 4096);
    if (!mem) return false;
    static_assert(std::size(g_events) * 128 <= 2048, "thunks below the unwind data");
    { // every thunk slot's frame, registered before any hook goes live
        stub_frame::Table unwind(mem, mem + 2048, mem + 4096, uint32_t(std::size(g_events)));
        const uint8_t* info = script_events::thunk_info(unwind);
        for (size_t i = 0; i < std::size(g_events); i++) unwind.add(mem + i * 128, mem + i * 128 + script_events::kThunkFrameEnd, info);
        if (!unwind.commit()) swlog("script events: the thunks' unwind data couldn't be registered");
    }
    int on = 0;
    for (size_t i = 0; i < std::size(g_events); i++) {
        Event& e = g_events[i];
        if (!GetPrivateProfileIntW(L"script_events", e.key, 1, ini)) continue;
        const uintptr_t op = *reinterpret_cast<const uintptr_t*>(vt + size_t(e.slot) * 8);
        const auto* q = reinterpret_cast<const uint8_t*>(op);
        bool ok = false;
        for (size_t k = 0; k < e.num_op_shapes && !ok; k++) ok = code_shape::masked_hash(q, e.op_shapes[k]) == e.op_shapes[k].hash;
        const size_t call = ok ? script_events::find_dispatch_call(q, e.op_shapes[0].size) : 0;
        const uintptr_t fn = call ? vehicle_damaged::call_target(q, op, call) : 0;
        const auto* f = reinterpret_cast<const uint8_t*>(fn);
        ok = false;
        size_t fsize = 0;
        for (size_t k = 0; fn && k < e.num_fn_shapes && !ok; k++)
            if (code_shape::masked_hash(f, e.fn_shapes[k]) == e.fn_shapes[k].hash) ok = true, fsize = e.fn_shapes[k].size;
        uintptr_t literal = 0;
        if (!ok || calls_to(f, fsize, fn, lua) != 1 || calls_to(f, fsize, fn, clock) != 2 ||
            script_events::count_name_leas(f, fsize, fn, e.name, &literal) != 2) {
            game_code_missing("script events: an event operator or its per-script function isn't the known code");
            swlog("script events: %s off (slot %d isn't the known code)", e.name, e.slot);
            continue;
        }
        e.literal = reinterpret_cast<const char*>(literal);
        uint8_t* thunk = mem + i * 128;
        script_events::build_thunk(thunk, reinterpret_cast<uint64_t>(&decide), reinterpret_cast<uint64_t>(&e));
        FlushInstructionCache(GetCurrentProcess(), thunk, script_events::kThunkSize);
        void** trampoline = reinterpret_cast<void**>(thunk + script_events::kThunkTrampoline);
        if (!hook_address(fn, thunk, trampoline)) {
            swlog("script events: %s: hooking its per-script function failed", e.name);
            continue;
        }
        e.on.store(true);
        on++;
        swlog("script events: %s only for scripts that define it (operator slot %d, per-script function +0x%llx; clock %s; "
              "self-check every %u; string cache %s)",
              e.name, e.slot, static_cast<unsigned long long>(fn - game_base()),
              g_skipped_clock ? "stored for skipped scripts" : "not stored for skipped scripts", g_verify,
              g_fns.string_cache ? "read" : "not read");
    }
    return on > 0;
}

HookRegistrar reg{{"script_events", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
