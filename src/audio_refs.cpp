// Sound handle use counts made atomic: see audio_refs.h. [sound] atomic_handle_counts (1 on, 0 off).
#include "audio_refs.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <cstdint>
#include <cstring>

namespace {

bool install()
{
    if (!GetPrivateProfileIntW(L"sound", L"atomic_handle_counts", 1, settings_ini())) {
        swlog("audio handle counts: off in settings");
        return true;
    }
    const uintptr_t fn = native_find_pattern(audio_refs::kFunction);
    if (!fn) {
        swlog("audio handle counts: off, the sound handle release isn't the supported code on this build");
        return true;
    }
    if (!game_code_unpatched(fn, audio_refs::kFunctionSize)) {
        swlog("audio handle counts: off, something else already changed the sound handle release");
        return true;
    }
    auto* code = reinterpret_cast<uint8_t*>(fn);
    if (memcmp(code + audio_refs::kDecAt, audio_refs::kDecOriginal, audio_refs::kDecSize) ||
        memcmp(code + audio_refs::kIncAt, audio_refs::kIncOriginal, audio_refs::kIncSize)) {
        swlog("audio handle counts: off, the patch sites differ");
        return true;
    }
    // the caves at 0x100 and 0x120 of a 4 KB block, their unwind data from 0x200
    uint8_t* block = swml4::patch::allocate_near(fn, 4096);
    if (!block) {
        swlog("audio handle counts: off, no memory near the game code");
        return true;
    }
    uint8_t* cave = block + 0x100;
    const uintptr_t c = reinterpret_cast<uintptr_t>(cave);
    const size_t dec = audio_refs::build_dec_cave(cave, c, fn + audio_refs::kFreePath, fn + audio_refs::kKeepPath);
    const size_t inc = dec ? audio_refs::build_inc_cave(cave + 32, c + 32, fn + audio_refs::kAfterInc) : 0;
    if (!dec || !inc) {
        VirtualFree(block, 0, MEM_RELEASE);
        swlog("audio handle counts: off, the code cave is out of reach");
        return true;
    }
    FlushInstructionCache(GetCurrentProcess(), cave, 64);
    {
        // The caves run in the sound function's own frame (no pushes, no calls): a fault at one of their loads or
        // locked adds (a handle record freed under it) unwinds as the function at the patched site would, so it reaches
        // the crash handler. The final jumps are left out (a jump out of an entry reads as a tail call to the walk).
        swml4::patch::unwind::Table unwind(block, block + 0x200, block + 4096, 2);
        unwind.add(cave, cave + audio_refs::kDecCaveJump, unwind.in_game_frame(fn + audio_refs::kDecAt, cave, false));
        unwind.add(cave + 32, cave + 32 + audio_refs::kIncCaveJump, unwind.in_game_frame(fn + audio_refs::kIncAt, cave + 32, false));
        if (!unwind.commit()) swlog("audio handle counts: the caves' unwind data couldn't be registered");
    }
    uint8_t site_dec[audio_refs::kDecSize], site_inc[audio_refs::kIncSize];
    audio_refs::build_site(site_dec, sizeof site_dec, fn + audio_refs::kDecAt, c);
    audio_refs::build_site(site_inc, sizeof site_inc, fn + audio_refs::kIncAt, c + 32);
    if (!swml4::patch::write_code(code + audio_refs::kDecAt, site_dec, sizeof site_dec) ||
        !swml4::patch::write_code(code + audio_refs::kIncAt, site_inc, sizeof site_inc)) {
        swlog("audio handle counts: FAILED to write the patch");
        return false;
    }
    swlog("audio handle counts: on (sound handle use counts change atomically: the render and update threads released "
          "one handle record twice)");
    return true;
}

HookRegistrar reg{{"audio handle counts", /*needs_known_build=*/false, &install, HookSide::both}};

} // namespace
