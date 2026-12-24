#include "gone_vehicle.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <cstring>

namespace {

bool install()
{
    if (!GetPrivateProfileIntW(L"fixes", L"gone_vehicle", 1, settings_ini())) {
        swlog("gone vehicle: off in settings.ini");
        return true;
    }
    const uintptr_t at = native_find_pattern(gone_vehicle::kPattern);
    if (!at || !game_code_unpatched(at, gone_vehicle::kSize)) {
        swlog("gone vehicle: off, the game's removal of a vehicle that left the world isn't as expected");
        return true;
    }
    auto* code = reinterpret_cast<uint8_t*>(at);
    if (!swml4::patch::write_code(code + gone_vehicle::kPlaceAt, gone_vehicle::kPlaceNew, sizeof gone_vehicle::kPlaceNew) ||
        !swml4::patch::write_code(code + gone_vehicle::kReadAt, gone_vehicle::kReadNew, sizeof gone_vehicle::kReadNew)) {
        swlog("gone vehicle: FAILED to write the patch");
        return false;
    }
    swlog("gone vehicle: a vehicle that leaves the world isn't read any more once it is freed");
    return true;
}

HookRegistrar reg{{"gone_vehicle", /*needs_known_build=*/false, &install, HookSide::both}};

} // namespace
