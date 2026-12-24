#include "far_body_core.h"
#include "game.h"
#include "gate_closures.h"
#include "log.h"
#include "native_finally.h"
#include "resolve.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

uintptr_t overlay_cells_pass_stub(); // overlay_cells.cpp: its detour on the per-body pass, 0 without one

namespace {

using far_body::Fn;

template <typename T> T rd(uintptr_t a)
{
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof v);
    return v;
}

int g_mode = 0;
uint64_t g_period_ms = 60000;
bool g_ready = false, g_tick_on = false, g_phase_on = true;
std::atomic<bool> g_dead{false};
far_body::Walk g_walk;
uintptr_t g_base_set_state = 0;
uint32_t g_bodies = 0;                // the vehicle's body ring (read from the body pass's code)
const far_body::Row* g_row = nullptr; // the audited row the code holds for
bool g_row_own = false;               // ... of the running build (else its closure was checked)
bool g_live_checked = false;          // the code checked again at the first tick that acts
uintptr_t g_body_pass = 0;
uintptr_t g_damage_cb = 0;            // the damage callback the per-body pass may call during the narrowed call
far_body::Cache g_cache;
uint64_t g_pass = 0;
ULONGLONG g_last_log = 0;
double g_cyc_per_us = 0;

using far_body::Cls;
std::mutex g_cls_mu;
std::unordered_map<uintptr_t, Cls> g_cls;

// The far_body closure of an audited build (gate_closures.h) lists a function starting at rva.
bool in_closure(uint32_t build, uint32_t rva)
{
    for (const gate_closure::Closure& c : gate_closure::kClosures) {
        if (c.build != build || std::strcmp(c.table, "far_body") != 0) continue;
        for (size_t i = 0; i < c.count; i++)
            if (c.fns[i].rva == rva) return true;
    }
    return false;
}

bool audited_target(uintptr_t fn)
{
    if (g_row_own) return true;
    const uintptr_t base = game_base();
    return g_row && fn > base && fn - base < 0x80000000ull && in_closure(g_row->build, uint32_t(fn - base));
}

bool function_extent(uintptr_t fn, uintptr_t& end);

// The running game's image, as far_body::decode / classify read it (callers guard faults).
struct LiveImage {
    const uint8_t* code(uintptr_t va, size_t) const { return va ? reinterpret_cast<const uint8_t*>(va) : nullptr; }
    size_t extent(uintptr_t va) const
    {
        uintptr_t e = 0;
        return function_extent(va, e) && e > va ? e - va : 0;
    }
    uintptr_t vtable(const char* name) const { return native_find_vtable(name); }
    uintptr_t q(uintptr_t va) const { return rd<uintptr_t>(va); }
    bool audited(uintptr_t fn) const { return audited_target(fn); }
};

Cls cls_of(uintptr_t vt)
{
    {
        std::lock_guard<std::mutex> lk(g_cls_mu);
        auto it = g_cls.find(vt);
        if (it != g_cls.end()) return it->second;
    }
    LiveImage img;
    const Cls c = far_body::classify(img, vt, g_walk.slot, g_base_set_state);
    std::lock_guard<std::mutex> lk(g_cls_mu);
    g_cls[vt] = c;
    return c;
}

bool keep_part(uintptr_t p)
{
    const Cls c = cls_of(rd<uintptr_t>(p));
    return far_body::keep(c.own, c.fn, c.fn == Fn::kCountdown ? rd<uint32_t>(p + c.count) : 0);
}

// A left-out part does nothing in the walk now: no flag, and its call returns at once.
bool idle_part(uintptr_t p)
{
    const Cls c = cls_of(rd<uintptr_t>(p));
    if (c.own || c.fn == Fn::kUnknown || rd<uint8_t>(p + g_walk.flag)) return false;
    return c.fn == Fn::kNoop || rd<uint32_t>(p + c.count) == 0;
}

// The running game's .pdata, as far_body::function_extent reads it (callers guard faults).
struct LivePdata {
    uintptr_t base = game_base();
    bool unit(uint32_t rva, uint32_t& begin, uint32_t& end, uint32_t& unwind) const
    {
        DWORD64 b = 0;
        const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(base + rva, &b, nullptr);
        if (!rf || b != base) return false;
        begin = rf->BeginAddress, end = rf->EndAddress, unwind = rf->UnwindData;
        return true;
    }
    const uint8_t* at(uint32_t rva, size_t) const { return reinterpret_cast<const uint8_t*>(base + rva); }
};

