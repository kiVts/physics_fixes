#pragma once
// Settings panel switches for the crash / fire / leak work ([damage] in settings.default.ini). Each part's own section
// still applies while its switch is on; turning a switch off leaves the game's own code for all of it.
#include "log.h"

#include <windows.h>

// [damage] faster: damage overlay, overlay buffers, area damage, breach cleanup and flow, onVehicleDamaged and the
// other script event skips.
inline bool damage_faster_on()
{
    return GetPrivateProfileIntW(L"damage", L"faster", 1, settings_ini()) != 0;
}

// [damage] explosion_fix (and the older [fixes] explosion_body): explosions placed on the vehicle part they belong to.
inline bool damage_explosion_fix_on()
{
    return GetPrivateProfileIntW(L"damage", L"explosion_fix", 1, settings_ini()) != 0 &&
           GetPrivateProfileIntW(L"fixes", L"explosion_body", 1, settings_ini()) != 0;
}
