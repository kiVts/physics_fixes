// A removed wreck's breach groups are freed by a thread of ours: see breach_clear.h.
// The clear has one caller, the body's destructor. Server and hosting player alike; only they have breach groups.
// [breach_flow] clear_later=1.

#include "breach_clear.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>

namespace {

constexpr uintptr_t kGroupClear = 0x1408b8840; // (ring)

using Clear_t = void(__fastcall*)(void* ring);
Clear_t o_clear = nullptr;
breach_clear::Fns g_fns{};
breach_clear::Later g_later;

void __fastcall clear_detour(void* ring)
{
    const uint32_t n = ring ? static_cast<const breach_clear::Ring*>(ring)->count : 0;
    if (!g_later.take(ring, g_fns)) return o_clear(ring);
    static std::atomic<uint64_t> said{0};
    const uint64_t now = GetTickCount64();
    uint64_t was = said.load(std::memory_order_relaxed);
    if ((!was || now - was >= 5000) && said.compare_exchange_strong(was, now))
        swlog("breach clear: %u breach groups of a removed body are freed beside the game (%llu waiting; %llu bodies, %llu groups done)", n,
              static_cast<unsigned long long>(g_later.waiting.load()), static_cast<unsigned long long>(g_later.rings.load()),
              static_cast<unsigned long long>(g_later.groups.load()));
}

bool install()
{
    if (!GetPrivateProfileIntW(L"breach_flow", L"clear_later", 1, settings_ini())) {
        swlog("breach clear: off in settings.ini");
        return true;
    }
    const uintptr_t clear = game_live(kGroupClear);
    DWORD64 image = 0;
    const RUNTIME_FUNCTION* f = clear ? RtlLookupFunctionEntry(clear, &image, nullptr) : nullptr;
    const size_t size = f && image + f->BeginAddress == clear ? f->EndAddress - f->BeginAddress : 0;
    const auto* code = reinterpret_cast<const uint8_t*>(clear);
    const breach_clear::Calls c = size ? breach_clear::find_calls(code, size) : breach_clear::Calls{};
    if (!c.destroy) {
        game_code_missing("the clear of a body's breach groups isn't the expected code (breach clear)");
        return false;
    }
    auto target = [&](size_t at) {
        int32_t rel;
        memcpy(&rel, code + at + 1, 4);
        return clear + at + 5 + intptr_t(rel);
    };
    g_fns.destroy = reinterpret_cast<void(__fastcall*)(void*)>(target(c.destroy));
    g_fns.free = reinterpret_cast<void(__fastcall*)(void*, size_t)>(target(c.free));
    g_fns.size = c.size;
    if (!hook_address(clear, reinterpret_cast<void*>(&clear_detour), reinterpret_cast<void**>(&o_clear))) {
        swlog("breach clear: the game's function could not be hooked; off");
        return false;
    }
    g_fns.clear = o_clear;
    swlog("breach clear: the breach groups of removed bodies are freed beside the game (from %u groups on)", breach_clear::Later::kLeast);
    return true;
}

HookRegistrar reg{{"breach_clear", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