// A game function's whole extent (far_body::function_extent).
bool function_extent(uintptr_t fn, uintptr_t& end)
{
    LivePdata pd;
    if (fn <= pd.base || fn - pd.base >= 0x80000000ull) return false;
    const uint32_t n = far_body::function_extent(pd, uint32_t(fn - pd.base));
    end = fn + n;
    return n != 0;
}

uintptr_t jump_chain_end(uintptr_t fn)
{
    uintptr_t p = fn;
    for (int k = 0; k < 8; k++) {
        const uint8_t* c = reinterpret_cast<const uint8_t*>(p);
        if (c[0] == 0xe9) p = p + 5 + static_cast<intptr_t>(static_cast<int32_t>(rd<uint32_t>(p + 1)));
        else if (c[0] == 0xff && c[1] == 0x25 && rd<uint32_t>(p + 2) < 0x40)
            p = rd<uintptr_t>(p + 6 + rd<uint32_t>(p + 2));
        else break;
    }
    return p;
}

// The audited row the zone 0x33 code holds for now (far_body_core.h), or nullptr. Reads the live image: callers guard.
const far_body::Row* code_row(uintptr_t body_pass)
{
    const uintptr_t base = game_base();
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const size_t size = nt->OptionalHeader.SizeOfImage;
    if (!base || body_pass < base || body_pass - base >= size) return nullptr;
    const auto* image = reinterpret_cast<const uint8_t*>(base);
    return far_body::row_for(
        far_body::kRows, std::size(far_body::kRows), image, size, body_pass - base, game_build(),
        [&](uint32_t build) { return gate_closure::first_changed("far_body", build, image, size) == 0; },
        [&](uint32_t rva) {
            const uintptr_t stub = overlay_cells_pass_stub();
            return stub && jump_chain_end(base + rva) == stub;
        });
}

