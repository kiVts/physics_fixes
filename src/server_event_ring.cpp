
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

struct FrameShape {
    uint32_t world = 0; // game state: the world state pointer
    uint32_t state = 0; // game state: the current state pointer
    uint32_t flag = 0;  // game state: byte, update thread running the world
    uint32_t ring = 0;  // game state: the simulate ring the frame frees
    size_t site = 0;    // offset in the frame function of its `lea rcx, [rbx + ring]`
    uintptr_t free_fn = 0;
};

uint32_t rd32(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
uintptr_t call_target(const uint8_t* f, uintptr_t va, size_t i) // E8 rel32 at f[i]
{
    return va + i + 5 + uintptr_t(intptr_t(int32_t(rd32(f + i + 1))));
}

// The frame function's inline-update guard:
//   mov rax, [rbx + world]; cmp [rbx + state], rax; jne; cmp byte [rbx + flag], r13b | 0; jne; ... call update
// and its pair of ring frees: lea rcx, [rbx + a]; call free; lea rcx, [rbx + ring]; call free. Each exactly once.
bool scan_frame(const uint8_t* f, size_t n, uintptr_t va, uintptr_t update, FrameShape& out)
{
    FrameShape s;
    int guards = 0, pairs = 0;
    for (size_t i = 0; i + 26 <= n; i++) {
        if (f[i] == 0x48 && f[i + 1] == 0x8B && f[i + 2] == 0x83 && f[i + 7] == 0x48 && f[i + 8] == 0x39 &&
            f[i + 9] == 0x83 && f[i + 14] == 0x75) {
            size_t j = i + 16, after = 0;
            uint32_t flag = 0;
            if (f[j] == 0x44 && f[j + 1] == 0x38 && f[j + 2] == 0xAB && f[j + 7] == 0x75) // cmp [rbx + d], r13b
                flag = rd32(f + j + 3), after = j + 9;
            else if (f[j] == 0x80 && f[j + 1] == 0xBB && f[j + 6] == 0x00 && f[j + 7] == 0x75) // cmp byte [rbx + d], 0
                flag = rd32(f + j + 2), after = j + 9;
            if (!after) continue;
            bool calls = false;
            for (size_t k = after; k + 5 <= n && k < after + 0x40; k++)
                if (f[k] == 0xE8 && call_target(f, va, k) == update) calls = true;
            if (!calls) continue;
            s.world = rd32(f + i + 3);
            s.state = rd32(f + i + 10);
            s.flag = flag;
            guards++;
        }
        if (f[i] == 0x48 && f[i + 1] == 0x8D && f[i + 2] == 0x8B && f[i + 7] == 0xE8 && f[i + 12] == 0x48 &&
            f[i + 13] == 0x8D && f[i + 14] == 0x8B && f[i + 19] == 0xE8) {
            const uintptr_t a = call_target(f, va, i + 7), b = call_target(f, va, i + 19);
            if (a != b || rd32(f + i + 3) == rd32(f + i + 15)) continue;
            s.ring = rd32(f + i + 15);
            s.site = i + 12;
            s.free_fn = a;
            pairs++;
        }
    }
    if (guards != 1 || pairs != 1) return false;
    if (s.flag < 0x10 || s.flag > 0x10000 || s.state < 0x10 || s.state > 0x10000 || s.world < 0x1000 ||
        s.world > 0x200000 || s.ring < 0x1000 || s.ring > 0x200000)
        return false;
    out = s;
    return true;
}

bool has(const uint8_t* f, size_t n, std::initializer_list<uint8_t> bytes)
{
    const size_t m = bytes.size();
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(f + i, bytes.begin(), m) == 0) return true;
    return false;
}

bool free_shape_ok(const uint8_t* f, size_t n)
{
    return has(f, n, {0x39, 0x71, 0x10}) && has(f, n, {0x8B, 0x43, 0x0C}) && has(f, n, {0xF7, 0x73, 0x08}) &&
           has(f, n, {0x48, 0x8B, 0x0B, 0xE8});
}

// lea r64, [r64 + disp32] with that displacement (no SIB).
bool has_lea_disp(const uint8_t* f, size_t n, uint32_t disp)
{
    for (size_t i = 0; i + 7 <= n; i++)
        if ((f[i] & 0xF0) == 0x40 && (f[i] & 0x08) && f[i + 1] == 0x8D && (f[i + 2] & 0xC0) == 0x80 &&
            (f[i + 2] & 7) != 4 && rd32(f + i + 3) == disp)
            return true;
    return false;
}

using Update_t = uint64_t(__fastcall*)(uint8_t*, void*, void*, void*);
using Free_t = void(__fastcall*)(uint8_t*);
Update_t g_orig = nullptr;
Free_t g_free = nullptr;
FrameShape g_shape;
std::atomic<bool> g_active{false};
std::atomic<uint64_t> g_skipped{0}, g_freed{0}, g_events{0}, g_max{0};
std::atomic<int> g_logged{0};
alignas(16) uint8_t g_empty[0x20] = {}; // what the main thread's free gets while the update thread owns the ring

