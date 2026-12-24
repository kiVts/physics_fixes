
#include "damage_settings.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>

namespace {

constexpr uintptr_t kPartCells = 0x1404a0c50;   // lists the cells a part covers, rebuilds each
constexpr uintptr_t kCellRebuild = 0x1404a2ad0; // (body, resource manager, int cell[3])

using Cell_t = void(__fastcall*)(void* body, void* manager, const int* cell);
Cell_t g_orig = nullptr;
int g_mode = 1;
uint64_t g_half_ms = 20000;
std::atomic<uint64_t> g_skipped{0}, g_built{0}, g_built_us{0}, g_next_log{0};

bool skip_now(uint64_t now)
{
    if (g_mode == 1) return true;
    const bool skip = (now / g_half_ms) % 2 == 0;
    static std::atomic<int> s_last{-1};
    if (s_last.exchange(skip) != int(skip)) swlog("damage overlay (server) A/B: %s", skip ? "not built" : "built");
    return skip;
}

void log_30s(uint64_t now)
{
    uint64_t due = g_next_log.load(std::memory_order_relaxed);
    if (now < due || !g_next_log.compare_exchange_strong(due, now + 30000)) return;
    if (!due) return; // the first call: nothing counted yet
    const auto skipped = g_skipped.exchange(0), built = g_built.exchange(0), us = g_built_us.exchange(0);
    swlog("damage overlay (server) 30s: %llu cell rebuilds skipped, %llu built in %.1f ms%s",
          static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(built), double(us) / 1000.0,
          g_mode == 2 ? " (A/B)" : "");
}

void __fastcall cell_detour(void* body, void* manager, const int* cell)
{
    const uint64_t now = GetTickCount64();
    log_30s(now);
    if (skip_now(now)) {
        g_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceCounter(&t0);
    g_orig(body, manager, cell);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    g_built.fetch_add(1, std::memory_order_relaxed);
    g_built_us.fetch_add(uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart), std::memory_order_relaxed);
}

// Direct calls (E8 rel32) in the function at `fn` that go to `target`.
int calls_to(uintptr_t fn, uintptr_t target)
{
    int n = 0;
    __try {
        DWORD64 base = 0;
        const auto* f = RtlLookupFunctionEntry(fn, &base, nullptr);
        if (!f) return 0;
        const auto* p = reinterpret_cast<const uint8_t*>(base + f->BeginAddress);
        const size_t size = f->EndAddress - f->BeginAddress;
        for (size_t i = 0; i + 5 <= size; i++)
            if (p[i] == 0xE8 &&
                reinterpret_cast<uintptr_t>(p) + i + 5 + intptr_t(*reinterpret_cast<const int32_t*>(p + i + 1)) == target)
                n++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return n;
}

bool install()
{
    g_mode = static_cast<int>(GetPrivateProfileIntW(L"damage_overlay", L"server", 1, settings_ini()));
    if (!damage_faster_on() || (g_mode != 1 && g_mode != 2)) {
        swlog("damage overlay (server): off in settings.ini (built as the game does)");
        return true;
    }
    const int half = static_cast<int>(GetPrivateProfileIntW(L"damage_overlay", L"server_ab_s", 20, settings_ini()));
    g_half_ms = uint64_t(half < 1 ? 1 : half) * 1000;
    const uintptr_t part = game_live(kPartCells), cell = game_live(kCellRebuild);
    if (!part || !cell || calls_to(part, cell) != 1) {
        game_code_missing("the damage overlay's cell rebuild (FUN_1404a0c50 -> FUN_1404a2ad0)");
        return false;
    }
    if (!hook_address(cell, reinterpret_cast<void*>(&cell_detour), reinterpret_cast<void**>(&g_orig))) return false;
    swlog("damage overlay (server): %s", g_mode == 1 ? "not built (nothing on a server draws it)" : "A/B");
    return true;
}

HookRegistrar reg{{"damage overlay (server)", /*needs_known_build=*/true, &install, HookSide::server}};

} // namespace
