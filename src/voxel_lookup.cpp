#include "game.h"
#include "hooks.h"
#include "log.h"
#include "preserving_thunk.h"
#include "resolve.h"
#include "sdk.h"
#include "standalone_fast_spawn.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

using Lookup = uintptr_t (*)(const void*, const int32_t*);
Lookup g_original = nullptr;

constexpr auto kPathBits = [] {
    std::array<uint32_t, 512> paths{};
    for (uint32_t coordinate = 0; coordinate < paths.size(); ++coordinate) {
        for (int depth = 0; depth < 9; ++depth)
            paths[coordinate] |= ((coordinate >> (8 - depth)) & 1) << (3 * depth);
    }
    return paths;
}();

// [load] voxel_lookup_check=1: every lookup is compared with the game's own lookup; a difference is logged and the
// game's answer used. It compares answers only: our code still runs, so it can't show registers clobbered for the
// caller (the thunk's job, install()).
bool g_check = false;
std::atomic<uint64_t> g_checked{0}, g_mismatches{0};
std::atomic<uint32_t> g_mismatch_lines{0};

uintptr_t walk(const void* body, uint32_t path)
{
    const auto* slots = reinterpret_cast<const uintptr_t*>(static_cast<const uint8_t*>(body) + 0x3b0);
    for (int depth = 0; depth < 9; ++depth) {
        slots = reinterpret_cast<const uintptr_t*>(slots[path & 7]);
        if (!slots) return 0;
        path >>= 3;
    }
    return slots[0];
}

uintptr_t find_voxel(const void* body, const int32_t* position)
{
    // Midpoint comparisons in the original walk choose an outermost leaf for
    // any coordinate beyond the edge. Clamp before extracting the path bits.
    const uint32_t cx = uint32_t(std::clamp(position[0], -256, 255) + 256);
    const uint32_t cy = uint32_t(std::clamp(position[1], -256, 255) + 256);
    const uint32_t cz = uint32_t(std::clamp(position[2], -256, 255) + 256);
    const uintptr_t answer = walk(body, kPathBits[cx] | (kPathBits[cy] << 1) | (kPathBits[cz] << 2));
    if (!g_check) return answer;
    // Check mode: the game's own lookup decides; ours is compared with it.
    const uintptr_t game = g_original(body, position);
    g_checked.fetch_add(1, std::memory_order_relaxed);
    if (answer != game) {
        g_mismatches.fetch_add(1, std::memory_order_relaxed);
        if (g_mismatch_lines.fetch_add(1, std::memory_order_relaxed) < 40)
            swlog("voxel lookup check: MISMATCH, thread %lu: body %p voxel (%d, %d, %d): ours %p, game's %p",
                  GetCurrentThreadId(), body, position[0], position[1], position[2], reinterpret_cast<void*>(answer),
                  reinterpret_cast<void*>(game));
    }
    return game;
}

void report(void*)
{
    static ULONGLONG last = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - last < 10000) return;
    last = now;
    const uint64_t checked = g_checked.exchange(0), mismatches = g_mismatches.exchange(0);
    if (checked)
        swlog("voxel lookup check 10s: %llu lookups compared with the game's own, %llu differed%s",
              static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches),
              mismatches ? " (the game's answers were used)" : "");
}

bool code_span(uintptr_t address, size_t size);

uint64_t fingerprint(uintptr_t address, size_t size, size_t ignore = 0, size_t ignore_size = 0)
{
    const auto* code = reinterpret_cast<const uint8_t*>(address);
    uint64_t hash = 0xcbf29ce484222325;
    for (size_t i = 0; i < size; ++i) {
        if (i >= ignore && i - ignore < ignore_size) continue;
        hash = (hash ^ code[i]) * 0x100000001b3;
    }
    return hash;
}

bool code_span(uintptr_t address, size_t size)
{
    uintptr_t begin = 0, end = 0;
    // The compiler emits separate unwind regions for paths in these routines.
    return native_function_bounds(address, &begin, &end) && begin == address &&
           native_function_bounds(address + size - 1, &begin, &end) && end == address + size;
}

bool install()
{
    if (standalone_fast_spawn("vehicle voxel lookup")) return true;
    if (!GetPrivateProfileIntW(L"load", L"voxel_lookup", 0, settings_ini())) return true;

    const uintptr_t lookup = native_find_pattern(
        "40 53 48 83 EC 50 F2 0F 10 02 48 8D 99 A8 03 00 00 44 8B 5A 08 48 8D 4B 08 "
        "F2 0F 11 44 24 30 44 89 5C 24 38");
    const uintptr_t voxel_walk = native_find_pattern(
        "48 89 4C 24 08 41 54 41 55 48 83 EC 68 4D 8B 20 4C 8B EA 4D 85 E4 0F 84 05 01 00 00 "
        "8B 84 24 A0 00 00 00 83 F8 01 75 0D 49 8B 04 24");
    constexpr size_t displacement = 0xb6;
    int32_t relative = 0;
    if (!lookup || !voxel_walk || !code_span(lookup, 0xd1) || !code_span(voxel_walk, 0x12c) ||
        fingerprint(lookup, 0xd1, displacement, sizeof relative) != 0x4670dacb4626585dull ||
        fingerprint(voxel_walk, 0x12c) != 0x8f805d18ca981091ull) {
        swlog("voxel lookup: not available on this game version (its voxel lookup differs), using the game's lookup");
        return true;
    }
    memcpy(&relative, reinterpret_cast<const void*>(lookup + displacement), sizeof relative);
    if (lookup + displacement + sizeof relative + relative != voxel_walk) {
        swlog("voxel lookup: not available on this game version (its voxel lookup differs), using the game's lookup");
        return true;
    }
    void* thunk = preserving_thunk::build(reinterpret_cast<const void*>(&find_voxel));
    if (!thunk) {
        swlog("voxel lookup: no memory for the register-preserving thunk, using the game's lookup");
        return true;
    }
    if (!hook_address(lookup, thunk, reinterpret_cast<void**>(&g_original))) return false;
    g_check = GetPrivateProfileIntW(L"load", L"voxel_lookup_check", 0, settings_ini()) != 0;
    if (g_check) swml()->on_loop(swml_self(), &report, nullptr, nullptr, nullptr);
    swlog("voxel lookup: iterative traversal enabled%s",
          g_check ? "; CHECK MODE: every lookup compared with the game's own lookup" : "");
    return true;
}

HookRegistrar reg{{"vehicle voxel lookup", /*needs_known_build=*/false, &install}};

} // namespace