bool update_thread_runs_world(const uint8_t* gs)
{
    return gs[g_shape.flag] != 0 &&
           *reinterpret_cast<void* const*>(gs + g_shape.state) == *reinterpret_cast<void* const*>(gs + g_shape.world);
}

void frame_handler(swml4::patch::Registers& r) // main thread, after `lea rcx, [rbx + ring]`
{
    auto* gs = reinterpret_cast<const uint8_t*>(r.rbx);
    if (!g_active.load(std::memory_order_acquire) || !gs || !update_thread_runs_world(gs)) return;
    memset(g_empty, 0, sizeof g_empty);
    r.rcx = reinterpret_cast<uint64_t>(g_empty);
    if (g_skipped.fetch_add(1, std::memory_order_relaxed) == 0)
        swlog("server event ring: update thread running the world, its event ring is freed there from now on");
}

uint64_t __fastcall update_detour(uint8_t* gs, void* a2, void* a3, void* a4)
{
    const uint64_t ret = g_orig(gs, a2, a3, a4);
    if (g_active.load(std::memory_order_acquire) && gs && update_thread_runs_world(gs)) {
        uint8_t* ring = gs + g_shape.ring;
        const uint32_t count = *reinterpret_cast<const uint32_t*>(ring + 0x10);
        g_free(ring);
        g_events.fetch_add(count, std::memory_order_relaxed);
        uint64_t m = g_max.load(std::memory_order_relaxed);
        while (count > m && !g_max.compare_exchange_weak(m, count, std::memory_order_relaxed)) {}
        const uint64_t n = g_freed.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || n % 36000 == 0) // first one, then about every 10 minutes at 60 ticks/s
            swlog("server event ring: %llu update(s) freed the ring on the update thread, %llu events (at most %llu at "
                  "once); main-thread frees skipped %llu", static_cast<unsigned long long>(n),
                  static_cast<unsigned long long>(g_events.load()), static_cast<unsigned long long>(g_max.load()),
                  static_cast<unsigned long long>(g_skipped.load()));
    }
    return ret;
}

bool function_span(uintptr_t f, size_t& n) // the unwind entry starting at f
{
    DWORD64 image = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(DWORD64(f), &image, nullptr);
    if (!rf || image + rf->BeginAddress != f || rf->EndAddress <= rf->BeginAddress) return false;
    n = rf->EndAddress - rf->BeginAddress;
    return true;
}

// A function the update calls directly addresses the same ring (the update -> simulate path).
bool update_feeds_ring(uintptr_t update, uint32_t ring)
{
    size_t n = 0;
    if (!function_span(update, n)) return false;
    const auto* f = reinterpret_cast<const uint8_t*>(update);
    for (size_t i = 0; i + 5 <= n; i++) {
        if (f[i] != 0xE8) continue;
        const uintptr_t t = call_target(f, update, i);
        size_t m = 0;
        if (function_span(t, m) && has_lea_disp(reinterpret_cast<const uint8_t*>(t), m, ring)) return true;
    }
    return false;
}

bool install()
{
    if (!GetPrivateProfileIntW(L"fixes", L"server_event_ring", 1, settings_ini())) {
        swlog("server event ring: off in settings.ini");
        return true;
    }
    const uintptr_t frame = game_live_server_native(0x6afb8253, 0x140693380);
    const uintptr_t update = game_live_server_native(0x6afb8253, 0x140692e80);
    if (!frame || !update) {
        game_code_missing("the game state's frame and update functions (server event ring)");
        return false;
    }
    FrameShape s;
    bool ok = false;
    __try {
        size_t n = 0, fn = 0;
        ok = function_span(frame, n) && scan_frame(reinterpret_cast<const uint8_t*>(frame), n, frame, update, s) &&
             function_span(s.free_fn, fn) && free_shape_ok(reinterpret_cast<const uint8_t*>(s.free_fn), fn) &&
             update_feeds_ring(update, s.ring);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (!ok) {
        game_code_missing("the event ring free in the game state's frame function (server event ring)");
        return false;
    }
    g_shape = s;
    g_free = reinterpret_cast<Free_t>(s.free_fn);
    if (!hook_address(update, reinterpret_cast<void*>(&update_detour), reinterpret_cast<void**>(&g_orig))) return false;
    uint8_t expected[7] = {0x48, 0x8D, 0x8B};
    memcpy(expected + 3, &s.ring, 4);
    if (!swml4::patch::mid_hook(reinterpret_cast<uint8_t*>(frame + s.site), expected, sizeof expected, &frame_handler)) {
        swlog("server event ring: the frame function's ring free couldn't be patched; left as it was");
        return false; // the update detour stays a pass-through (g_active is false)
    }
    g_active.store(true, std::memory_order_release);
    swlog("server event ring: ring at game state +0x%x freed on the update thread while it runs the world (flag +0x%x, "
          "state +0x%x / world +0x%x)", s.ring, s.flag, s.state, s.world);
    return true;
}

HookRegistrar reg{{"server event ring", /*needs_known_build=*/true, &install, HookSide::server}};

} // namespace
