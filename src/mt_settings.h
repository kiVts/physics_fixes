#pragma once
// The player-facing switches in settings.default.ini [multithreading]. Each one turns a whole area off on top of that
// area's own detailed settings, which are no longer in settings.default.ini but are still read (with the same
// defaults) when written into settings.overrides.ini by hand.
#include "log.h"
#include <windows.h>

// Vehicles with radio antennas on several threads. The key used to be "radio"; every settings file was made with
// radio=0, so that 0 doesn't say anybody chose it, and the old key isn't read.
inline constexpr wchar_t kRadioVehicles[] = L"radio_vehicles";

// [multithreading] <area>; `fallback` when the key is missing (an install without the current settings.default.ini)
inline bool mt_area(const wchar_t* area, int fallback = 1)
{
    return GetPrivateProfileIntW(L"multithreading", area, fallback, settings_ini()) != 0;
}
