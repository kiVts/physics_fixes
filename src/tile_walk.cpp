#include "ab_turn.h"
#include "patch_stub.h"
#include "tile_walk.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>

namespace {

tile_walk::Found g_found;
const uint8_t *g_into = nullptr, *g_past = nullptr; // where the game goes on: into the loop's body, or past the loop
AbTurn g_turn{"idle_tiles"};
bool g_check = false;

// the update thread's
uint64_t g_walks = 0, g_tiles = 0, g_busy = 0, g_cycles = 0;
ULONGLONG g_log_at = 0;
uint64_t g_log_tsc = 0;

// check mode: the tile the last step was called for, as it was before
constexpr size_t kTileBytes = 0xb8;
const uint8_t* g_judged = nullptr;
uint8_t g_before[kTileBytes];
uint64_t g_checked = 0, g_changed = 0;

void compare_judged()
{
    if (!g_judged) return;
    ++g_checked;
    if (memcmp(g_judged, g_before, kTileBytes) && g_changed++ < 5)
        swlog("idle tiles: CHECK: the step changed a tile that was taken for idle (state %u, to become %u)", g_before[0], g_before[4]);
    g_judged = nullptr;
}

void log_sometimes()
{
    const ULONGLONG now = GetTickCount64();
    if (!g_log_at) g_log_at = now, g_log_tsc = __rdtsc();
    const ULONGLONG t = now - g_log_at;
    if (t < (g_turn.mode == 2 || g_check ? 5000 : 60000)) return;
    const double s = double(t) / 1000.0, per_ms = double(__rdtsc() - g_log_tsc) / double(t);
    if (g_check)
        swlog("idle tiles 5s: check: %llu tiles taken for idle, %llu changed by their step", static_cast<unsigned long long>(g_checked),
              static_cast<unsigned long long>(g_changed));
    else
        swlog("idle tiles 5s: %.0f walks/s, %.0f tiles each, %.1f with something to do, %.2f ms/s", double(g_walks) / s,
              g_walks ? double(g_tiles) / double(g_walks) : 0.0, g_walks ? double(g_busy) / double(g_walks) : 0.0, double(g_cycles) / per_ms / s);
    g_walks = g_tiles = g_busy = g_cycles = 0;
    g_log_at = now, g_log_tsc = __rdtsc();
}

// The loop's head: `index` < the number of tiles. Says in *index where to go on.
const uint8_t* idle_tiles(const uint8_t* grid, uint32_t start, uint32_t* index)
{
    *index = start;
    const uint32_t load = *g_found.is_host ? g_found.host_load : g_found.client_load;
    if (!start) {
        log_sometimes();
        if (!g_check && !g_turn.on()) return g_into;
    } else if (!g_check && g_turn.mode == 2 && g_turn.last.load(std::memory_order_relaxed) != 1) {
        return g_into;
    }
    if (g_check) {
        if (start) compare_judged(); // (what happens between two walks is somebody else's)
        g_judged = nullptr;
        if (tile_walk::next(grid, g_found.l, start, load) != start) {
            const uint32_t cap = tile_walk::at<uint32_t>(grid, g_found.l.cap), sum = tile_walk::at<uint32_t>(grid, g_found.l.head) + start;
            g_judged = tile_walk::at<const uint8_t* const*>(grid, g_found.l.data)[sum % cap];
            memcpy(g_before, g_judged, kTileBytes);
        }
        return g_into;
    }
    const uint64_t t0 = __rdtsc();
    const uint32_t n = tile_walk::at<uint32_t>(grid, g_found.l.count);
    *index = tile_walk::next(grid, g_found.l, start, load);
    g_cycles += __rdtsc() - t0;
    if (!start) ++g_walks, g_tiles += n;
    if (*index < n) ++g_busy;
    return *index < n ? g_into : g_past;
}

bool off(const char* why)
{
    swlog("idle tiles: off, %s", why);
    return true;
}

bool install()
{
    g_turn.read(L"world", L"idle_tiles", L"idle_tiles_period_s", 1);
    g_check = GetPrivateProfileIntW(L"world", L"idle_tiles", 1, settings_ini()) == 3;
    if (g_check) g_turn.mode = 1;
    if (!g_turn.mode) return off("in settings.ini");
    const auto* head = reinterpret_cast<const uint8_t*>(native_find_pattern(tile_walk::kHead));
    if (!head) return off("the walk over the tiles isn't the one known");
    const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
    const uint8_t* end = image + nt->OptionalHeader.BaseOfCode + nt->OptionalHeader.SizeOfCode;
    if (!tile_walk::read({head, end}, g_found)) return off("a step does something else with a tile that has nothing to do than the known one");

    uint8_t* mem = patch_stub::alloc_near(reinterpret_cast<uintptr_t>(head), 0x1000);
    if (!mem) return off("no memory near the game's code");
    patch_stub::Emit e{mem, 0x100};
    const size_t begin = e.n;
    patch_stub::stub(e, "48 8B 4D 00 44 89 F2 4C 8D 45 30", reinterpret_cast<const void*>(&idle_tiles));
    const size_t stub_end = e.n;
    e.align();
    g_into = mem + e.n;
    e.hex("44 8B 74 24 20");
    for (int i = 0; i < tile_walk::kHeadPatch; ++i) mem[e.n++] = head[i];
    e.hex("E9");
    e.rel32(head + tile_walk::kHeadPatch);
    e.align();
    g_past = mem + e.n;
    e.hex("44 8B 74 24 20 E9");
    e.rel32(g_found.exit);
    if (!e.range || !patch_stub::finish(mem, e.n, {{begin, stub_end}})) return off("its code can't be placed");
    if (!patch_stub::write_call(const_cast<uint8_t*>(head), tile_walk::kHeadPatch, mem + begin)) return off("the game's code can't be changed");
    swlog("idle tiles: %s; the walk over the tiles at the game's +%llx goes straight to those with something to do (flags +0x%x / +0x%x, "
          "load = %u here, %u on a host)", g_check ? "check only" : g_turn.state(), static_cast<unsigned long long>(head - image), g_found.l.flag,
          g_found.l.followed, g_found.client_load, g_found.host_load);
    return true;
}

HookRegistrar reg{{"idle tiles", /*needs_known_build=*/false, &install}};

} // namespace
