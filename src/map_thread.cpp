// The full-screen map keeps the world on its own thread, and map frames don't sleep.
//
// The game simulates the world on its update thread and draws on the main thread. When the full-screen map opens, the
// per-frame update on the main thread stops the update thread and then simulates the world itself, once per frame,
// before drawing. In a busy world that costs 10-20 ms a tick, so every map frame carries it: few frames, a client falls
// behind its host, and in single player and when hosting the whole world slows to the map's frame rate. The map's
// drawing also sleeps 10 ms after every frame.
//
// This part skips that one stop, so the game stays in its normal threaded mode with the map on screen: the map's icons
// arrive in the render frame the simulation hands over, as the 3D world does, and the map's actions go through the
// game's locked event queues. Only the per-frame update's own call is skipped (its return address, found at install;
// exactly one such call or the part stays off). Every other stop (leaving the game, the editor, the debug overlays)
// still runs.
//
// The map's menu belongs to the main thread. Two network messages change it inside the world's tick: a settings sync
// (sent to every player at each join) rebuilds its list, and a vehicle popup result sets a text. The game only runs
// those with the map open on the main thread, where the world then is. With the world on its own thread they would race
// the drawing, so both functions are detoured: a call from any other thread while the map is open (the byte the settings
// refresh itself tests first, read from its code at install) is left for the main thread. With the map closed the call
// runs where it is, as in the game.
//
// The main thread makes what is left between two frames (the present callback), but only right after a frame in which
// the per-frame update kept the thread for the open map: the world and its map are live on this thread then. At any
// other present the work is dropped: the map has closed since (its next opening refreshes the menu again), or the game is
// leaving the world. Leaving ends the update thread from another thread, without the stop below, and takes the world and
// its menu apart there while this thread draws the loading screen; work made then would race that. Before a stop of the
// update thread returns, the main thread makes what is left. The thread is kept only with both detours and the stop's in
// place; with any piece missing the game's own behaviour runs.
//
// The map frame's sleep (one place, 11 bytes) becomes a call to map_frame_sleep, which sleeps the game's 10 ms unless
// this map opening is kept. It is written the first time an opening is kept, not at install: a part that stepped aside
// for another mod then leaves the game's code as it was.
//
// Another mod that changes one of the three functions: this part steps aside as a whole, whichever mod loaded first
// (the loader's yielding hooks are one group per part and are settled before any hook is enabled). A loader without
// yielding hooks can't promise that, so the part stays off there. While Frontier is loaded the part is off too: its map
// menu reads the world on the main thread and needs the game's own mode.
//
// Settings (settings.ini, [map]): update_thread (0 off, 1 on, 2 for testing: on and off in turns of
// update_thread_period_s; the turn at the map's opening decides for the whole opening), update_thread_host (1 = single player and hosting too, 0 = only
// when joined to someone), frame_sleep (1 = keep the game's 10 ms sleep on kept map frames). Logs "map thread:" lines.

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"
#include "map_thread.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>

#pragma intrinsic(_ReturnAddress)

