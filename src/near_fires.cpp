#include "near_fires_core.h"

#include "ab_turn.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <cmath>
#include <cstdint>

namespace {

using Draw_t = void(__fastcall*)(uint8_t* effects, uintptr_t queue, uintptr_t right, uintptr_t up, float size, const double* offset, uintptr_t buffers);
Draw_t o_draw = nullptr;
near_fires::Order g_order;
AbTurn g_turn{"near_fires"}; // [render] near_fires (2: on and off in turns, near_fires_period_s, for measuring)
uint64_t g_said = 0;
bool g_lost = false;

void say(uint64_t now)
{
    if (g_said && now - g_said < 10000) return;
    g_said = now;
    g_order.count();
    swlog("near fires: %u burning trees want %llu flames, %u can be drawn: the nearest first; %u trees get none, the nearest of them %.0f m away",
          g_order.trees(), static_cast<unsigned long long>(g_order.wanted()), near_fires::kRoom, g_order.left_out(), std::sqrt(g_order.nearest_out()));
}

void __fastcall draw_detour(uint8_t* effects, uintptr_t queue, uintptr_t right, uintptr_t up, float size, const double* offset, uintptr_t buffers)
{
    if (g_lost || !g_turn.on() || !g_order.arrange(effects, offset)) return o_draw(effects, queue, right, up, size, offset, buffers);
    say(GetTickCount64());
    o_draw(effects, queue, right, up, size, offset, buffers);
    if (!g_order.restore(effects)) {
        g_lost = true;
        swlog("near fires: the list of burning trees changed while it was drawn; off from here on");
    }
}

bool install()
{
    g_turn.read(L"render", L"near_fires", L"near_fires_period_s", 1);
    if (!g_turn.mode) {
        swlog("near fires: off, burning trees are drawn in the game's order");
        return true;
    }
    using namespace near_fires;
    const uintptr_t entry = native_find_pattern(kCodeEntry), list = native_find_pattern(kCodeList), flame = native_find_pattern(kCodeFlames),
                    place = native_find_pattern(kCodePlace);
    uintptr_t begin = 0, end = 0;
    if (!entry || !list || !flame || !place || !native_function_bounds(entry, &begin, &end) || !starts_as_expected(reinterpret_cast<const uint8_t*>(begin)) ||
        list < entry || flame < list || flame - begin > 0x600) {
        swlog("near fires: off, the game's code for burning trees isn't as expected (%d %d %d %d)", entry != 0, list != 0, flame != 0, place != 0);
        return true;
    }
    if (!hook_address(begin, reinterpret_cast<void*>(&draw_detour), reinterpret_cast<void**>(&o_draw))) return false;
    swlog("near fires: %s: when not all burning trees can be drawn, the nearest are", g_turn.state());
    return true;
}

HookRegistrar reg{{"nearest forest fires first", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