// The two functions' bytes as they were when the row held at install, for the first-tick check's report (which one
// changed, where, to what: whose detour).
uint8_t g_snap_body[0x800], g_snap_per[0x800];
void snap_rows()
{
    if (!g_row) return;
    const uintptr_t base = game_base();
    __try {
        memcpy(g_snap_body, reinterpret_cast<const void*>(base + g_row->body_pass.rva), std::min<size_t>(g_row->body_pass.size, sizeof g_snap_body));
        memcpy(g_snap_per, reinterpret_cast<const void*>(base + g_row->per_body.rva), std::min<size_t>(g_row->per_body.size, sizeof g_snap_per));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
void report_change()
{
    if (!g_row) return;
    const uintptr_t base = game_base();
    struct F {
        const char* name;
        uint32_t rva, size;
        const uint8_t* snap;
    } fs[] = {{"body pass", g_row->body_pass.rva, g_row->body_pass.size, g_snap_body}, {"per-body pass", g_row->per_body.rva, g_row->per_body.size, g_snap_per}};
    for (const F& f : fs) {
        const auto* live = reinterpret_cast<const uint8_t*>(base + f.rva);
        const size_t n = std::min<size_t>(f.size, sizeof g_snap_body);
        size_t at = n;
        __try {
            for (size_t i = 0; i < n; i++)
                if (live[i] != f.snap[i]) {
                    at = i;
                    break;
                }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            at = n;
        }
        if (at == n) continue;
        char hex[3 * 16 + 1] = {};
        for (size_t i = 0; i < 16 && at + i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", live[at + i]);
        HMODULE m = nullptr;
        uintptr_t target = 0;
        if (live[at] == 0xE9) target = reinterpret_cast<uintptr_t>(live + at + 5) + *reinterpret_cast<const int32_t*>(live + at + 1);
        else if (live[at] == 0xFF && live[at + 1] == 0x25) target = *reinterpret_cast<const uintptr_t*>(live + at + 6 + *reinterpret_cast<const int32_t*>(live + at + 2));
        wchar_t mod[MAX_PATH] = L"?";
        if (target && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                         reinterpret_cast<LPCWSTR>(target), &m) && m)
            GetModuleFileNameW(m, mod, MAX_PATH);
        uintptr_t end = 0;
        __try {
            end = jump_chain_end(base + f.rva);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            end = 0;
        }
        uint8_t eb[16] = {};
        __try {
            if (end) memcpy(eb, reinterpret_cast<const void*>(end), sizeof eb);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        swlog("far body parts: the %s changed at +0x%zx after install: %s(jump target %llx in %ls; chain end %llx: %02x %02x %02x %02x"
              " %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x; overlay_cells stub %llx)", f.name, at, hex,
              static_cast<unsigned long long>(target), mod, static_cast<unsigned long long>(end), eb[0], eb[1], eb[2], eb[3], eb[4],
              eb[5], eb[6], eb[7], eb[8], eb[9], eb[10], eb[11], eb[12], eb[13], static_cast<unsigned long long>(overlay_cells_pass_stub()));
    }
}

const char* decode(uintptr_t body_pass)
{
    g_row = code_row(body_pass);
    snap_rows();
    if (!g_row) return "no audited row holds for this build's zone 0x33 body pass and per-body pass (far_body_core.h kRows; another build's row also needs its closure, gate_closures.h)";
    g_row_own = g_row->build == game_build();
    LiveImage img;
    far_body::Decoded d;
    if (const char* why = far_body::decode(img, body_pass, d)) return why;
    const uintptr_t base = game_base();
    if (body_pass - base != g_row->body_pass.rva || d.body_pass_size != g_row->body_pass.size || d.per_body - base != g_row->per_body.rva ||
        d.per_body_size != g_row->per_body.size)
        return "the body pass / per-body pass found aren't the audited row's";
    g_walk = d.walk, g_bodies = d.bodies, g_base_set_state = d.base_set_state, g_damage_cb = d.damage;
    return nullptr;
}

void log_window();

struct Totals {
    std::atomic<uint64_t> vehicles{0}, bodies{0}, narrowed{0}, rebuilds{0}, parts{0}, kept{0};
    std::atomic<uint64_t> cyc[2]{}, calls[2]{}; // fed vehicles' zone 0x33 body pass: [0] whole, [1] narrowed
    std::atomic<uint64_t> checks{0}, busy_before{0}, busy_after{0};
    uint64_t ticks = 0;     // ticks this cut acted on (zone 0x33 taken over for it)
    uint64_t fed_ticks = 0; // ticks with fed vehicles, any phase
    uint64_t tick_cyc = 0;  // those ticks' whole cost: upkeep + Physics Fixes' zone 0x33 loop (far_body_tick_done)
} g_t;
uint64_t g_tick_t0 = 0;

} // namespace

// After the zone 0x33 runner is in place (vehicle_mt.cpp): reads the setting and the code. false = off.
bool far_body_install(uintptr_t body_pass)
{
    g_mode = std::clamp(int(GetPrivateProfileIntW(L"client", L"far_body_parts", 0, settings_ini())), 0, 3);
    g_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"far_body_parts_period_s", 60, settings_ini()));
    if (!g_mode) return false;
    const char* why = nullptr;
    g_body_pass = body_pass;
    __try {
        why = decode(body_pass);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        why = "reading the code faulted";
    }
    if (why) {
        swlog("far body parts: off (%s)", why);
        g_mode = 0;
        return false;
    }
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    const uint64_t c0 = __rdtsc();
    Sleep(20);
    QueryPerformanceCounter(&q1);
    g_cyc_per_us = double(__rdtsc() - c0) / (double(q1.QuadPart - q0.QuadPart) * 1e6 / double(f.QuadPart));
    g_ready = true;
    swlog("far body parts: %s; Tier P vehicles' zone 0x33 part walk skips parts that do nothing there (ring +0x%x, walk slot"
          " +0x%x, overlay flag +0x%x, vehicle bodies +0x%x; audited row %08x%s; \"far body parts 5s\" lines)",
          g_mode == 1 ? "on" : g_mode == 2 ? "A/B" : "check (nothing skipped)", g_walk.ring, g_walk.slot, g_walk.flag, g_bodies,
          g_row->build, g_row_own ? "" : " (another build's, its closure unchanged)");
    return true;
}

