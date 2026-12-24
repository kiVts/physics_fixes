#pragma once
// The spawn and load parts came from the Fast Spawn mod. A PC that still has that mod enabled loads fast_spawn.dll
// first (mod.ini load_after=fast_spawn), and its hooks and patches are already in place: every part here then stays
// off, so nothing is hooked or patched twice. Each part's install() asks this first.
#include "log.h"

#include <windows.h>

inline bool standalone_fast_spawn(const char* part)
{
    static const bool loaded = GetModuleHandleW(L"fast_spawn.dll") != nullptr;
    if (loaded) swlog("%s: off (the separate Fast Spawn mod is enabled and does this; turn it off to use this one)", part);
    return loaded;
}