namespace {

constexpr uintptr_t kStopUpdate = 0x140849660; // stops the update thread (the game state)
constexpr uintptr_t kMainLoop = 0x140848ae0;   // the game state's per-frame update
constexpr uintptr_t kSimRender = 0x1407af440;  // the simulation's drawing (the map frame's sleep)
constexpr uintptr_t kMapRefresh = 0x1406ac200; // map menu after a settings change: (map)
constexpr uintptr_t kMapPopup = 0x1406acbb0;   // map menu's vehicle popup text: (map, unused, result)
constexpr uintptr_t kIsHost = 0x140ceb6ff;     // byte: 1 host / single player, 0 client
constexpr size_t kOpenTestBytes = 16;           // the settings refresh tests the map's state within its first bytes

using U = uint64_t;
using Stop_t = void(__fastcall*)(U);
Stop_t g_orig = nullptr;
using Refresh_t = void(__fastcall*)(U);
using Popup_t = void(__fastcall*)(U, U, int);
Refresh_t g_orig_refresh = nullptr;
Popup_t g_orig_popup = nullptr;
map_thread::UiWork g_ui;
std::atomic<bool> g_ui_active{false};      // all three detours are in
std::atomic<uint32_t> g_main_thread{0};    // the thread that presents; the per-frame update's own when the map opens
std::atomic<uint64_t> g_ui_left{0}, g_ui_dropped{0};
std::atomic<bool> g_kept_frame{false};     // the per-frame update kept the thread for the open map since the last present
long g_open_flag = -1;                     // the map's "minimised" byte, as the settings refresh tests it (install)
uintptr_t g_site_ret = 0;
const volatile uint8_t* g_is_host = nullptr;
int g_mode = 0, g_period_s = 60;
bool g_skip_sleep = false;                 // the sleep site is patched
bool g_sleep_pending = false;              // found and prepared at install, written at the first kept opening
bool g_host_too = true;  // update_thread_host
ULONGLONG g_t0 = 0;
std::atomic<uint64_t> g_kept{0}, g_opens{0}, g_vanilla_opens{0}, g_sleeps_skipped{0};
std::atomic<ULONGLONG> g_last_kept{0};
ULONGLONG g_last_log = 0;
int g_frontier = -1; // -1 not checked yet, 0 no, 1 loaded (checked at the first map opening: every mod is loaded by then)

// Another thread's call while the map is open waits for the main thread (the map is read only off the main thread).
bool leave_for_main_thread(U map)
{
    return map_thread::defer_ui(g_ui_active.load(std::memory_order_acquire), GetCurrentThreadId(),
                                g_main_thread.load(std::memory_order_relaxed)) &&
           map_thread::map_open(reinterpret_cast<const volatile uint8_t*>(map), g_open_flag);
}

void __fastcall refresh_detour(U map)
{
    if (leave_for_main_thread(map)) {
        g_ui.refresh(map);
        g_ui_left.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_orig_refresh(map);
}

void __fastcall popup_detour(U map, U unused, int result)
{
    if (leave_for_main_thread(map)) {
        g_ui.popup(map, result);
        g_ui_left.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_orig_popup(map, unused, result);
}

// Main thread only: the map UI work the update thread left.
void run_ui_work()
{
    const map_thread::UiWork::Taken w = g_ui.take();
    if (!w.any()) return;
    if (w.refresh_map) g_orig_refresh(w.refresh_map);
    if (w.popup_map) g_orig_popup(w.popup_map, 0, w.popup_result);
    static uint64_t runs = 0;
    if (++runs <= 3 || runs % 100 == 0)
        swlog("map thread: the map's menu updated on the main thread (%llu times; asked %llu times by the world's tick)", runs,
              g_ui_left.load(std::memory_order_relaxed));
}

// Main thread only: work left when no kept map frame came before this present (see the top of the file).
void drop_ui_work()
{
    if (!g_ui.take().any()) return;
    const uint64_t n = g_ui_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 3 || n % 100 == 0)
        swlog("map thread: map menu work from the world's tick dropped (%llu times): the map closed or the game left the "
              "world before the main thread could make it", n);
}

void on_present(void*, void*)
{
    const uint32_t me = GetCurrentThreadId();
    uint32_t none = 0;
    g_main_thread.compare_exchange_strong(none, me, std::memory_order_relaxed);
    if (g_main_thread.load(std::memory_order_relaxed) != me) return;
    if (g_kept_frame.exchange(false, std::memory_order_acq_rel)) run_ui_work();
    else drop_ui_work();
}

bool patch_sleep();

void stop_update_thread(U app)
{
    g_orig(app); // returns once the update thread has ended
    if (GetCurrentThreadId() == g_main_thread.load(std::memory_order_relaxed)) run_ui_work();
}

void __fastcall stop_detour(U app)
{
    const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (ret == g_site_ret) g_main_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    if (ret == g_site_ret && g_is_host && g_ui_active.load(std::memory_order_acquire)) {
        const bool host = *g_is_host != 0;
        if (g_frontier < 0) {
            g_frontier = GetModuleHandleW(L"frontier.dll") ? 1 : 0;
            if (g_frontier)
                swlog("map thread: off while Frontier runs (its map menu reads the world's inventory on the main thread, "
                      "which needs the game's own mode)");
        }
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG last = g_last_kept.load(std::memory_order_relaxed);
        const bool open_kept = last && now - last <= 1000;
        if (!g_frontier && map_thread::keep_thread(ret, g_site_ret, map_thread::role_off(host, g_host_too), g_mode, now - g_t0, g_period_s,
                                                   open_kept)) {
            // the per-frame update asks every frame while the map is open: one line per opening (a gap of 1 s or more)
            g_last_kept.store(now, std::memory_order_relaxed);
            g_kept.fetch_add(1, std::memory_order_relaxed);
            g_kept_frame.store(true, std::memory_order_release);
            if (!open_kept) {
                if (g_sleep_pending) {
                    g_sleep_pending = false;
                    g_skip_sleep = patch_sleep();
                    if (!g_skip_sleep)
                        swlog("map thread: the map frame's sleep isn't the game's any more (another mod's change): map "
                              "frames keep it");
                }
                const uint64_t n = g_opens.fetch_add(1, std::memory_order_relaxed) + 1;
                if (now - g_last_log > 5000 || n <= 3 || g_mode == 2) {
                    g_last_log = now;
                    swlog("map thread: the map opened (%llu, %s); the update thread keeps simulating%s%s (%llu map "
                          "frame sleeps skipped so far)", n, host ? "single player / hosting" : "client",
                          g_skip_sleep ? ", map frames without the 10 ms sleep" : "", g_mode == 2 ? " (A/B half on)" : "",
                          g_sleeps_skipped.load(std::memory_order_relaxed));
                }
            }
            return;
        }
        // the game's own behaviour: the thread stops once and the world runs on the main thread until the map closes
        const uint64_t n = g_vanilla_opens.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_mode == 2 || n <= 3)
            swlog("map thread: the map opened (%llu, %s); the game's own mode, the world on the main thread%s", n,
                  host ? "single player / hosting" : "client",
                  g_frontier ? "" : map_thread::role_off(host, g_host_too) ? " (update_thread_host=0)" : g_mode == 2 ? " (A/B half off)" : "");
    }
    stop_update_thread(app);
}

void __fastcall map_frame_sleep()
{
    if (map_thread::skip_sleep(g_skip_sleep, GetTickCount64(), g_last_kept.load(std::memory_order_relaxed))) {
        g_sleeps_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Sleep(10);
}

uint8_t* g_sleep_site = nullptr;
uint8_t g_sleep_code[11] = {}, g_sleep_patch[11] = {0xE8, 0, 0, 0, 0, 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00}; // call; nop
const void* const* g_sleep_slot = nullptr;

bool slot_is_sleep()
{
    const void* sleep = reinterpret_cast<const void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "Sleep"));
    return sleep && *g_sleep_slot == sleep;
}