// Update thread, every zone 0x33 tick on a client before its units run (vehicle_mt.cpp vl_run33; fed: the tick has
// fed vehicles): does this tick narrow / check / time the fed vehicles' zone 0x33 body pass? The pass count advances on
// every tick, so a list not used in the previous tick is rebuilt before its next use.
bool far_body_tick(bool fed)
{
    const uint64_t t0 = __rdtsc();
    g_tick_on = false;
    g_pass++;
    if (!g_ready || !fed) return false;
    g_t.fed_ticks++;
    g_phase_on = g_mode != 2 || (GetTickCount64() / g_period_ms) % 2 == 0;
    log_window();
    if (!g_phase_on || (g_mode == 3 && g_pass % 16)) return false;
    static uint64_t swept = 0;
    if (g_pass - swept >= 600) { // lists unused for that long: gone (they would be rebuilt before any use anyway)
        swept = g_pass;
        g_cache.sweep(g_pass - 600);
    }
    if (g_dead.load(std::memory_order_relaxed) && g_mode != 3) return false;
    if (!g_live_checked) { // every mod's hooks are in now: the code must still be the audited row's (or carry our stub)
        g_live_checked = true;
        const far_body::Row* r = nullptr;
        __try {
            r = code_row(g_body_pass);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            r = nullptr;
        }
        if (r != g_row) {
            g_dead.store(true);
            g_mode = 0;
            g_ready = false;
            report_change();
            swlog("far body parts: off (the zone 0x33 body pass or per-body pass changed after install: another mod's detour?)");
            return false;
        }
    }
    g_tick_on = true;
    g_t.ticks++;
    g_tick_t0 = t0;
    return true;
}

// Update thread, after zone 0x33's loop on a tick far_body_tick() returned true for (taken over or not).
void far_body_tick_done()
{
    if (g_tick_on) g_t.tick_cyc += __rdtsc() - g_tick_t0;
}

