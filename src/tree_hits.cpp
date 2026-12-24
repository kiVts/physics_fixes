
#include "tree_hits.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

namespace {

constexpr uintptr_t kContactCallback = 0x1405ed160; // (world, time step), inside the step; holds the only call of the hit
constexpr uintptr_t kWait = 0x14017d2c0;            // (task): until it has run

using Wait_t = uint64_t(__fastcall*)(void* task);
tree_hits::Hit g_hit_orig = nullptr;
Wait_t g_wait_orig = nullptr;
uintptr_t g_task_table = 0; // c_scene::update_thread_task
tree_hits::Notes g_notes;

uint64_t __fastcall hit_detour(uint64_t trees, uint64_t tile, uint64_t index, uint64_t scene, uint64_t particles, uint64_t more)
{
    const uint64_t a[6] = {trees, tile, index, scene, particles, more};
    if (g_notes.note(a, GetTickCount64())) return 0;
    return g_hit_orig(trees, tile, index, scene, particles, more);
}

void log_counts(uint64_t now)
{
    static uint64_t since = 0, was = 0;
    if (now - since < 60000) return;
    const uint64_t n = g_notes.noted.load(std::memory_order_relaxed);
    if (since && n != was)
        swlog("tree hits 60s: %llu hits on trees inside a physics step, done right after it (%llu since the start; %llu at once, %llu too old)",
              static_cast<unsigned long long>(n - was), static_cast<unsigned long long>(n),
              static_cast<unsigned long long>(g_notes.direct.load(std::memory_order_relaxed)), static_cast<unsigned long long>(g_notes.old.load(std::memory_order_relaxed)));
    since = now, was = n;
}

uint64_t __fastcall wait_detour(void* task)
{
    const uint64_t r = g_wait_orig(task);
    if (*static_cast<const uintptr_t*>(task) == g_task_table) {
        g_notes.waiter.store(GetCurrentThreadId(), std::memory_order_release);
        const uint64_t now = GetTickCount64();
        g_notes.replay(g_hit_orig, now);
        log_counts(now);
    }
    return r;
}

bool install()
{
    if (!GetPrivateProfileIntW(L"fixes", L"tree_hits", 1, settings_ini())) {
        swlog("tree hits: off in settings.ini");
        return true;
    }
    const uintptr_t callback = game_live(kContactCallback), wait = game_live(kWait);
    g_task_table = native_find_vtable("update_thread_task@c_scene");
    if (!callback || !wait || !g_task_table) {
        game_code_missing("the physics step's contact callback, its wait or its task (tree hits)");
        return false;
    }
    DWORD64 image = 0;
    const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(callback, &image, nullptr);
    const size_t size = f && image + f->BeginAddress == callback ? f->EndAddress - f->BeginAddress : 0;
    const int at = tree_hits::find_call(reinterpret_cast<const uint8_t*>(callback), size);
    if (at < 0) {
        game_code_missing("the contact callback's call for a tree that is hit isn't the expected code (tree hits)");
        return false;
    }
    int32_t rel;
    memcpy(&rel, reinterpret_cast<const void*>(callback + at + 1), 4);
    const uintptr_t hit = callback + at + 5 + intptr_t(rel);
    if (dedicated_server()) g_notes.old_ms = ~0ull;
    // the wait first: a hit is only written down once a wait was seen
    if (!hook_address(wait, reinterpret_cast<void*>(&wait_detour), reinterpret_cast<void**>(&g_wait_orig)) ||
        !hook_address(hit, reinterpret_cast<void*>(&hit_detour), reinterpret_cast<void**>(&g_hit_orig))) {
        swlog("tree hits: a function could not be hooked; off");
        g_notes.waiter.store(0);
        return false;
    }
    swlog("tree hits: trees felled inside a physics step are felled right after it, by the thread that owns the lists (callback +0x%x)", at);
    return true;
}

HookRegistrar reg{{"tree_hits", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
