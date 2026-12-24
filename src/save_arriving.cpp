// World saves leave out the vehicles that are on their way into the world: save_arriving.h says why. [serialize] save_arriving=1 (0: as the game does).
#include "save_arriving.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>

namespace {
using namespace save_arriving;

constexpr uintptr_t kRingResize = 0x1408de0b0; // (list of pointers, room)
using Resize_t = void (*)(void*, uint32_t);
Resize_t g_resize = nullptr;
size_t g_vehicles = 0; // of the world: its list of vehicles, the ones in it and those on their way
OutOfSave g_out;

bool install()
{
    if (GetPrivateProfileIntW(L"serialize", L"save_arriving", 1, settings_ini()) == 0) {
        swlog("world saves: vehicles on their way into the world are written as the game does (off in settings.ini)");
        return true;
    }
    g_resize = game_ptr<Resize_t>(kRingResize);
    g_vehicles = g_resize ? game_field("world", 0x4ca8) : 0;
    if (!g_vehicles) return false;
    swlog("world saves: vehicles on their way into the world keep the files they have");
    return true;
}
HookRegistrar reg{{"world saves leave out vehicles on their way", /*needs_known_build=*/true, &install}};

} // namespace

void save_arriving_begin(uint64_t save)
{
    if (!g_vehicles || !save) return;
    uint8_t* world = *reinterpret_cast<uint8_t* const*>(save);
    if (!world) return;
    if (const uint32_t n = g_out.begin(*reinterpret_cast<Ring<Vehicle*>*>(world + g_vehicles)))
        swlog("world saves: %u vehicles are on their way into the world: this save keeps the files they have", n);
}

void save_arriving_end()
{
    if (g_out.end([](Ring<Vehicle*>* ring, uint32_t room) { g_resize(ring, room); })) return;
    swlog("world saves: FAULT: the list of vehicles was changed during a save; vehicles on their way are left out of saves no longer");
    g_vehicles = 0;
}