bool prepare_sleep()
{
    const uintptr_t fn = reinterpret_cast<uintptr_t>(game_ptr<void*>(kSimRender));
    uintptr_t begin = 0, end = 0;
    if (!fn || !native_function_bounds(fn, &begin, &end) || begin != fn || end <= fn) return false;
    uintptr_t slot = 0;
    const long at = map_thread::sleep_site(reinterpret_cast<const uint8_t*>(fn), end - fn, fn, &slot);
    if (at < 0 || !slot) return false;
    g_sleep_slot = reinterpret_cast<const void* const*>(slot);
    if (!slot_is_sleep()) return false;
    uint8_t* site = reinterpret_cast<uint8_t*>(fn + at);
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uint8_t* mem = nullptr;
    for (uintptr_t d = si.dwAllocationGranularity; d < 0x70000000 && !mem; d += si.dwAllocationGranularity) {
        for (uintptr_t a : {uintptr_t(site) - d, uintptr_t(site) + d}) {
            a &= ~(uintptr_t(si.dwAllocationGranularity) - 1);
            mem = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(a), si.dwPageSize, MEM_RESERVE | MEM_COMMIT,
                                                     PAGE_READWRITE));
            if (mem) break;
        }
    }
    if (!mem) return false;
    uint8_t thunk[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
    const uint64_t target = reinterpret_cast<uint64_t>(&map_frame_sleep);
    std::memcpy(thunk + 2, &target, 8);
    std::memcpy(mem, thunk, sizeof(thunk));
    DWORD old = 0;
    const intptr_t rel = intptr_t(mem) - intptr_t(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX || !VirtualProtect(mem, si.dwPageSize, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), mem, sizeof(thunk));
    const int32_t rel32 = int32_t(rel);
    std::memcpy(g_sleep_patch + 1, &rel32, 4);
    std::memcpy(g_sleep_code, site, sizeof(g_sleep_code));
    g_sleep_site = site;
    return true;
}

