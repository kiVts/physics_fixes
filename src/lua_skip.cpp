#include "lua_skip_core.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

using Tick_t = void(__fastcall*)(uintptr_t comp, uintptr_t arg);
using Copy_t = void(__fastcall*)(uintptr_t dst, uintptr_t src);

lua_skip::Layout g_l;
Tick_t g_orig = nullptr;
Copy_t g_copy = nullptr;
std::atomic<int> g_mode{0};
uint64_t g_period_ms = 60000;
std::atomic<uint64_t> g_skipped{0}, g_ran{0}, g_observed{0}, g_absent{0}, g_present{0}, g_unchecked{0}, g_checks{0},
    g_would{0}, g_would_cyc{0}, g_ran_cyc{0};
uint64_t g_cyc_per_ms = 0;
// per-thread counts (the call runs ~2,000 times a tick on several threads: no shared atomics per call), flushed every
// 256 calls
struct Local {
    uint64_t skipped = 0, ran = 0, ran_cyc = 0, would = 0, would_cyc = 0;
    uint32_t calls = 0, checks = 0;
    void flush()
    {
        g_skipped.fetch_add(skipped, std::memory_order_relaxed), g_ran.fetch_add(ran, std::memory_order_relaxed);
        g_ran_cyc.fetch_add(ran_cyc, std::memory_order_relaxed), g_would.fetch_add(would, std::memory_order_relaxed);
        g_would_cyc.fetch_add(would_cyc, std::memory_order_relaxed);
        skipped = ran = ran_cyc = would = would_cyc = 0;
    }
    void tick()
    {
        if ((++calls & 255) == 0) flush();
    }
};
thread_local Local tl;