namespace {

bool seh_run(void (*fn)(void*), void* ctx)
{
    __try {
        fn(ctx);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// far_body::vehicle_call's environment in the game: structured exceptions caught (guarded) or let through after the
// rings went back (finally: native_finally), the vehicle's bodies from its body ring, the game's call timed.
struct LiveEnv {
    uintptr_t veh;
    void (*fn)(void*);
    void* ctx;
    uint64_t cycles = 0;
    template <class F> bool guarded(F&& f)
    {
        return seh_run([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &f);
    }
    template <class F> void rings(F&& f)
    {
        const far_body::Ring bodies = far_body::read_ring(veh + g_bodies);
        if (!far_body::ring_ok(bodies)) return;
        const uint32_t nb = std::min<uint32_t>(bodies.count, far_body::Narrowing::kMax);
        for (uint32_t i = 0; i < nb; i++)
            if (const uintptr_t body = far_body::ring_at(bodies, i)) f(body + g_walk.ring);
    }
    bool keep(uintptr_t p) const { return keep_part(p); }
    bool idle(uintptr_t p) const { return idle_part(p); }
    void call()
    {
        const uint64_t t0 = __rdtsc();
        fn(ctx);
        cycles = __rdtsc() - t0;
    }
    template <class B, class C> void finally(B&& b, C&& c) { native_finally(b, c); }
};

// The call's argument 19 still has the audited damage callback (the per-body pass calls it during the narrowed call).
bool damage_ok(uintptr_t sink)
{
    __try {
        return rd<uintptr_t>(rd<uintptr_t>(sink) + far_body::kDamageSlot) == g_damage_cb;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void turn_off(const char* why, unsigned long long n)
{
    if (!g_dead.exchange(true)) swlog("far body parts: %s (%llu); off for the session", why, n);
}

} // namespace

void far_body_call(uintptr_t veh, uintptr_t damage_sink, void (*call)(void*), void* ctx)
{
    if (!g_tick_on) {
        call(ctx);
        return;
    }
    static std::atomic<uint64_t> seq{0};
    const uint64_t s = seq.fetch_add(1, std::memory_order_relaxed);
    far_body::Plan plan;
    plan.narrow = (g_mode == 1 || (g_mode == 2 && g_phase_on)) && !g_dead.load(std::memory_order_relaxed);
    if (plan.narrow && !damage_ok(damage_sink)) {
        turn_off("the body pass's damage callback isn't the audited one", 0);
        plan.narrow = false;
    }
    plan.check = g_mode == 3 || (plan.narrow && s % 64 == 0);
    plan.after = g_mode == 3 && plan.check;
    LiveEnv env{veh, call, ctx};
    far_body::Stats st;
    const far_body::Outcome o = far_body::vehicle_call(env, g_cache, g_pass, plan, st);
    if (o.faulted) turn_off("reading a fed vehicle's bodies faulted", 0);
    if (o.aborted) turn_off("a part left out of the walk had work", o.busy_before);
    if (o.changed) turn_off("a narrowed ring changed during the game's call (put back; its list left to the game)", unsigned(o.changed));
    g_t.cyc[o.narrowed ? 1 : 0].fetch_add(env.cycles, std::memory_order_relaxed);
    g_t.calls[o.narrowed ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
    if (plan.check) {
        g_t.checks.fetch_add(1, std::memory_order_relaxed);
        g_t.busy_before.fetch_add(o.busy_before, std::memory_order_relaxed);
        g_t.busy_after.fetch_add(o.busy_after, std::memory_order_relaxed);
    }
    g_t.vehicles.fetch_add(1, std::memory_order_relaxed);
    g_t.bodies.fetch_add(st.bodies, std::memory_order_relaxed);
    g_t.narrowed.fetch_add(st.narrowed, std::memory_order_relaxed);
    g_t.rebuilds.fetch_add(st.rebuilds, std::memory_order_relaxed);
    g_t.parts.fetch_add(st.parts, std::memory_order_relaxed);
    g_t.kept.fetch_add(st.kept, std::memory_order_relaxed);
}

namespace {

void log_window()
{
    const ULONGLONG now = GetTickCount64();
    if (!g_last_log) g_last_log = now;
    if (now - g_last_log < 5000) return;
    g_last_log = now;
    const uint64_t ticks = g_t.ticks, fed = g_t.fed_ticks, tick_cyc = g_t.tick_cyc;
    const double t = ticks ? double(ticks) : 1.0;
    const uint64_t bodies = g_t.bodies.exchange(0), parts = g_t.parts.exchange(0), kept = g_t.kept.exchange(0);
    const uint64_t c0 = g_t.cyc[0].exchange(0), c1 = g_t.cyc[1].exchange(0), n0 = g_t.calls[0].exchange(0), n1 = g_t.calls[1].exchange(0);
    const uint64_t veh = g_t.vehicles.exchange(0);
    g_t.ticks = g_t.fed_ticks = g_t.tick_cyc = 0;
    if (!fed && !g_dead.load()) return;
    if (g_mode == 2 && !g_phase_on) {
        swlog("far body parts 5s: A/B, phase off; %llu ticks with fed vehicles, the game's own zone 0x33 (nothing narrowed, no upkeep)%s",
              (unsigned long long)fed, g_dead.load() ? "; OFF for the session" : "");
        return;
    }
    swlog("far body parts 5s: %s, phase %s; %llu ticks acted on of %llu with fed vehicles, zone 0x33 with the cut %.3f ms per tick"
          " (upkeep + Physics Fixes' loop over every vehicle); %.1f fed vehicles, %.1f bodies per tick; %.0f parts per body, %.1f%% stay"
          " in the walk; %llu lists rebuilt, %llu rings narrowed; zone 0x33 body pass %.1f us per fed vehicle narrowed (%llu calls), %.1f"
          " us whole (%llu); %llu checks: %llu left-out parts with work before the call, %llu after the real pass%s",
          g_mode == 1 ? "on" : g_mode == 2 ? "A/B" : "check", g_mode == 2 ? "ON" : "-", (unsigned long long)ticks, (unsigned long long)fed,
          ticks ? tick_cyc / g_cyc_per_us / 1000.0 / ticks : 0.0, veh / t, bodies / t,
          bodies ? double(parts) / bodies : 0.0, parts ? 100.0 * kept / parts : 0.0, (unsigned long long)g_t.rebuilds.exchange(0),
          (unsigned long long)g_t.narrowed.exchange(0), n1 ? c1 / g_cyc_per_us / n1 : 0.0, (unsigned long long)n1,
          n0 ? c0 / g_cyc_per_us / n0 : 0.0, (unsigned long long)n0, (unsigned long long)g_t.checks.exchange(0),
          (unsigned long long)g_t.busy_before.exchange(0), (unsigned long long)g_t.busy_after.exchange(0),
          g_dead.load() ? "; OFF for the session" : "");
}

} // namespace
