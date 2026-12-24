
#include "addon_stack.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>

namespace {

constexpr uintptr_t kWalk = 0x14059bac0;
constexpr uintptr_t kRead = 0x14059c010;
constexpr uintptr_t kCheckStack = 0x140097a10;

addon_stack::Walk g_orig = nullptr;
addon_stack::Read g_read_orig = nullptr;
addon_stack::Check g_check = nullptr;
thread_local addon_stack::Seen g_seen; // (a world save writes several addons at once: save_addons.cpp)
bool g_log = false;

uint64_t __fastcall walk_detour(void* script, addon_stack::Lua* lua, void* node, int32_t* depth)
{
    const bool first = *depth == 0;
    const uint64_t refused = g_seen.refused.load(std::memory_order_relaxed);
    const uint64_t r = addon_stack::walk(g_orig, g_check, script, lua, node, depth, g_seen);
    if (!first) return r;
    if (g_log) swlog("addon stack: written: %d slots taken, the stack had %d (%d now)", g_seen.deepest, g_seen.size, lua->size);
    static std::atomic<int> told{0};
    if (g_seen.over > 0 && told.fetch_add(1) < 5) {
        swlog("addon stack: an addon's saved tables take %d slots of its script's stack, which had %d: made larger first (the game writes past its end)", g_seen.deepest, g_seen.size);
    }
    if (g_seen.refused.load(std::memory_order_relaxed) != refused) swlog("addon stack: no room for an addon's saved tables: the deepest ones are saved empty");
    return r;
}

uint64_t __fastcall read_detour(void* script, addon_stack::Lua* lua, void* node) { return addon_stack::read(g_read_orig, g_check, script, lua, node); }

bool install()
{
    if (!GetPrivateProfileIntW(L"fixes", L"addon_stack", 1, settings_ini())) {
        swlog("addon stack: off in settings.ini");
        return true;
    }
    g_log = GetPrivateProfileIntW(L"fixes", L"addon_stack_log", 0, settings_ini()) != 0;
    g_check = game_ptr<addon_stack::Check>(kCheckStack);
    if (!g_check || !game_live(kWalk) || !game_live(kRead)) {
        game_code_missing("the game's writer or reader of an addon's saved tables, or Lua's own request for room (addon stack)");
        return false;
    }
    if (!hook_game(kWalk, reinterpret_cast<void*>(&walk_detour), reinterpret_cast<void**>(&g_orig)) || !hook_game(kRead, reinterpret_cast<void*>(&read_detour), reinterpret_cast<void**>(&g_read_orig))) return false;
    swlog("addon stack: an addon's saved tables get the room they need on its script's stack");
    return true;
}

HookRegistrar reg{{"addon_stack", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
