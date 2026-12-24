#include "camera_screens_core.h"

#include "game.h"
#include "hooks.h"
#include "log.h"

#include <windows.h>
#include <cstdint>

namespace {
constexpr uintptr_t kFlightFrame = 0x1407ad620; // 6 arguments
constexpr uintptr_t kRender = 0x1406d2030;      // 8 arguments, the 3rd the tick's packet
constexpr uintptr_t kReplace = 0x140899920;     // 2 arguments: the packet's place, the new packet

using Frame_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Render_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Replace_t = void(__fastcall*)(uintptr_t, uintptr_t);
Frame_t o_frame = nullptr;
Render_t o_render = nullptr;
Replace_t o_replace = nullptr;

// (the render thread's own)
thread_local int t_renders = -1;        // renders so far in this flight frame; -1: not in one
thread_local const void* t_main = nullptr;
thread_local uint64_t t_handed_over = 0; // packets put in place on this thread
camera_screens::Once g_once;
uint64_t g_said_ms = 0;
uint32_t g_drawn = 0, g_left_out = 0;

void count(bool drawn, uint64_t now)
{
    ++(drawn ? g_drawn : g_left_out);
    if (!g_said_ms) g_said_ms = now;
    if (now - g_said_ms < 10000) return;
    swlog("camera screens: drawn %u times in %.0f s, left out in %u frames", g_drawn, double(now - g_said_ms) / 1000, g_left_out);
    g_drawn = g_left_out = 0, g_said_ms = now;
}

void __fastcall replace_detour(uintptr_t place, uintptr_t packet)
{
    ++t_handed_over;
    o_replace(place, packet);
}

void __fastcall frame_detour(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f)
{
    t_renders = 0, t_main = nullptr;
    o_frame(a, b, c, d, e, f);
    t_renders = -1, t_main = nullptr;
}

void __fastcall render_detour(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g, uintptr_t h)
{
    if (t_renders >= 0) {
        const auto* packet = reinterpret_cast<const void*>(c);
        if (++t_renders == 1) t_main = packet;
        else if (t_renders == 2 && packet != t_main) {
            const uint64_t now = GetTickCount64();
            const bool draw = g_once.draw(t_main, packet, t_handed_over, now);
            count(draw, now);
            if (!draw) return;
        }
    }
    o_render(a, b, c, d, e, f, g, h);
}

bool install()
{
    if (!GetPrivateProfileIntW(L"render", L"camera_screens", 1, settings_ini())) {
        swlog("camera screens: drawn in every frame (the game's way)");
        return true;
    }
    if (!hook_game(kReplace, reinterpret_cast<void*>(&replace_detour), reinterpret_cast<void**>(&o_replace)) ||
        !hook_game(kFlightFrame, reinterpret_cast<void*>(&frame_detour), reinterpret_cast<void**>(&o_frame)) ||
        !hook_game(kRender, reinterpret_cast<void*>(&render_detour), reinterpret_cast<void**>(&o_render)))
        return false;
    swlog("camera screens: what a vehicle's camera sees is drawn once for each game tick");
    return true;
}

HookRegistrar reg{{"camera screens once a tick", /*needs_known_build=*/false, &install, HookSide::client}};
} // namespace