bool safe_read(uint64_t a, void* out, size_t n)
{
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
auto rd = [](uint64_t a, void* out, size_t n) { return safe_read(a, out, n); };

bool phase_on()
{
    const int m = g_mode.load(std::memory_order_relaxed);
    return m == 1 || (m == 2 && (GetTickCount64() / g_period_ms) % 2 == 0);
}

// After the block's own call: is onTick in its globals? Remembered in the table's flags byte. The base library's
// "tostring" must be found first (else the layout isn't what this expects: nothing is remembered).
void observe(uintptr_t t)
{
    if (lua_skip::has_key(t, "tostring", rd) != 1) {
        g_unchecked.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const int k = lua_skip::has_key(t, "onTick", rd);
    if (k < 0) return;
    uint8_t* flags = reinterpret_cast<uint8_t*>(t + 0xa);
    *flags = lua_skip::remember(*flags, k == 1);
    g_observed.fetch_add(1, std::memory_order_relaxed);
    (k == 1 ? g_present : g_absent).fetch_add(1, std::memory_order_relaxed);
}

void __fastcall fast(uintptr_t comp, uintptr_t arg)
{
    const int mode = g_mode.load(std::memory_order_relaxed);
    const uintptr_t script = comp + g_l.script;
    uint64_t L = 0;
    uintptr_t t = 0;
    if (mode > 0 && safe_read(script + 8, &L, 8) && L) t = lua_skip::globals(uintptr_t(L), rd);
    bool skip = false;
    if (t) {
        uint8_t flags = 0;
        uint64_t meta = 0;
        uint32_t pending = 1, flight = 1, error = 1;
        if (safe_read(t + 0xa, &flags, 1) && safe_read(t + 0x28, &meta, 8) &&
            safe_read(script + g_l.http_pending, &pending, 4) && safe_read(script + g_l.http_flight, &flight, 4) &&
            safe_read(script + g_l.error, &error, 4))
            skip = lua_skip::may_skip(flags, pending, flight, error, uintptr_t(meta));
        if (skip && mode != 3 && phase_on()) {
            if ((++tl.checks & 63) == 0) {
                g_checks.fetch_add(1, std::memory_order_relaxed);
                if (lua_skip::has_key(t, "onTick", rd) != 0) { // the cache was wrong: never trust it again
                    g_mode.store(0, std::memory_order_relaxed);
                    swlog("Lua skip: self-check found onTick in a script remembered without it; off for the session");
                    g_orig(comp, arg);
                    return;
                }
            }
            lua_skip::head_only(comp, g_l, [](uintptr_t d, uintptr_t src) { g_copy(d, src); });
            tl.skipped++;
            tl.tick();
            return;
        }
    }
    const uint64_t c0 = __rdtsc();
    g_orig(comp, arg);
    const uint64_t dc = __rdtsc() - c0;
    tl.ran++, tl.ran_cyc += dc;
    if (skip) tl.would++, tl.would_cyc += dc; // observe only (mode 3) or phase off: what the skip would have saved
    tl.tick();
    if (!t) return;
    // the call may have replaced the script's VM (a reload): look the globals up again before writing to them
    L = 0;
    t = safe_read(script + 8, &L, 8) && L ? lua_skip::globals(uintptr_t(L), rd) : 0;
    uint8_t flags = 0;
    if (t && safe_read(t + 0xa, &flags, 1) && lua_skip::cached(flags) == lua_skip::Seen::unknown) observe(t);
}

bool copy_code(uintptr_t at, uint8_t* out, size_t n) { return safe_read(at, out, n); }

bool install()
{
    const wchar_t* ini = settings_ini();
    const int mode = std::min(3, int(GetPrivateProfileIntW(L"vehicle_logic", L"lua_skip_absent_tick", 1, ini)));
    g_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"vehicle_logic", L"lua_skip_period_s", 60, ini));
    if (!mode) return true;
    const uintptr_t vt = native_find_vtable("c_microprocessor_component_lua_script");
    if (!vt) {
        swlog("Lua skip: the Lua block's class isn't found; off");
        return true;
    }
    uintptr_t* const slot = reinterpret_cast<uintptr_t*>(vt) + 10;
    const uintptr_t fn = *slot;
    static uint8_t head[lua_skip::kTailJmp + 5], tail[lua_skip::kTailSize];
    lua_skip::Layout l;
    if (!copy_code(fn, head, sizeof head) || !lua_skip::match_head(head, sizeof head, fn, l) ||
        !copy_code(uintptr_t(l.tail), tail, sizeof tail) || !lua_skip::match_tail(tail, sizeof tail, l)) {
        swlog("Lua skip: the Lua block's tick isn't the audited code shape (slot 10 -> %p); off", reinterpret_cast<void*>(fn));
        return true;
    }
    g_l = l;
    g_orig = reinterpret_cast<Tick_t>(fn);
    g_copy = reinterpret_cast<Copy_t>(l.copy_fn);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) {
        swlog("Lua skip: the vftable isn't writable; off");
        return true;
    }
    *slot = reinterpret_cast<uintptr_t>(&fast);
    VirtualProtect(slot, sizeof *slot, old, &old);
    g_mode.store(mode, std::memory_order_relaxed);
    {
        // rdtsc ticks per ms, roughly (for the log only)
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        const uint64_t c0 = __rdtsc();
        do QueryPerformanceCounter(&b); while (double(b.QuadPart - a.QuadPart) / double(f.QuadPart) < 0.01);
        g_cyc_per_ms = (__rdtsc() - c0) * 100 / 1000;
    }
    const bool loop = swml()->on_loop(swml_self(), [](void*) {
            static uint64_t last = 0;
            const uint64_t now = GetTickCount64();
            if (!last) last = now;
            if (now - last < 5000) return;
            last = now;
            const int m = g_mode.load();
            const uint64_t ran = g_ran.exchange(0), would = g_would.exchange(0);
            const double ms = g_cyc_per_ms ? double(g_cyc_per_ms) : 1.0;
            swlog("lua skip 5s: %s, phase %s, %llu calls skipped, %llu ran (%.3f ms/s), %llu of them could skip (%.3f ms/s); "
                  "observed %llu (%llu without onTick, %llu with), %llu tables failed the layout check, %llu self-checks",
                  m == 3 ? "observe" : m == 2 ? "A/B" : m == 1 ? "on" : "OFF", m == 3 ? "off" : phase_on() ? "ON" : "off",
                  (unsigned long long)g_skipped.exchange(0), (unsigned long long)ran, g_ran_cyc.exchange(0) / ms / 5.0,
                  (unsigned long long)would, g_would_cyc.exchange(0) / ms / 5.0, (unsigned long long)g_observed.exchange(0),
                  (unsigned long long)g_absent.exchange(0), (unsigned long long)g_present.exchange(0),
                  (unsigned long long)g_unchecked.exchange(0), (unsigned long long)g_checks.exchange(0));
        }, nullptr, nullptr, nullptr);
    swlog("Lua skip: %s (Lua blocks whose script has no onTick and no HTTP request only copy their video data; video +0x%x, "
          "script +0x%x, error +0x%x, HTTP +0x%x / +0x%x)%s",
          mode == 3 ? "observe only" : mode == 2 ? "A/B" : "on", l.video, l.script, l.error, l.http_pending, l.http_flight,
          loop ? "" : "; no game loop events: no log lines");
    return true;
}

HookRegistrar reg{{"lua skip", /*needs_known_build=*/false, &install}};

} // namespace

uintptr_t lua_skip_original(uintptr_t slot) { return slot == reinterpret_cast<uintptr_t>(&fast) ? reinterpret_cast<uintptr_t>(g_orig) : 0; }