// On the main thread inside the per-frame update: the only thread that runs the drawing, so never inside these bytes.
bool patch_sleep()
{
    if (!g_sleep_site || std::memcmp(g_sleep_site, g_sleep_code, sizeof(g_sleep_code)) != 0 || !slot_is_sleep()) return false;
    DWORD old = 0;
    if (!VirtualProtect(g_sleep_site, sizeof(g_sleep_patch), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(g_sleep_site, g_sleep_patch, sizeof(g_sleep_patch));
    DWORD ignored = 0;
    VirtualProtect(g_sleep_site, sizeof(g_sleep_patch), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), g_sleep_site, sizeof(g_sleep_patch));
    return true;
}

// All three detours or none.
HookYield hook_all()
{
    struct Hook {
        uintptr_t target;
        void* detour;
        void** original;
    };
    const Hook hooks[] = {
        {reinterpret_cast<uintptr_t>(game_ptr<void*>(kMapRefresh)), reinterpret_cast<void*>(&refresh_detour), reinterpret_cast<void**>(&g_orig_refresh)},
        {reinterpret_cast<uintptr_t>(game_ptr<void*>(kMapPopup)), reinterpret_cast<void*>(&popup_detour), reinterpret_cast<void**>(&g_orig_popup)},
        {reinterpret_cast<uintptr_t>(game_ptr<void*>(kStopUpdate)), reinterpret_cast<void*>(&stop_detour), reinterpret_cast<void**>(&g_orig)},
    };
    for (const Hook& h : hooks)
        if (!h.target) return HookYield::failed;
    for (const Hook& h : hooks) // changed by something that doesn't hook through the loader
        if (!game_code_unpatched(h.target, 16)) return HookYield::stepped_aside;
    for (size_t i = 0; i < std::size(hooks); ++i) {
        const HookYield y = hook_address_yielding(hooks[i].target, hooks[i].detour, hooks[i].original);
        if (y == HookYield::hooked) continue;
        while (i--) unhook_address(hooks[i].target);
        return y;
    }
    return HookYield::hooked;
}

bool install()
{
    g_mode = std::clamp(int(GetPrivateProfileIntW(L"map", L"update_thread", 1, settings_ini())), 0, 2);
    g_period_s = std::clamp(int(GetPrivateProfileIntW(L"map", L"update_thread_period_s", 60, settings_ini())), 5, 3600);
    g_host_too = GetPrivateProfileIntW(L"map", L"update_thread_host", 1, settings_ini()) != 0;
    if (!g_mode) {
        swlog("map thread: off (update_thread=0: the full-screen map runs the world on the main thread, as the game does)");
        return true;
    }
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    const uintptr_t main = reinterpret_cast<uintptr_t>(game_ptr<void*>(kMainLoop));
    const uintptr_t stop = reinterpret_cast<uintptr_t>(game_ptr<void*>(kStopUpdate));
    uintptr_t begin = 0, end = 0;
    if (!g_is_host || !main || !stop || !native_function_bounds(main, &begin, &end) || begin != main || end <= main) {
        swlog("map thread: off (the per-frame update or its stop of the update thread isn't known on this build)");
        return false;
    }
    // The stop is called from the per-frame update once, in its map branch; any other count means the code changed
    uintptr_t site = 0;
    const int n = map_thread::calls_to(reinterpret_cast<const uint8_t*>(main), end - main, main, stop, &site);
    if (n != 1) {
        swlog("map thread: off (the per-frame update calls the stop of the update thread %d times, 1 expected)", n);
        return false;
    }
    g_site_ret = site + 5;
    g_t0 = GetTickCount64();
    // Whichever mod loads first, another mod's change of these functions wins; only yielding hooks can promise that
    if (!SWML_API_HAS_HOOK_YIELDING(swml())) {
        swlog("map thread: off (this SWML version can't tell whether another mod changes the same code; update SWML)");
        g_site_ret = 0;
        return true;
    }
    // Whether the map is open, as the settings refresh reads it: from the refresh's own first bytes, still the game's here
    // (no hook is enabled before every mod has installed). Code another tool changed makes hook_all step aside below.
    const uintptr_t refresh = reinterpret_cast<uintptr_t>(game_ptr<void*>(kMapRefresh));
    if (refresh && game_code_unpatched(refresh, kOpenTestBytes)) {
        g_open_flag = map_thread::open_flag_offset(reinterpret_cast<const uint8_t*>(refresh), kOpenTestBytes);
        if (g_open_flag < 0) {
            swlog("map thread: off (the map menu's settings refresh doesn't test the map's state as expected on this "
                  "build)");
            g_site_ret = 0;
            return false;
        }
    }
    const HookYield y = hook_all();
    if (y != HookYield::hooked) {
        g_site_ret = 0;
        if (y == HookYield::stepped_aside) {
            swlog("map thread: off, another mod already changes the map's code (an older Network Fixes test version has "
                  "this fix itself)");
            return true;
        }
        swlog("map thread: off (the map's code can't be hooked on this build)");
        return false;
    }
    swml()->on_present(swml_self(), &on_present, nullptr);
    g_ui_active.store(true, std::memory_order_release);
    const bool sleep_wanted = GetPrivateProfileIntW(L"map", L"frame_sleep", 0, settings_ini()) == 0;
    g_sleep_pending = sleep_wanted && prepare_sleep();
    const char* sleep_state = !sleep_wanted ? "kept map frames keep the game's 10 ms sleep (frame_sleep=1)"
                              : g_sleep_pending ? "kept map frames skip the game's 10 ms sleep"
                                             : "the map frame's sleep site isn't the game's (changed or another mod's): "
                                               "kept map frames keep the 10 ms sleep";
    if (g_mode == 2)
        swlog("map thread: A/B in %d s halves (%s, full-screen map: first half the update thread keeps simulating, "
              "second half the game's own mode; the half at the map's opening decides); %s", g_period_s,
              g_host_too ? "clients, single player and hosting" : "clients only", sleep_state);
    else
        swlog("map thread: on (%s, full-screen map: the update thread keeps simulating; the stop at %p is skipped); %s; it "
              "steps aside if another mod changes the same code",
              g_host_too ? "clients, single player and hosting" : "clients only", reinterpret_cast<void*>(site), sleep_state);
    return true;
}

HookRegistrar reg{{"map keeps update thread", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace
