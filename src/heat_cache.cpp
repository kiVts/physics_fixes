
#include "bullet_rtti.h" // text_range / function_of / rel32_target
#include "census_kinds.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "mt_settings.h"
#include "phys_pool.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

constexpr uintptr_t kBox = 0x1404bf330, kHeatFieldRet = 0x14054a322, kZone12 = 0x1401a3b60, kGhostContacts = 0x14019e070;

using Box_t = void(__fastcall*)(void* ring, double* out);
using Zone12_t = void(__fastcall*)(void* scene, void* a2, void* a3, void* a4);
Box_t o_box = nullptr;
Zone12_t o_zone12 = nullptr;

using Ghost_t = bool(__fastcall*)(void* ghost, void* world);
Ghost_t o_ghost = nullptr;
bool g_par_ghosts = true, g_deferring = false;
struct GhostCall {
    void *ghost, *world;
};
std::vector<GhostCall> g_ghosts;
std::atomic<int> g_ghost_next{0};
uint64_t g_ghost_batches = 0, g_ghost_calls = 0, g_ghost_cyc = 0;

constexpr size_t kSceneGhostBt = 0x148;
struct GhostKind {
    uint64_t calls, skipped, cyc;
};
GhostKind g_gk[16][census_kinds::kKindN] = {};
bool g_ghost_census = false;
census_kinds::Kind ghost_kind(const void* scene_ghost)
{
    __try {
        return census_kind_of(*reinterpret_cast<void* const*>(static_cast<const uint8_t*>(scene_ghost) + kSceneGhostBt));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return census_kinds::kUnknown;
    }
}

bool __fastcall ghost_detour(void* ghost, void* world)
{
    if (crew_pin_skip_ghost(*reinterpret_cast<void* const*>(static_cast<const uint8_t*>(ghost) + kSceneGhostBt))) {
        // a pinned crew member's hitbox (crew_pin.cpp): out of the broadphase, no pairs; empty its ring as for puppets
        *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(ghost) + 0x164) = 0;
        return true;
    }
    if (census_pin_skip(*reinterpret_cast<void* const*>(static_cast<const uint8_t*>(ghost) + kSceneGhostBt))) {
        *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(ghost) + 0x164) = 0;
        if (g_ghost_census) g_gk[0][census_kinds::kHitboxCrewP].skipped++;
        return true;
    }
    if (puppet_skip_ghost(ghost)) {
        if (g_ghost_census) g_gk[0][ghost_kind(ghost)].skipped++;
        *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(ghost) + 0x164) = 0;
        return true;
    }
    if (!g_deferring) return o_ghost(ghost, world);
    g_ghosts.push_back({ghost, world});
    return true; // the caller ignores it
}

void ghost_job(int slot, void*)
{
    int n = static_cast<int>(g_ghosts.size());
    for (;;) {
        int i = g_ghost_next.fetch_add(4, std::memory_order_relaxed);
        if (i >= n) return;
        for (int k = i; k < i + 4 && k < n; k++) {
            if (g_ghost_census && slot >= 0 && slot < 16) {
                uint64_t t0 = __rdtsc();
                o_ghost(g_ghosts[k].ghost, g_ghosts[k].world);
                GhostKind& gk = g_gk[slot][ghost_kind(g_ghosts[k].ghost)];
                gk.calls++;
                gk.cyc += __rdtsc() - t0;
                continue;
            }
            o_ghost(g_ghosts[k].ghost, g_ghosts[k].world);
        }
    }
}
uintptr_t g_ret = 0;

struct Slot {
    const void* key;
    uint32_t gen;
    double box[6];
};
std::vector<Slot> g_tab(1 << 10);
uint32_t g_gen = 1;
size_t g_used = 0;
std::mutex g_mx;
int g_verify_every = 64;
bool g_off = false;
uint64_t g_calls = 0, g_hits = 0, g_verified = 0, g_diff = 0, g_last_log = 0;

void maybe_log()
{
    uint64_t now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    if (g_last_log && g_calls)
        swlog("heat boxes 5s: %.0f vehicle boxes/s asked by the heat field, %.0f/s from this tick's cache (%.0f%%), %llu re-checked, %llu"
              " different%s",
              g_calls / 5.0, g_hits / 5.0, 100.0 * g_hits / g_calls, static_cast<unsigned long long>(g_verified),
              static_cast<unsigned long long>(g_diff), g_off ? " (cache off)" : "");
    if (g_last_log && g_ghost_batches) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        static double cyc_per_ms = 0;
        if (!cyc_per_ms) {
            LARGE_INTEGER a, b;
            QueryPerformanceCounter(&a);
            uint64_t t = __rdtsc();
            Sleep(2);
            QueryPerformanceCounter(&b);
            cyc_per_ms = double(__rdtsc() - t) / (double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart));
        }
        swlog("ghost contacts 5s: %.0f ghosts per tick on the physics pool, %.3f ms per tick", double(g_ghost_calls) / g_ghost_batches,
              g_ghost_cyc / cyc_per_ms / g_ghost_batches);
        if (g_ghost_census) {
            double b = double(g_ghost_batches);
            GhostKind sum[census_kinds::kKindN] = {};
            uint64_t all = 0, crew_p = 0;
            for (auto& slot : g_gk)
                for (int k = 0; k < census_kinds::kKindN; k++)
                    sum[k].calls += slot[k].calls, sum[k].skipped += slot[k].skipped, sum[k].cyc += slot[k].cyc;
            for (int k = 0; k < census_kinds::kKindN; k++) all += sum[k].cyc;
            crew_p = sum[census_kinds::kCrewP].cyc;
            char buf[1024];
            int len = 0;
            for (int k = 0; k < census_kinds::kKindN && len < 900; k++)
                if (sum[k].calls || sum[k].skipped)
                    len += snprintf(buf + len, sizeof buf - len, "%s%s %.0f (%.0f skipped) %.3f thread-ms", len ? "; " : "",
                                    census_kinds::kind_name(k), sum[k].calls / b, sum[k].skipped / b, sum[k].cyc / cyc_per_ms / b);
            swlog("ghost census 5s: per tick by owner: %s; pinned crew (crew P) %.3f thread-ms of %.3f", len ? buf : "none",
                  crew_p / cyc_per_ms / b, all / cyc_per_ms / b);
            memset(g_gk, 0, sizeof g_gk);
        }
    }
    g_ghost_batches = g_ghost_calls = g_ghost_cyc = 0;
    g_last_log = now;
    g_calls = g_hits = g_verified = 0;
}

Slot* find(const void* key)
{
    size_t mask = g_tab.size() - 1;
    size_t h = ((reinterpret_cast<uintptr_t>(key) >> 4) * 0x9E3779B97F4A7C15ull) >> 22;
    for (size_t i = 0; i <= mask; i++) {
        Slot& s = g_tab[(h + i) & mask];
        if (s.gen != g_gen || s.key == key) return &s;
    }
    return nullptr;
}

void __fastcall box_detour(void* ring, double* out)
{
    if (g_off || reinterpret_cast<uintptr_t>(_ReturnAddress()) != g_ret) return o_box(ring, out);
    std::lock_guard<std::mutex> lk(g_mx);
    g_calls++;
    if (g_used * 2 >= g_tab.size()) { // grow: keep the load under half
        std::vector<Slot> old;
        old.swap(g_tab);
        g_tab.assign(old.size() * 2, Slot{});
        g_used = 0;
        for (const Slot& s : old)
            if (s.gen == g_gen) {
                *find(s.key) = s;
                g_used++;
            }
    }
    Slot* s = find(ring);
    if (s && s->gen == g_gen && s->key == ring) {
        g_hits++;
        if (g_verify_every > 0 && g_hits % g_verify_every == 0) {
            double fresh[6];
            memcpy(fresh, out, sizeof fresh); // the caller pre-zeroes its buffer
            o_box(ring, fresh);
            g_verified++;
            if (memcmp(fresh, s->box, sizeof fresh) != 0 && ++g_diff >= 100 && !g_off) {
                g_off = true;
                swlog("heat boxes: 100 cached boxes differed from a fresh one; cache off");
            }
            memcpy(out, fresh, sizeof fresh);
        } else {
            memcpy(out, s->box, sizeof s->box);
        }
    } else {
        o_box(ring, out);
        if (s) {
            s->key = ring;
            s->gen = g_gen;
            memcpy(s->box, out, sizeof s->box);
            g_used++;
        }
    }
    maybe_log();
}

void __fastcall zone12_detour(void* scene, void* a2, void* a3, void* a4)
{
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (++g_gen == 0) {
            for (auto& s : g_tab) s.gen = 0;
            g_gen = 1;
        }
        g_used = 0;
    }
    if (!g_par_ghosts) return o_zone12(scene, a2, a3, a4);
    g_ghost_census = lab_census();
    g_ghosts.clear();
    g_deferring = true;
    o_zone12(scene, a2, a3, a4);
    g_deferring = false;
    uint64_t t0 = __rdtsc();
    g_ghost_next.store(0, std::memory_order_relaxed);
    phys_pool_run(g_ghosts.size() >= 32 ? phys_pool_threads() - 1 : 0, &ghost_job, nullptr);
    g_ghost_cyc += __rdtsc() - t0;
    g_ghost_batches++;
    g_ghost_calls += g_ghosts.size();
}

// Dedicated server: zone 0x12 calls the ghost contacts function exactly once (its last loop).
bool server_zone12_calls(uintptr_t zone12, uintptr_t ghost)
{
    DWORD64 image = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(zone12, &image, nullptr);
    if (!rf || image + rf->BeginAddress != zone12) return false;
    int calls = 0;
    for (const uint8_t* q = reinterpret_cast<const uint8_t*>(zone12); q + 5 <= reinterpret_cast<const uint8_t*>(image + rf->EndAddress); q++) {
        if (*q != 0xE8) continue;
        int32_t rel;
        memcpy(&rel, q + 1, 4);
        if (reinterpret_cast<uintptr_t>(q + 5) + rel == ghost) calls++;
    }
    return calls == 1;
}

uintptr_t zone12_from_ghost(uintptr_t ghost)
{
    uintptr_t b = 0, e = 0, site = 0;
    if (!bullet_rtti::text_range(&b, &e)) return 0;
    int calls = 0;
    __try {
        for (uintptr_t p = b; p + 5 <= e; p++)
            if (*reinterpret_cast<const uint8_t*>(p) == 0xE8 && bullet_rtti::rel32_target(p) == ghost) site = p, calls++;
        if (calls != 1) return 0;
        const uintptr_t f = bullet_rtti::function_of(site);
        static constexpr uint8_t kSceneSync[4] = {0x48, 0x8D, 0x51, 0x48};
        if (!f || f == site || memcmp(reinterpret_cast<const void*>(f + 10), kSceneSync, sizeof kSceneSync)) return 0;
        return f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool install()
{
    const wchar_t* ini = settings_ini();
    bool puppet_ghosts = GetPrivateProfileIntW(L"puppets", L"cull", 1, ini) && GetPrivateProfileIntW(L"puppets", L"cull_ghosts", 1, ini);
    // pinned crew's hitboxes are skipped in the same hook (crew_pin.cpp)
    if (!dedicated_server() && GetPrivateProfileIntW(L"client", L"pin_crew", 0, ini)) puppet_ghosts = true;
    uintptr_t zone12 = 0, ghost = 0;
    if (dedicated_server()) {
        zone12 = game_live_server_native(0x6afb8253, 0x1400f44d0);
        ghost = game_live_server_native(0x6afb8253, 0x1400ef780);
        if (!zone12 || !ghost) return false; // logged and counted: not ported to this server build
        if (!server_zone12_calls(zone12, ghost)) {
            game_code_missing("zone 0x12's ghost contact loop on the server (not the expected code)");
            return false;
        }
    } else {
        ghost = game_live(kGhostContacts);
        if (!ghost) return false;
        zone12 = game_live_if_mapped(kZone12);
        if (!zone12 && !(zone12 = zone12_from_ghost(ghost))) {
            game_code_missing("zone 0x12's entry (the one function calling the ghost contacts)");
            return false;
        }
    }
    if (!GetPrivateProfileIntW(L"heat", L"cache_boxes", 1, ini)) {
        swlog("heat boxes: off in settings.ini");
        // The ghost hook alone, for the puppet cull (ghosts run in the game's own order, not deferred).
        return !puppet_ghosts || hook_address(ghost, reinterpret_cast<void*>(&ghost_detour), reinterpret_cast<void**>(&o_ghost));
    }
    g_verify_every = static_cast<int>(GetPrivateProfileIntW(L"heat", L"verify_every", 64, ini));
    g_par_ghosts = mt_area(L"physics") && GetPrivateProfileIntW(L"heat", L"parallel_ghosts", 1, ini) != 0;
    g_ret = reinterpret_cast<uintptr_t>(game_ptr(kHeatFieldRet));
    if (!g_ret) return false;
    if (!hook_game(kBox, reinterpret_cast<void*>(&box_detour), reinterpret_cast<void**>(&o_box)) ||
        !hook_address(zone12, reinterpret_cast<void*>(&zone12_detour), reinterpret_cast<void**>(&o_zone12)) ||
        ((g_par_ghosts || puppet_ghosts) && !hook_address(ghost, reinterpret_cast<void*>(&ghost_detour), reinterpret_cast<void**>(&o_ghost))))
        return false;
    if (g_par_ghosts) phys_pool_threads();
    swlog("heat boxes: vehicle bounding boxes for temperature queries cached per tick, re-checked every %d hits (\"heat boxes 5s\" lines)",
          g_verify_every);
    return true;
}

HookRegistrar reg{{"heat_boxes", /*needs_known_build=*/true, &install}};

} // namespace

// seat_pin.cpp: zone 0x12's entry on a game client (it copies Bullet's transforms into the scene objects first thing):
// the mapped original address, else found from its one call to the ghost contacts (1.15.28 on); 0 when neither.
uintptr_t zone12_client_entry()
{
    if (const uintptr_t z = game_live_if_mapped(kZone12)) return z;
    const uintptr_t ghost = game_live(kGhostContacts);
    return ghost ? zone12_from_ghost(ghost) : 0;
}
