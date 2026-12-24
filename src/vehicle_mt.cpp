
#include "ab_turn.h"
#include "cpus.h"
#include "hull_rays.h"
#include "game.h"
#include "ring_segments.h"
#include "join_wait.h"
#include "hooks.h"
#include "log.h"
#include "mt_settings.h"
#include "sdk.h"
#include "vehicle_aero.h"
#include "sensor_lists.h"
#include "sensor_sources.h"
#include "world.h"
#include "far_logic.h"
#include "p1_feed.h"
#include "far_wheels_core.h"
#include "client_relevance.h"
#include "wheel_settle_core.h"
#include "pres_channel.h"
#include "wheel_feed_core.h"
#include "mc_jobs.h"
#include "mc_watch.h"
#include "mc_skip_core.h"
#include "far_lean_core.h"
#include "frozen_hold_core.h"
#include "radar_feed_core.h"
#include "class_probe.h"
#include "census_kinds.h"
#include "body_pass_filter.h"
#include "logic_trace_bridge.h"
#include "resolve.h"
#include "exe_image.h"
#include "gate_closures.h"
#include "formula_stacks.h"
#include "radio_phase_contract.h"
#include "lua_tick_contract.h"
#include "lua_gate.h"
#include "lua_clock_hook.h"
#include "lua_tokens.h"
#include "bullet_rtti.h"
#include "train_parallel_plan.h"
#include "train_adaptive_shadow.h"
#include "train_config_options.h"
#include "train_boundary.h"
#include "thread_random.h"
#include "unit_order.h"
#include "vehicle_links.h"
#include "vehicle_loop_code.h"
#include "queue_code.h"
#include "z33_merge.h"
#include "vehicle_stubs.h"

#include <windows.h>
#include <share.h>
#include <intrin.h>
#include <xmmintrin.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <array>
#include <iterator>
#include <map>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// this mod's own _aligned_free detour and what it calls on (render_scratch.cpp / render_mt.cpp); false = not hooked there
bool scratch_free_hook(uintptr_t* detour, uintptr_t* next);
bool rp_free_hook(uintptr_t* detour, uintptr_t* next);
// this mod's own serialization hooks on audited units: the sprintf routing stub (fast_format.cpp) and the string
// capacity detour (serialize.cpp); false = not hooked
bool fast_format_hook(uintptr_t* detour, uintptr_t* next);
bool string_capacity_hook(uintptr_t* detour, uintptr_t* next);
bool hull_tasks_push_hook(uintptr_t unit,uintptr_t* detour,uintptr_t* next);
int64_t hull_tasks_vehicle_times(std::unordered_map<uintptr_t, int64_t>& out); // hull_tasks.cpp

bool addon_parallel_suspended(int phase); // addon_api.cpp
uintptr_t lua_skip_original(uintptr_t slot); // lua_skip.cpp: what its stand-in for the Lua block's tick calls on; 0 = not its

bool catchup_intermediate_tick(); // catchup_skip.cpp ([client] elastic)
bool catchup_hook_on();
bool catchup_intermediate_next();

// far_body.cpp ([client] far_body_parts): Tier P vehicles' zone 0x33 part walk without the parts that do nothing there
bool far_body_install(uintptr_t body_pass);
bool far_body_tick(bool fed);
void far_body_tick_done();
void far_body_call(uintptr_t veh, uintptr_t damage_sink, void (*call)(void*), void* ctx);

namespace {

constexpr uintptr_t kLoopPatch = 0x1405496e9, kLoopBody = 0x1405496ee, kLoopDone = 0x14054991a;
constexpr uint8_t kPatchBytes[5] = {0x33, 0xC9, 0x89, 0x4D, 0x84};
constexpr uintptr_t kBodyUpdate = 0x14049d7b0;
constexpr uintptr_t kSeedRandom = 0x1409afa4c; // srand(seed), of the calling thread (thread_random.h)
constexpr uintptr_t kVehicleFn = 0x140549240;
constexpr uintptr_t kVtConnector = 0x140b50988, kVtDoorDock = 0x140af90e8, kVtRopeHook = 0x140b600f0;
// The link function (connector / door dock partners), the connector's link and unlink (its network peers): their code
// gives the offsets (vehicle_loop_code.h).
constexpr uintptr_t kLinkFn = 0x140547d10, kConnectorLink = 0x1403d19f0, kConnectorUnlink = 0x1403d1450;
vehicle_loop::Links g_part{0x950, 0x300, 0xa98, 0xaa0, 0x908, 0x938, 0x880, 0x8b8};
// The loop's layout (vehicle_loop::decode), set in install() before anything reads it.
vehicle_loop::Layout g_lay{};
constexpr size_t kVehFluidNets = 0x68, kVehTorqueNets = 0x80, kVehElectricNets = 0x98, kElectricPool = 0x20, kPoolInNetwork = 0x18;
bool g_train_peers = false; // the connector network slots came from the game's code (or a build checked by hand)
constexpr size_t kPartBody = 0x28; // the body a vehicle part (component) sits in
constexpr uintptr_t kRayStackLoad = 0x1400ccbbc;
constexpr uint8_t kRayStackBytes[7] = {0x48, 0x8B, 0xB1, 0xF8, 0x00, 0x00, 0x00};
constexpr uintptr_t kRaySinks[] = {0x1401a4300, 0x1401a4710, 0x1400de610};
bool g_ray_patched = false;

enum SinkKind {
    kAlways, // always locked, for the call
    kQueue,
             // hand its caller a slot to fill)
    kResize,
             // unlocked code (a locked caller fills the slot before it returns itself)
    kWriter,
    kReader,
             // exclusive when argument out_arg (the one it writes) points into the world
};
struct Sink {
    uintptr_t addr;
    const char* name;
    SinkKind kind = kAlways;
    int out_arg = 0; // kReader: 1-based argument it writes through, 0 = none
    bool new_build = false; // addr is the signatures' build's own address (vehicle_sinks_ported.inc), found by game_live_native
    bool required = false;
};
constexpr uint32_t kServerSinkBuild = 0x6afb8253;
const Sink kSinks[] = {
#include "vehicle_sinks.inc"
#include "vehicle_queue_sinks.inc"
#include "vehicle_sinks_ported.inc"
#define game_live_server_native(key_build, server_address) uintptr_t(server_address)
#include "vehicle_sinks_server.inc"
#undef game_live_server_native
};
constexpr int kNumSinks = sizeof kSinks / sizeof kSinks[0];
// the first vehicle_sinks_server.inc entry (counted from the client lists, which are plain initializers)
const Sink kClientSinks[] = {
#include "vehicle_sinks.inc"
#include "vehicle_queue_sinks.inc"
#include "vehicle_sinks_ported.inc"
};
constexpr int kFirstServerSink = sizeof kClientSinks / sizeof kClientSinks[0];
// [vehicle_logic] isolate_s (see "finding what breaks a vehicle" below): the ray sinks are wrapped although the
// per-thread ray stack is installed, and take the lock only in the stages that ask for it.
bool g_sink_is_ray[kNumSinks] = {};
bool g_iso_lock_rays = false;

uintptr_t live(uintptr_t ghidra_address) { return game_live(ghidra_address); }

enum Mode { kOff, kSerial, kGrouped, kParallel };
Mode g_mode = kOff;
int g_threads = 0, g_min_vehicles = 8, g_grouped_first_s = 0;
int g_lod_logic = 0, g_lod_n = 3; // [lod] logic (0 off, 1 on, 2 compare), logic_n
double g_lod_far2 = 1200.0 * 1200.0, g_lod_near2 = 1000.0 * 1000.0;
std::atomic<VehicleAeroObserver> g_aero_observer{nullptr};
std::atomic<bool> g_aero_observer_ready{false};
const LogicTraceBridge* g_logic_trace=nullptr; // resolved by the batch owner, stable during worker dispatch
DWORD g_logic_trace_lookup=0;
thread_local uint32_t tl_trace_unit=UINT32_MAX;

void trace_batch(uintptr_t list,uint32_t mode, uint32_t reason, uint32_t vehicles, uint32_t units)
{
    if (!g_logic_trace && GetTickCount()-g_logic_trace_lookup>=1000) {
        g_logic_trace_lookup=GetTickCount();
        HMODULE mod=GetModuleHandleW(L"network_fixes.dll");
        auto get=mod?reinterpret_cast<GetLogicTraceBridge>(GetProcAddress(mod,"swml_logic_trace_bridge")):nullptr;
        auto bridge=get?get():nullptr;
        if (bridge && bridge->version==1 && bridge->size>=sizeof(LogicTraceBridge)) g_logic_trace=bridge;
    }
    if (g_logic_trace) g_logic_trace->batch(list,mode,reason,vehicles,units);
}
ULONGLONG g_parallel_from = 0; // GetTickCount64 when parallel mode may start (after the grouped warm-up)

// --- the game's calls -----------------------------------------------------------------------------------------
using BodyUpdate_t = void(__fastcall*)(uintptr_t body, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7);
using Tick_t = void(__fastcall*)(uintptr_t comp, uintptr_t rdx, uintptr_t r8, uintptr_t r9, uintptr_t s20, uintptr_t s28, float s30,
                                 uintptr_t s38, uintptr_t s40, uintptr_t s48, uintptr_t s50, uintptr_t s58, uint32_t s60, uint32_t s68,
                                 uintptr_t s70, uintptr_t s78, uintptr_t s80, uintptr_t s88, uintptr_t s90, uintptr_t s98, uint8_t sa0,
                                 uint8_t sa8, uintptr_t sb0, uintptr_t sb8, uintptr_t sc0);
BodyUpdate_t g_body_update = nullptr;
uintptr_t g_vt_conn = 0, g_vt_dock = 0, g_vt_rope = 0;

struct Frame {
    uintptr_t list;
    uintptr_t p2, p3, p4, p5, p6, p7, p8;
    uintptr_t p9, p11, p12, p13, p14, p15, p19;
};
Frame g_f;

bool g_server = false;
uintptr_t g_srv_args[19] = {}; // argument k at [k - 1], this call of the vehicle function
bool g_srv_args_set = false;
uintptr_t g_srv_world_lo = 0, g_srv_world_hi = 0;

template <typename T>
T rd(uintptr_t a)
{
    return *reinterpret_cast<const T*>(a);
}
uintptr_t q_at(uintptr_t q, uint32_t i, size_t elem = 8) { return rd<uintptr_t>(q) + size_t((rd<uint32_t>(q + 0xc) + i) % rd<uint32_t>(q + 8)) * elem; }

inline void release_sticky();

// Split trains (train scheduler below): connectors whose partner runs in another chunk. Written by the update thread
// between batches only; workers read it. run_unit points tl_defer at its unit's list while such a split is active.
std::vector<uintptr_t> g_train_boundary;
thread_local std::vector<train_boundary::Deferred>* tl_defer = nullptr;
thread_local int tl_defer_vehicle = -1;

bool g_probe_tick = false; // this loop (zone 0x32, then its zone 0x33) is timed; set before workers start
uint64_t g_probe_loops = 0;
std::mutex g_probe_mu;
std::vector<std::unique_ptr<class_probe::Acc>> g_probe_accs; // one per thread that timed something; read between batches
thread_local class_probe::Acc* tl_probe = nullptr;

class_probe::Acc* probe_acc()
{
    if (!tl_probe) {
        auto a = std::make_unique<class_probe::Acc>();
        tl_probe = a.get();
        std::lock_guard<std::mutex> lock(g_probe_mu);
        g_probe_accs.push_back(std::move(a));
    }
    return tl_probe;
}

std::unordered_map<uintptr_t, uint8_t> g_cen_tier; // vehicle object -> 0 Tier I, 1 Tier P (absent: frozen / not decided)
std::vector<std::unique_ptr<class_probe::Acc>> g_cen_accs[2];
thread_local class_probe::Acc* tl_cen[2] = {};
uint64_t g_cen_sampled = 0; // sampled ticks with a tier map
constexpr size_t kComponentDef = 0x58;
uintptr_t g_vt_water = 0;
size_t g_def_fluid_kind = 0;
constexpr int kFluidKinds = 40;
std::atomic<uint64_t> g_wk_cycles[kFluidKinds + 1], g_wk_calls[kFluidKinds + 1];
void cen_water_kind(uintptr_t comp, uint64_t cycles)
{
    uint32_t k = kFluidKinds;
    if (g_def_fluid_kind)
        if (const uintptr_t def = rd<uintptr_t>(comp + kComponentDef)) k = std::min<uint32_t>(rd<uint32_t>(def + g_def_fluid_kind), kFluidKinds);
    g_wk_cycles[k].fetch_add(cycles, std::memory_order_relaxed);
    g_wk_calls[k].fetch_add(1, std::memory_order_relaxed);
}

class_probe::Acc* cen_acc(uintptr_t veh)
{
    if (g_cen_tier.empty()) return nullptr;
    auto it = g_cen_tier.find(veh);
    if (it == g_cen_tier.end()) return nullptr;
    const int t = it->second ? 1 : 0;
    if (!tl_cen[t]) {
        auto a = std::make_unique<class_probe::Acc>();
        tl_cen[t] = a.get();
        std::lock_guard<std::mutex> lock(g_probe_mu);
        g_cen_accs[t].push_back(std::move(a));
    }
    return tl_cen[t];
}

int g_bp_mode = 0;
uint32_t g_bp_ring = 0;
body_pass_filter::Cache g_bp_cache;
uint64_t g_bp_pass_no = 0; // vehicle loops so far (entries unused for a while are swept)
struct BpStats {
    std::atomic<uint64_t> passes{0}, filtered{0}, rebuilds{0}, parts{0}, kept{0};
    std::atomic<uint64_t> cyc[2]{}, n[2]{}; // body pass cycles and calls, [0] unfiltered, [1] filtered half
    uint64_t loop_cyc[2]{}, loops[2]{};
} g_bp;
bool g_bp_half_on = true;

// A part stays in the pass's list unless the code of every one of its eight casts provably returns null (read, not run):
// then the game's loop does nothing for it but throw-away matrix work. A cast the classifier can't read keeps the part.
std::atomic<uint64_t> g_bp_unknown_casts{0};
uintptr_t bp_answers(uintptr_t part)
{
    const uintptr_t vt = rd<uintptr_t>(part);
    for (uint32_t slot : body_pass_filter::kCastSlots) {
        const auto code = body_pass_filter::cast_code(reinterpret_cast<const uint8_t*>(rd<uintptr_t>(vt + slot)));
        if (code == body_pass_filter::CastCode::kNull) continue;
        if (code == body_pass_filter::CastCode::kUnknown) g_bp_unknown_casts.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    return 0;
}

void body_update(uintptr_t body)
{
    const Frame& f = g_f;
    if (!g_bp_mode) {
        g_body_update(body, f.p12, f.p6, f.p7, f.p11, f.p8, f.list);
        return;
    }
    const uint64_t t0 = __rdtsc();
    const bool on = g_bp_mode == 1 || g_bp_half_on;
    if (on) {
        body_pass_filter::Stats st;
        g_bp_cache.run(body + g_bp_ring, g_bp_pass_no, bp_answers,
                       [&] { g_body_update(body, f.p12, f.p6, f.p7, f.p11, f.p8, f.list); }, st);
        g_bp.passes.fetch_add(st.passes, std::memory_order_relaxed);
        g_bp.filtered.fetch_add(st.filtered, std::memory_order_relaxed);
        g_bp.rebuilds.fetch_add(st.rebuilds, std::memory_order_relaxed);
        g_bp.parts.fetch_add(st.parts, std::memory_order_relaxed);
        g_bp.kept.fetch_add(st.kept, std::memory_order_relaxed);
    } else {
        g_body_update(body, f.p12, f.p6, f.p7, f.p11, f.p8, f.list);
    }
    g_bp.cyc[on].fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
    g_bp.n[on].fetch_add(1, std::memory_order_relaxed);
}

bool function_extent(uintptr_t fn, uintptr_t& end)
{
    DWORD64 base = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(fn, &base, nullptr);
    if (!rf || base + rf->BeginAddress != fn) return false;
    std::vector<DWORD> mine{rf->BeginAddress};
    end = base + rf->EndAddress;
    for (int k = 0; k < 16; k++) {
        DWORD64 b2 = 0;
        const RUNTIME_FUNCTION* nx = RtlLookupFunctionEntry(end, &b2, nullptr);
        if (!nx || b2 != base || base + nx->BeginAddress != end) break;
        const uint8_t* ui = reinterpret_cast<const uint8_t*>(base + nx->UnwindData);
        if (!((ui[0] >> 3) & UNW_FLAG_CHAININFO)) break;
        const auto* parent = reinterpret_cast<const RUNTIME_FUNCTION*>(ui + 4 + ((ui[2] + 1) & ~1) * 2);
        if (std::find(mine.begin(), mine.end(), parent->BeginAddress) == mine.end()) break;
        mine.push_back(nx->BeginAddress);
        end = base + nx->EndAddress;
    }
    return true;
}

const char* check_body_pass(uintptr_t fn, uint32_t& ring)
{
    uintptr_t e = 0;
    if (!fn) return "the body pass wasn't found";
    if (!function_extent(fn, e) || e <= fn || e - fn < 0x600 || e - fn > 0x4000) return "the body pass's extent isn't known";
    const uint8_t* c = reinterpret_cast<const uint8_t*>(fn);
    const size_t n = e - fn;
    auto count = [&](std::initializer_list<uint8_t> op, uint32_t disp) {
        int k = 0;
        const size_t m = op.size();
        for (size_t i = 0; i + m + 4 <= n; i++)
            if (std::memcmp(c + i, op.begin(), m) == 0 && std::memcmp(c + i + m, &disp, 4) == 0) k++;
        return k;
    };
    ring = 0;
    for (size_t i = 0; i + 7 <= n; i++) {
        if (c[i] != 0x48 || c[i + 1] != 0x8b || c[i + 2] != 0x83) continue;
        uint32_t d;
        std::memcpy(&d, c + i + 3, 4);
        if (d < 0x40 || d >= 0x4000 || (d & 7)) continue;
        if (count({0x48, 0x8b, 0x83}, d) == 1 && count({0xf7, 0xb3}, d + 8) == 1 && count({0x8b, 0x83}, d + 0xc) == 1 &&
            count({0x3b, 0xb3}, d + 0x10) == 1) {
            if (ring) return "two rings read like the part loop's";
            ring = d;
        }
    }
    if (!ring) return "its part loop's ring reads weren't found";
    {
        size_t head = n, end = n;
        for (size_t i = 0; i + 6 <= n; i++) {
            uint32_t d;
            std::memcpy(&d, c + i + 2, 4);
            if (head == n && c[i] == 0x8b && c[i + 1] == 0x83 && d == ring + 0xc) head = i;
            if (c[i] == 0x3b && c[i + 1] == 0xb3 && d == ring + 0x10) end = i;
        }
        if (head >= end || end == n) return "its part loop's bounds weren't found";
        std::vector<uintptr_t> targets;
        for (size_t i = head; i + 5 <= end; i++) {
            if (c[i] != 0xe8) continue;
            int32_t rel;
            std::memcpy(&rel, c + i + 1, 4);
            const uintptr_t t = fn + i + 5 + static_cast<intptr_t>(rel);
            DWORD64 tb = 0;
            const RUNTIME_FUNCTION* tf = RtlLookupFunctionEntry(t, &tb, nullptr);
            if (!tf || tb + tf->BeginAddress != t) continue;
            if (std::find(targets.begin(), targets.end(), t) == targets.end()) targets.push_back(t);
        }
        if (targets.size() != 3) return "its part loop calls other functions than the audited three";
    }
    std::vector<uint32_t> slots;
    for (size_t i = 0; i + 3 <= n; i++) {
        if (c[i] != 0xff) continue;
        uint32_t d;
        if ((c[i + 1] == 0x90 || c[i + 1] == 0x92) && i + 6 <= n) std::memcpy(&d, c + i + 2, 4);
        else if (c[i + 1] == 0x50 || c[i + 1] == 0x52) d = c[i + 2];
        else continue;
        if (std::find(slots.begin(), slots.end(), d) == slots.end()) slots.push_back(d);
    }
    std::sort(slots.begin(), slots.end());
    if (!std::equal(slots.begin(), slots.end(), std::begin(body_pass_filter::kCastSlots), std::end(body_pass_filter::kCastSlots)))
        return "it asks other virtual functions than the audited eight casts";
    return nullptr;
}

void log_body_pass(double cyc_ms, double secs)
{
    const uint64_t passes = g_bp.passes.exchange(0), filtered = g_bp.filtered.exchange(0), rebuilds = g_bp.rebuilds.exchange(0);
    const uint64_t parts = g_bp.parts.exchange(0), kept = g_bp.kept.exchange(0);
    const uint64_t c0 = g_bp.cyc[0].exchange(0), c1 = g_bp.cyc[1].exchange(0), n0 = g_bp.n[0].exchange(0), n1 = g_bp.n[1].exchange(0);
    if (!n0 && !n1) return;
    const double loop_on = g_bp.loops[1] ? g_bp.loop_cyc[1] / cyc_ms / g_bp.loops[1] : 0.0;
    const double loop_off = g_bp.loops[0] ? g_bp.loop_cyc[0] / cyc_ms / g_bp.loops[0] : 0.0;
    const uint64_t loops_on = g_bp.loops[1], loops_off = g_bp.loops[0];
    g_bp.loop_cyc[0] = g_bp.loop_cyc[1] = g_bp.loops[0] = g_bp.loops[1] = 0;
    const size_t cached = g_bp_cache.sweep(g_bp_pass_no > 600 ? g_bp_pass_no - 600 : 0);
    static int windows = 0;
    if (g_bp_mode == 1 && windows++ % 12) return;
    swlog("body pass 5s (%s): %.0f bodies/s; part loop over %.1f%% of the parts (%.0f of %.0f per body: those that answer the fluid"
          " casts), %llu bodies narrowed, %llu lists rebuilt (%llu parts kept for a cast whose code isn't a plain one), %zu cached |"
          " per body %.2f us filtered (%llu), %.2f us whole (%llu) | vehicle loop %.3f ms/tick filtered (%llu ticks), %.3f whole (%llu)",
          g_bp_mode == 2 ? "A/B" : "on", (n0 + n1) / secs, parts ? 100.0 * kept / parts : 0.0, passes ? double(kept) / passes : 0.0,
          passes ? double(parts) / passes : 0.0, static_cast<unsigned long long>(filtered), static_cast<unsigned long long>(rebuilds),
          static_cast<unsigned long long>(g_bp_unknown_casts.exchange(0)), cached, n1 ? c1 / cyc_ms * 1000.0 / n1 : 0.0,
          static_cast<unsigned long long>(n1), n0 ? c0 / cyc_ms * 1000.0 / n0 : 0.0, static_cast<unsigned long long>(n0), loop_on,
          static_cast<unsigned long long>(loops_on), loop_off, static_cast<unsigned long long>(loops_off));
}

std::string event_class(uintptr_t vt);
int g_p1_mode = -1;
uint64_t g_p1_period_ms = 60000;
bool g_p1_on = false; // this tick (set before the workers start)
std::atomic<uint64_t> g_p1_skipped{0}, g_p1_vehicles{0};
int g_ceil_mode = -1, g_ceil_bodies = 0;
uint64_t g_ceil_period_ms = 60000;
bool g_ceil_on = false;
uintptr_t g_ceil_weapon = 0, g_ceil_flares = 0; // vehicle_mt's g_vt_weapon / g_vt_flares (set by rel_install)
std::atomic<uint64_t> g_ceil_parts{0}, g_ceil_kept{0}, g_ceil_bodies_n{0}, g_ceil_vehicles{0};
int g_rf_mode = -1;
uint64_t g_rf_period_ms = 60000;
bool g_rf_phase = false;
uintptr_t g_rf_vt = 0;
radar_feed::Offsets g_rf_off;
std::vector<uintptr_t> g_rf_ok, g_rf_prev; // this tick's held radars, last tick's (sorted; update thread fills them)
struct RadarFix {
    uintptr_t comp, slot;
    p1_feed::Value val;
};
std::vector<RadarFix> g_rf_fix; // the host's values for held radars' read outputs (sorted by comp)
std::atomic<uint64_t> g_rf_held{0}, g_rf_released{0}, g_rf_written{0};
uint64_t g_rf_unfed = 0; // update thread: radars kept scanning because a read output isn't fed
std::vector<uintptr_t> g_rf_bad; // update thread scratch
int g_lean_mode = -1;
uint64_t g_lean_period_ms = 60000;
bool g_lean_phase = false;
std::vector<uintptr_t> g_lean;
std::vector<uint8_t> g_lean_cand, g_lean_bad, g_lean_ok; // update thread, by vehicle index
int g_mcs_mode = -1;
uint64_t g_mcs_period_ms = 60000;
bool g_mcs_phase = false, g_mcs_latching = false;
std::vector<uintptr_t> g_mc_skip;
uint64_t g_mcs_seen = 0, g_mcs_would = 0, g_mcs_why[5] = {}, g_mcs_unfed = 0; // update thread (5 s window)
std::atomic<uint64_t> g_mcs_skipped{0};
uint64_t g_lean_group = 0;                    // candidates kept running because their link group isn't all lean
uint64_t g_lean_n = 0, g_lean_armed_only = 0, g_lean_unfed = 0, g_lean_drivers = 0; // update thread (5 s window)
std::atomic<uint64_t> g_lean_parts{0}, g_lean_kept{0}, g_lean_bodies{0};
bool g_ws_probe = false;
uint32_t g_ws_hi = 0;
uint32_t g_ws_sphere = 0; // the wheel's sphere scene object pointer offset (the audited row's)
bool g_sph_census = false;
std::mutex g_sph_mu;
std::unordered_map<uintptr_t, uintptr_t> g_sph_veh; // sphere scene object -> vehicle (noted on real wheel ticks)
std::unordered_map<uintptr_t, uint8_t> g_sph_state; // vehicle -> 1 frozen, 2 thinned, 3 lean, 4 running
uint32_t g_sph_snap = 0;
struct WheelSettle {
    uint64_t in = 0, out = 0; // the inputs' hash before the last tick, the wheel bytes' hash after it
    bool changed = true;
};
constexpr int kWsShards = 64;
std::mutex g_ws_mu[kWsShards];
std::unordered_map<uintptr_t, WheelSettle> g_ws[kWsShards];
std::atomic<uint64_t> g_ws_ticks{0}, g_ws_would{0}, g_ws_mismatch{0}, g_ws_hull_same{0}, g_ws_unchanged{0};
int g_wsk_mode = 0;
uint64_t g_wsk_period_ms = 60000, g_wsk_tick = 0;
bool g_wsk_phase = false;
std::mutex g_wsk_mu[kWsShards];
std::unordered_map<uintptr_t, wheel_settle::State> g_wsk[kWsShards];
std::atomic<uint64_t> g_wsk_skipped{0}, g_wsk_ran{0}, g_wsk_checks{0}, g_wsk_check_bad{0};
std::atomic<uint32_t> g_wsk_seq{0};
std::atomic<bool> g_wsk_dead{false}; // a self-check found a skip that would have been wrong: off for the session
thread_local uint8_t tl_wsk_before[0x1000];
constexpr uintptr_t kBodyTransformPost = 0x1401a6c70;
using BodyPost_t = void(__fastcall*)(uintptr_t scene, uintptr_t body, const double* m);
BodyPost_t g_body_post = nullptr;  // the next in the hook chain (the detour's own)
BodyPost_t g_body_entry = nullptr; // the function's entry: every hook on it runs, as for the game's own call (the
                                   // parallel loop's physics event sink takes its lock there: a replay must too)
thread_local wheel_settle::State* tl_wsk_cap = nullptr;
void __fastcall body_post_detour(uintptr_t scene, uintptr_t body, const double* m)
{
    if (wheel_settle::State* st = tl_wsk_cap) {
        if (++st->posts == 1) {
            st->scene = scene, st->sphere = body;
            memcpy(st->origin, m + 12, sizeof st->origin);
            st->layout = memcmp(m, reinterpret_cast<const void*>(body + wheel_settle::kSphereMatrix), 12 * sizeof(double)) == 0;
        }
    }
    g_body_post(scene, body, m);
}
// A skipped tick's post: the sphere's matrix now with the origin the last real tick posted, to the scene the tick
// would post to (its argument 8): what the tick would post. Through the entry, as the game's call (locks and all).
void wsk_replay(const wheel_settle::State& st, uintptr_t scene)
{
    double m[16];
    memcpy(m, reinterpret_cast<const void*>(st.sphere + wheel_settle::kSphereMatrix), sizeof m);
    memcpy(m + 12, st.origin, sizeof st.origin);
    g_body_entry(scene, st.sphere, m);
}
// The audited row holding for the wheel tick at fn on this image (wheel_settle_core.h), else nullptr.
const wheel_settle::Row* wsk_row(uintptr_t fn)
{
    __try {
        const uintptr_t base = game_base();
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const size_t size = nt->OptionalHeader.SizeOfImage;
        if (fn < base || fn - base >= size) return nullptr;
        const auto image = reinterpret_cast<const uint8_t*>(base);
        return wheel_settle::row_for(wheel_settle::kRows, std::size(wheel_settle::kRows), image, size, fn - base, game_build(),
                                       [&](uint32_t build) { return gate_closure::first_changed("wheel_settle", build, image, size) == 0; });
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
wheel_settle::State* wsk_state(uintptr_t comp)
{
    const size_t sh = (comp >> 4) % kWsShards;
    std::lock_guard<std::mutex> lk(g_wsk_mu[sh]);
    return &g_wsk[sh][comp]; // node-based: stays put while others are added
}
uint64_t ws_hash(const void* p, size_t n, uint64_t h = 1469598103934665603ull)
{
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
int g_wf_mode = 0;
uint64_t g_wf_period_ms = 60000;
bool g_wf_phase = false;
bool g_wfh_on = true;
const wheel_feed::Fields* g_wf_F = nullptr; // the wheel tick's fields, picked with its audited row (fw_wheel); else none
std::atomic<bool> g_wf_dead{false};         // a check found the sphere where the prediction didn't put it: off for the session
struct WfItem {
    uintptr_t comp;
    wheel_feed::Rec rec;
};
std::vector<WfItem> g_wf_list; // this tick's wheels with a host record, by comp (update thread, before the workers)
std::mutex g_wfs_mu[kWsShards];
std::unordered_map<uintptr_t, wheel_feed::State> g_wfs[kWsShards];
std::atomic<uint64_t> g_wf_fed{0}, g_wf_ran{0}, g_wf_checks{0}, g_wf_check_bad{0}, g_wf_skid{0}, g_wf_noref{0}, g_wf_busy{0};
uint64_t g_wfc_tick = 0, g_wfh_tick = 0, g_wfh_gathers = 0; // client ticks / host ticks / host gathers (update thread)
thread_local wheel_settle::State tl_wf_cap; // a fed wheel's real tick's post (settled wheels' capture serves otherwise)
std::mutex g_wf_cmp_mu; // check: the host's values against this PC's own tick
double g_wf_d_rate = 0, g_wf_d_steer = 0, g_wf_d_travel = 0, g_wf_max_travel = 0, g_wf_d_origin = 0;
uint64_t g_wf_cmp_n = 0;
// The presentation channel (pres_channel.h; network_fixes calls the swml_pres_net_* exports).
std::mutex g_pres_mu; // g_pres_taken, g_pres_out (network thread and update thread)
pres::Taken g_pres_taken;
pres::Outbox g_pres_out;
pres::Registry g_pres_reg; // filled once in p1_settings, before network_fixes reads it
std::mutex g_wf_mu;        // g_wf_store (network thread and update thread)
wheel_feed::Store g_wf_store;
std::atomic<uint64_t> g_wf_chunks_ok{0}, g_wf_chunks_bad{0};

const WfItem* wf_find(uintptr_t comp)
{
    auto it = std::lower_bound(g_wf_list.begin(), g_wf_list.end(), comp, [](const WfItem& a, uintptr_t c) { return a.comp < c; });
    return it != g_wf_list.end() && it->comp == comp ? &*it : nullptr;
}
wheel_feed::State* wf_state(uintptr_t comp)
{
    const size_t sh = (comp >> 4) % kWsShards;
    std::lock_guard<std::mutex> lk(g_wfs_mu[sh]);
    return &g_wfs[sh][comp]; // node-based: stays put while others are added
}
// A fed tick: the host's spin, steering and travel; the angle advanced as the tick's tail does; the sphere posted where
// the tick would post it with that travel (through the post's entry, as the game's own call: locks and all).
void wf_apply(uintptr_t comp, const wheel_feed::Fields& F, const wheel_feed::Rec& r, const wheel_feed::State& s,
              const double* hull, uintptr_t scene);
// After a real tick of a wheel the feed knows: its post becomes the reference; in a check, the prediction from the old
// reference and the host's values are compared with what the tick did.
void wf_after_real(uintptr_t comp, const wheel_feed::Fields& F, wheel_feed::State& s, const wheel_settle::State& cap,
                   const double* hull, const float* arg6, uintptr_t scene, const wheel_feed::Rec* check);
bool wf_receive(const uint8_t* data, uint32_t size); // network thread: a kWheels chunk
bool wf_wants();                                      // this PC takes far wheels (a client with the feed on)

uintptr_t g_fire_vt = 0;
uint32_t g_fire_flag = 0;
std::atomic<uint64_t> g_fire_lean{0}, g_fire_full{0}, g_fire_rockets_lean{0}, g_fire_rockets_full{0};
uint32_t g_shot_off = 0;
std::atomic<uint64_t> g_shot_lean{0}, g_shot_full{0};
uint32_t shot_off_from_code(const uint8_t* p, size_t n)
{
    for (size_t i = 0; i + 15 <= n; i++) {
        if (p[i] != 0xE8) continue;
        size_t k = i + 5;
        if ((p[k] & 0xF0) == 0x40) k++;
        const uint8_t m = p[k + 1];
        if (p[k] != 0xC7 || (m & 0xC0) != 0x80 || (m & 0x38) != 0 || (m & 7) == 4) continue; // mov dword [r + d32], imm32
        uint32_t d, imm;
        memcpy(&d, p + k + 2, 4);
        memcpy(&imm, p + k + 6, 4);
        if (imm == 2 && d >= 0x100 && d < 0x2000) return d;
    }
    return 0;
}
uint32_t fire_flag_from_code(const uint8_t* p, size_t n)
{
    for (size_t i = 8; i + 7 <= n; i++) {
        size_t k = i;
        const bool rex = (p[k] & 0xF0) == 0x40 && p[k + 1] == 0xC6;
        if (rex) k++;
        if (p[k] != 0xC6) continue;
        const uint8_t m = p[k + 1];
        if ((m & 0xC0) != 0x80 || (m & 0x38) != 0 || (m & 7) == 4 || p[k + 6] != 1) continue; // mov byte [r + d32], 1
        uint32_t d;
        memcpy(&d, p + k + 2, 4);
        if (d < 0x100 || d >= 0x2000) continue;
        for (size_t j = i > 96 ? i - 96 : 0; j + 7 <= i; j++)
            if (p[j] == 0x0F && p[j + 1] == 0xB6 && (p[j + 2] & 0xC7) == (m & 0xC7)) {
                uint32_t d2;
                memcpy(&d2, p + j + 3, 4);
                if (d2 == d) return d;
            }
    }
    return 0;
}
constexpr int kP1Cache = 256;
std::atomic<uintptr_t> g_p1_vt[kP1Cache];
std::atomic<uint8_t> g_p1_code[kP1Cache]; // P1Code + 1 (0: slot being filled)
enum P1Code : uint8_t { kP1Other, kP1Gate, kP1Camera, kP1Mc, kP1Lua, kP1Wheel, kP1Radar, kP1Weapon, kP1Electric, kP1Rocket };
P1Code p1_name_code(uintptr_t vt)
{
    std::string nm = event_class(vt);
    const char* pre = "c_scene_vehicle_component_";
    if (nm.rfind(pre, 0) == 0) nm = nm.substr(strlen(pre));
    return nm == "logic_gate" ? kP1Gate : nm == "camera" ? kP1Camera : nm == "microprocessor" ? kP1Mc
         : nm.rfind("lua", 0) == 0 ? kP1Lua : nm == "wheel_advanced" ? kP1Wheel : nm == "radar" ? kP1Radar
         : nm == "weapon" ? kP1Weapon : nm == "electric" ? kP1Electric : nm == "solid_rocket" ? kP1Rocket : kP1Other;
}
P1Code p1_class_code(uintptr_t vt)
{
    size_t h = (vt >> 3) * 0x9E3779B97F4A7C15ull >> 56;
    for (int i = 0; i < kP1Cache; i++, h = (h + 1) % kP1Cache) {
        uintptr_t cur = g_p1_vt[h].load(std::memory_order_acquire);
        if (cur == vt) {
            uint8_t s = g_p1_code[h].load(std::memory_order_acquire);
            if (s) return P1Code(s - 1);
            break; // another thread is filling it: decide locally
        }
        if (!cur) {
            uintptr_t expected = 0;
            if (!g_p1_vt[h].compare_exchange_strong(expected, vt) && expected != vt) continue;
            const P1Code c = p1_name_code(vt);
            g_p1_code[h].store(uint8_t(c + 1), std::memory_order_release);
            return c;
        }
    }
    return p1_name_code(vt);
}
bool p1_class_skips(uintptr_t vt)
{
    const P1Code c = p1_class_code(vt);
    return c == kP1Gate || c == kP1Camera || c == kP1Mc || c == kP1Lua;
}
bool p1_feed_skips(uintptr_t vt)
{
    const P1Code c = p1_class_code(vt);
    return c == kP1Gate || c == kP1Camera;
}
// Far logic feed ([client] p1): this tick's vehicles whose gates and cameras don't tick, their outputs written from the
// host's feed instead (sorted; the update thread fills it before the workers start, section "far logic feed" below).
std::vector<uintptr_t> g_p1c_skip;
std::atomic<uint64_t> g_p1c_parts{0};

// Far wheels at half rate ([client] far_wheels_half, far_wheels_core.h): this tick's far vehicles (the far logic feed's
// distance, fed or not), sorted; filled by p1_client_tick on the update thread before the workers start.
std::vector<uintptr_t> g_fw_far;
int g_fw_mode = 0;
uint64_t g_fw_period_ms = 60000;
bool g_fw_phase = false;           // this tick
uint64_t g_fw_tick = 0;
std::atomic<uintptr_t> g_fw_vt{0};
std::atomic<int> g_fw_state{0};    // 0 not looked yet, 1 found, -1 not found (off)
far_wheels::Offsets g_fw_off;
std::atomic<uint64_t> g_fw_skipped{0}, g_fw_ran{0};
std::mutex g_fw_mu;

bool fw_read_float(uint64_t a, float& out)
{
    __try {
        out = *reinterpret_cast<const float*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool fw_copy(uint8_t* dst, uintptr_t src, size_t n)
{
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Whether vt is the wheel_advanced class whose tick's spin fields are known (looked up once, from its code).
bool fw_wheel(uintptr_t vt)
{
    if (vt == g_fw_vt.load(std::memory_order_acquire)) return true;
    if (g_fw_state.load(std::memory_order_acquire) != 0 || p1_class_code(vt) != kP1Wheel) return false;
    std::lock_guard<std::mutex> lock(g_fw_mu);
    if (g_fw_state.load(std::memory_order_relaxed) != 0) return vt == g_fw_vt.load(std::memory_order_relaxed);
    const uintptr_t fn = rd<uintptr_t>(vt + g_lay.tick_slot);
    static uint8_t code[0x4000];
    far_wheels::Offsets o;
    size_t len = sizeof code; // clamped to the tick's mapped region (the copy fails whole otherwise)
    MEMORY_BASIC_INFORMATION mbi{};
    if (fn && VirtualQuery(reinterpret_cast<const void*>(fn), &mbi, sizeof mbi))
        len = std::min(len, size_t(reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - fn));
    const bool ok = fn && fw_copy(code, fn, len) && far_wheels::find_offsets(code, len, fn, fw_read_float, o);
    if (ok) {
        g_fw_off = o;
        // settled wheels' byte range: an audited row picked by the tick's own code (wheel_settle_core.h); else none
        const wheel_settle::Row* wr = wsk_row(fn);
        g_ws_hi = wr ? wr->hi : 0, g_ws_sphere = wr ? wr->sphere : 0;
        // far wheels from the host: the fields of the same audited tick (wheel_feed_core.h), else the feed stays off
        const wheel_feed::Fields* wf = wr ? wheel_feed::fields_for(wr->build, wr->rva) : nullptr;
        g_wf_F = wf && wf->sphere == wr->sphere ? wf : nullptr;
        g_fw_vt.store(vt, std::memory_order_release);
    }
    g_fw_state.store(ok ? 1 : -1, std::memory_order_release);
    if (ok) swlog("far wheels: the wheel tick's fields found (spin angle +0x%x, spin +0x%x); half rate %s; settled-wheel range %s",
                  o.angle, o.spin, g_fw_mode == 2 ? "A/B" : g_fw_mode ? "on" : "off", g_ws_hi ? "known (audited tick)" : "unknown (no skip)");
    else swlog("far wheels: the wheel tick's spin update isn't found on this build; off (wheels tick as before)");
    return ok;
}
size_t sph_of_vehicle(uintptr_t veh, uintptr_t* out, size_t cap)
{
    size_t k = 0;
    const uintptr_t wheel_vt = g_fw_vt.load(std::memory_order_acquire);
    if (!wheel_vt || !g_ws_sphere) return 0;
    __try {
        const uint32_t bodies = rd<uint32_t>(veh + 0x10);
        for (uint32_t bi = 0; bi < bodies && bi < 4096; bi++) {
            const uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
            if (!body || !rd<uintptr_t>(body + g_lay.body_scene)) continue;
            const uint32_t n = rd<uint32_t>(body + g_lay.body_parts + 0x10);
            for (uint32_t ci = 0; ci < n && ci < 100000 && k < cap; ci++) {
                const uintptr_t comp = rd<uintptr_t>(q_at(body + g_lay.body_parts, ci));
                if (comp && rd<uintptr_t>(comp) == wheel_vt) out[k++] = rd<uintptr_t>(comp + g_ws_sphere);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return k;
}
void p1_tick_begin() // update thread, before the workers start (rel_decide, after census_tiers)
{
    if (g_p1_mode < 0) {
        g_p1_mode = lab_census() ? int(GetPrivateProfileIntW(L"lab", L"p1_skip", 0, settings_ini())) : 0;
        g_p1_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"lab", L"p1_period_s", 60, settings_ini()));
        if (g_p1_mode) swlog("p1 test: %s (lab: Tier P vehicles' logic gates, MCs, Lua and cameras don't tick; no feed)",
                             g_p1_mode == 2 ? "A/B" : "on");
    }
    g_p1_on = g_p1_mode == 1 || (g_p1_mode == 2 && (GetTickCount64() / g_p1_period_ms) % 2 == 0);
    if (g_ceil_mode < 0) {
        g_ceil_mode = lab_census() ? std::min(2, int(GetPrivateProfileIntW(L"lab", L"armed_ceiling", 0, settings_ini()))) : 0;
        g_ceil_bodies = int(GetPrivateProfileIntW(L"lab", L"armed_ceiling_bodies", 0, settings_ini()));
        g_ceil_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"lab", L"armed_ceiling_period_s", 60, settings_ini()));
        if (g_ceil_mode)
            swlog("armed ceiling: %s (lab: fed far vehicles tick only weapons and flare launchers%s; wrong on purpose)",
                  g_ceil_mode == 2 ? "A/B" : "on", g_ceil_bodies ? ", no body passes" : "");
    }
    g_ceil_on = g_ceil_mode == 1 || (g_ceil_mode == 2 && (GetTickCount64() / g_ceil_period_ms) % 2 == 0);
}
void log_p1()
{
    if (g_p1_mode <= 0) return;
    swlog("p1 test 5s: %s, phase %s, %llu parts skipped on %llu Tier P vehicle runs", g_p1_mode == 2 ? "A/B" : "on",
          g_p1_on ? "ON" : "off", static_cast<unsigned long long>(g_p1_skipped.exchange(0)),
          static_cast<unsigned long long>(g_p1_vehicles.exchange(0)));
}
void log_ceiling()
{
    if (g_ceil_mode <= 0) return;
    swlog("armed ceiling 5s: %s, phase %s, %llu vehicle runs, %llu parts skipped, %llu weapon parts ran, %llu body passes skipped",
          g_ceil_mode == 2 ? "A/B" : "on", g_ceil_on ? "ON" : "off", (unsigned long long)g_ceil_vehicles.exchange(0),
          (unsigned long long)g_ceil_parts.exchange(0), (unsigned long long)g_ceil_kept.exchange(0),
          (unsigned long long)g_ceil_bodies_n.exchange(0));
}

void p1_write(uintptr_t slot, const p1_feed::Value& v); // far logic feed (below)

// p1_radar around a radar's tick (its vehicle's worker: the component is live and only this thread touches it). Before:
// hold or release its scan counter; returns whether it is held this tick. After (held): the host's values back.
bool radar_before(uintptr_t comp, bool fed)
{
    const bool held = fed && g_rf_phase && std::binary_search(g_rf_ok.begin(), g_rf_ok.end(), comp);
    const bool was = !g_rf_prev.empty() && std::binary_search(g_rf_prev.begin(), g_rf_prev.end(), comp);
    if (!held && !was) return false;
    uint32_t* const counter = reinterpret_cast<uint32_t*>(comp + g_rf_off.counter);
    const uint32_t interval = *reinterpret_cast<const uint32_t*>(comp + g_rf_off.interval);
    *counter = radar_feed::before(*counter, interval, held, was);
    (held ? g_rf_held : g_rf_released).fetch_add(1, std::memory_order_relaxed);
    return held;
}
void radar_after(uintptr_t comp)
{
    auto it = std::lower_bound(g_rf_fix.begin(), g_rf_fix.end(), comp, [](const RadarFix& f, uintptr_t c) { return f.comp < c; });
    uint64_t n = 0;
    for (; it != g_rf_fix.end() && it->comp == comp; ++it, ++n) p1_write(it->slot, it->val);
    if (n) g_rf_written.fetch_add(n, std::memory_order_relaxed);
}

thread_local bool tl_wheels_only = false;
std::atomic<uint64_t> g_wb_wheel_parts{0}, g_wb_wheel_vehicles{0};

// One vehicle, exactly as the original loop does it (re-reads counts the same way).
// Microcontrollers as jobs of their own (mc_jobs.h; "microcontrollers as jobs" below).
extern uintptr_t g_vt_mc;
struct McRan {
    uintptr_t mc;
    int vehicle; // g_veh index
    uint64_t cycles;
};
thread_local std::vector<McRan>* tl_mc_ran = nullptr; // set while this thread runs a unit whose microcontrollers are timed
mc_jobs::Jobs g_mcj;                                  // this tick's jobs: ticked apart from their vehicle
void mc_in_place(mc_jobs::Job& j);

void run_vehicle(uintptr_t entry, uintptr_t veh)
{
    bool p1_skip = false;
    if (g_p1_on && !g_cen_tier.empty()) {
        auto it = g_cen_tier.find(veh);
        p1_skip = it != g_cen_tier.end() && it->second == 1;
        if (p1_skip) g_p1_vehicles.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t p1_n = 0;
    const bool p1_fed = !g_p1c_skip.empty() && std::binary_search(g_p1c_skip.begin(), g_p1c_skip.end(), veh);
    const bool ceil = p1_fed && g_ceil_on && g_ceil_weapon;
    const bool lean = p1_fed && !g_lean.empty() && std::binary_search(g_lean.begin(), g_lean.end(), veh);
    uint64_t lean_n = 0, lean_kept = 0, lean_bodies = 0;
    uint64_t ceil_n = 0, ceil_kept = 0, ceil_bodies = 0;
    const bool fw_far = g_fw_phase && !g_fw_far.empty() && std::binary_search(g_fw_far.begin(), g_fw_far.end(), veh);
    uint64_t fw_n = 0, fw_ran = 0;
    uint64_t p1_fed_n = 0;
    class_probe::Acc* const pa = g_probe_tick ? probe_acc() : nullptr;
    class_probe::Acc* const ct = pa ? cen_acc(veh) : nullptr;
    const LogicTraceBridge* trace=g_logic_trace;
    uint32_t trace_order=0;
    VehicleAeroObserver observer = g_aero_observer.load(std::memory_order_acquire);
    if (observer) observer(veh, true);
    const Frame& f = g_f;
    const vehicle_loop::Layout& lay = g_lay;
    uint8_t sa8 = rd<uint8_t>(entry + 0x48);
    uint8_t sa0 = rd<uint8_t>(veh + lay.veh_flag);
    uint32_t bi = 0;
    do {
        uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
        float s30 = rd<float>(q_at(veh + 0x30, bi, 4));
        if (trace) trace->body(body,1);
        const uint64_t tb = pa ? __rdtsc() : 0;
        if (ceil && g_ceil_bodies) ceil_bodies++;
        else if (lean || tl_wheels_only) lean_bodies++; // nothing its weapons (or wheels) read
        else body_update(body);
        if (pa) {
            const uint64_t dt = __rdtsc() - tb;
            pa->body_cycles += dt, pa->bodies++;
            if (ct) ct->body_cycles += dt, ct->bodies++;
        }
        if (trace) trace->body(body,2);
        release_sticky();
        if (rd<uintptr_t>(body + lay.body_scene)) {
            uint32_t n = rd<uint32_t>(body + lay.body_parts + 0x10);
            for (uint32_t ci = 0; ci != n; ci++) {
                uintptr_t comp = rd<uintptr_t>(q_at(body + lay.body_parts, ci));
                const uintptr_t vt=rd<uintptr_t>(comp);
                auto tick = rd<Tick_t>(vt + lay.tick_slot);
                const bool mc_timed = tl_mc_ran && vt == g_vt_mc; // (no unit with vehicles whose parts are left out below)
                if (mc_timed)
                    if (mc_jobs::Job* job = g_mcj.find(comp)) { // it ticks as a job, on any thread
                        if (job->compared) mc_in_place(*job);
                        ++trace_order;
                        continue;
                    }
                if (tl_defer && vt == g_vt_conn && train_boundary::deferred(g_train_boundary, comp)) {
                    // its partner ticks on another thread right now: run it after the join (train_run_deferred)
                    tl_defer->push_back(train_boundary::Deferred{comp, reinterpret_cast<uintptr_t>(tick), tl_defer_vehicle,
                        static_cast<uint32_t>(tl_defer->size()), tl_trace_unit, trace_order, rd<uintptr_t>(body + lay.body_scene),
                        body + lay.body_arg6, body + lay.body_arg10, body + lay.body_arg12, s30, rd<uint32_t>(body + lay.body_arg13),
                        rd<uint32_t>(body + lay.body_arg14), sa0, sa8});
                    ++trace_order;
                    continue;
                }
                if (p1_skip && p1_class_skips(vt)) {
                    p1_n++;
                    continue;
                }
                if (p1_fed && p1_feed_skips(vt)) { // far logic feed: the host's outputs stand in for it
                    p1_fed_n++;
                    continue;
                }
                if (p1_fed && !g_mc_skip.empty() && std::binary_search(g_mc_skip.begin(), g_mc_skip.end(), comp)) {
                    g_mcs_skipped.fetch_add(1, std::memory_order_relaxed); // far MC: the host's outputs stand in
                    continue;
                }
                if (tl_wheels_only) { // elastic's skipped tick: only the wheels, which hold their spheres in place
                    if (p1_class_code(vt) != kP1Wheel) continue;
                    g_wb_wheel_parts.fetch_add(1, std::memory_order_relaxed);
                }
                if (lean) { // far armed lean: only what its shots need ticks
                    const P1Code lc = p1_class_code(vt);
                    if (far_lean::keep(lc == kP1Weapon, lc == kP1Electric, lc == kP1Rocket, lc == kP1Wheel) == far_lean::kSkip) {
                        lean_n++;
                        continue;
                    }
                    lean_kept++;
                }
                if (ceil) {
                    if (vt != g_ceil_weapon && vt != g_ceil_flares) {
                        ceil_n++;
                        continue;
                    }
                    ceil_kept++;
                }
                // far wheels from the host (wheel_feed_core.h): a wheel with a host record and a reference post takes the
                // host's spin, steering and travel and posts its sphere as the tick would; a skid, a sounding wheel or no
                // reference yet: the real tick (which becomes the reference)
                const wheel_feed::Fields* const wff = g_wf_F;
                const WfItem* wfi = nullptr;
                wheel_feed::State* wfs = nullptr;
                const double* wf_hull = nullptr;
                bool wf_check = false;
                if (g_wf_phase && wff && p1_fed && g_body_entry && !g_wf_dead.load(std::memory_order_relaxed) && fw_wheel(vt) &&
                    (wfi = wf_find(comp)) != nullptr) {
                    wfs = wf_state(comp);
                    wf_hull = reinterpret_cast<const double*>(rd<uintptr_t>(body + lay.body_scene) + 0x18);
                    const bool busy = rd<int32_t>(comp + wff->sound) != 0 || rd<uint8_t>(comp + wff->active) == 0;
                    const int32_t voxel[3] = {rd<int32_t>(comp + 0x18), rd<int32_t>(comp + 0x1c), rd<int32_t>(comp + 0x20)};
                    const bool may = wheel_feed::may_feed(*wfs, wfi->rec, busy, rd<uintptr_t>(comp + wff->sphere), f.p5,
                                                          reinterpret_cast<uintptr_t>(wf_hull),
                                                          reinterpret_cast<const float*>(body + lay.body_arg6), voxel,
                                                          wheel_feed::rigid(wf_hull));
                    if (wfi->rec.skid) g_wf_skid.fetch_add(1, std::memory_order_relaxed);
                    else if (busy) g_wf_busy.fetch_add(1, std::memory_order_relaxed);
                    else if (!wfs->have) g_wf_noref.fetch_add(1, std::memory_order_relaxed);
                    if (may) {
                        if (g_wf_mode == 3 || wheel_feed::refresh_due(g_wfc_tick, comp)) {
                            wf_check = true; // runs below and is compared; its post is the new reference
                        } else {
                            wf_apply(comp, *wff, wfi->rec, *wfs, wf_hull, f.p5);
                            wfs->fed_last = true;
                            g_wf_fed.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    }
                    if (wfs->fed_last) { // fed until now: the real tick starts a fresh contact (no anchor from before)
                        *reinterpret_cast<uintptr_t*>(comp + wff->contact) = 0;
                        wfs->fed_last = false;
                    }
                }
                const bool wsk_on = g_wsk_phase && g_body_entry && !g_wsk_dead.load(std::memory_order_relaxed) && p1_fed &&
                                    fw_wheel(vt) && g_ws_hi;
                if (fw_far && !wsk_on && fw_wheel(vt)) { // far wheels at half rate: on a skipped tick only the spin angle moves
                                                         // (settled wheels instead, when on: half rate posts no sphere)
                    if (far_wheels::skip_now(g_fw_tick, ci)) {
                        float* const angle = reinterpret_cast<float*>(comp + g_fw_off.angle);
                        *angle = far_wheels::advance(*angle, *reinterpret_cast<const float*>(comp + g_fw_off.spin));
                        fw_n++;
                        continue;
                    }
                    fw_ran++;
                }
                wheel_settle::State* wst = nullptr;
                uint32_t wsn = 0;
                uintptr_t ws_scene = 0;
                bool wsk_check = false; // this would-skip tick runs for real and is compared (self-check, 1 in 64)
                double wsk_origin[3] = {};
                if (wsk_on) {
                    wsn = g_ws_hi - uint32_t(wheel_settle::kWheelLo);
                    ws_scene = rd<uintptr_t>(body + lay.body_scene);
                    wst = wsk_state(comp);
                    if (!wfs && wheel_settle::may_skip(*wst, reinterpret_cast<const uint8_t*>(comp + wheel_settle::kWheelLo), wsn,
                                               reinterpret_cast<const uint8_t*>(ws_scene + wheel_settle::kHullLo),
                                               reinterpret_cast<const float*>(body + lay.body_arg6), s30,
                                               wheel_settle::refresh_due(g_wsk_tick, comp))) {
                        if (g_wsk_seq.fetch_add(1, std::memory_order_relaxed) % 64 != 0) {
                            wsk_replay(*wst, f.p5);
                            g_wsk_skipped.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        wsk_check = true; // runs below; it must change nothing and post the same origin
                        memcpy(wsk_origin, wst->origin, sizeof wsk_origin);
                    }
                    memcpy(tl_wsk_before, reinterpret_cast<const void*>(comp + wheel_settle::kWheelLo), wsn);
                    wst->posts = 0, wst->layout = false;
                    tl_wsk_cap = wst; // the real tick's post is recorded (body_post_detour)
                }
                if (trace) trace->component(comp,1,tl_trace_unit,trace_order);
                const bool radar_held = vt == g_rf_vt && g_rf_vt && radar_before(comp, p1_fed);
                const bool fire_probe = p1_fed && g_fire_flag && vt == g_fire_vt;
                const uint8_t fire_was = fire_probe ? rd<uint8_t>(comp + g_fire_flag) : 0;
                const bool shot_probe = p1_fed && g_shot_off && vt == g_ceil_weapon;
                const bool ws_probe = g_ws_probe && p1_fed && fw_wheel(vt) && g_ws_hi;
                uint64_t ws_in = 0, ws_pre = 0;
                if (ws_probe) {
                    const uintptr_t scene = rd<uintptr_t>(body + lay.body_scene);
                    ws_pre = ws_hash(reinterpret_cast<const void*>(comp + 8), g_ws_hi - 8);
                    ws_in = ws_hash(reinterpret_cast<const void*>(scene + 0x18), 0x98, ws_pre);
                    ws_in = ws_hash(reinterpret_cast<const void*>(body + lay.body_arg6), 12, ws_in);
                    ws_in = ws_hash(&s30, sizeof s30, ws_in);
                }
                const uint32_t shot_was = shot_probe ? rd<uint32_t>(comp + g_shot_off) : 0;
                if (wfs && !wst) {
                    tl_wf_cap.posts = 0, tl_wf_cap.layout = false, tl_wf_cap.scene = tl_wf_cap.sphere = 0;
                    tl_wsk_cap = &tl_wf_cap;
                }
                const uint64_t tc = pa || mc_timed ? __rdtsc() : 0;
                tick(comp, f.p2, f.p4, f.p6, rd<uintptr_t>(body + lay.body_scene), body + lay.body_arg6, s30, f.p5, f.p7,
                     body + lay.body_arg10, f.p8, body + lay.body_arg12, rd<uint32_t>(body + lay.body_arg13),
                     rd<uint32_t>(body + lay.body_arg14), f.p11, f.p12, f.p13, f.p14, f.p15, f.p9, sa0, sa8, f.p3, f.list, f.p19);
                if (mc_timed) tl_mc_ran->push_back({comp, tl_defer_vehicle, __rdtsc() - tc});
                if (radar_held) radar_after(comp);
                if (wfs) {
                    if (!wst) tl_wsk_cap = nullptr;
                    wf_after_real(comp, *wff, *wfs, wst ? *wst : tl_wf_cap, wf_hull, reinterpret_cast<const float*>(body + lay.body_arg6),
                                  f.p5, wf_check ? &wfi->rec : nullptr);
                }
                if (g_sph_census && g_ws_sphere && fw_wheel(vt)) {
                    const uintptr_t sph = rd<uintptr_t>(comp + g_ws_sphere);
                    std::lock_guard<std::mutex> lk(g_sph_mu);
                    g_sph_veh[sph] = veh;
                }
                if (wst) {
                    tl_wsk_cap = nullptr;
                    if (wst->scene != f.p5) wst->layout = false; // it posted elsewhere than argument 8: no replay
                    if (wsk_check) {
                        g_wsk_checks.fetch_add(1, std::memory_order_relaxed);
                        const bool same = memcmp(tl_wsk_before, reinterpret_cast<const void*>(comp + wheel_settle::kWheelLo), wsn) == 0 &&
                                          wst->posts == 1 && wst->layout && memcmp(wsk_origin, wst->origin, sizeof wsk_origin) == 0;
                        if (!same && !g_wsk_dead.exchange(true)) {
                            g_wsk_check_bad.fetch_add(1, std::memory_order_relaxed);
                            swlog("far wheels settle: a self-check's real tick changed a settled wheel; off for the session");
                        }
                    }
                    wheel_settle::record(*wst, tl_wsk_before, reinterpret_cast<const uint8_t*>(comp + wheel_settle::kWheelLo), wsn,
                                         reinterpret_cast<const uint8_t*>(ws_scene + wheel_settle::kHullLo),
                                         reinterpret_cast<const float*>(body + lay.body_arg6), s30);
                    g_wsk_ran.fetch_add(1, std::memory_order_relaxed);
                }
                if (ws_probe) {
                    const uint64_t post = ws_hash(reinterpret_cast<const void*>(comp + 8), g_ws_hi - 8);
                    const size_t sh = (comp >> 4) % kWsShards;
                    std::lock_guard<std::mutex> lk(g_ws_mu[sh]);
                    WheelSettle& w = g_ws[sh][comp];
                    g_ws_ticks.fetch_add(1, std::memory_order_relaxed);
                    if (ws_in == w.in) g_ws_hull_same.fetch_add(1, std::memory_order_relaxed);
                    if (post == ws_pre) g_ws_unchanged.fetch_add(1, std::memory_order_relaxed);
                    if (ws_in == w.in && !w.changed && ws_pre == w.out) {
                        g_ws_would.fetch_add(1, std::memory_order_relaxed);
                        if (post != ws_pre) g_ws_mismatch.fetch_add(1, std::memory_order_relaxed);
                    }
                    w.in = ws_in, w.out = post, w.changed = post != ws_pre;
                }
                if (shot_probe && shot_was != 2 && rd<uint32_t>(comp + g_shot_off) == 2)
                    (lean ? g_shot_lean : g_shot_full).fetch_add(1, std::memory_order_relaxed);
                if (fire_probe) {
                    (lean ? g_fire_rockets_lean : g_fire_rockets_full).fetch_add(1, std::memory_order_relaxed);
                    if (!fire_was && rd<uint8_t>(comp + g_fire_flag)) (lean ? g_fire_lean : g_fire_full).fetch_add(1, std::memory_order_relaxed);
                }
                if (pa) {
                    const uint64_t dt = __rdtsc() - tc;
                    pa->add(vt, dt), pa->ticked++;
                    if (ct) ct->add(vt, dt), ct->ticked++;
                    if (ct && vt == g_vt_water && ct == tl_cen[1]) cen_water_kind(comp, dt);
                }
                if (trace) trace->component(comp,2,tl_trace_unit,trace_order);
                ++trace_order;
                release_sticky();
            }
        }
        bi++;
    } while (bi < rd<uint32_t>(veh + 0x10));
    if (p1_n) g_p1_skipped.fetch_add(p1_n, std::memory_order_relaxed);
    if (lean) {
        g_lean_parts.fetch_add(lean_n, std::memory_order_relaxed);
        g_lean_kept.fetch_add(lean_kept, std::memory_order_relaxed);
        g_lean_bodies.fetch_add(lean_bodies, std::memory_order_relaxed);
    }
    if (ceil) {
        g_ceil_vehicles.fetch_add(1, std::memory_order_relaxed);
        g_ceil_parts.fetch_add(ceil_n, std::memory_order_relaxed);
        g_ceil_kept.fetch_add(ceil_kept, std::memory_order_relaxed);
        g_ceil_bodies_n.fetch_add(ceil_bodies, std::memory_order_relaxed);
    }
    if (p1_fed_n) g_p1c_parts.fetch_add(p1_fed_n, std::memory_order_relaxed);
    if (fw_n) g_fw_skipped.fetch_add(fw_n, std::memory_order_relaxed);
    if (fw_ran) g_fw_ran.fetch_add(fw_ran, std::memory_order_relaxed);
    if (observer) {
        observer(veh, false);
        // Aero can post its collected forces here through our usual queue wrappers.
        release_sticky();
    }
}

constexpr uintptr_t kZ33Patch = 0x14054993a, kZ33Body = 0x140549941, kZ33Done = 0x140549aed;
constexpr uint8_t kZ33Bytes[7] = {0x45, 0x33, 0xF6, 0x4C, 0x89, 0x75, 0xA0};
constexpr uintptr_t kBodyPass = 0x1404baf80, kWaterSample = 0x1404cb790, kRingGrow32 = 0x1408dd1f0;
using U64 = uintptr_t;
using BodyPass_t = void(__fastcall*)(U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64);
using Water_t = void(__fastcall*)(U64, U64, U64, U64, U64, U64, U64, U64);
using Grow_t = void(__fastcall*)(void* ring, uint32_t capacity); // the caller picks the capacity (z33_merge.h)
using Vcall_t = void(__fastcall*)(U64);
BodyPass_t g_body_pass = nullptr;
Water_t g_water = nullptr;
Grow_t g_grow32 = nullptr;
using Ring32 = z33::Ring32;
std::vector<Ring32> g_acc; // per vehicle index (g_veh), reused across ticks
struct Z33Frame {
    U64 list, p2, p3, p4, p5, p7, p8, p9, p10, p12, p13, p19, p20, q18;
};
Z33Frame g_z;
vehicle_loop::Zone33 g_z33l{}; // the loop as read from the code (vehicle_loop::decode_zone33): its calls and frame slots
int g_z33_ab = 0;
bool g_z33_ab_on = true;
bool g_z33_defer_vcalls = false;
int g_job = 0;                   // 0x33 while run_unit runs zone 0x33's loop
constexpr int kZ33Vts = 32;
std::atomic<uintptr_t> g_z33_vt[kZ33Vts];

void z33_note_vt(uintptr_t vt)
{
    for (int i = 0; i < kZ33Vts; i++) {
        uintptr_t cur = g_z33_vt[i].load(std::memory_order_relaxed);
        if (cur == vt) return;
        if (!cur) {
            uintptr_t expected = 0;
            if (g_z33_vt[i].compare_exchange_strong(expected, vt) || expected == vt) return;
        }
    }
}

void z33_vcalls(uintptr_t veh)
{
    class_probe::Acc* const pa = g_probe_tick ? probe_acc() : nullptr;
    class_probe::Acc* const ct = pa ? cen_acc(veh) : nullptr;
    const uint64_t t0 = pa ? __rdtsc() : 0;
    if (pa) pa->z33_pushes += rd<uint32_t>(veh + 0x60);
    if (ct) ct->z33_pushes += rd<uint32_t>(veh + 0x60);
    for (uint32_t i = 0; i < rd<uint32_t>(veh + 0x60); i++) {
        uintptr_t obj = rd<uintptr_t>(rd<uintptr_t>(veh + 0x50) + size_t((rd<uint32_t>(veh + 0x5c) + i) % rd<uint32_t>(veh + 0x58)) * 0x30 + 0x18);
        if (!obj) continue;
        uintptr_t vt = rd<uintptr_t>(obj);
        z33_note_vt(vt);
        reinterpret_cast<Vcall_t>(rd<uintptr_t>(vt + 0x28))(obj);
        release_sticky();
    }
    if (pa) {
        const uint64_t dt = __rdtsc() - t0;
        pa->z33_push += dt;
        if (ct) ct->z33_push += dt;
    }
}

struct BodyPassCall {
    uintptr_t entry, veh;
    Ring32* acc;
};
void body_pass_call(void* p)
{
    const BodyPassCall& a = *static_cast<const BodyPassCall*>(p);
    const Z33Frame& f = g_z;
    const uintptr_t veh = a.veh;
    g_body_pass(veh, f.p2, f.p3, f.p4, f.p5, veh + 0x190, f.p7, f.p8, f.p9, f.p10, veh + 0x30, f.p12, f.p13, rd<uint8_t>(veh + g_lay.veh_flag),
                rd<uint8_t>(a.entry + 0x48), f.list + 0x70, reinterpret_cast<U64>(a.acc), rd<uint32_t>(veh + 0x178), f.p19, f.p20);
}
bool g_fb_tick = false; // [client] far_body_parts acts this tick (set before zone 0x33's units run)

void run_vehicle33(uintptr_t entry, uintptr_t veh, Ring32* acc)
{
    const Z33Frame& f = g_z;
    class_probe::Acc* const pa = g_probe_tick ? probe_acc() : nullptr;
    const uint64_t t0 = pa ? __rdtsc() : 0;
    BodyPassCall bpc{entry, veh, acc};
    if (g_fb_tick && std::binary_search(g_p1c_skip.begin(), g_p1c_skip.end(), veh)) far_body_call(veh, f.p19, body_pass_call, &bpc);
    else body_pass_call(&bpc);
    release_sticky();
    const uint64_t t1 = pa ? __rdtsc() : 0;
    for (int k = 0; k < 4; k++) *reinterpret_cast<uint64_t*>(veh + 0x140 + 8 * k) = 0;
    g_water(veh, f.p12, f.p7, f.p5, f.q18, f.p10, f.p7, f.list);
    release_sticky();
    if (pa) {
        const uint64_t t2 = __rdtsc();
        pa->z33_body += t1 - t0, pa->z33_water += t2 - t1, pa->z33_vehicles++;
        if (class_probe::Acc* const ct = cen_acc(veh)) ct->z33_body += t1 - t0, ct->z33_water += t2 - t1, ct->z33_vehicles++;
    }
    if (!g_z33_defer_vcalls) z33_vcalls(veh);
}

bool eligible(uintptr_t entry, uintptr_t* veh)
{
    if (rd<int>(entry + 0x10) != 5) return false;
    uintptr_t v = rd<uintptr_t>(entry + 8);
    if (!v || rd<uint32_t>(v + 0x10) == 0 || rd<uint8_t>(entry) != 0) return false;
    *veh = v;
    return true;
}

CRITICAL_SECTION g_world_cs;
SRWLOCK g_world_lock = SRWLOCK_INIT;
bool g_reader_lock = false;
constexpr int kLockSpin = 4000;
enum LockMode { kUnlocked, kShared, kExclusive };
thread_local LockMode tl_mode = kUnlocked;
thread_local int tl_count = 0;
thread_local bool tl_par = false; // this thread runs vehicle units of a grouped / parallel phase
thread_local int tl_vehicle = -1; // index of the vehicle this thread is running
struct WrapFrame {
    uintptr_t ret;
    int sink;
    bool sticky;
    uint64_t t0;
    bool nolock = false; // a microcontroller onTick running without the lock (lua_gate.h)
    uintptr_t token = 0;  // a Lua VM token this frame holds (dropped when it leaves)
    bool token_only = false; // holds only a VM token, no lock (a Lua entry on a thread that isn't under the lock)
};
constexpr int kMaxDepth = 64;
thread_local WrapFrame tl_frames[kMaxDepth];
thread_local int tl_depth = 0;
thread_local bool tl_sticky = false; // this thread keeps one lock count until its current tick returns
thread_local uint64_t tl_sticky_t0 = 0;
thread_local int tl_sticky_sink = 0;
// A wrapped call's return address is swapped for this stub (push_token_frame, lua_enter_unlocked, vl_sink_enter); the
// real one waits in tl_frames. Windows' frame walk can't get past such a frame (vehicle_stubs::post_stub): a fault in
// a wrapped function still ends the game without a log line. Known gap, kept until the wrappers get a real frame.
uint8_t* g_post_stub = nullptr;
void* g_tramps[kNumSinks];
uintptr_t g_world_lo = 0, g_world_hi = 0; // the world object (set per tick in read_frame)
constexpr uintptr_t kWorldFromList = 0x16a68, kWorldSize = 845799;
uintptr_t g_vt_game = 0;

std::atomic<uint64_t> g_sink_calls[kNumSinks], g_sink_cycles[kNumSinks], g_sticky_by_sink[kNumSinks], g_sticky_n_by_sink[kNumSinks], g_upgrades_by_sink[kNumSinks];
std::atomic<uint64_t> g_wait_cycles{0}, g_overflow{0}, g_sticky_holds{0}, g_sticky_cycles{0}, g_cond_free{0}, g_shared_calls{0}, g_upgrades{0};
bool g_profile_waits = false;
std::atomic<uint64_t> g_sink_wait_cycles[kNumSinks], g_sink_waits[kNumSinks];

void record_wait(int sink, uint64_t cycles)
{
    g_wait_cycles += cycles;
    if (g_profile_waits) {
        g_sink_wait_cycles[sink].fetch_add(cycles, std::memory_order_relaxed);
        g_sink_waits[sink].fetch_add(1, std::memory_order_relaxed);
    }
}

// Known shared queues: count before / after each outermost locked call, attributed to the running vehicle.
struct Queue {
    const char* name;
    uintptr_t header; // 0 = unknown this tick
    uint32_t before;  // count at the start of the loop
    uint64_t tracked; // appended under the lock this tick
    uint32_t at_enter;
};
// The physics event queue, the rings decoded from the code that appends to them (queue_code.h), and the projectile and
// old audio queues, counted only before 1.15.28 (offsets checked by hand on those builds).
enum {
    kQPhysics,
    kQDecoded,
    kQProjectile = kQDecoded + queue_code::kNumQueues,
    kQWeapon18,
    kQWeapon30,
    kQAudio,
    kNumQueues
};
Queue g_queues[kNumQueues] = {{"physics events"}};
const char* const kOldQueueNames[] = {"projectile (arg14)", "weapon (arg14+0x18)", "weapon (arg14+0x30)", "audio (arg10+0x10)"};
static_assert(kNumQueues - kQProjectile == sizeof kOldQueueNames / sizeof kOldQueueNames[0], "one name per old queue");
uint32_t g_qoff[queue_code::kNumQueues] = {}; // the decoded rings' offsets on this build, 0 = not counted
struct Posted {
    int vehicle;
    uint32_t n;
};
std::vector<Posted> g_posted; // physics events appended per outermost locked call, in lock order

uint32_t q_count(const Queue& q) { return q.header ? rd<uint32_t>(q.header + 0x10) : 0; }

bool in_world(uintptr_t a) { return a - g_world_lo < g_world_hi - g_world_lo; }

uintptr_t sink_arg(const uintptr_t* ret_slot, int n);

constexpr uintptr_t kSensorScan = 0x14090a290;
struct Snap {
    uintptr_t src = 0;
    struct {
        const uintptr_t* data;
        uint32_t cap, head, count, pad;
    } hdr{};
    std::vector<uintptr_t> buf, good; // good: buf without dead sources, only when there are any
};
bool g_snap_on = true;
constexpr int kMaxSnaps = 32;
Snap g_snaps[kMaxSnaps];
int g_nsnaps = 0;
std::mutex g_snap_mx;
sensor_lists::Known g_snap_known{kMaxSnaps}; // list addresses seen by the scan (guarded by g_snap_mx)
std::atomic<uint64_t> g_snap_hits{0}, g_snap_misses{0};
uint64_t g_snap_ticks = 0, g_snap_grown = 0, g_snap_changed = 0, g_snap_logged = 0, g_snap_dead = 0, g_snap_dead_logged = 0;
int g_sensor_sink = -1;

bool copy_ring(uintptr_t src, Snap& sn)
{
    __try {
        auto data = rd<const uintptr_t*>(src);
        uint32_t cap = rd<uint32_t>(src + 8), head = rd<uint32_t>(src + 0xc), count = rd<uint32_t>(src + 0x10);
        if (count > cap || cap > (1u << 24) || (count && !data)) return false;
        sn.buf.resize(count);
        for (uint32_t i = 0; i < count; i++) sn.buf[i] = data[(head + i) % cap];
        sn.src = src;
        sn.hdr = {sn.buf.data(), std::max(1u, count), 0, count, 0};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void drop_dead_sources(Snap& sn)
{
    size_t dead = 0;
    for (uintptr_t source : sn.buf) dead += !sensor_source_ok(source);
    if (!dead) return;
    sn.good.clear();
    for (uintptr_t source : sn.buf) {
        if (sensor_source_ok(source)) {
            sn.good.push_back(source);
        } else if (g_snap_dead_logged++ < 20) {
            swlog("vehicle logic: sensor source %llx in list %llx has a dead character owner; left out of this tick's scan",
                  static_cast<unsigned long long>(source), static_cast<unsigned long long>(sn.src));
        }
    }
    sn.hdr = {sn.good.data(), std::max(1u, static_cast<uint32_t>(sn.good.size())), 0, static_cast<uint32_t>(sn.good.size()), 0};
    g_snap_dead += dead;
}

// Loop thread, before the workers start.
void snapshot_sensor_lists()
{
    g_nsnaps = 0;
    if (!g_snap_on) return;
    std::lock_guard<std::mutex> lk(g_snap_mx);
    g_snap_known.keep(in_world);
    for (uintptr_t a : g_snap_known.lists())
        if (g_nsnaps < kMaxSnaps && copy_ring(a, g_snaps[g_nsnaps])) drop_dead_sources(g_snaps[g_nsnaps++]);
    g_snap_ticks++;
}

// Loop thread, after the workers finished: did any copied list change while the copies were in use?
void check_sensor_lists()
{
    for (int i = 0; i < g_nsnaps; i++) {
        const Snap& sn = g_snaps[i];
        Snap live;
        if (!copy_ring(sn.src, live)) continue;
        if (live.buf == sn.buf) continue;
        bool prefix = live.buf.size() >= sn.buf.size() && std::equal(sn.buf.begin(), sn.buf.end(), live.buf.begin());
        (prefix ? g_snap_grown : g_snap_changed)++;
        if (!prefix && g_snap_logged++ < 10)
            swlog("vehicle logic: sensor source list %llx changed during the loop (%zu -> %zu entries, not just appended)",
                  static_cast<unsigned long long>(sn.src), sn.buf.size(), live.buf.size());
    }
}

// vl_sink_enter for the sensor scan: true = handled (runs on a copy, unlocked).
bool sensor_scan_unlocked(uintptr_t* ret_slot)
{
    uintptr_t list = ret_slot[-3];
    if (in_world(sink_arg(ret_slot, 7))) return false; // writes into the world: the normal exclusive path
    for (int i = 0; i < g_nsnaps; i++)
        if (g_snaps[i].src == list) {
            ret_slot[-3] = reinterpret_cast<uintptr_t>(&g_snaps[i].hdr);
            g_snap_hits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    g_snap_misses.fetch_add(1, std::memory_order_relaxed);
    if (in_world(list)) {
        std::lock_guard<std::mutex> lk(g_snap_mx);
        g_snap_known.add(list);
    }
    return false;
}

// Appends to the known queues since the lock was taken (called right before its last release).
void count_appends()
{
    for (int i = 0; i < kNumQueues; i++) {
        Queue& q = g_queues[i];
        uint32_t now = q_count(q);
        if (now > q.at_enter) {
            q.tracked += now - q.at_enter;
            if (i == kQPhysics) g_posted.push_back(Posted{tl_vehicle, now - q.at_enter});
        }
    }
}

// SRW locks go to sleep almost at once; spin first like the critical section does.
template <typename Try>
bool spin_try(Try try_fn)
{
    for (int i = 0; i < kLockSpin; i++) {
        if (try_fn()) return true;
        _mm_pause();
    }
    return false;
}

void acquire_exclusive_raw(int sink)
{
    uint64_t t0 = __rdtsc();
    if (!g_reader_lock) {
        if (!TryEnterCriticalSection(&g_world_cs)) {
            EnterCriticalSection(&g_world_cs);
            record_wait(sink, __rdtsc() - t0);
        }
    } else if (!TryAcquireSRWLockExclusive(&g_world_lock)) {
        if (!spin_try([] { return TryAcquireSRWLockExclusive(&g_world_lock) != 0; })) AcquireSRWLockExclusive(&g_world_lock);
        record_wait(sink, __rdtsc() - t0);
    }
    for (Queue& q : g_queues) q.at_enter = q_count(q); // only exclusive holders append
}

void lock_acquire(bool exclusive, int sink)
{
    exclusive = exclusive || !g_reader_lock;
    if (tl_mode == kUnlocked) {
        if (exclusive) {
            acquire_exclusive_raw(sink);
            tl_mode = kExclusive;
        } else {
            uint64_t t0 = __rdtsc();
            if (!TryAcquireSRWLockShared(&g_world_lock)) {
                if (!spin_try([] { return TryAcquireSRWLockShared(&g_world_lock) != 0; })) AcquireSRWLockShared(&g_world_lock);
                record_wait(sink, __rdtsc() - t0);
            }
            tl_mode = kShared;
        }
        tl_count = 1;
        return;
    }
    if (exclusive && tl_mode == kShared) {
        // no in-place upgrade: drop the shared hold (a reader appended nothing) and wait for the exclusive one;
        // the outer reader frames then run on under the exclusive lock until the count drops to 0
        g_upgrades++;
        g_upgrades_by_sink[sink].fetch_add(1, std::memory_order_relaxed);
        ReleaseSRWLockShared(&g_world_lock);
        acquire_exclusive_raw(sink);
        tl_mode = kExclusive;
    }
    tl_count++;
}

void lock_release()
{
    if (--tl_count) return;
    if (tl_mode == kExclusive) {
        count_appends();
        if (g_reader_lock) ReleaseSRWLockExclusive(&g_world_lock);
        else LeaveCriticalSection(&g_world_cs);
    } else {
        ReleaseSRWLockShared(&g_world_lock);
    }
    tl_mode = kUnlocked;
}

uintptr_t sink_arg(const uintptr_t* ret_slot, int n) { return n <= 4 ? ret_slot[-n] : ret_slot[n]; }

constexpr uintptr_t kLuaCaller = 0x1403894d0, kLuaHttpTail = 0x1402e4d40; // both wrapped sinks (vehicle_*sinks.inc)
struct LuaObs {
    uintptr_t addr;
    uint16_t l_offset; // where the sink's object keeps the lua_State
};
const LuaObs kLuaObs[] = {
    {0x1401e1e80, 8},     {0x1401e1eb0, 8},
    {0x1402e4cb0, 8},     {0x1402e5230, 8},     {0x1402e5c40, 8},
    {0x14032be50, 8},     {0x14032c8d0, 8},
    {0x1403892d0, 0x668}, {0x140389410, 0x668}, {0x1403896c0, 0x668}, {0x1403897d0, 0x668},
};
bool g_lua_on = false;
int g_lua_sink = -1, g_http_tail_sink = -1;
uintptr_t g_lua_hook = 0, g_lua_alloc = 0;
std::atomic<int> g_lua_active{0}; // threads inside an unlocked onTick (gates the C-function check)
thread_local bool tl_lua = false;
thread_local uintptr_t tl_lua_L = 0, tl_lua_G = 0;
thread_local int tl_nolock_frames = 0; // nolock frames on tl_frames (0 or 1)
std::atomic<uint64_t> g_lua_free{0}, g_lua_free_cycles{0}, g_lua_went_locked{0}, g_lua_foreign{0}, g_lua_pre_locked{0},
    g_lua_conflicts{0}, g_lua_tail_locked{0}, g_lua_other_conflicts{0}, g_lua_life_calls{0}, g_lua_life_during{0};
std::atomic<bool> g_lua_kill{false}; // a conflict that couldn't be serialized: unlocked Lua goes off before the next tick
constexpr int kLuaLockFns = 32; // which C functions made scripts take the lock: the first 32 distinct ones
std::atomic<uintptr_t> g_lua_lock_fn[kLuaLockFns];
std::atomic<uint64_t> g_lua_lock_fn_n[kLuaLockFns], g_lua_lock_fn_other{0};
std::atomic<int> g_lua_logged{0};
uint16_t g_lua_obs_off[kNumSinks] = {};
uintptr_t g_sink_live[kNumSinks] = {};  // where each wrapped sink was hooked, and its entry stub
uint8_t* g_sink_stub[kNumSinks] = {};
void* g_tramp_seen[kNumSinks] = {};     // the "original" last found outside every module (a MinHook trampoline)
HMODULE g_core_module = nullptr;        // the SWML core (its clock hook is the one foreign detour an audited unit may have)
uintptr_t g_clock_seen = 0;

// VM ownership: lua_tokens.h (one owner thread per VM; the waiting rule there).
void lua_conflict(int sink, uintptr_t G)
{
    g_lua_other_conflicts.fetch_add(1, std::memory_order_relaxed);
    const bool first = !g_lua_kill.exchange(true);
    if (g_lua_logged.fetch_add(1) < 20)
        swlog("vehicle logic: %s entered Lua VM %llx while another thread used it, and this thread can't wait (it holds the lock or"
              " another VM); unlocked Lua switches off before the next tick", kSinks[sink].name, static_cast<unsigned long long>(G));
    if (first) swml_report_fault(swml(), swml_self());
}

// the token for a Lua entry on VM G: G if this call took it (its frame drops it), 0 if this thread already owns it, G is
// unknown, or it couldn't be taken (then a conflict is reported)
uintptr_t lua_token_for_call(uintptr_t G, int sink)
{
    if (!G) return 0;
    bool waited = false;
    const lua_tokens::State t = lua_tokens::take_or_wait(G, tl_mode == kUnlocked && !lua_tokens::tl_held, &waited);
    if (waited) g_lua_conflicts.fetch_add(1, std::memory_order_relaxed); // waits: two threads wanted one VM
    if (t == lua_tokens::kBusy || t == lua_tokens::kFull) lua_conflict(sink, G);
    return t == lua_tokens::kTaken ? G : 0;
}

// a token-only frame (no lock): the call returns through the post stub, which drops the token
bool push_token_frame(uintptr_t* ret_slot, int sink, uintptr_t token)
{
    if (tl_depth >= kMaxDepth) return false;
    WrapFrame fr{*ret_slot, sink, false, __rdtsc()};
    fr.token = token;
    fr.token_only = true;
    tl_frames[tl_depth++] = fr;
    tl_nolock_frames++; // holds no lock: "no locked frame below" stays true for what it calls
    *ret_slot = reinterpret_cast<uintptr_t>(g_post_stub);
    return true;
}

uintptr_t lua_state_of(uintptr_t obj, uint16_t off)
{
    __try {
        const uintptr_t L = rd<uintptr_t>(obj + off);
        return L ? rd<uintptr_t>(L + 0x18) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// --- after every hook is on: the executed code is still the audited code ----------------------------------------
HMODULE module_of(uintptr_t a)
{
    HMODULE h = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(a), &h) ? h : nullptr;
}

// sink i's hook is live and this mod's wrapper is the newest detour on it; `alone`: and what it calls on is MinHook's
// trampoline (the game code), not another mod's detour - that one would run inside an unlocked onTick
bool own_hook(int i, bool alone)
{
    if (i < 0 || !g_sink_live[i] || lua_gate::hook_target(g_sink_live[i]) != reinterpret_cast<uintptr_t>(g_sink_stub[i])) return false;
    if (!alone || g_tramps[i] == g_tramp_seen[i]) return true;
    if (module_of(reinterpret_cast<uintptr_t>(g_tramps[i]))) return false;
    g_tramp_seen[i] = g_tramps[i];
    return true;
}

// in a loaded image (MinHook's trampolines are private memory); VirtualQuery doesn't take the loader lock
bool in_image(uintptr_t a)
{
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(reinterpret_cast<const void*>(a), &mbi, sizeof mbi) && mbi.Type == MEM_IMAGE;
}

const char* g_hook_why = nullptr; // why lua_hook_ok refused a clock detour (logged by lua_post_check)

bool lua_hook_ok(uintptr_t unit, uintptr_t detour, lua_gate::Clock which)
{
    // each clock unit has exactly one accepted foreign detour: the core's on the game clock, the SDK flight-pass
    // timer detour on the game timer. Neither is accepted on the other unit.
    if (which == lua_gate::Clock::clock) {
        if (detour == g_clock_seen) return true;
        if (g_core_module && module_of(detour) == g_core_module) {
            g_clock_seen = detour;
            return true;
        }
        g_hook_why = "the game clock is hooked by code outside the SWML core";
        return false;
    }
    if (which == lua_gate::Clock::timer) {
        // checked every tick: its next hop and key are other mods' variables
        const char* why = lua_clock_hook::check(detour, unit, &in_image, &lua_gate::audited);
        if (!why) return true;
        g_hook_why = why;
        return false;
    }
    for (int i = 0; i < kNumSinks; i++) {
        if (g_sink_live[i] != unit) continue;
        if(detour!=reinterpret_cast<uintptr_t>(g_sink_stub[i])||!own_hook(i,false)) return false;
        if(own_hook(i,true)) return true;
        uintptr_t push=0,next=0;
        if(kSinks[i].kind==kQueue&&hull_tasks_push_hook(unit,&push,&next)&&reinterpret_cast<uintptr_t>(g_tramps[i])==push) {
            const char* why=lua_clock_hook::own_alone(push,unit,push,next,&in_image);
            if(!why) return true;
            g_hook_why=why;
        }
        return false;
    }
    // this mod's own detours, each alone on its unit: _aligned_free (render_scratch.cpp, or render_mt.cpp with
    // scratch_buffers=0), the sprintf routing stub (fast_format.cpp) and the string capacity check (serialize.cpp)
    using OwnHook = bool (*)(uintptr_t*, uintptr_t*);
    for (OwnHook own_hook_of : {&scratch_free_hook, &rp_free_hook, &fast_format_hook, &string_capacity_hook}) {
        uintptr_t own = 0, next = 0;
        if (!own_hook_of(&own, &next) || detour != own) continue;
        const char* why = lua_clock_hook::own_alone(detour, unit, own, next, &in_image);
        if (!why) return true;
        g_hook_why = why;
        return false;
    }
    return false;
}

// lua_post_check, once unlocked Lua goes off: every refused unit, with game-relative addresses and the detour's module
void note_refused(uintptr_t at, uintptr_t detour, const char* why)
{
    char where[MAX_PATH] = "private memory";
    uintptr_t off = detour;
    if (HMODULE m = detour ? module_of(detour) : nullptr) {
        char path[MAX_PATH] = {};
        if (GetModuleFileNameA(m, path, MAX_PATH)) {
            const char* name = strrchr(path, '\\');
            snprintf(where, sizeof where, "%s", name ? name + 1 : path);
        }
        off = detour - reinterpret_cast<uintptr_t>(m);
    }
    swlog("vehicle logic: Lua unlocked: refused at game+%llx: %s%s%s; detour %s+%llx", static_cast<unsigned long long>(at - game_base()),
          why, g_hook_why ? "; " : "", g_hook_why ? g_hook_why : "", detour ? where : "none", static_cast<unsigned long long>(off));
    g_hook_why = nullptr;
}

// update thread, before the loop's units run (no Lua entry in flight). false = unlocked Lua must go off (logged)
bool lua_post_check()
{
    const char* why = nullptr;
    uintptr_t at = 0;
    g_hook_why = nullptr;
    if (!own_hook(g_lua_sink, true) || !own_hook(g_http_tail_sink, true)) {
        why = "the onTick caller / HTTP tail wrapper isn't live, or another detour shares its function";
        at = g_sink_live[own_hook(g_lua_sink, true) ? g_http_tail_sink : g_lua_sink];
    }
    for (int i = 0; !why && i < kNumSinks; i++)
        if (g_lua_obs_off[i] && !own_hook(i, false)) {
            why = "a Lua entry wrapper isn't live, or another mod's detour runs before it";
            at = g_sink_live[i];
        }
    if (!why) {
        uintptr_t window = 0;
        const uint8_t* bytes = nullptr;
        size_t size = 0;
        if (!lua_tick::installed_window(&window, &bytes, &size)) window = 0;
        why = lua_gate::recheck(&lua_hook_ok, window, bytes, size, &at);
        if (why) {
            // the same pass again, logging every refused unit (one session shows all of them, not only the first)
            g_hook_why = nullptr;
            uintptr_t first = 0;
            lua_gate::recheck(&lua_hook_ok, window, bytes, size, &first, &note_refused);
            g_hook_why = nullptr;
        }
    }
    if (!why) return true;
    swlog("vehicle logic: Lua unlocked: off (%s%s%s, at game+%llx); microcontroller Lua stays under the lock", why,
          g_hook_why ? "; " : "", g_hook_why ? g_hook_why : "", static_cast<unsigned long long>(at ? at - game_base() : 0));
    return false;
}

bool lua_enter_unlocked(uintptr_t* ret_slot, int sink, uintptr_t G, uintptr_t* token)
{
    *token = 0;
    if (tl_depth >= kMaxDepth) {
        // no frame left (the caller goes sticky): nothing could drop a token; only check nobody else is in this VM
        if (G) {
            const lua_tokens::State t = lua_tokens::take(G);
            if (t == lua_tokens::kTaken) lua_tokens::drop(G); // free: give it straight back
            else if (t != lua_tokens::kOwn) lua_conflict(sink, G);
        }
        return false;
    }
    *token = lua_token_for_call(G, sink);
    if (!G) {
        g_lua_pre_locked.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (tl_mode != kUnlocked || tl_lua || !*token) return false; // under the lock already, or an outer frame owns the VM
    const uintptr_t comp = ret_slot[-1];
    const uintptr_t L = rd<uintptr_t>(comp + 0x668);
    const uintptr_t hook = L ? rd<uintptr_t>(L + 0xa8) : 0;
    if (rd<uintptr_t>(G) != g_lua_alloc || rd<uintptr_t>(G + 0xc8) != L || (hook && hook != g_lua_hook)) {
        g_lua_pre_locked.fetch_add(1, std::memory_order_relaxed);
        return false; // locked, still holding the token
    }
    tl_lua = true;
    tl_lua_L = L;
    tl_lua_G = G;
    g_lua_active.fetch_add(1, std::memory_order_relaxed); // read by this thread's own checks (program order)
    WrapFrame fr{*ret_slot, sink, false, __rdtsc(), true};
    fr.token = *token;
    *token = 0; // the nolock frame owns it now
    tl_frames[tl_depth++] = fr;
    tl_nolock_frames++;
    *ret_slot = reinterpret_cast<uintptr_t>(g_post_stub);
    return true;
}

void lua_leave_unlocked(const WrapFrame& fr)
{
    tl_nolock_frames--;
    tl_lua = false;
    tl_lua_L = tl_lua_G = 0;
    g_lua_active.fetch_sub(1, std::memory_order_relaxed);
    g_lua_free.fetch_add(1, std::memory_order_relaxed);
    g_lua_free_cycles.fetch_add(__rdtsc() - fr.t0, std::memory_order_relaxed);
}

void lua_note_lock_fn(uintptr_t f)
{
    for (int i = 0; i < kLuaLockFns; i++) {
        uintptr_t cur = g_lua_lock_fn[i].load(std::memory_order_relaxed);
        if (!cur && g_lua_lock_fn[i].compare_exchange_strong(cur, f)) cur = f;
        if (cur == f) {
            g_lua_lock_fn_n[i].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_lua_lock_fn_other.fetch_add(1, std::memory_order_relaxed);
}

// Scripts whose microcontroller stays in its vehicle's order (mc_jobs.h): they drew a random number, or called something that
// isn't on lua_gate's list. By VM, with the loop they did it in.
uintptr_t g_mc_random = 0, g_mc_randomseed = 0; // 0: no microcontroller with a script is a job
std::mutex g_mc_order_mx;
std::unordered_map<uintptr_t, uint64_t> g_mc_order_vm;
thread_local uintptr_t tl_mc_order_vm = 0;
thread_local uint64_t tl_mc_order_pass = 0;
void mc_note_order_call(uintptr_t L)
{
    if (tl_mc_order_vm == L && tl_mc_order_pass == g_bp_pass_no) return;
    tl_mc_order_vm = L, tl_mc_order_pass = g_bp_pass_no;
    std::lock_guard<std::mutex> lk(g_mc_order_mx);
    g_mc_order_vm[L] = g_bp_pass_no;
}

// Before every Lua C function call while g_lua_active != 0 (lua_gate::patch)
extern "C" void __fastcall vl_lua_cfunc(uintptr_t L, uintptr_t f)
{
    if (!tl_lua || tl_mode != kUnlocked) return; // not an unlocked onTick, or the lock is held already
    if (L == tl_lua_L && lua_gate::allowed(f)) {
        if (f == g_mc_random || f == g_mc_randomseed) mc_note_order_call(L);
        return;
    }
    if (g_mc_random) mc_note_order_call(tl_lua_L);
    // fail closed: the rest of this component tick under the lock
    lock_acquire(true, g_lua_sink);
    tl_sticky = true;
    tl_sticky_t0 = __rdtsc();
    tl_sticky_sink = g_lua_sink;
    g_sticky_holds++;
    (L == tl_lua_L ? g_lua_went_locked : g_lua_foreign).fetch_add(1, std::memory_order_relaxed);
    lua_note_lock_fn(f);
}

constexpr uintptr_t kRadarScan = 0x140909e40;
int g_radar_sink = -1;
std::atomic<uint64_t> g_live_lists{0}, g_live_dead{0}, g_radar_copies{0};
thread_local Snap tl_live;
void scan_without_dead(uintptr_t* ret_slot)
{
    const uintptr_t list = ret_slot[-3];
    if (!in_world(list)) return;
    if (tl_par)
        for (int i = 0; i < g_nsnaps; i++)
            if (g_snaps[i].src == list) {
                ret_slot[-3] = reinterpret_cast<uintptr_t>(&g_snaps[i].hdr);
                g_radar_copies.fetch_add(1, std::memory_order_relaxed);
                return;
            }
    {
        std::lock_guard<std::mutex> lk(g_snap_mx);
        g_snap_known.add(list);
    }
    if (!copy_ring(list, tl_live)) return;
    g_live_lists.fetch_add(1, std::memory_order_relaxed);
    size_t dead = 0;
    for (uintptr_t source : tl_live.buf) dead += !sensor_source_ok(source);
    if (!dead) return; // nothing to leave out: the game reads its own list
    drop_dead_sources(tl_live);
    g_live_dead.fetch_add(dead, std::memory_order_relaxed);
    ret_slot[-3] = reinterpret_cast<uintptr_t>(&tl_live.hdr);
}

extern "C" void __fastcall vl_sink_enter(uintptr_t* ret_slot, int sink)
{
    uintptr_t token = 0;
    // the radar scan always; the logic-gate scan here when it runs outside a worker's own locking (below otherwise)
    if (sink == g_radar_sink || (sink == g_sensor_sink && (!tl_par || tl_sticky))) scan_without_dead(ret_slot);
    if (g_lua_on && (sink == g_lua_sink || g_lua_obs_off[sink])) {
        // every Lua entry, on every thread, holds its VM's token for the call (see lua_token_for_call)
        const uintptr_t G = lua_state_of(ret_slot[-1], sink == g_lua_sink ? uint16_t(0x668) : g_lua_obs_off[sink]);
        if (sink != g_lua_sink) {
            g_lua_life_calls.fetch_add(1, std::memory_order_relaxed);
            if (g_lua_active.load(std::memory_order_relaxed)) g_lua_life_during.fetch_add(1, std::memory_order_relaxed);
        }
        if (!tl_par || tl_sticky) {
            // not a vehicle worker's own locking (another thread, or this worker is sticky): token around the call only
            token = lua_token_for_call(G, sink);
            if (token && !push_token_frame(ret_slot, sink, token)) lua_tokens::drop(token);
            return;
        }
        if (sink == g_lua_sink) {
            if (lua_enter_unlocked(ret_slot, sink, G, &token)) return;
            // runs locked as before (kAlways); its frame drops the token
        } else {
            token = lua_token_for_call(G, sink); // the other Lua sinks run locked as before; their frame drops it
        }
    }
    if (!tl_par || tl_sticky) return; // tl_sticky: the exclusive lock is held until the tick returns already
    bool force_exclusive = false;
    if (g_lua_on) {
        if (sink == g_lua_sink) {
        } else if (sink == g_http_tail_sink && tl_lua) {
            const uintptr_t script = ret_slot[-1];
            if (!rd<uint32_t>(script + 0x38) && !rd<uint32_t>(script + 0x50)) return;
            g_lua_tail_locked.fetch_add(1, std::memory_order_relaxed);
            force_exclusive = true;
        }
    }
    if (token) force_exclusive = true; // a Lua entry that holds a token: always a locked frame (it drops the token)
    if (g_sink_is_ray[sink] && g_ray_patched && !g_iso_lock_rays) return; // per-thread ray stack: no lock needed
    const Sink& sk = kSinks[sink];
    if (sink == g_sensor_sink && tl_mode == kUnlocked && sensor_scan_unlocked(ret_slot)) return;
    if (sink == g_sensor_sink) scan_without_dead(ret_slot); // the locked path reads the list too
    SinkKind kind = force_exclusive ? kAlways : sk.kind;
    bool exclusive = true;
    if (kind != kAlways) {
        bool world = in_world(ret_slot[-1]);
        if (kind == kWriter || kind == kReader) world = world || in_world(ret_slot[-2]) || in_world(ret_slot[-3]) || in_world(ret_slot[-4]);
        if (!world) {
            g_cond_free.fetch_add(1, std::memory_order_relaxed);
            return; // this vehicle's own queue
        }
        if (kind == kReader) {
            exclusive = sk.out_arg && in_world(sink_arg(ret_slot, sk.out_arg));
            if (!exclusive) {
                if (tl_mode != kUnlocked) return; // already covered (shared or exclusive)
                if (g_reader_lock) g_shared_calls.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // keep the lock to the end of the tick: a push helper may hand out a slot; a resize called from unlocked code
    // is followed by its caller's unlocked fill
    bool sticky = kind == kQueue || (kind == kResize && tl_depth == tl_nolock_frames); // no locked frame below: unlocked caller
    if (tl_depth >= kMaxDepth) {
        // no frame left: take the exclusive lock and keep it for the rest of the tick
        if (token) lua_tokens::drop(token); // (lua_enter_unlocked / lua_token_for_call only take one with a frame free)
        g_overflow++;
        lock_acquire(true, sink);
        tl_sticky = true;
        tl_sticky_t0 = __rdtsc();
        tl_sticky_sink = sink;
        g_sticky_holds++;
        return;
    }
    lock_acquire(exclusive, sink);
    WrapFrame fr{*ret_slot, sink, sticky, __rdtsc()};
    fr.token = token;
    tl_frames[tl_depth++] = fr;
    *ret_slot = reinterpret_cast<uintptr_t>(g_post_stub);
}

extern "C" uintptr_t __fastcall vl_sink_leave()
{
    WrapFrame fr = tl_frames[--tl_depth];
    if (fr.token) lua_tokens::drop(fr.token); // the VM call is over
    if (fr.token_only) {
        tl_nolock_frames--;
        return fr.ret;
    }
    if (fr.nolock) {
        lua_leave_unlocked(fr); // no lock to release; a lock a C function took stays tl_sticky until the tick ends
        return fr.ret;
    }
    if (tl_depth == tl_nolock_frames) {
        g_sink_calls[fr.sink].fetch_add(1, std::memory_order_relaxed);
        g_sink_cycles[fr.sink].fetch_add(__rdtsc() - fr.t0, std::memory_order_relaxed);
    }
    if (fr.sticky && !tl_sticky) {
        // a slot handed out by a world queue may still be filled by the caller: keep this lock count
        tl_sticky = true;
        tl_sticky_t0 = __rdtsc();
        tl_sticky_sink = fr.sink;
        g_sticky_holds++;
        return fr.ret;
    }
    lock_release();
    return fr.ret;
}

// After every body update / component tick: drops the lock a world-queue call kept.
inline void release_sticky()
{
    if (!tl_sticky) return;
    tl_sticky = false;
    uint64_t held = __rdtsc() - tl_sticky_t0;
    g_sticky_cycles.fetch_add(held, std::memory_order_relaxed);
    g_sticky_by_sink[tl_sticky_sink].fetch_add(held, std::memory_order_relaxed);
    g_sticky_n_by_sink[tl_sticky_sink].fetch_add(1, std::memory_order_relaxed);
    lock_release();
}

// The sink entry stubs and the post stub they return through: vehicle_stubs.h.

// A sink must start a real function: the begin of a .pdata entry that isn't a chained fragment.
bool is_function_start(uintptr_t a)
{
    DWORD64 base = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(a, &base, nullptr);
    if (!rf || base + rf->BeginAddress != a) return false;
    const uint8_t* unwind = reinterpret_cast<const uint8_t*>(base + rf->UnwindData);
    return ((unwind[0] >> 3) & 0x4) == 0; // UNW_FLAG_CHAININFO
}

struct alignas(16) RayStack {
    uint8_t bytes[0x20];
};
thread_local RayStack tl_ray_stack = {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
extern "C" void* __fastcall vl_ray_stack() { return &tl_ray_stack; }

// The ray stub (vehicle_stubs::ray_stub) calls vl_ray_stack from the patched load.

// --- units ------------------------------------------------------------------------------------------------------
struct Veh {
    uintptr_t entry, veh;
    int cost;    // components
    uint32_t id; // the game's vehicle id (object list entry +4): the same on every PC
    bool radio = false; // has a radio antenna (build_units, when antennas are looked for)
    bool armed = false; // has a weapon component (build_units, while the relevance client is on)
    float armed_reach = 0; // its parts that fire: the longest reach (client_relevance weapon_reach; INFINITY = armed_m); 0 = none
    bool weapon = false;     // armed by a weapon part (not only by flare launchers)
    float weapon_reach = 0;  // armed_reach without the flare launchers
};
std::vector<Veh> g_veh;
std::vector<int> g_parent;
using vehicle_links::Link;
uint64_t g_link_unions[3], g_rope_unresolved, g_link_by_body; // this tick
std::vector<Link> g_links;
struct McRef {
    uintptr_t mc, body;
    int vehicle;
    uint32_t body_index;
};
std::vector<McRef> g_mcs; // this tick's microcontrollers, when any may be a job
bool mc_wanted();
bool g_mc_sums = false;
std::vector<vehicle_links::BodyOwner> g_body_owner; // this tick's bodies, sorted
// Antenna vehicles run apart by default where the game's radio code is the checked code: their ticks update their own
// endpoints only, and the world exchanges the signals after the vehicle loops have finished, on one thread as always.
// Otherwise they stay one group. Connector, dock and rope unions still apply.
uintptr_t g_vt_radio = 0;
bool g_rel_on = false;
uintptr_t g_vt_weapon = 0, g_vt_flares = 0;
size_t g_def_weapon_type = 0, g_def_weapon_class = 0;
double rel_weapon_reach(int32_t type, int32_t cls) { return client_relevance::weapon_reach(type, cls, INFINITY); }
int g_pc_m = -1;
bool g_pc_on = false;
int g_dc_m = -1;
bool g_dc_on = false;
std::vector<uintptr_t> g_dc_skip;
uint32_t g_dc_tick = 0;
uint64_t g_dc_vehicles = 0, g_dc_ticks = 0;
std::atomic<uint64_t> g_dc_skipped{0};
int g_flare_mode = -1;
uint64_t g_flare_period_ms = 60000;
bool g_flare_free = false; // this tick: flare launchers don't arm
bool flares_free_now()
{
    if (g_flare_mode < 0) {
        g_flare_mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"flares_arm", 1, settings_ini())));
        g_flare_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"flares_arm_period_s", 60, settings_ini()));
        if (g_flare_mode != 1)
            swlog("lightweight client: flare launchers %s keep a vehicle running (flares are launched by the host)",
                  g_flare_mode == 2 ? "A/B: half the time don't" : "don't");
    }
    g_flare_free = g_flare_mode == 0 || (g_flare_mode == 2 && (GetTickCount64() / g_flare_period_ms) % 2 == 0);
    return g_flare_free;
}
std::vector<uint8_t> g_wb_wheels;                // per vehicle index, this tick: 1 = the elastic client thinned it (2 below):
                                                 // its wheels still tick (run_vehicle, tl_wheels_only)
std::vector<uint8_t> g_rel_frozen_veh;           // per vehicle index, this tick: 1 stopped (its link group has no reason to
                                                 // run), 2 logic thinned (skips this tick's logic only); 0 runs
std::vector<std::pair<int, uintptr_t>> g_rel_rx; // this tick's antennas: vehicle index, component (build_units)
bool rel_veh_frozen(int v) { return size_t(v) < g_rel_frozen_veh.size() && g_rel_frozen_veh[v]; }
// Every vehicle of the unit frozen this loop. From the per-vehicle flags only: a unit's own frozen flag can come back
// stale through the train splitter's saved native units.
template <class U> bool rel_unit_frozen(const U& u)
{
    if (u.vehicles.empty()) return false;
    for (int v : u.vehicles)
        if (!rel_veh_frozen(v)) return false;
    return true;
}
void rel_frozen33(uintptr_t veh, uint8_t = 1)
{
    for (int k = 0; k < 4; k++) *reinterpret_cast<uint64_t*>(veh + 0x140 + 8 * k) = 0;
}
bool g_group_radios = true;
bool g_radio_native_phase = false;
uint64_t g_radio_vehicles = 0; // this tick
int g_radio_logged = 0;
constexpr size_t kComponentState = 8;
uintptr_t g_vt_mc = 0;
uint64_t g_damaged = 0, g_damaged_mc = 0; // this tick

// --- finding what breaks a vehicle, in one session ([vehicle_logic] isolate_s) -----------------------------------------
// With isolate_s=N (and mode=parallel) the loop changes every N seconds, by the PC's clock, through the stages below:
// each adds one thing to the one before. Drive the vehicle that misbehaves and note the time it does: the "ISOLATE"
// lines in the log say which stage ran then. The stage a fault first appears in names the part responsible.
struct IsoStage {
    Mode mode;
    bool sensor_copies, lock_rays;
    const char* name;
};
const IsoStage kIso[] = {
    {kOff, false, true, "1/7 the game's own loop (nothing of this mod's)"},
    {kSerial, false, true, "2/7 this mod's loop on one thread in the game's order, no locks"},
    {kGrouped, false, true, "3/7 groups one after another on one thread, costliest first, locks on"},
    {kParallel, false, true, "4/7 several threads; raycasts and sensor scans under the lock"},
    {kParallel, false, false, "5/7 several threads; raycasts outside the lock"},
    {kParallel, true, true, "6/7 several threads; sensor scans on per-tick copies outside the lock"},
    {kParallel, true, false, "7/7 several threads; raycasts and sensor scans outside the lock (the normal setting)"},
};
constexpr int kIsoStages = sizeof kIso / sizeof kIso[0];
int g_isolate_s = 0, g_iso_stage = -1;
bool g_snap_cfg = true;
struct Unit {
    std::vector<int> vehicles; // ascending
    int cost;
    uint64_t cycles;
    int lod = 0;       // distant AI logic: 0 not eligible, 1 decimated, 2 control (compare mode)
    bool skip = false; // decimated and not its tick: not run, its impulses are replayed
    bool frozen = false; // relevance client: nobody on this PC perceives it; zones 0x32 and 0x33 don't run it this tick
    DWORD sampled_worker = 0; // written only by the worker owning this unit during a sampled batch
    std::vector<train_boundary::Deferred> deferred; // split trains: this unit's cross-chunk connector ticks, this batch
    bool mc_timed = false;
    std::vector<McRan> mc_ran;  // those that ticked in their place
};
bool g_train_defer = false; // a train split is published for this batch: cross-chunk connectors are deferred
std::vector<Unit> g_units;
std::vector<int> g_order; // units, costliest first
// [vehicle_logic] longest_first=1: on several threads the units go by the time they took in the last ticks (unit_order.h).
bool g_longest_first = true;
AbTurn g_longest_turn{"longest_first"}; // (2: on and off in turns, for measuring)
unit_order::Times g_unit_times;
std::vector<uint64_t> g_unit_expected;
void order_by_time()
{
    if (!g_unit_times.known()) return;
    g_unit_expected.resize(g_units.size());
    for (size_t i = 0; i < g_units.size(); i++) {
        const Unit& u = g_units[i];
        g_unit_expected[i] = u.vehicles.empty() ? 0 : g_unit_times.expected(g_veh[u.vehicles.front()].id, u.cost);
    }
    unit_order::longest_first(g_order, g_unit_expected);
}
void note_unit_times()
{
    for (const Unit& u : g_units)
        if (!u.vehicles.empty()) g_unit_times.note(g_veh[u.vehicles.front()].id, u.cost, u.cycles);
    g_unit_times.end_tick();
}
bool g_profile_groups = false;
std::vector<uint64_t> g_vehicle_cycles;
std::vector<int> g_unit_of;

int find(int a)
{
    while (g_parent[a] != a) a = g_parent[a] = g_parent[g_parent[a]];
    return a;
}
void unite(int a, int b)
{
    a = find(a), b = find(b);
    if (a != b) g_parent[std::max(a, b)] = std::min(a, b);
}

bool build_units()
{
    const uintptr_t vt_conn = g_vt_conn, vt_dock = g_vt_dock, vt_rope = g_vt_rope;
    const bool list_mcs = mc_wanted() || g_mc_sums;
    g_mcs.clear();
    g_links.clear();
    g_body_owner.clear();
    g_parent.resize(g_veh.size());
    int radio_first = -1;
    const uintptr_t vt_radio = g_group_radios || g_radio_native_phase || g_rel_on ? g_vt_radio : 0, vt_mc = g_vt_mc;
    const uintptr_t vt_weapon = g_rel_on ? g_vt_weapon : 0, vt_flares = g_rel_on ? g_vt_flares : 0;
    g_radio_vehicles = 0;
    g_damaged = g_damaged_mc = 0;
    g_rel_rx.clear();
    for (int v = 0; v < static_cast<int>(g_veh.size()); v++) {
        g_parent[v] = v;
        uintptr_t veh = g_veh[v].veh;
        int cost = 0;
        bool radio = false, armed = false, weapon = false;
        float reach = 0, wreach = 0;
        uint32_t nb = rd<uint32_t>(veh + 0x10);
        for (uint32_t bi = 0; bi < nb; bi++) {
            uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
            g_body_owner.push_back(vehicle_links::BodyOwner{body, v});
            const auto* components = rd<const uintptr_t*>(body + g_lay.body_parts);
            const uint32_t capacity = rd<uint32_t>(body + g_lay.body_parts + 8), head = rd<uint32_t>(body + g_lay.body_parts + 0xc);
            uint32_t nc = rd<uint32_t>(body + g_lay.body_parts + 0x10);
            cost += 1 + nc;
            if (nc && (!components || head >= capacity || nc > capacity)) return false;
            for (const auto part : physics::ring_segments(components, capacity, head, nc)) for (const uintptr_t& at : part) {
                // each one's first bytes are somewhere else in the heap: fetched while the ones before it are looked at
                constexpr ptrdiff_t kAhead = 10;
                if (part.data() + part.size() - &at > kAhead) _mm_prefetch(reinterpret_cast<const char*>((&at)[kAhead]), _MM_HINT_T0);
                const uintptr_t comp = at;
                uintptr_t vt = rd<uintptr_t>(comp);
                if (rd<uint32_t>(comp + kComponentState)) {
                    g_damaged++;
                    if (vt == vt_mc) g_damaged_mc++;
                }
                if (list_mcs && vt == vt_mc && rd<uintptr_t>(body + g_lay.body_scene)) // (else run_vehicle ticks no part of it)
                    g_mcs.push_back(McRef{comp, body, v, bi});
                if (vt == vt_conn) g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.connector), v, 0});
                else if (vt == vt_dock) g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.dock), v, 1});
                else if (vt == vt_rope) {
                    g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.rope_a), v, 2});
                    g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.rope_b), v, 2});
                } else if (vt_radio && vt == vt_radio) {
                    radio = true;
                    if (g_rel_on) g_rel_rx.emplace_back(v, comp);
                }
                else if (vt_flares && vt == vt_flares) armed = true, reach = INFINITY;
                else if (vt_weapon && vt == vt_weapon) {
                    armed = weapon = true;
                    float r = INFINITY;
                    const uintptr_t def = g_def_weapon_type && g_def_weapon_class ? rd<uintptr_t>(comp + kComponentDef) : 0;
                    if (def)
                        r = static_cast<float>(rel_weapon_reach(rd<int32_t>(def + g_def_weapon_type), rd<int32_t>(def + g_def_weapon_class)));
                    reach = std::max(reach, r);
                    wreach = std::max(wreach, r);
                }
            }
        }
        g_veh[v].cost = cost;
        g_veh[v].radio = radio;
        g_veh[v].armed = armed;
        g_veh[v].armed_reach = reach;
        g_veh[v].weapon = weapon;
        g_veh[v].weapon_reach = wreach;
        if (radio) {
            g_radio_vehicles++;
            if (radio_first < 0) radio_first = v; // lower indices are initialised: uniting here is safe
            else if (g_group_radios) unite(radio_first, v);
        }
    }
    if (g_group_radios && g_radio_vehicles >= 2 && static_cast<int>(g_radio_vehicles) > g_radio_logged) {
        g_radio_logged = static_cast<int>(g_radio_vehicles);
        swlog("vehicle logic: %d vehicles with radio antennas run as one conservative group, in the game's order",
              g_radio_logged);
    }
    std::sort(g_links.begin(), g_links.end(), [](const Link& a, const Link& b) { return a.comp < b.comp; });
    std::sort(g_body_owner.begin(), g_body_owner.end(),
              [](const vehicle_links::BodyOwner& a, const vehicle_links::BodyOwner& b) { return a.body < b.body; });
    vehicle_links::Counts lc;
    vehicle_links::unite_links(
        g_links, g_body_owner, [](uintptr_t part) { return rd<uintptr_t>(part + kPartBody); }, find, unite, lc);
    for (int k = 0; k < 3; k++) g_link_unions[k] = lc.unions[k];
    g_rope_unresolved = lc.rope_unresolved;
    g_link_by_body = lc.by_body;
    for (Unit& u : g_units) u.vehicles.clear();
    g_unit_of.assign(g_veh.size(), -1);
    int nu = 0;
    for (int v = 0; v < static_cast<int>(g_veh.size()); v++) {
        int r = find(v);
        if (g_unit_of[r] < 0) {
            g_unit_of[r] = nu++;
            if (static_cast<int>(g_units.size()) < nu) g_units.emplace_back();
            g_units[nu - 1].vehicles.clear();
            g_units[nu - 1].frozen = false;
            g_units[nu - 1].cost = 0;
        }
        Unit& u = g_units[g_unit_of[r]];
        u.vehicles.push_back(v);
        u.cost += g_veh[v].cost;
    }
    g_units.resize(nu);
    g_order.resize(nu);
    for (int i = 0; i < nu; i++) g_order[i] = i;
    std::sort(g_order.begin(), g_order.end(), [](int a, int b) { return g_units[a].cost > g_units[b].cost; });
    return true;
}

bool build_units_raw()
{
    __try {
        return build_units();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void run_unit(Unit& u)
{
    tl_trace_unit=u.vehicles.empty()?UINT32_MAX:g_veh[u.vehicles.front()].id;
    if (g_job != 0x33) u.deferred.clear();
    if (rel_unit_frozen(u)) { // lightweight client (client_relevance.h): not run in zone 0x32 or 0x33 this tick
        bool wheels = false; // the elastic client's thinned vehicles still tick their wheels (loop below)
        if (g_job != 0x33)
            for (int v : u.vehicles) wheels = wheels || (size_t(v) < g_wb_wheels.size() && g_wb_wheels[v]);
        if (!wheels) {
            if (g_job == 0x33)
                for (int v : u.vehicles) rel_frozen33(g_veh[v].veh, g_rel_frozen_veh[v]);
            u.cycles = 0;
            return;
        }
    }
    if (u.skip && g_job != 0x33) { // distant AI logic decimates zone 0x32 only
        u.cycles = 0;
        return;
    }
    uint64_t t0 = __rdtsc();
    tl_defer = g_train_defer && g_job != 0x33 ? &u.deferred : nullptr;
    tl_mc_ran = u.mc_timed && g_job != 0x33 ? &u.mc_ran : nullptr;
    for (int v : u.vehicles) {
        if (rel_veh_frozen(v)) { // lightweight client: its link group stopped; its unit runs for others (grouped radios)
            if (g_job == 0x33) rel_frozen33(g_veh[v].veh, g_rel_frozen_veh[v]);
            else if (g_rel_frozen_veh[v] == 2 && size_t(v) < g_wb_wheels.size() && g_wb_wheels[v]) {
                tl_vehicle = v;
                tl_defer_vehicle = v;
                tl_wheels_only = true;
                run_vehicle(g_veh[v].entry, g_veh[v].veh);
                tl_wheels_only = false;
                g_wb_wheel_vehicles.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        tl_vehicle = v;
        tl_defer_vehicle = v;
        const uint64_t vehicle_start = g_profile_groups && g_job != 0x33 ? __rdtsc() : 0;
        if (g_job == 0x33) run_vehicle33(g_veh[v].entry, g_veh[v].veh, &g_acc[v]);
        else run_vehicle(g_veh[v].entry, g_veh[v].veh);
        if (vehicle_start) g_vehicle_cycles[v] = __rdtsc() - vehicle_start;
    }
    release_sticky();
    tl_defer = nullptr;
    tl_mc_ran = nullptr;
    tl_defer_vehicle = -1;
    tl_vehicle = -1;
    u.cycles = __rdtsc() - t0;
}

int g_mcj_mode = 0;
uint32_t g_mcj_every = 8;    // mode 2: compared on every so many-th loop
double g_mcj_least_us = 20;  // shorter ones stay: handing one out costs about a microsecond
bool g_mcj_all = false;
                             // jobs and units in another order in every loop
const gate_closure::Closure* g_mcj_code = nullptr; // the audited build whose code this is
std::atomic<bool> g_mcj_dead{false};               // a difference, or the code changed: off for the session
bool g_mcj_compared = false;                       // this loop's jobs are compared (its times say nothing)
mc_jobs::Watch g_mcj_watch;
std::unordered_map<uintptr_t, int> g_mcj_blocks, g_mcj_nodes;
struct McCode {
    uintptr_t slot, fn;
    uint32_t size;      // 0: a script's tick, watched by lua_gate
    uint64_t hash;
};
std::vector<McCode> g_mcj_slots;
size_t g_mcj_next_code = 0;
using ScriptTick_t = void(__fastcall*)(uintptr_t block, uintptr_t arg);
ScriptTick_t g_mcj_script_next = nullptr;
uint64_t g_mcj_tsc0 = 0;
LARGE_INTEGER g_mcj_qpc0{};
struct McStats {
    uint64_t ticks = 0, planned = 0, jobs = 0, units = 0, before = 0, after = 0, job_cycles = 0, late = 0;
    uint64_t plan = 0, longest_plan = 0; // choosing them, on the update thread before the loop
    uint64_t why[mc_jobs::kWhys] = {};
};
McStats g_mcj_st; // update thread, 5 s window
std::atomic<uint64_t> g_mcj_compares{0}, g_mcj_compare_bytes{0}, g_mcj_compare_scripts{0}, g_mcj_uncompared{0};
// mode 2, the loops that aren't compared: four slots of jobs' microcontrollers are watched (mc_watch.h)
std::vector<HANDLE> g_workers; // (the pool's, below)
mc_watch::Spot g_mcj_spots[4];
int g_mcj_nspots = 0;
bool g_mcj_armed = false; // the workers' debug registers are set
uint64_t g_mcj_watched = 0, g_mcj_touched = 0, g_mcj_watched_kinds[mc_watch::kSpotKinds] = {};
std::unordered_set<uintptr_t> g_mcj_places; // every place watched so far

struct McSum {
    uint32_t vehicle = 0, age = 0, jobs = 0, compares = 0, sound = 0, why = 0;
    uint32_t moves_in = 0, moves_out = 0; // loops in which they were others than in the one before
    uint64_t pass = 0, in = 0x9e3779b97f4a7c15ull, out = 0x9e3779b97f4a7c15ull, last_in = 0, last_out = 0;
};
std::unordered_map<uintptr_t, McSum> g_mc_sum;
FILE* g_mc_sums_file = nullptr;
uint32_t g_mc_sums_every = 60;

bool mc_wanted() { return g_mcj_mode > 0 && g_mcj_code && !g_mcj_dead.load(std::memory_order_relaxed); }

void mc_off(const char* why)
{
    if (!g_mcj_dead.exchange(true)) swlog("microcontroller jobs: off for the session: %s", why);
}

const gate_closure::Fn* mc_audited(uintptr_t fn)
{
    if (!g_mcj_code || fn < game_base()) return nullptr;
    for (size_t i = 0; i < g_mcj_code->count; i++)
        if (g_mcj_code->fns[i].rva == fn - game_base()) return &g_mcj_code->fns[i];
    return nullptr;
}

// A function in memory, all of it: the table lists it unwind fragment by unwind fragment, one running on into the next. The hash is
// of the whole; size 0: it isn't in the table, or isn't the code listed there.
struct McWhole {
    uint32_t size = 0;
    uint64_t hash = 0;
};
McWhole mc_whole_function(uintptr_t fn)
{
    uintptr_t end = fn;
    while (const gate_closure::Fn* f = mc_audited(end)) {
        if (!f->size || gate_closure::fnv(reinterpret_cast<const uint8_t*>(end), f->size) != f->hash) return {};
        end += f->size;
    }
    return end == fn ? McWhole{} : McWhole{uint32_t(end - fn), gate_closure::fnv(reinterpret_cast<const uint8_t*>(fn), end - fn)};
}

// A script block's tick in mode 2: a compared tick runs the script in the job only (mc_jobs::Compare).
void __fastcall mc_script_tick(uintptr_t block, uintptr_t arg)
{
    if (mc_jobs::Compare* c = mc_jobs::tl_compare) c->script(block, [&] { g_mcj_script_next(block, arg); });
    else g_mcj_script_next(block, arg);
}

bool mc_check_slots(uintptr_t vt, std::initializer_list<int> slots, bool script)
{
    for (int s : slots) {
        const uintptr_t at = vt + uintptr_t(s) * 8, fn = rd<uintptr_t>(at);
        const uintptr_t own = script ? lua_skip_original(fn) : 0;
        const McWhole f = script ? McWhole{} : mc_whole_function(fn);
        if (script ? !mc_audited(own ? own : fn) : !f.size) return false;
        uintptr_t now = fn;
        if (script && g_mcj_mode == 2) {
            DWORD old;
            if (!VirtualProtect(reinterpret_cast<void*>(at), 8, PAGE_READWRITE, &old)) return false;
            g_mcj_script_next = reinterpret_cast<ScriptTick_t>(fn);
            *reinterpret_cast<uintptr_t*>(at) = now = reinterpret_cast<uintptr_t>(&mc_script_tick);
            VirtualProtect(reinterpret_cast<void*>(at), 8, old, &old);
        }
        g_mcj_slots.push_back(McCode{at, now, f.size, f.hash});
    }
    return true;
}
// The circuit's tick, which the microcontroller's calls and which calls itself for the groups in it: watched as well.
bool mc_check_circuit(uintptr_t tick)
{
    const auto calls = [](uintptr_t fn, uint32_t size, auto use) {
        for (uint32_t i = 0; i + 5 <= size; i++)
            if (rd<uint8_t>(fn + i) == 0xE8) use(fn + i + 5 + intptr_t(rd<int32_t>(fn + i + 1)));
    };
    McWhole circuit;
    uintptr_t at = 0;
    calls(tick, mc_whole_function(tick).size, [&](uintptr_t to) {
        const McWhole c = mc_whole_function(to);
        calls(to, c.size, [&](uintptr_t again) { if (again == to) circuit = c, at = to; });
    });
    if (!at) return false;
    g_mcj_slots.push_back(McCode{0, at, circuit.size, circuit.hash});
    return true;
}
int mc_block_class(uintptr_t vt)
{
    const auto it = g_mcj_blocks.find(vt);
    if (it != g_mcj_blocks.end()) return it->second;
    const std::string n = event_class(vt);
    static const char pre[] = "c_microprocessor_component_";
    int k = n.rfind(pre, 0) == 0 ? mc_jobs::block_of(n.substr(sizeof pre - 1)) : mc_jobs::kUnknownBlock;
    if (k != mc_jobs::kUnknownBlock && !mc_check_slots(vt, {10}, k == mc_jobs::kLuaBlock)) {
        swlog("microcontroller jobs: the tick of %s isn't the audited code; microcontrollers with it stay in their place", n.c_str());
        k = mc_jobs::kUnknownBlock;
    }
    return g_mcj_blocks[vt] = k;
}
int mc_node_class(uintptr_t vt)
{
    const auto it = g_mcj_nodes.find(vt);
    if (it != g_mcj_nodes.end()) return it->second;
    const std::string n = event_class(vt);
    static const char pre[] = "c_microprocessor_logic_node_";
    int k = n.rfind(pre, 0) == 0 ? mc_jobs::node_of(n.substr(sizeof pre - 1)) : -1;
    if (k >= 0 && !(k & 1 ? mc_check_slots(vt, {9}, false) : mc_check_slots(vt, {11, 12, 13}, false))) k = -1;
    return g_mcj_nodes[vt] = k;
}

struct McEnv { // mc_jobs::run / in_place
    uint64_t now() const { return __rdtsc(); }
    int block_kind(uintptr_t vt) const
    {
        const auto it = g_mcj_blocks.find(vt);
        return it != g_mcj_blocks.end() ? it->second : mc_jobs::kUnknownBlock;
    }
    int node_kind(uintptr_t vt) const
    {
        const auto it = g_mcj_nodes.find(vt);
        return it != g_mcj_nodes.end() ? it->second : -1;
    }
    // the call run_vehicle makes in its place
    void tick(const mc_jobs::Job& j) const
    {
        const mc_watch::Inside inside;
        const Frame& f = g_f;
        const vehicle_loop::Layout& lay = g_lay;
        const Veh& v = g_veh[size_t(j.vehicle)];
        const uintptr_t body = j.body;
        const auto fn = rd<Tick_t>(rd<uintptr_t>(j.mc) + lay.tick_slot);
        fn(j.mc, f.p2, f.p4, f.p6, rd<uintptr_t>(body + lay.body_scene), body + lay.body_arg6,
           rd<float>(q_at(v.veh + 0x30, j.body_index, 4)), f.p5, f.p7, body + lay.body_arg10, f.p8, body + lay.body_arg12,
           rd<uint32_t>(body + lay.body_arg13), rd<uint32_t>(body + lay.body_arg14), f.p11, f.p12, f.p13, f.p14, f.p15, f.p9,
           rd<uint8_t>(v.veh + lay.veh_flag), rd<uint8_t>(v.entry + 0x48), f.p3, f.list, f.p19);
        release_sticky();
    }
};

void run_mc_job(mc_jobs::Job& j)
{
    tl_vehicle = j.vehicle;
    tl_trace_unit = g_veh[size_t(j.vehicle)].id;
    McEnv env;
    mc_jobs::run(j, env);
    tl_vehicle = -1;
}

// Its vehicle has come to it, on a compared tick.
void mc_in_place(mc_jobs::Job& j)
{
    McEnv env;
    const mc_jobs::Difference d = mc_jobs::in_place(j, env, [] { SwitchToThread(); });
    if (!j.kept) {
        g_mcj_uncompared.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_mcj_compares.fetch_add(1, std::memory_order_relaxed);
    g_mcj_compare_bytes.fetch_add(j.compare.bytes(), std::memory_order_relaxed);
    g_mcj_compare_scripts.fetch_add(j.compare.scripts(), std::memory_order_relaxed);
    if (!d || g_mcj_dead.exchange(true)) return;
    static const char* const kinds[] = {" (bool)", " (number)", " (composite)", " (video)", ""};
    const char* what = d.what == 'c' ? "damage counters" : d.what == 'b' ? "block" : d.what == 'n' ? "a wire of block"
                     : d.what == 'o' ? "output slot" : "input slot";
    swlog("microcontroller jobs: DIFFERENT on vehicle %u, microcontroller at voxel %d %d %d: %s; %s %u%s +0x%x was %016llx, is %016llx."
          " Off for the session; the game's way counted on this tick",
          g_veh[size_t(j.vehicle)].id, rd<int32_t>(j.mc + 0x18), rd<int32_t>(j.mc + 0x1c), rd<int32_t>(j.mc + 0x20), d.stage, what,
          d.what == 'o' || d.what == 'i' ? d.index & 0xffff : d.index,
          d.what == 'o' || d.what == 'i' ? kinds[(d.index >> 17) % 5] : "",
          d.offset, static_cast<unsigned long long>(d.was), static_cast<unsigned long long>(d.is));
}

double mc_cycles_per_us()
{
    static double known = 0;
    if (known > 0) return known;
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    const double us = 1e6 * double(now.QuadPart - g_mcj_qpc0.QuadPart) / double(f.QuadPart);
    return us >= 100000 ? known = double(__rdtsc() - g_mcj_tsc0) / us : 0;
}

// A unit whose every part ticks as the game has it: nothing the far logic, the distant or the lightweight client leaves out.
bool mc_whole(const Unit& u)
{
    if (u.skip || u.frozen || u.vehicles.empty() || rel_unit_frozen(u)) return false;
    for (int v : u.vehicles)
        if (rel_veh_frozen(v) || std::binary_search(g_p1c_skip.begin(), g_p1c_skip.end(), g_veh[size_t(v)].veh)) return false;
    return true;
}

// Mode 2: does anybody but the microcontroller itself touch what is its own during the loop? Four places of the jobs' microcontrollers
// at a time: outputs of every kind (sound: the pointer to its samples and their number) and a wire inside the circuit, which nobody
// may touch, and an input or its damage state, which nobody may write. The workers wait now.
void mc_watch_loop(bool on)
{
    static uint32_t pick = 1;
    const auto next = [] { return (pick = pick * 1664525 + 1013904223) >> 8; };
    const auto value_of = [&](uintptr_t value, int kind) { // a place in a value of that kind, and its size
        const uint32_t words = kind == 2 || kind == 3 ? mc_jobs::kValueSize[kind] / 4 : kind == 4 ? 4 : 1;
        return std::pair<uintptr_t, uint8_t>{value + (next() % words) * 4, uint8_t(kind ? 4 : 1)};
    };
    g_mcj_nspots = 0;
    for (int tries = 0; on && tries < 32 && g_mcj_nspots < 4; tries++) {
        const uintptr_t mc = g_mcj[next() % g_mcj.size()].mc;
        const uint32_t what = next();
        if (g_mcj_nspots == 3 && what % 2) {
            g_mcj_spots[g_mcj_nspots++] = {mc + kComponentState, 4, true, mc_watch::kState};
            continue;
        }
        if (g_mcj_nspots == 2 && what % 2) { // the node a wire block hands on: written by the microcontroller's own tick only
            const uint32_t n = rd<uint32_t>(mc + mc_jobs::kWires + 0x10);
            if (!n) continue;
            const uintptr_t block = rd<uintptr_t>(q_at(mc + mc_jobs::kWires, next() % n));
            if (!rd<uint32_t>(block + mc_jobs::kOutNodes + 0x10)) continue;
            const uintptr_t node = rd<uintptr_t>(q_at(block + mc_jobs::kOutNodes, 0));
            const int k = mc_node_class(rd<uintptr_t>(node));
            if (k < 0) continue;
            const auto [at, size] = value_of(node + mc_jobs::kOutValue, k / 2);
            g_mcj_spots[g_mcj_nspots++] = {at, size, false, mc_watch::kWire};
            continue;
        }
        const bool input = g_mcj_nspots == 3;
        // (video and sound are rare: where the microcontroller has some, half of the looks)
        int kind = int(next() % 3);
        for (int k : {3, 4})
            if (next() % 2 && rd<uint32_t>(mc + mc_jobs::kSlots + uintptr_t(k * 2 + !input) * mc_jobs::kSlotRing + 0x10)) kind = k;
        const uintptr_t ring = mc + mc_jobs::kSlots + uintptr_t(kind * 2 + !input) * mc_jobs::kSlotRing;
        const uint32_t n = rd<uint32_t>(ring + 0x10);
        if (!n) continue;
        const auto [at, size] = value_of(rd<uintptr_t>(q_at(ring, next() % n)) + mc_jobs::kSlotValue, kind);
        g_mcj_spots[g_mcj_nspots++] = {at, size, input, kind + (input ? 5 : 0)};
    }
    if (!g_mcj_nspots && !g_mcj_armed) return;
    bool ok = mc_watch::start() && mc_watch::arm(GetCurrentThread(), g_mcj_spots, g_mcj_nspots);
    for (HANDLE h : g_workers) ok = mc_watch::arm(h, g_mcj_spots, g_mcj_nspots) && ok;
    g_mcj_armed = g_mcj_nspots != 0;
    if (!ok) g_mcj_nspots = 0;
    mc_watch::g_on.store(g_mcj_nspots != 0);
}
void mc_watch_done()
{
    if (!g_mcj_nspots) return;
    mc_watch::g_on.store(false);
    mc_watch::arm(GetCurrentThread(), nullptr, 0); // the workers keep theirs until the next loop: they do nothing before it
    g_mcj_watched += uint64_t(g_mcj_nspots);
    for (int i = 0; i < g_mcj_nspots; i++) g_mcj_watched_kinds[g_mcj_spots[i].kind]++, g_mcj_places.insert(g_mcj_spots[i].at);
    g_mcj_touched += mc_watch::g_own.exchange(0);
    mc_watch::Hit hit;
    const uint64_t others = mc_watch::take(hit);
    if (!others || hit.spot < 0 || g_mcj_dead.exchange(true)) return;
    const mc_watch::Spot& spot = g_mcj_spots[hit.spot];
    swlog("microcontroller jobs: DIFFERENT: code at game+%llx %s a microcontroller's %s during the vehicle loop (%llu times on this tick)."
          " Off for the session", static_cast<unsigned long long>(hit.code - game_base()), spot.writes ? "wrote into" : "touched",
          mc_watch::kSpotNames[spot.kind], static_cast<unsigned long long>(others));
}

void mc_plan_here(bool may)
{
    g_mcj.clear();
    g_mcj.ready();
    g_mcj_compared = false;
    for (Unit& u : g_units) u.mc_timed = false, u.mc_ran.clear();
    if (g_mcj_armed && (!may || !mc_wanted())) mc_watch_loop(false); // no loop with jobs comes that would take the watch back
    if (!may || !mc_wanted() || g_unit_expected.size() != g_units.size()) return;
    const double per_us = mc_cycles_per_us();
    if (!(per_us > 0)) return;
    // the code a job runs: every slot each time, one function's bytes each time
    for (const McCode& c : g_mcj_slots)
        if (c.slot && rd<uintptr_t>(c.slot) != c.fn) return mc_off("another mod took over a microcontroller block's tick");
    if (!g_mcj_slots.empty()) {
        const McCode& c = g_mcj_slots[g_mcj_next_code++ % g_mcj_slots.size()];
        if (c.size && gate_closure::fnv(reinterpret_cast<const uint8_t*>(c.fn), c.size) != c.hash)
            return mc_off("a microcontroller block's code was changed");
    }
    g_mcj_st.ticks++;
    uint64_t total = 0, longest = 0;
    for (uint64_t e : g_unit_expected) total += e, longest = std::max(longest, e);
    const int threads = g_threads + 1;
    const uint64_t share = total / uint64_t(threads);
    for (size_t i = 0; i < g_units.size(); i++) g_units[i].mc_timed = (g_mcj_all || g_unit_expected[i] > share / 2) && mc_whole(g_units[i]);
    std::vector<mc_jobs::Candidate> all;
    for (size_t i = 0; i < g_mcs.size(); i++) {
        const int unit = g_unit_of[size_t(find(g_mcs[i].vehicle))];
        if (!g_units[size_t(unit)].mc_timed) continue;
        if (const uint64_t e = g_mcj_watch.expected(g_mcs[i].mc, g_veh[size_t(g_mcs[i].vehicle)].id)) all.push_back({unit, int(i), e});
    }
    std::vector<uint64_t> rest = g_unit_expected;
    const auto may_tick_apart = [&](int i) {
        const mc_jobs::Why why = g_mcj_watch.may(
            g_mcs[size_t(i)].mc, g_lua_on && g_mc_random && g_mc_randomseed,
            [](uintptr_t mc) { return mc_jobs::look(mc, &mc_block_class, &mc_node_class); },
            [](uintptr_t vm) -> uint64_t { // (no unit runs now)
                const auto it = g_mc_order_vm.find(vm);
                return it != g_mc_order_vm.end() ? it->second : 0;
            });
        g_mcj_st.why[why]++;
        if (g_mc_sums && why != mc_jobs::kMay) g_mc_sum[g_mcs[size_t(i)].mc].why |= 1u << why;
        return why == mc_jobs::kMay;
    };
    std::vector<mc_jobs::Candidate> chosen;
    if (!g_mcj_all) chosen = mc_jobs::choose(rest, std::move(all), threads, uint64_t(g_mcj_least_us * per_us), may_tick_apart);
    else for (const mc_jobs::Candidate& c : all)
        if (may_tick_apart(c.mc)) rest[size_t(c.unit)] -= std::min(rest[size_t(c.unit)], c.expected), chosen.push_back(c);
    if (chosen.empty()) {
        if (g_mcj_armed) mc_watch_loop(false);
        return;
    }
    g_mcj_compared = g_mcj_mode == 2 && g_bp_pass_no % g_mcj_every == 0;
    std::vector<int> units;
    for (const mc_jobs::Candidate& c : chosen) {
        const McRef& m = g_mcs[size_t(c.mc)];
        mc_jobs::Job& j = g_mcj.add();
        j.mc = m.mc, j.body = m.body, j.unit = c.unit, j.vehicle = m.vehicle, j.body_index = m.body_index, j.compared = g_mcj_compared;
        units.push_back(c.unit);
    }
    g_mcj.ready();
    if (g_mcj_mode == 2) mc_watch_loop(!g_mcj_compared);
    mc_jobs::merge(g_order, rest, chosen);
    if (g_mcj_all) {
        static std::mt19937 dice{1};
        std::shuffle(g_order.begin(), g_order.end(), dice);
    }
    std::sort(units.begin(), units.end());
    g_mcj_st.planned++;
    g_mcj_st.jobs += chosen.size();
    g_mcj_st.units += size_t(std::unique(units.begin(), units.end()) - units.begin());
    g_mcj_st.before += longest;
    uint64_t left = 0;
    for (uint64_t r : rest) left = std::max(left, r);
    for (const mc_jobs::Candidate& c : chosen) left = std::max(left, c.expected);
    g_mcj_st.after += left;
}
bool mc_plan_guarded(bool may)
{
    __try {
        mc_plan_here(may);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Update thread, before the workers start; g_order holds this loop's units.
void mc_plan(bool may)
{
    if (!g_mcj_mode) return;
    const uint64_t t0 = __rdtsc();
    const bool planned = mc_plan_guarded(may);
    const uint64_t took = __rdtsc() - t0;
    g_mcj_st.plan += took, g_mcj_st.longest_plan = std::max(g_mcj_st.longest_plan, took);
    if (planned) return;
    // a circuit exchanged under a remembered one: forget them all; if that doesn't help, it's the layout
    static int faults = 0;
    g_mcj_watch = {};
    if (++faults >= 3) mc_off("reading a microcontroller faulted");
    std::erase_if(g_order, [](int i) { return i < 0; });
    g_mcj.clear();
    g_mcj.ready();
    g_mcj_compared = false;
    for (Unit& u : g_units) u.mc_timed = false;
}

// Update thread, after the join (still counted as a worker): every job is done, g_order is the units' again.
void mc_after()
{
    if (!g_mcj_mode) return;
    mc_watch_done();
    g_mcj_nspots = 0;
    for (size_t i = 0; i < g_mcj.size(); i++) {
        mc_jobs::Job& j = g_mcj[i];
        if (j.state.load(std::memory_order_acquire) != 2) { // never seen: a job nobody took would leave the microcontroller out
            run_mc_job(j);
            g_mcj_st.late++;
        }
        const uint32_t id = g_veh[size_t(j.vehicle)].id;
        g_units[size_t(j.unit)].cycles += j.cycles;
        // (its vehicle's time as the train planner and the log know it; on a compared tick it ran in its place too)
        if (!j.compared && size_t(j.vehicle) < g_vehicle_cycles.size()) g_vehicle_cycles[size_t(j.vehicle)] += j.cycles;
        g_mcj_st.job_cycles += j.cycles;
        g_mcj_watch.note(j.mc, id, g_mcj_compared ? g_mcj_watch.expected(j.mc, id) : j.cycles, false);
    }
    if (g_mcj.size()) std::erase_if(g_order, [](int i) { return i < 0; });
    if (!mc_wanted()) return;
    for (Unit& u : g_units)
        if (u.mc_timed)
            for (const McRan& r : u.mc_ran) g_mcj_watch.note(r.mc, g_veh[size_t(r.vehicle)].id, r.cycles, true);
    g_mcj_watch.end_tick();
    if (g_bp_pass_no % 4096 == 0) std::erase_if(g_mc_order_vm, [](const auto& e) { return g_bp_pass_no - e.second > 216000; }); // an hour
}

// After the loop, before anything it put out is passed on.
void mc_sums()
{
    if (!g_mc_sums) return;
    const auto mix = [](uint64_t h, uint64_t v) { h = (h ^ v) * 0xff51afd7ed558ccdull; return h ^ h >> 32; };
    for (const McRef& m : g_mcs) {
        const uint32_t id = g_veh[size_t(m.vehicle)].id;
        McSum& e = g_mc_sum[m.mc];
        if (e.vehicle != id || e.pass + 600 < g_bp_pass_no) e = McSum{id};
        e.pass = g_bp_pass_no, e.age++;
        uint64_t now[2] = {mix(1, rd<uint32_t>(m.mc + kComponentState)), 1}; // in, out
        for (int k = 0; k < 6; k++) { // on/off, number, composite: in, out
            uint64_t& h = now[k & 1];
            mc_jobs::each(m.mc + mc_jobs::kSlots + uintptr_t(k) * mc_jobs::kSlotRing, mc_jobs::kMaxNodes, [&](uintptr_t slot) {
                const uintptr_t v = slot + mc_jobs::kSlotValue;
                if (k < 2) h = mix(h, rd<uint8_t>(v));
                else for (uint32_t o = 0; o < mc_jobs::kValueSize[k / 2]; o += 4) h = mix(h, rd<uint32_t>(v + o));
                return true;
            });
        }
        e.moves_in += now[0] != e.last_in, e.moves_out += now[1] != e.last_out;
        e.last_in = now[0], e.last_out = now[1], e.in = mix(e.in, now[0]), e.out = mix(e.out, now[1]);
        if (const mc_jobs::Job* j = g_mcj.find(m.mc)) e.jobs++, e.compares += j->compared && j->kept, e.sound += j->compared && !j->kept;
        if (e.age % g_mc_sums_every == 0)
            fprintf(g_mc_sums_file, "%u\t%d\t%d\t%d\t%u\t%016llx\t%016llx\t%u\t%u\t%u\t%u\t%u\t%u\t%u\n", id, rd<int32_t>(m.mc + 0x18), rd<int32_t>(m.mc + 0x1c),
                    rd<int32_t>(m.mc + 0x20), e.age, static_cast<unsigned long long>(e.in), static_cast<unsigned long long>(e.out), e.jobs, e.compares, e.sound,
                    e.why, rd<uint32_t>(m.mc + kComponentState), e.moves_in, e.moves_out);
    }
    if (g_bp_pass_no % 256 == 0) {
        fflush(g_mc_sums_file);
        std::erase_if(g_mc_sum, [](const auto& e) { return e.second.pass + 600 < g_bp_pass_no; });
    }
}
void mc_sums_install(const std::wstring& ini)
{
    wchar_t path[MAX_PATH] = {};
    if (!GetPrivateProfileStringW(L"lab", L"mc_sums", L"", path, MAX_PATH, ini.c_str())) return;
    g_mc_sums_file = _wfsopen(path, L"w", _SH_DENYWR);
    g_mc_sums_every = std::max(1u, GetPrivateProfileIntW(L"lab", L"mc_sums_every", 60, ini.c_str()));
    g_mc_sums = g_mc_sums_file && g_vt_mc;
    swlog("microcontroller sums: %s (lab only)", g_mc_sums ? "written" : "the file can't be written, or the class isn't known");
}

void log_mc_jobs(double cyc_ms)
{
    if (!g_mcj_mode) return;
    const McStats s = g_mcj_st;
    g_mcj_st = {};
    if (!s.ticks) return;
    const double t = double(s.ticks), p = s.planned ? double(s.planned) : 1;
    std::string stay;
    for (int w = 0; w < mc_jobs::kWhys; w++)
        if (w != mc_jobs::kMay && s.why[w]) stay += (stay.empty() ? "" : ", ") + std::to_string(s.why[w]) + " " + mc_jobs::kWhyNames[w];
    swlog("  microcontroller jobs: %.1f a tick from %.1f units (%.0f%% of the ticks), %.3f ms of work; the longest item %.3f -> %.3f ms as"
          " planned (that took %.3f ms a tick, once %.3f); kept in their place: %s; %llu done late (must be 0)",
          double(s.jobs) / t, double(s.units) / t, 100.0 * double(s.planned) / t, double(s.job_cycles) / cyc_ms / t, double(s.before) / cyc_ms / p,
          double(s.after) / cyc_ms / p, double(s.plan) / cyc_ms / t, double(s.longest_plan) / cyc_ms, stay.empty() ? "none" : stay.c_str(), static_cast<unsigned long long>(s.late));
    if (g_mcj_mode == 2)
        swlog("  microcontroller jobs compared with the game's way: %llu (%llu bytes, %llu scripts), all the same%s; %llu with sound wires not"
              " compared", static_cast<unsigned long long>(g_mcj_compares.exchange(0)),
              static_cast<unsigned long long>(g_mcj_compare_bytes.exchange(0)), static_cast<unsigned long long>(g_mcj_compare_scripts.exchange(0)),
              g_mcj_dead.load() ? " BUT ONE (see DIFFERENT above)" : "", static_cast<unsigned long long>(g_mcj_uncompared.exchange(0)));
    if (g_mcj_mode == 2) {
        std::string kinds;
        for (int k = 0; k < mc_watch::kSpotKinds; k++)
            if (const uint64_t n = std::exchange(g_mcj_watched_kinds[k], 0)) kinds += (kinds.empty() ? "" : ", ") + std::to_string(n) + " " + mc_watch::kSpotNames[k];
        swlog("  microcontroller slots watched during the loop: %llu (%s), %zu different places so far; touched %llu times by their own tick, %s",
              static_cast<unsigned long long>(std::exchange(g_mcj_watched, 0)), kinds.c_str(), g_mcj_places.size(),
              static_cast<unsigned long long>(std::exchange(g_mcj_touched, 0)),
              g_mcj_dead.load() ? "off (see DIFFERENT above)" : "never by anything else");
    }
}

void mc_install(const std::wstring& ini)
{
    g_mcj_mode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"vehicle_logic", L"mc_jobs", 1, ini.c_str())), 0, 2);
    if (!g_mcj_mode) return;
    g_mcj_every = std::max(1u, GetPrivateProfileIntW(L"vehicle_logic", L"mc_jobs_compare_every", 8, ini.c_str()));
    g_mcj_least_us = std::max(1.0, double(GetPrivateProfileIntW(L"vehicle_logic", L"mc_jobs_least_us", 20, ini.c_str())));
    g_mcj_all = GetPrivateProfileIntW(L"lab", L"mc_jobs_all", 0, ini.c_str()) != 0;
    const char* why = nullptr;
    if (g_mode != kParallel) why = "vehicle logic isn't parallel";
    else if (!g_longest_first) why = "it needs longest_first=1";
    std::vector<uint8_t> exe;
    if (!why && !exe_image::load_module(reinterpret_cast<HMODULE>(game_base()), exe)) why = "the game's EXE file couldn't be read";
    if (!why)
        for (uint32_t build : mc_jobs::kAudited)
            if (gate_closure::first_changed("mc_jobs", build, exe.data(), exe.size()) == 0) {
                for (const gate_closure::Closure& c : gate_closure::kClosures)
                    if (c.build == build && !strcmp(c.table, "mc_jobs")) g_mcj_code = &c;
                break;
            }
    if (!why && !g_mcj_code) why = "this game build's code isn't one it was proven on";
    if (!why && (!g_vt_mc || !mc_check_slots(g_vt_mc, {int(g_lay.tick_slot / 8)}, false) ||
                 !mc_check_circuit(rd<uintptr_t>(g_vt_mc + g_lay.tick_slot))))
        why = "the microcontroller's tick isn't the audited code";
    if (why) {
        g_mcj_mode = 0;
        g_mcj_code = nullptr;
        swlog("microcontroller jobs: off (%s)", why);
        return;
    }
    if (g_lua_on) g_mc_random = lua_gate::named("math.random"), g_mc_randomseed = lua_gate::named("math.randomseed");
    QueryPerformanceCounter(&g_mcj_qpc0);
    g_mcj_tsc0 = __rdtsc();
    swlog("microcontroller jobs: %s: microcontrollers over %.0f us in vehicles longer than their share tick on any thread (code of build %08x,"
          " %zu functions and tables compared)%s",
          g_mcj_mode == 2 ? "on, compared with the game's way" : "on", g_mcj_least_us, g_mcj_code->build, g_mcj_code->count,
          g_mc_random && g_mc_randomseed ? "" : "; those with scripts stay in their place (Lua runs under the lock)");
}

// --- worker pool ------------------------------------------------------------------------------------------------
std::mutex g_mu;
std::condition_variable g_cv;
uint64_t g_gen = 0;
std::atomic<int> g_next{0}, g_done{0};
unsigned g_mxcsr = 0;
// Set before waking workers, cleared after join; never changed during a batch.
bool g_train_capture_workers=false;

void run_units()
{
    const DWORD worker=g_train_capture_workers?GetCurrentThreadId():0;
    for (;;) {
        int i = g_next.fetch_add(1, std::memory_order_relaxed);
        if (i >= static_cast<int>(g_order.size())) return;
        if (g_order[i] < 0) { // ~ a microcontroller's job
            run_mc_job(g_mcj[size_t(~g_order[i])]);
            continue;
        }
        Unit& unit=g_units[g_order[i]];
        if (worker) unit.sampled_worker=worker;
        run_unit(unit);
    }
}

// Split trains: the connector ticks left out of the parallel phase, on the update thread after every worker has
// finished, in vehicle order. tl_par stays set (the caller clears it afterwards), so what they post goes through the
// usual locked sinks and is tagged with its own vehicle for the physics event re-sort.
std::vector<train_boundary::Deferred> g_train_deferred_all;
uint64_t g_train_deferred_ticks = 0;
void train_run_deferred()
{
    g_train_deferred_all.clear();
    for (Unit& u : g_units) {
        g_train_deferred_all.insert(g_train_deferred_all.end(), u.deferred.begin(), u.deferred.end());
        u.deferred.clear();
    }
    if (g_train_deferred_all.empty()) return;
    train_boundary::order(g_train_deferred_all);
    const LogicTraceBridge* trace = g_logic_trace;
    const Frame& f = g_f;
    for (const auto& d : g_train_deferred_all) {
        tl_vehicle = d.vehicle;
        tl_trace_unit = d.trace_unit;
        if (trace) trace->component(d.comp, 1, d.trace_unit, d.trace_order);
        reinterpret_cast<Tick_t>(d.tick)(d.comp, f.p2, f.p4, f.p6, d.s20, d.s28, d.s30, f.p5, f.p7, d.s48, f.p8, d.s58, d.s60, d.s68,
                                          f.p11, f.p12, f.p13, f.p14, f.p15, f.p9, d.sa0, d.sa8, f.p3, f.list, f.p19);
        if (trace) trace->component(d.comp, 2, d.trace_unit, d.trace_order);
        release_sticky();
    }
    tl_vehicle = -1;
    tl_trace_unit = UINT32_MAX;
    g_train_deferred_ticks += g_train_deferred_all.size();
}

void(__fastcall* g_seed_random)(uint32_t seed) = nullptr;

DWORD WINAPI worker_main(void*)
{
    tl_par = true;
    static std::atomic<uint32_t> workers{0};
    if (g_seed_random) g_seed_random(thread_random::seed(workers.fetch_add(1), __rdtsc()));
    uint64_t seen = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(g_mu);
            g_cv.wait(lock, [&] { return g_gen != seen; });
            seen = g_gen;
        }
        _mm_setcsr(g_mxcsr);
        run_units();
        g_done.fetch_add(1, std::memory_order_acq_rel);
    }
}

// --- stats ------------------------------------------------------------------------------------------------------
struct Stats {
    uint64_t ticks = 0, original = 0, cycles = 0, unit_cycles = 0, vehicles = 0, units = 0, largest = 0, group_cycles = 0;
    uint64_t reordered = 0, reorder_ok = 0, reorder_skipped = 0, list_changed = 0;
    uint64_t unions[3] = {}, rope_unresolved = 0, link_by_body = 0, radio_vehicles = 0, damaged = 0, damaged_mc = 0;
    uint64_t unprotected[kNumQueues] = {};
    // by distance from your character (local_player.cpp): work and vehicles per ring, in ticks where it was known
    uint64_t ring_cycles[kDistRings] = {}, ring_vehicles[kDistRings] = {}, ring_ticks = 0, ring_unplaced = 0;
    // distant AI logic ([lod] logic)
    uint64_t lod_ticks = 0, ai_vehicles = 0, group_vehicles = 0, unsafe_vehicles = 0, tainted_vehicles = 0, crew_seats = 0, seat_hits = 0, ai_scans = 0, units_decimated = 0, units_control = 0;
    uint64_t units_skipped = 0, vehicles_skipped = 0, captured = 0, replayed = 0, stash_dropped = 0, capture_failed = 0, faults = 0;
    uint64_t lod_cycles = 0;
    uint64_t no_tick = 0, host_blocked = 0, net_reports = 0, net_connected = 0, net_capable = 0;
    uint64_t client_no_set = 0, client_sets = 0, client_set_ids = 0, client_set_lag = 0;
    double speed_dec = 0, speed_ctl = 0;
    uint64_t speed_dec_n = 0, speed_ctl_n = 0;
    Mode mode = kOff;
} g_st;

int nearest_ring(const double p[3], const double (*players)[3], int n)
{
    double best = INFINITY;
    for (int i = 0; i < n; i++) {
        double dx = p[0] - players[i][0], dy = p[1] - players[i][1], dz = p[2] - players[i][2];
        best = std::min(best, dx * dx + dy * dy + dz * dz);
    }
    double d = std::sqrt(best);
    return d < 500.0 ? 0 : d < 1000.0 ? 1 : d < 2000.0 ? 2 : 3;
}

int unit_ring_raw(const Unit& u, const double (*players)[3], int np)
{
    __try {
        for (int v : u.vehicles) {
            uintptr_t veh = g_veh[v].veh;
            uint32_t nb = rd<uint32_t>(veh + 0x10);
            for (uint32_t bi = 0; bi < nb; bi++) {
                uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(veh, bi)) + g_lay.body_scene);
                if (!so) continue;
                const double* p = reinterpret_cast<const double*>(so + 0x78);
                if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) continue;
                return nearest_ring(p, players, np);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return -1;
}

void count_rings()
{
    double players[kMaxPlayers][3];
    int np = players_snapshot(players, kMaxPlayers);
    if (np <= 0) return;
    g_st.ring_ticks++;
    for (const Unit& u : g_units) {
        int k = unit_ring_raw(u, players, np);
        if (k < 0) {
            g_st.ring_unplaced += u.cycles;
            continue;
        }
        g_st.ring_cycles[k] += u.cycles;
        g_st.ring_vehicles[k] += u.vehicles.size();
    }
}
ULONGLONG g_window = 0;
uint64_t g_window_tsc = 0;

const char* mode_name(Mode m) { return m == kSerial ? "serial" : m == kGrouped ? "grouped" : m == kParallel ? "parallel" : "off"; }

void log_group_profile(double cyc_ms)
{
    if (!g_profile_groups || g_vehicle_cycles.size() != g_veh.size() || g_units.empty()) return;
    std::vector<size_t> order(g_units.size());
    uint64_t total = 0, biggest = 0;
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
        total += g_units[i].cycles;
        biggest = std::max(biggest, g_units[i].cycles);
    }
    const int workers = g_st.mode == kParallel ? g_threads + 1 : 1;
    swlog("logic groups latest tick: %.3f thread-ms, largest unit %.3f ms, ideal lower bound %.3f ms on %d threads (includes waits)",
          total / cyc_ms, biggest / cyc_ms, std::max(double(biggest), double(total) / workers) / cyc_ms, workers);
    const size_t count = std::min<size_t>(5, order.size());
    std::partial_sort(order.begin(), order.begin() + count, order.end(),
                      [](size_t a, size_t b) { return g_units[a].cycles > g_units[b].cycles; });
    for (size_t rank = 0; rank < count; ++rank) {
        const Unit& unit = g_units[order[rank]];
        std::string ids;
        for (size_t i = 0; i < std::min<size_t>(8, unit.vehicles.size()); ++i)
            ids += (i ? "," : "") + std::to_string(g_veh[unit.vehicles[i]].id);
        swlog("  logic group #%zu: %.3f ms, %zu vehicles, cost %d, member ids [%s%s]", rank + 1,
              unit.cycles / cyc_ms, unit.vehicles.size(), unit.cost, ids.c_str(), unit.vehicles.size() > 8 ? ",..." : "");
    }
    order.resize(g_veh.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    const size_t vehicles = std::min<size_t>(8, order.size());
    std::partial_sort(order.begin(), order.begin() + vehicles, order.end(),
                      [](size_t a, size_t b) { return g_vehicle_cycles[a] > g_vehicle_cycles[b]; });
    for (size_t rank = 0; rank < vehicles; ++rank) {
        const size_t v = order[rank];
        swlog("  logic vehicle #%zu: id %u, %.3f ms, cost %d", rank + 1, g_veh[v].id, g_vehicle_cycles[v] / cyc_ms, g_veh[v].cost);
    }
}

void log_lod(uint64_t t, double cyc_ms);
void count_far_work();
void log_far_work(double t, double cyc_ms);
void log_rel(double cyc_ms, double secs);
void log_census_feed(double cyc_ms, double secs);
void log_p1_feed(double cyc_ms);
void log_class_probe(double cyc_ms, const char* label);
void host_still_log(double cyc_ms);

void maybe_log(Mode m)
{
    ULONGLONG now = GetTickCount64();
    if (!g_window) {
        g_window = now;
        g_window_tsc = __rdtsc();
        g_st.mode = m;
        return;
    }
    if (now - g_window < 5000 && m == g_st.mode) return;
    double secs = (now - g_window) / 1000.0;
    double cyc_ms = double(__rdtsc() - g_window_tsc) / (secs * 1000.0);
    uint64_t t = g_st.ticks ? g_st.ticks : 1;
    if ((g_st.ticks || g_st.original) && secs > 0.5) {
        swlog("vehicle logic 5s: mode %s on %d threads, %.0f ticks/s (%.0f/s ran the original loop), loop %.2f ms/tick (work %.2f ms/tick,"
              " grouping %.3f ms), %.0f vehicles in %.0f units (largest %.0f vehicles)",
              mode_name(g_st.mode), g_st.mode == kParallel ? g_threads + 1 : 1, g_st.ticks / secs, g_st.original / secs, g_st.cycles / cyc_ms / t,
              g_st.unit_cycles / cyc_ms / t, g_st.group_cycles / cyc_ms / t, double(g_st.vehicles) / t, double(g_st.units) / t, double(g_st.largest) / t);
        if (g_st.mode >= kGrouped) log_group_profile(cyc_ms);
        log_mc_jobs(cyc_ms);
        if (g_st.mode >= kGrouped)
            swlog("  groups formed by: %.1f connector links (%.1f of them through the partner's body), %.1f dock links, %.1f rope"
                  " links, %.1f rope hooks with an unknown partner (kept together), %.1f vehicles with radio antennas (%s); raycasts %s",
                  double(g_st.unions[0]) / t, double(g_st.link_by_body) / t, double(g_st.unions[1]) / t, double(g_st.unions[2]) / t,
                  double(g_st.rope_unresolved) / t,
                  double(g_st.radio_vehicles) / t, g_radio_native_phase ? "native serial exchange after logic" : "one group",
                  !g_ray_patched ? "under the lock" : g_iso_lock_rays ? "under the lock (isolate stage)" : "in parallel (per-thread ray stack)");
        if (g_st.mode >= kGrouped && g_st.damaged)
            swlog("  damage: %.1f components in a damaged state per tick, %.1f of them microcontrollers (state 1 runs some ticks only and"
                  " zeroes its outputs on the others)",
                  double(g_st.damaged) / t, double(g_st.damaged_mc) / t);
        if (g_st.mode >= kGrouped) {
            uint64_t calls = 0, cyc = 0;
            for (int i = 0; i < kNumSinks; i++) calls += g_sink_calls[i].load(), cyc += g_sink_cycles[i].load();
            swlog("  shared systems: %.0f locked calls/tick, %.2f ms/tick under the lock, %.2f ms/tick waiting for it; physics events put back in"
                  " order: %.0f/tick (%llu ticks ok, %llu skipped)%s",
                  double(calls) / t, cyc / cyc_ms / t, g_wait_cycles.load() / cyc_ms / t, double(g_st.reordered) / t,
                  static_cast<unsigned long long>(g_st.reorder_ok), static_cast<unsigned long long>(g_st.reorder_skipped),
                  g_overflow.load() ? " (wrapper nesting overflow!)" : "");
            swlog("  world-queue calls: %.1f/tick kept the lock to the end of their tick (%.3f ms/tick held that way), %.0f/tick on a"
                  " vehicle's own queues ran unlocked; %.0f/tick read-only calls shared the lock (%.1f/tick had to switch to exclusive)",
                  double(g_sticky_holds.load()) / t, g_sticky_cycles.load() / cyc_ms / t, double(g_cond_free.load()) / t,
                  double(g_shared_calls.load()) / t, double(g_upgrades.load()) / t);
            if (g_lua_on) {
                swlog("  Lua unlocked: %.0f/tick onTick calls started without the lock (%.2f thread-ms/tick); %.1f/tick then took it for an"
                      " unaudited C function, %.1f/tick for a call on another VM; %.1f/tick ran locked from the start (VM check), %.1f/tick"
                      " HTTP tails locked; other Lua entries %.2f/tick (%.2f/tick while an unlocked onTick ran); VM token waits %llu,"
                      " conflicts %llu (both must stay 0)",
                      double(g_lua_free.exchange(0)) / t, g_lua_free_cycles.exchange(0) / cyc_ms / t, double(g_lua_went_locked.exchange(0)) / t,
                      double(g_lua_foreign.exchange(0)) / t, double(g_lua_pre_locked.exchange(0)) / t, double(g_lua_tail_locked.exchange(0)) / t,
                      double(g_lua_life_calls.exchange(0)) / t, double(g_lua_life_during.exchange(0)) / t,
                      static_cast<unsigned long long>(g_lua_conflicts.load()), static_cast<unsigned long long>(g_lua_other_conflicts.load()));
                std::vector<int> lf;
                for (int i = 0; i < kLuaLockFns; i++)
                    if (g_lua_lock_fn_n[i].load()) lf.push_back(i);
                std::sort(lf.begin(), lf.end(), [](int a, int b) { return g_lua_lock_fn_n[a].load() > g_lua_lock_fn_n[b].load(); });
                for (size_t k = 0; k < std::min<size_t>(6, lf.size()); k++) {
                    const uintptr_t f = g_lua_lock_fn[lf[k]].load();
                    const char* nm = lua_gate::name_of(f);
                    swlog("    Lua took the lock for: %6.1f/tick  %s (%llx)", double(g_lua_lock_fn_n[lf[k]].load()) / t, nm ? nm : "unnamed C function",
                          static_cast<unsigned long long>(f));
                }
                if (g_lua_lock_fn_other.load())
                    swlog("    Lua took the lock for: %6.1f/tick  other C functions", double(g_lua_lock_fn_other.load()) / t);
                for (int i = 0; i < kLuaLockFns; i++) g_lua_lock_fn_n[i] = 0;
                g_lua_lock_fn_other = 0;
            }
            if (g_snap_on)
                swlog("  sensor lists: %.0f/tick scans ran unlocked on per-tick copies, %.0f/tick locked (list not copied yet); copies"
                      " checked after the loop: %llu grew (seen next tick), %llu changed otherwise; %llu dead sources skipped",
                      double(g_snap_hits.exchange(0)) / t, double(g_snap_misses.exchange(0)) / t,
                      static_cast<unsigned long long>(g_snap_grown), static_cast<unsigned long long>(g_snap_changed), static_cast<unsigned long long>(g_snap_dead));
            swlog("  source lists read in place: radar scans on per-tick copies %.0f/tick; %.0f/tick live lists checked, %llu dead"
                  " sources left out of them (radar sink %s)",
                  double(g_radar_copies.exchange(0)) / t, double(g_live_lists.exchange(0)) / t,
                  static_cast<unsigned long long>(g_live_dead.exchange(0)), g_radar_sink >= 0 ? "found" : "MISSING");
            g_snap_grown = g_snap_changed = 0;
            std::vector<int> top;
            for (int i = 0; i < kNumSinks; i++)
                if (g_sink_cycles[i].load()) top.push_back(i);
            size_t nt = std::min<size_t>(8, top.size());
            std::partial_sort(top.begin(), top.begin() + nt, top.end(), [](int a, int b) { return g_sink_cycles[a].load() > g_sink_cycles[b].load(); });
            for (size_t k = 0; k < nt; k++)
                swlog("    %6.3f ms/tick  %7.1f calls/tick  %llx %s", g_sink_cycles[top[k]].load() / cyc_ms / t, double(g_sink_calls[top[k]].load()) / t,
                      static_cast<unsigned long long>(kSinks[top[k]].addr), kSinks[top[k]].name);
            if (g_profile_waits) {
                std::vector<int> waiting;
                for (int i = 0; i < kNumSinks; ++i)
                    if (g_sink_wait_cycles[i].load()) waiting.push_back(i);
                const size_t count = std::min<size_t>(8, waiting.size());
                std::partial_sort(waiting.begin(), waiting.begin() + count, waiting.end(),
                                  [](int a, int b) { return g_sink_wait_cycles[a].load() > g_sink_wait_cycles[b].load(); });
                for (size_t k = 0; k < count; ++k) {
                    const int i = waiting[k];
                    swlog("    wait requesting: %6.3f thread-ms/tick  %7.1f waits/tick  %llx %s",
                          g_sink_wait_cycles[i].load() / cyc_ms / t, double(g_sink_waits[i].load()) / t,
                          static_cast<unsigned long long>(kSinks[i].addr), kSinks[i].name);
                }
                for (int i = 0; i < kNumSinks; ++i) g_sink_wait_cycles[i] = 0, g_sink_waits[i] = 0;
            }
            std::vector<int> st;
            for (int i = 0; i < kNumSinks; i++)
                if (g_sticky_by_sink[i].load()) st.push_back(i);
            size_t ns = std::min<size_t>(5, st.size());
            std::partial_sort(st.begin(), st.begin() + ns, st.end(), [](int a, int b) { return g_sticky_by_sink[a].load() > g_sticky_by_sink[b].load(); });
            for (size_t k = 0; k < ns; k++)
                swlog("    held to the end of the tick after: %6.3f ms/tick  %6.1f/tick  %llx %s", g_sticky_by_sink[st[k]].load() / cyc_ms / t,
                      double(g_sticky_n_by_sink[st[k]].load()) / t, static_cast<unsigned long long>(kSinks[st[k]].addr), kSinks[st[k]].name);
            for (int i = 0; i < kNumSinks; i++)
                if (g_upgrades_by_sink[i].load())
                    swlog("    switched a reader to exclusive: %6.1f/tick  %llx %s", double(g_upgrades_by_sink[i].load()) / t,
                          static_cast<unsigned long long>(kSinks[i].addr), kSinks[i].name);
            for (int i = 0; i < kNumSinks; i++) g_sticky_by_sink[i] = 0, g_sticky_n_by_sink[i] = 0, g_upgrades_by_sink[i] = 0;
            if (g_st.list_changed)
                swlog("  note: the object list changed during the loop in %llu ticks", static_cast<unsigned long long>(g_st.list_changed));
            for (int i = 0; i < kNumQueues; i++)
                if (g_st.unprotected[i])
                    swlog("  WARNING: %llu appends to %s happened outside the lock (a function missing from vehicle_sinks.inc?)",
                          static_cast<unsigned long long>(g_st.unprotected[i]), g_queues[i].name);
            for (int i = 0; i < kNumSinks; i++) g_sink_calls[i] = 0, g_sink_cycles[i] = 0;
            g_wait_cycles = 0, g_sticky_holds = 0, g_sticky_cycles = 0, g_cond_free = 0, g_shared_calls = 0, g_upgrades = 0;
            if (g_st.ring_ticks) {
                double rt = double(g_st.ring_ticks);
                std::string line;
                for (int k = 0; k < kDistRings; k++) {
                    char buf[96];
                    snprintf(buf, sizeof buf, "%s%s %.0f vehicles %.2f ms", k ? " | " : "", kDistRingNames[k], g_st.ring_vehicles[k] / rt,
                             g_st.ring_cycles[k] / cyc_ms / rt);
                    line += buf;
                }
                swlog("  work by distance from the nearest player (per tick, %.0f%% of ticks placed): %s; no position %.2f ms", 100.0 * rt / t,
                      line.c_str(), g_st.ring_unplaced / cyc_ms / rt);
            } else {
                swlog("  work by distance: no player position known (not spawned, or the player scan isn't finding them)");
            }
            log_lod(t, cyc_ms);
            log_far_work(double(t), cyc_ms);
        }
    }
    if (g_rel_on) log_rel(cyc_ms, secs);
    host_still_log(cyc_ms);
    if (lab_census()) log_census_feed(cyc_ms, secs);
    log_p1_feed(cyc_ms);
    if (g_bp_mode) log_body_pass(cyc_ms, secs);
    g_st = Stats{};
    g_st.mode = m;
    g_window = now;
    g_window_tsc = __rdtsc();
}

// --- physics event order ---------------------------------------------------------------------------------------
std::vector<std::pair<int, uintptr_t>> g_events;

bool reorder_physics_events()
{
    Queue& q = g_queues[kQPhysics];
    if (!q.header) return false;
    uint32_t now = q_count(q);
    uint64_t sum = 0;
    for (const Posted& p : g_posted) sum += p.n;
    if (now < q.before || now - q.before != sum) return false;
    g_events.clear();
    uint32_t i = q.before;
    for (const Posted& p : g_posted)
        for (uint32_t k = 0; k < p.n; k++, i++) g_events.emplace_back(p.vehicle, rd<uintptr_t>(q_at(q.header, i)));
    std::stable_sort(g_events.begin(), g_events.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    i = q.before;
    for (const auto& e : g_events) *reinterpret_cast<uintptr_t*>(q_at(q.header, i++)) = e.second;
    g_st.reordered += sum;
    return true;
}

bool reorder_raw()
{
    __try {
        return reorder_physics_events();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

constexpr uintptr_t kGameNew = 0x140958c28, kRingPush = 0x1408f06c0;
using GameNew_t = void*(__cdecl*)(size_t);
using RingPush_t = void(__fastcall*)(uintptr_t ring, void* value);
struct FarVeh {
    bool is_far = false, crew = false, player = false, stash_ok = false;
    uint64_t ai_tick = 0, seen = 0;
    uint64_t unsafe_until = 0; // posted an event that can't be repeated (or a force on another vehicle): full logic until then
    std::vector<uint8_t> stash;
};
constexpr uint64_t kUnsafeTicks = 600;
constexpr uint64_t kAbPeriod = 1800;

constexpr uintptr_t kIsHost = 0x140ceb6ff; // byte: 1 host / single player, 0 client
uint8_t host_flag() // looked up once: a lookup goes through every ported address (3 us), and this is asked per vehicle and tick
{
    static const auto* const at = game_ptr<const volatile uint8_t*>(kIsHost);
    return *at;
}
std::atomic<int> g_net_connected{0}, g_net_capable{0};
std::atomic<uint32_t> g_net_report_at{0};
std::mutex g_set_mu;
far_logic::FarSet g_pub, g_recv; // host: published; client: last received
uint32_t g_pub_ms = 0, g_recv_ms = 0;
std::vector<uint32_t> g_unit_ids;
bool g_ids_ok = true, g_ids_logged = false;
std::vector<uint32_t> g_ids_scratch;

bool ids_unique()
{
    g_ids_scratch.clear();
    for (const Veh& v : g_veh) g_ids_scratch.push_back(v.id);
    std::sort(g_ids_scratch.begin(), g_ids_scratch.end());
    bool ok = std::adjacent_find(g_ids_scratch.begin(), g_ids_scratch.end()) == g_ids_scratch.end() &&
              (g_ids_scratch.empty() || g_ids_scratch.front() != 0);
    if (!g_ids_logged && !g_ids_scratch.empty()) {
        g_ids_logged = true;
        swlog("vehicle logic: vehicle ids %s (%zu vehicles, smallest %u, largest %u)", ok ? "unique" : "NOT unique: multiplayer"
              " distant AI logic stays off", g_ids_scratch.size(), g_ids_scratch.front(), g_ids_scratch.back());
    }
    return ok;
}
struct AbState {
    uint64_t ticks = 0, period = 0, loop = 0, work = 0, skipped = 0;
};
AbState g_ab[2];
int g_ab_now = -1, g_ab_prev = -1; // state of this tick / the last counted one (-1: not counted, e.g. no player)
uint64_t g_ab_last = 0, g_last_work = 0, g_ab_skipped = 0;
std::unordered_map<uintptr_t, uint64_t> g_unsafe_hist;
constexpr double kGroupM = 80.0;         // an uncrewed vehicle this close to an AI-crewed one is part of its group
constexpr uint64_t kComparePeriod = 1800; // compare mode: each unit switches between decimated and full every 30 s
// per vehicle index this tick
struct VehNow {
    FarVeh* f;
    bool low, ai, tainted;
    double anchor[3];
    bool anchored;
};
std::vector<VehNow> g_vnow;
std::vector<std::array<double, 3>> g_ai_anchors;
std::unordered_map<uintptr_t, uint64_t> g_ev_hist;
std::unordered_map<uintptr_t, FarVeh> g_farveh;
uint64_t g_lod_tick = 0;
std::vector<const void*> g_crew_seats, g_player_seats;
std::vector<uintptr_t> g_comps, g_scenes;
std::vector<int8_t> g_lod_capture; // per vehicle index this tick: 1 = a decimated unit's vehicle that ran (copy its impulses)

void vehicle_seats(uintptr_t veh, FarVeh& f)
{
    g_comps.clear();
    uint32_t nb = rd<uint32_t>(veh + 0x10);
    for (uint32_t bi = 0; bi < nb; bi++) {
        uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
        uint32_t nc = rd<uint32_t>(body + g_lay.body_parts + 0x10);
        for (uint32_t ci = 0; ci < nc; ci++) g_comps.push_back(rd<uintptr_t>(q_at(body + g_lay.body_parts, ci)));
    }
    int hits = 0;
    bool player = false;
    f.crew = far_logic::ai_crewed(g_comps, g_crew_seats, g_player_seats, &hits, &player);
    f.player = player;
    g_st.ai_scans++;
    g_st.seat_hits += hits;
}

// The vehicle's body scene objects (g_lay.body_scene), sorted.
void body_scenes(uintptr_t veh, std::vector<uintptr_t>& out)
{
    out.clear();
    uint32_t nb = rd<uint32_t>(veh + 0x10);
    for (uint32_t bi = 0; bi < nb; bi++)
        if (uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(veh, bi)) + g_lay.body_scene)) out.push_back(so);
    std::sort(out.begin(), out.end());
}

// Nearest squared distance of the vehicle's bodies to any player; low = every body at sea level; anchor = first body.
double vehicle_d2(uintptr_t veh, const double (*players)[3], int np, bool& low, double anchor[3], bool& anchored)
{
    double best = INFINITY;
    anchored = false;
    uint32_t nb = rd<uint32_t>(veh + 0x10);
    for (uint32_t bi = 0; bi < nb; bi++) {
        uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(veh, bi)) + g_lay.body_scene);
        if (!so) continue;
        const double* p = reinterpret_cast<const double*>(so + 0x78);
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) {
            low = false;
            continue;
        }
        if (p[1] < -60.0 || p[1] > 40.0) low = false;
        if (!anchored) {
            for (int k = 0; k < 3; k++) anchor[k] = p[k];
            anchored = true;
        }
        for (int i = 0; i < np; i++) {
            double dx = p[0] - players[i][0], dy = p[1] - players[i][1], dz = p[2] - players[i][2];
            best = std::min(best, dx * dx + dy * dy + dz * dz);
        }
    }
    return best;
}

// The eligible-unit rule on the host: AI (crewed, or the rest of a crewed group), every body at sea level, far, not kept at
// full logic. Fills g_unit_ids with the eligible vehicles' ids (at most kSetMaxIds) and sets u.lod = 1 on eligible units.
// Every vehicle, on the host and on clients: seats (every 30 ticks), the far rule, sea level, anchor, and the taint rule:
// a vehicle that ever had a player in a seat, or ever came within kTaintM of a player, is never decimated and never
// held by far physics again this session (by vehicle id: it survives unloading). Players' own vehicles stay out.
constexpr double kTaintM = 300.0;
std::unordered_set<uint32_t> g_tainted;

void lod_scan_vehicles(const double (*players)[3], int np)
{
    if (g_lod_tick % 30 == 1) lod_seats(g_crew_seats, g_player_seats);
    g_st.crew_seats += g_crew_seats.size();
    g_vnow.resize(g_veh.size());
    g_ai_anchors.clear();
    for (size_t v = 0; v < g_veh.size(); v++) {
        uintptr_t veh = g_veh[v].veh;
        FarVeh& f = g_farveh[veh];
        f.seen = g_lod_tick;
        if (!f.ai_tick || g_lod_tick - f.ai_tick >= 30) {
            vehicle_seats(veh, f);
            f.ai_tick = g_lod_tick;
        }
        VehNow& n = g_vnow[v];
        n.f = &f;
        n.low = true;
        double d2 = vehicle_d2(veh, players, np, n.low, n.anchor, n.anchored);
        f.is_far = far_logic::far_rule(f.is_far, d2, g_lod_far2, g_lod_near2);
        if (f.player || !(d2 > kTaintM * kTaintM)) g_tainted.insert(g_veh[v].id);
        n.tainted = g_tainted.count(g_veh[v].id) != 0;
        if (f.crew && n.anchored) g_ai_anchors.push_back({n.anchor[0], n.anchor[1], n.anchor[2]});
    }
}

void lod_host_eligible(bool allowed)
{
    for (VehNow& n : g_vnow) {
        n.ai = !n.tainted && (n.f->crew || (!n.f->player && n.anchored && far_logic::near_any(n.anchor, g_ai_anchors, kGroupM)));
        if (n.tainted) g_st.tainted_vehicles++;
        if (n.f->crew) g_st.ai_vehicles++;
        else if (n.ai) g_st.group_vehicles++;
        if (n.ai && g_lod_tick < n.f->unsafe_until) g_st.unsafe_vehicles++;
    }
    g_unit_ids.clear();
    if (!allowed) return;
    for (Unit& u : g_units) {
        bool eligible = !u.vehicles.empty() && g_unit_ids.size() + u.vehicles.size() <= far_logic::kSetMaxIds;
        for (int v : u.vehicles) {
            const VehNow& n = g_vnow[v];
            if (!n.ai || !n.low || !n.f->is_far || g_lod_tick < n.f->unsafe_until) eligible = false;
        }
        if (!eligible) continue;
        u.lod = 1;
        for (int v : u.vehicles) g_unit_ids.push_back(g_veh[v].id);
    }
    std::sort(g_unit_ids.begin(), g_unit_ids.end());
}

// Client: eligible = every vehicle of the unit is in the host's set (and not kept at full logic here).
void lod_client_eligible(const std::vector<uint32_t>& ids)
{
    for (Unit& u : g_units) {
        bool eligible = !u.vehicles.empty();
        for (int v : u.vehicles) {
            FarVeh& f = g_farveh[g_veh[v].veh];
            f.seen = g_lod_tick;
            if (!std::binary_search(ids.begin(), ids.end(), g_veh[v].id) || g_lod_tick < f.unsafe_until || g_tainted.count(g_veh[v].id))
                eligible = false;
        }
        if (eligible) u.lod = 1;
    }
}

void lod_decide()
{
    for (Unit& u : g_units) u.lod = 0, u.skip = false;
    if (!g_lod_logic) return;
    uint32_t ht = 0;
    if (!host_tick(ht)) {
        g_st.no_tick++;
        return;
    }
    double players[kMaxPlayers][3];
    int remote = 0;
    int np = players_snapshot(players, kMaxPlayers, &remote);
    if (np <= 0) return;
    g_lod_tick++;
    g_st.lod_ticks++;
    if (g_lod_tick % 60 == 1) g_ids_ok = ids_unique();
    bool host = host_flag() != 0;
    int mode = g_lod_logic, n = g_lod_n;
    uint32_t now = GetTickCount();
    if (host) {
        uint32_t at = g_net_report_at.load(std::memory_order_relaxed);
        int connected = g_net_connected.load(std::memory_order_relaxed), capable = g_net_capable.load(std::memory_order_relaxed);
        bool fresh = at && now - at < 3000;
        bool allowed = far_logic::host_may_decimate(fresh, connected, capable, remote);
        bool multiplayer = remote > 0 || (fresh && connected > 0);
        if (multiplayer && !g_ids_ok) allowed = false;
        if (!allowed) g_st.host_blocked++;
        if (fresh) g_st.net_connected += connected, g_st.net_capable += capable, g_st.net_reports++;
        lod_scan_vehicles(players, np);
        lod_host_eligible(allowed);
        std::lock_guard<std::mutex> lock(g_set_mu);
        g_pub.tick = ht;
        g_pub.mode = uint8_t(mode);
        g_pub.n = uint8_t(n);
        g_pub.ids = g_unit_ids;
        g_pub_ms = now;
    } else {
        far_logic::FarSet set;
        bool ok;
        {
            std::lock_guard<std::mutex> lock(g_set_mu);
            ok = far_logic::set_fresh(now, g_recv_ms, ht, g_recv.tick, 2000, 600);
            if (ok) set = g_recv;
        }
        if (!ok || !g_ids_ok) {
            g_st.client_no_set++;
            for (auto& [veh, f] : g_farveh) f.stash_ok = false;
            return;
        }
        mode = set.mode;
        n = set.n;
        lod_scan_vehicles(players, np); // the taint rule and far physics need it here too
        g_st.client_sets++;
        g_st.client_set_ids += set.ids.size();
        g_st.client_set_lag += ht > set.tick ? ht - set.tick : set.tick - ht;
        lod_client_eligible(set.ids);
    }
    if (mode == 3) {
        g_ab_now = ((ht / kAbPeriod) & 1) == 0 ? 1 : 0;
        if (!g_ab_now) {
            for (Unit& u : g_units) u.lod = 0;
            for (auto& [veh, f] : g_farveh) f.stash_ok = false; // copies from the last on period are stale by the next one
            return;
        }
    }
    for (Unit& u : g_units) {
        if (u.lod != 1) {
            for (int v : u.vehicles) g_farveh[g_veh[v].veh].stash_ok = false;
            continue;
        }
        uint32_t min_id = UINT32_MAX;
        for (int v : u.vehicles) min_id = std::min(min_id, g_veh[v].id);
        uint64_t key = far_logic::unit_key(min_id);
        if (mode == 2 && far_logic::control_now(ht, key, kComparePeriod)) {
            u.lod = 2;
            g_st.units_control++;
            for (int v : u.vehicles) g_farveh[g_veh[v].veh].stash_ok = false; // no copy from before its control period
            continue;
        }
        g_st.units_decimated++;
        if (far_logic::runs_this_tick(ht, key, n)) continue;
        bool stashed = true;
        for (int v : u.vehicles) stashed = stashed && g_farveh[g_veh[v].veh].stash_ok;
        if (!stashed) continue; // no copy of its forces yet: run it this tick
        u.skip = true;
        g_st.units_skipped++;
        g_st.vehicles_skipped += u.vehicles.size();
        g_ab_skipped += u.vehicles.size();
    }
}

// Far physics candidates (far_physics.cpp): every body (compound scene object) of every vehicle in a decimated unit this
// tick that has no player seat and is untainted, with its vehicle id and whether an NPC crews it. Far physics holds
// crewed ones, and uncrewed ones only as parts joined to a crewed one since loading. Published every tick (empty too).
std::vector<far_logic::Cand> g_far_cands;
struct PubStats {
    uint64_t calls = 0, size_mismatch = 0, units = 0, vehicles = 0, no_rec = 0, player = 0, tainted = 0, no_body = 0,
             bodies = 0, faults = 0;
} g_pubst;
void lod_publish_physics_raw()
{
    g_far_cands.clear();
    g_pubst.calls++;
    __try {
        if (g_vnow.size() != g_veh.size()) g_pubst.size_mismatch++;
        else
            for (const Unit& u : g_units) {
                if (u.lod != 1) continue;
                g_pubst.units++;
                for (int v : u.vehicles) {
                    const VehNow& n = g_vnow[v];
                    g_pubst.vehicles++;
                    if (!n.f) { g_pubst.no_rec++; continue; }
                    if (n.f->player) { g_pubst.player++; continue; }
                    if (n.tainted) { g_pubst.tainted++; continue; }
                    uintptr_t veh = g_veh[v].veh;
                    uint32_t nb = rd<uint32_t>(veh + 0x10);
                    for (uint32_t bi = 0; bi < nb; bi++)
                        if (uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(veh, bi)) + g_lay.body_scene)) {
                            g_far_cands.push_back(far_logic::Cand{so, g_veh[v].id, n.f->crew});
                            g_pubst.bodies++;
                        } else g_pubst.no_body++;
                }
            }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_far_cands.clear();
        g_pubst.faults++;
    }
}
void lod_publish_physics()
{
    if (!far_physics_on()) return;
    lod_publish_physics_raw();
    far_physics_candidates(g_far_cands);
}

void lod_after(bool reordered)
{
    if (!g_lod_logic || !g_lod_tick) return;
    uint64_t t0 = __rdtsc();
    // capture: decimated units that ran this tick
    g_lod_capture.assign(g_veh.size(), 0);
    for (const Unit& u : g_units) {
        if (u.lod != 1 || u.skip) continue;
        for (int v : u.vehicles) {
            FarVeh& f = g_farveh[g_veh[v].veh];
            f.stash.clear();
            f.stash_ok = reordered;
            if (reordered) g_lod_capture[v] = 1;
            else g_st.capture_failed++;
        }
    }
    if (reordered) {
        // g_events is sorted by vehicle: each vehicle's body scene objects are read once
        int scenes_of = -1;
        for (const auto& [v, ev] : g_events) {
            if (v < 0 || v >= static_cast<int>(g_veh.size()) || !g_lod_capture[v]) continue;
            FarVeh& f = g_farveh[g_veh[v].veh];
            uintptr_t evt = rd<uintptr_t>(ev);
            g_ev_hist[evt]++;
            size_t size = 0;
            far_logic::EventKind kind = far_logic::event_kind(game_ghidra(evt), &size);
            if (kind == far_logic::kHolds) continue;
            bool unsafe = kind == far_logic::kUnsafe;
            uintptr_t why = evt;
            if (!unsafe) {
                if (scenes_of != v) body_scenes(g_veh[v].veh, g_scenes), scenes_of = v;
                uintptr_t target = rd<uintptr_t>(ev + far_logic::kEventTarget);
                if (!std::binary_search(g_scenes.begin(), g_scenes.end(), target)) unsafe = true, why = 0; // a force on another vehicle
            }
            if (unsafe) {
                if (g_lod_tick >= f.unsafe_until) g_unsafe_hist[why]++;
                f.unsafe_until = g_lod_tick + kUnsafeTicks;
                f.stash.clear();
                f.stash_ok = false;
                continue;
            }
            if (!f.stash_ok) continue;
            far_logic::stash_add(f.stash, reinterpret_cast<const void*>(ev), static_cast<uint32_t>(size));
            g_st.captured++;
        }
    }
    // replay: skipped units post their copied forces again
    uintptr_t ring = g_queues[kQPhysics].header;
    auto game_new = game_ptr<GameNew_t>(kGameNew);
    auto push = game_ptr<RingPush_t>(kRingPush);
    for (const Unit& u : g_units) {
        if (!u.skip) continue;
        for (int v : u.vehicles) {
            FarVeh& f = g_farveh[g_veh[v].veh];
            body_scenes(g_veh[v].veh, g_scenes);
            if (!ring || !far_logic::stash_valid(f.stash, g_scenes)) {
                f.stash.clear();
                f.stash_ok = false;
                g_st.stash_dropped++;
                continue;
            }
            far_logic::stash_each(f.stash, [&](const uint8_t* bytes, uint32_t size) {
                void* ev = game_new(size);
                if (!ev) return;
                memcpy(ev, bytes, size);
                push(ring, ev);
                g_st.replayed++;
            });
        }
    }
    for (const Unit& u : g_units) {
        if (!u.lod) continue;
        uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(g_veh[u.vehicles[0]].veh, 0)) + g_lay.body_scene);
        if (!so) continue;
        const float* vel = reinterpret_cast<const float*>(so + 0x98);
        double sp = std::sqrt(double(vel[0]) * vel[0] + double(vel[1]) * vel[1] + double(vel[2]) * vel[2]);
        if (!std::isfinite(sp)) continue;
        (u.lod == 1 ? g_st.speed_dec : g_st.speed_ctl) += sp;
        (u.lod == 1 ? g_st.speed_dec_n : g_st.speed_ctl_n)++;
    }
    if (g_lod_tick % 600 == 0)
        for (auto it = g_farveh.begin(); it != g_farveh.end();) it = g_lod_tick - it->second.seen > 600 ? g_farveh.erase(it) : ++it;
    g_st.lod_cycles += __rdtsc() - t0;
}

// Any fault: no unit is skipped this tick and every stash is dropped (all units run fully until they have new copies).
void lod_reset()
{
    for (Unit& u : g_units) u.lod = 0, u.skip = false;
    for (auto& [veh, f] : g_farveh) f.stash_ok = false, f.stash.clear();
    g_st.faults++;
}

void lod_decide_raw()
{
    __try {
        lod_decide();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        lod_reset();
    }
}

void lod_after_raw(bool reordered)
{
    __try {
        lod_after(reordered);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        lod_reset();
    }
}

const char* event_rtti_raw(uintptr_t vt)
{
    static uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    __try {
        auto col = reinterpret_cast<const uint32_t*>(rd<uintptr_t>(vt - 8));
        if (!col || col[0] != 1 || reinterpret_cast<uintptr_t>(col) - col[5] != image) return nullptr;
        auto name = reinterpret_cast<const char*>(image + col[3] + 0x10);
        return name[0] == '.' && name[1] == '?' ? name : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

std::string event_class(uintptr_t vt)
{
    const char* raw = event_rtti_raw(vt);
    if (!raw) {
        char buf[24];
        snprintf(buf, sizeof buf, "%llx", static_cast<unsigned long long>(vt));
        return buf;
    }
    std::string n(raw + 4);
    size_t at = n.find('@');
    return at == std::string::npos ? n : n.substr(0, at);
}

enum FarClass { kFcDecimatedRun, kFcSkipped, kFcControl, kFcTainted, kFcPlayer, kFcNotAi, kFcHigh, kFcNear, kFcUnsafe, kFcOther, kFcN };
const char* const kFcNames[kFcN] = {"decimated (ran)", "decimated (skipped)", "compare control", "tainted (player was near)",
                                    "player seat", "no AI crew / group", "not at sea level", "inside far_m", "kept full (event)", "other"};
struct FarWork {
    uint64_t ticks = 0, n[kFcN] = {}, cyc[kFcN] = {}, idle_n[kFcN] = {}, idle_cyc[kFcN] = {}, near_n = 0, near_cyc = 0;
} g_fw;
std::vector<uint32_t> g_fw_events;

void count_far_work_raw()
{
    if (g_vnow.size() != g_veh.size()) return;
    double players[kMaxPlayers][3];
    int np = players_snapshot(players, kMaxPlayers);
    if (np <= 0) return;
    g_fw.ticks++;
    g_fw_events.assign(g_veh.size(), 0);
    for (const Posted& p : g_posted)
        if (p.vehicle >= 0 && size_t(p.vehicle) < g_fw_events.size()) g_fw_events[p.vehicle] += p.n;
    for (const Unit& u : g_units) {
        if (u.vehicles.empty()) continue;
        uint64_t per = u.cycles / u.vehicles.size();
        for (int v : u.vehicles) {
            const VehNow& n = g_vnow[v];
            bool low = true, anchored = false;
            double anchor[3];
            double d2 = vehicle_d2(g_veh[v].veh, players, np, low, anchor, anchored);
            if (!(d2 >= 500.0 * 500.0)) {
                g_fw.near_n++, g_fw.near_cyc += per;
                continue;
            }
            int c;
            if (u.lod == 1) c = u.skip ? kFcSkipped : kFcDecimatedRun;
            else if (u.lod == 2) c = kFcControl;
            else if (!n.f) c = kFcOther;
            else if (n.f->player) c = kFcPlayer;
            else if (n.tainted) c = kFcTainted;
            else if (!n.ai) c = kFcNotAi;
            else if (!n.low) c = kFcHigh;
            else if (!n.f->is_far) c = kFcNear;
            else if (g_lod_tick < n.f->unsafe_until) c = kFcUnsafe;
            else c = kFcOther;
            g_fw.n[c]++, g_fw.cyc[c] += per;
            bool idle = g_fw_events[v] == 0;
            if (idle) {
                uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(g_veh[v].veh, 0)) + g_lay.body_scene);
                if (so) {
                    const float* vel = reinterpret_cast<const float*>(so + 0x98);
                    double sp = std::sqrt(double(vel[0]) * vel[0] + double(vel[1]) * vel[1] + double(vel[2]) * vel[2]);
                    idle = std::isfinite(sp) && sp < 0.2;
                }
            }
            if (idle) g_fw.idle_n[c]++, g_fw.idle_cyc[c] += per;
        }
    }
}
void count_far_work()
{
    __try {
        count_far_work_raw();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
void log_far_work(double, double cyc_ms)
{
    if (!g_fw.ticks) return;
    double t = double(g_fw.ticks);
    std::string line;
    double total = 0, idle = 0;
    for (int c = 0; c < kFcN; c++) {
        if (!g_fw.n[c]) continue;
        char buf[160];
        snprintf(buf, sizeof buf, "%s%s %.1f veh %.2f ms (idle %.1f veh %.2f ms)", line.empty() ? "" : "; ", kFcNames[c], g_fw.n[c] / t,
                 g_fw.cyc[c] / cyc_ms / t, g_fw.idle_n[c] / t, g_fw.idle_cyc[c] / cyc_ms / t);
        line += buf;
        total += g_fw.cyc[c] / cyc_ms / t, idle += g_fw.idle_cyc[c] / cyc_ms / t;
    }
    swlog("  far vehicle work 5s (>= 0.5 km, per tick): %.2f ms, of it idle (still, no physics events) %.2f ms; under 0.5 km %.1f "
          "veh %.2f ms; by why not decimated: %s", total, idle, g_fw.near_n / t, g_fw.near_cyc / cyc_ms / t, line.c_str());
    g_fw = FarWork{};
}

void log_lod(uint64_t t, double cyc_ms)
{
    if (!g_lod_logic) return;
    if (g_lod_logic == 3 && (g_ab[0].ticks || g_ab[1].ticks)) {
        auto part = [&](const AbState& a, char* out, size_t n) {
            double secs = a.period / cyc_ms / 1000.0;
            double k = a.ticks ? double(a.ticks) : 1.0;
            snprintf(out, n, "%llu ticks, %.1f ticks/s (%.2f ms per tick), loop %.3f ms, work %.2f ms per tick, %.1f vehicles skipped",
                     static_cast<unsigned long long>(a.ticks), secs > 0 ? a.ticks / secs : 0.0, secs > 0 ? secs * 1000.0 / k : 0.0,
                     a.loop / cyc_ms / k, a.work / cyc_ms / k, a.skipped / k);
        };
        char on[256], off[256];
        part(g_ab[1], on, sizeof on);
        part(g_ab[0], off, sizeof off);
        swlog("  distant AI logic A/B since start (30 s each way): ON %s | OFF %s", on, off);
    }
    if (!g_st.lod_ticks) {
        swlog("  distant AI logic: no player position known (nothing decimated)");
        return;
    }
    double lt = double(g_st.lod_ticks);
    swlog("  distant AI logic%s: %.0f AI-crewed vehicles + %.0f in their groups (crew seats %.0f, found on vehicles %.2f per scan); units per tick: %.1f decimated,"
          " %.1f control, %.1f skipped (%.1f vehicles); impulses %.0f copied, %.0f replayed per tick; %llu stashes dropped, %llu"
          " captures failed, %llu faults; %.3f ms/tick%s",
          g_lod_logic == 2 ? " (compare)" : "", g_st.ai_vehicles / lt, g_st.group_vehicles / lt, g_st.crew_seats / lt,
          g_st.ai_scans ? double(g_st.seat_hits) / g_st.ai_scans : 0.0, g_st.units_decimated / lt, g_st.units_control / lt,
          g_st.units_skipped / lt, g_st.vehicles_skipped / lt, g_st.captured / lt, g_st.replayed / lt,
          static_cast<unsigned long long>(g_st.stash_dropped), static_cast<unsigned long long>(g_st.capture_failed),
          static_cast<unsigned long long>(g_st.faults), g_st.lod_cycles / cyc_ms / double(t),
          g_st.seat_hits == 0 && g_st.ai_scans ? " [no crew seat found on any vehicle: character +0x2100 isn't the seat component?]" : "");
    if (g_lod_logic == 2 && (g_st.speed_dec_n || g_st.speed_ctl_n))
        swlog("  distant AI logic compare (each unit alternates every 30 s): mean speed decimated %.2f m/s (%llu samples), full %.2f m/s"
              " (%llu samples)",
              g_st.speed_dec_n ? g_st.speed_dec / g_st.speed_dec_n : 0.0, static_cast<unsigned long long>(g_st.speed_dec_n),
              g_st.speed_ctl_n ? g_st.speed_ctl / g_st.speed_ctl_n : 0.0, static_cast<unsigned long long>(g_st.speed_ctl_n));
    if (!g_ev_hist.empty()) {
        std::vector<std::pair<uint64_t, uintptr_t>> top;
        uint64_t all = 0;
        for (auto& [vt, n] : g_ev_hist) top.push_back({n, vt}), all += n;
        std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string line;
        for (size_t k = 0; k < top.size() && k < 8; k++) {
            char buf[128];
            snprintf(buf, sizeof buf, "%s%s %.1f%%", k ? ", " : "", event_class(top[k].second).c_str(), 100.0 * top[k].first / all);
            line += buf;
        }
        swlog("  distant AI logic events of decimated units on their run ticks (%.0f per tick): %s", all / lt, line.c_str());
        g_ev_hist.clear();
    }
    if (g_st.unsafe_vehicles || !g_unsafe_hist.empty()) {
        std::string line;
        for (auto& [vt, n] : g_unsafe_hist) {
            char buf[128];
            snprintf(buf, sizeof buf, "%s%s %llu", line.empty() ? "" : ", ", vt ? event_class(vt).c_str() : "force on another vehicle",
                     static_cast<unsigned long long>(n));
            line += buf;
        }
        swlog("  distant AI logic kept at full logic: %.1f vehicles per tick (10 s after an event that can't be repeated); new this"
              " window: %s", g_st.unsafe_vehicles / lt, line.empty() ? "none" : line.c_str());
        g_unsafe_hist.clear();
    }
    if (g_st.tainted_vehicles)
        swlog("  distant AI logic: %.1f vehicles per tick never decimated or held (a player sat in them or came within %.0f m this"
              " session; %zu so far)", g_st.tainted_vehicles / lt, kTaintM, g_tainted.size());
    if (g_st.no_tick)
        swlog("  distant AI logic: the host tick isn't known yet in %llu ticks (nothing decimated then)",
              static_cast<unsigned long long>(g_st.no_tick));
    if (host_flag()) {
        if (g_st.net_connected || g_st.host_blocked) // nothing to say in single player
            swlog("  distant AI logic multiplayer (host): %.1f peers connected, %.1f run it; blocked in %llu of %llu ticks%s",
                  g_st.net_reports ? double(g_st.net_connected) / g_st.net_reports : 0.0,
                  g_st.net_reports ? double(g_st.net_capable) / g_st.net_reports : 0.0, static_cast<unsigned long long>(g_st.host_blocked),
                  static_cast<unsigned long long>(g_st.lod_ticks),
                  g_st.host_blocked ? " (a peer without it, or remote players and no network_fixes report: nothing decimated)" : "");
    } else {
        swlog("  distant AI logic multiplayer (client): followed the host's set in %llu ticks (%.0f vehicles, %.0f ticks from the"
              " host's), no fresh set in %llu ticks (nothing decimated then)",
              static_cast<unsigned long long>(g_st.client_sets), g_st.client_sets ? double(g_st.client_set_ids) / g_st.client_sets : 0.0,
              g_st.client_sets ? double(g_st.client_set_lag) / g_st.client_sets : 0.0, static_cast<unsigned long long>(g_st.client_no_set));
    }
}

namespace rel = client_relevance;
rel::Mode g_rel_mode = rel::Mode::off;
rel::Options g_rel_opt;
struct RelVeh {
    rel::State s;
    uintptr_t veh = 0;       // the vehicle object it was for: another object under the same id starts over
    bool was_frozen = false; // frozen last tick
    uint64_t radio_until = 0; // relevance tick until which radio coupling keeps it running
};
std::unordered_map<uint32_t, RelVeh> g_rel_state; // by vehicle id
uint32_t g_rel_last_ht = 0;                        // a host tick going back = another session: everything starts over
std::vector<uint32_t> g_rel_reasons;                  // per vehicle index, this tick
uint64_t g_rel_tick = 0;
bool g_rel_active = false;    // this tick: a client with a fresh local position and the host tick
bool g_rel_freezing = false;
bool g_rel_any_frozen = false; // this tick: at least one unit is frozen
bool g_rel_ids_ok = true;
bool g_rel_trains_logged = false;
constexpr int kRelFree = rel::kReasonCount; // bucket: no reason to run (frozen, or would be while observing)
struct RelStats {
    uint64_t calls = 0, active = 0, host = 0, no_tick = 0, no_position = 0, ids = 0, trains = 0, faults = 0, freezing = 0;
    uint64_t vehicles = 0, frozen_vehicles = 0, frozen_units = 0, froze = 0, woke = 0;
    uint64_t n[rel::kReasonCount + 1] = {}, cyc[rel::kReasonCount + 1] = {}; // vehicles and zone 0x32 work by first reason
    uint64_t z33_ticks = 0, z33_cyc[2] = {}; // zone 0x33 work (when this loop runs it): kept / free
    uint64_t radio = 0, armed = 0, armed_parts_only = 0; // armed_parts_only: weapon parts, none that fire (armed by class)
    uint64_t flares_only = 0; // armed only by flare launchers, not kept running for them ([client] flares_arm)
    uint64_t ab_ticks[2] = {}, ab_loop[2] = {}, ab_work[2] = {};
    int64_t hull[2] = {}, hull_freq = 0; // hull task time (pool threads, QPC ticks): kept / no reason to run
    uint64_t hull_unmatched = 0;         // task time of vehicles not in this tick's list
    uint64_t no_policy = 0, downgraded = 0;
    uint64_t thinned = 0;                   // running vehicles whose hull pass skips the next tick (thinning)
    int64_t hull_mid = 0;                   // hull time of running vehicles beyond hull_near_m (QPC ticks)
    uint32_t level_max = 0;
    uint64_t rx = 0, radio_kept = 0, radio_fallback = 0; // antennas; vehicles kept by radio coupling; ticks keeping every radio
    uint64_t rx_stale = 0, char_rx_bad = 0, char_rx_none = 0; // antennas not refreshed since they moved; your radio unreadable / none
    uint64_t logic_thinned = 0;                           // vehicles whose logic skipped the tick (thinning)
} g_rs;
std::unordered_map<uintptr_t, int64_t> g_rel_hull; // scratch: hull task time per vehicle body ring
std::vector<uintptr_t> g_rel_hull_skip;            // sorted body rings whose hull pass skips the next tick: frozen or thinned
uint32_t g_rel_hull_tick = 0;                       // the host tick g_rel_hull_skip was built on (used on the next one)
// Physics of frozen vehicles: their Bullet bodies, sorted, in a ring of four (written here while the physics thread waits
// for the next step: early launch joins it before the vehicle loop; narrowphase and solver threads read the current one,
// and a buffer is written again only three publications later).
std::vector<const void*> g_rel_bt[4];
std::atomic<int> g_rel_bt_cur{0};
// Frozen wheels hold (frozen_hold.cpp): the stopped vehicles' wheel spheres (rigid body + owning scene object), sorted
// by body, published with the frozen bodies (same buffer index). Each vehicle's list is cached and refreshed every
// 120 ticks (staggered by vehicle id) or when its vehicle object changes.
std::vector<frozen_hold::Want> g_rel_hold[4];
uint64_t g_rel_hold_hash[4] = {}; // FNV-1a of each list: the physics side walks the world again only when it changes
} // namespace
bool frozen_hold_publish(); // frozen_hold.cpp: list the frozen vehicles' wheel spheres this tick?
namespace {
struct HoldVeh {
    uintptr_t veh = 0;
    uint64_t sig = 0; // its bodies and parts counts when listed: a split, merge or lost part lists it again
    uint32_t seen = 0;
    bool fresh = false;
    std::vector<frozen_hold::Want> want;
};
constexpr int kHoldListsPerTick = 24; // vehicles listed afresh per tick at most (a join freezes many at once)
std::unordered_map<uint32_t, HoldVeh> g_hold_veh; // by vehicle id
uint32_t g_hold_tick = 0;
std::atomic<uint64_t> g_rel_pairs{0}, g_rel_cleared{0}, g_rel_islands{0}, g_rel_constraints{0};
// Islands of host-moved copies only (solver_log.cpp): 0 off, 1 count (observe, or the policy's switch off), 2 leave out.
// Set by each vehicle loop for the physics step that follows it.
std::atomic<int> g_rel_copies{0};
std::atomic<uint64_t> g_rel_copy_islands{0}, g_rel_copy_cons{0}, g_rel_copy_skipped{0};
std::vector<double> g_rel_d2;                       // per vehicle index, this tick: squared distance to your character
std::vector<std::array<double, 3>> g_rel_pos;        // per vehicle index, this tick: first body's position (NaN: none)
std::vector<int> g_rel_parent;                       // link groups: union-find over connector / dock / rope links only
std::vector<uint8_t> g_rel_grun;                     // per group root: runs

bool rel_policy(); // below

constexpr uintptr_t kRxRegister = 0x1404bc700, kObjectRemove = 0x140532fe0;
size_t g_rx_off = 0, g_char_rx_off = 0;
bool g_rx_bad = false; // a structural check failed: every vehicle with an antenna runs for the session
uint64_t g_rx_couple_at = 0;
bool g_rx_last_ok = false; // the last pass's answer, held until the next pass (a failed pass keeps every radio vehicle running
                           // for the whole 10 ticks, not one tick in ten)
struct EpRaw {
    double pos[3];
    uint32_t flags;
    int32_t channel;
    float range, power;
    uint8_t tx;
    uint64_t ptr[7];
};
bool ep_read(uintptr_t owner, size_t off, EpRaw& e)
{
    __try {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(owner + off);
        memcpy(e.pos, p, 24);
        memcpy(&e.flags, p + 0x24, 4);
        memcpy(&e.channel, p + 0x28, 4);
        memcpy(&e.range, p + 0x2c, 4);
        memcpy(&e.power, p + 0x30, 4);
        e.tx = p[0x34];
        memcpy(e.ptr, p + 0x38, sizeof e.ptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Everything but the position.
bool ep_sane(const EpRaw& e)
{
    for (double c : e.pos)
        if (!std::isfinite(c)) return false;
    if (!(e.flags & 1) || e.flags >= 0x40) return false;
    if (!std::isfinite(e.range) || e.range < 1.0f || e.range > 1e8f) return false;
    if (!std::isfinite(e.power) || e.power < 0.0f || e.power > 1.001f) return false;
    if (e.tx > 1) return false;
    for (uint64_t q : e.ptr)
        if (q && (q < 0x10000 || q >= 0x800000000000ull || (q & 7))) return false;
    return true;
}
bool ep_near(const EpRaw& e, const std::array<double, 3>& at, double m)
{
    double d2 = 0;
    for (int k = 0; k < 3; k++) d2 += (e.pos[k] - at[k]) * (e.pos[k] - at[k]);
    return std::isfinite(d2) && d2 <= m * m;
}
bool lea_rax(const uint8_t* c, uint32_t& disp, int& reg)
{
    if ((c[0] != 0x48 && c[0] != 0x4c) || c[1] != 0x8d || (c[2] & 0xc7) != 0x80) return false;
    memcpy(&disp, c + 3, 4);
    reg = ((c[2] >> 3) & 7) | (c[0] == 0x4c ? 8 : 0);
    return true;
}
size_t rx_off_from(uintptr_t fn)
{
    __try {
        const uint8_t* c = reinterpret_cast<const uint8_t*>(fn);
        size_t found = 0;
        for (int i = 0; i + 13 < 0x300; i++) {
            if (c[i] != 0xff || c[i + 1] != 0x90) continue;
            uint32_t d;
            int reg;
            if (!lea_rax(c + i + 6, d, reg) || d < 0x400 || d >= 0x4000 || (d & 7)) continue;
            if (found && found != d) return 0; // two answers: not the audited shape
            found = d;
        }
        return found;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
size_t char_rx_off_from(uintptr_t fn)
{
    __try {
        const uint8_t* c = reinterpret_cast<const uint8_t*>(fn);
        size_t found = 0;
        for (int i = 0; i + 7 < 0x400; i++) {
            uint32_t d;
            int reg;
            if (!lea_rax(c + i, d, reg) || d < 0x1000 || d >= 0x10000 || (d & 7)) continue;
            for (int j = i + 7; j < i + 0x30 && j + 3 < 0x400; j++) // cmp qword ptr [..], reg (REX.W 48..4f, 39)
                if ((c[j] & 0xf8) == 0x48 && c[j + 1] == 0x39 && (((c[j + 2] >> 3) & 7) | ((c[j] & 4) ? 8 : 0)) == reg) {
                    if (found && found != d) return 0;
                    found = d;
                    break;
                }
        }
        return found;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
void rx_offsets_from_code()
{
    const uintptr_t reg_fn = live(kRxRegister), rem_fn = live(kObjectRemove);
    g_rx_off = reg_fn ? rx_off_from(reg_fn) : 0;
    g_char_rx_off = rem_fn ? char_rx_off_from(rem_fn) : 0;
    if (g_rx_off && g_char_rx_off)
        swlog("lightweight client: radio endpoints from the game's code: antennas +0x%zx, characters (handheld radio) +0x%zx; a"
              " vehicle with an antenna keeps running only while it can reach a running vehicle's antenna or your radio",
              g_rx_off, g_char_rx_off);
    else
        swlog("lightweight client: radio endpoints not found in the game's code (antennas %s, characters %s); every vehicle"
              " with an antenna keeps running", g_rx_off ? "found" : "not found", g_char_rx_off ? "found" : "not found");
}
// Every 10 ticks: which link groups radio coupling wakes (rel::radio_couple over every antenna and your character's radio,
// from the groups running for other reasons). Marks their vehicles for 15 ticks. False: every vehicle with an antenna
// keeps running this tick.
bool rx_couple(const std::vector<int>& root, const double me[3], const void* character)
{
    if (!g_rx_off || !g_char_rx_off || g_rx_bad || !character) return false;
    if (g_rel_tick < g_rx_couple_at) return g_rx_last_ok;
    g_rx_couple_at = g_rel_tick + 10;
    g_rx_last_ok = false;
    const size_t n = g_veh.size();
    std::vector<rel::RadioEp> eps;
    eps.reserve(g_rel_rx.size() + 1);
    int stale = 0;
    for (const auto& [v, comp] : g_rel_rx) {
        if (!std::isfinite(g_rel_pos[v][0])) continue; // no position: it runs anyway (no position reason)
        EpRaw e;
        if (!ep_read(comp, g_rx_off, e) || !ep_sane(e)) {
            swlog("lightweight client: an antenna's endpoint at +0x%zx doesn't check out (flags 0x%x, range %g, power %g); every"
                  " vehicle with an antenna keeps running this session", g_rx_off, e.flags, double(e.range), double(e.power));
            g_rx_bad = true;
            return false;
        }
        RelVeh& rv = g_rel_state[g_veh[v].id];
        const bool ticked = !rv.was_frozen && g_rel_tick > rv.s.first_seen + 1;
        if (ticked && !ep_near(e, g_rel_pos[v], 400.0)) {
            rv.radio_until = g_rel_tick + 15; // not refreshed since it moved: can't tell its channel's reach, keep it
            stale++;
            continue;
        }
        eps.push_back(rel::RadioEp{root[v], e.channel, e.flags, e.range, {g_rel_pos[v][0], g_rel_pos[v][1], g_rel_pos[v][2]},
                                   rel::radio_rho(g_rel_pos[v][1])});
    }
    g_rs.rx_stale += stale;
    // your handheld radio: a receiver that always runs (its position: your character's)
    // flags 0: the character's endpoint isn't set up (no handheld radio): nothing to hear with
    EpRaw ce;
    if (!ep_read(reinterpret_cast<uintptr_t>(character), g_char_rx_off, ce)) {
        g_rs.char_rx_bad++;
        return false;
    }
    if (ce.flags != 0) {
        if (!ep_sane(ce)) {
            g_rs.char_rx_bad++;
            return false;
        }
        eps.push_back(rel::RadioEp{int(n), ce.channel, ce.flags, ce.range, {me[0], me[1], me[2]}, rel::radio_rho(me[1])});
    } else {
        g_rs.char_rx_none++;
    }
    std::vector<uint8_t> runs = g_rel_grun;
    runs.push_back(1);
    if (rel::radio_couple(eps, runs))
        for (const auto& [v, comp] : g_rel_rx)
            if (runs[root[v]] && !g_rel_grun[root[v]]) g_rel_state[g_veh[v].id].radio_until = g_rel_tick + 15;
    g_rx_last_ok = true;
    return true;
}

const wheel_settle::Row* hold_wheel_row(uintptr_t vt)
{
    static std::vector<std::pair<uintptr_t, const wheel_settle::Row*>> rows;
    for (const auto& [v, r] : rows)
        if (v == vt) return r;
    const wheel_settle::Row* r = wsk_row(rd<uintptr_t>(vt + g_lay.tick_slot));
    if (rows.size() < 16) rows.emplace_back(vt, r);
    return r;
}
// A stopped vehicle's wheel spheres (update thread: its parts are the game's, no other thread runs them now).
size_t hold_wheels_raw(uintptr_t veh, frozen_hold::Want* out, size_t cap)
{
    size_t k = 0;
    __try {
        const uint32_t bodies = rd<uint32_t>(veh + 0x10);
        for (uint32_t bi = 0; bi < bodies && bi < 4096; bi++) {
            const uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
            if (!body || !rd<uintptr_t>(body + g_lay.body_scene)) continue;
            const uint32_t n = rd<uint32_t>(body + g_lay.body_parts + 0x10);
            for (uint32_t ci = 0; ci < n && ci < 100000 && k < cap; ci++) {
                const uintptr_t comp = rd<uintptr_t>(q_at(body + g_lay.body_parts, ci));
                const uintptr_t vt = comp ? rd<uintptr_t>(comp) : 0;
                if (!vt || p1_class_code(vt) != kP1Wheel) continue;
                const wheel_settle::Row* row = hold_wheel_row(vt);
                if (!row) continue;
                const uintptr_t so = rd<uintptr_t>(comp + row->sphere);
                const uintptr_t bt = so ? rd<uintptr_t>(so + 0xb8) : 0;
                if (bt) out[k++] = frozen_hold::Want{reinterpret_cast<const void*>(bt), reinterpret_cast<const void*>(so)};
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return k;
    }
    return k;
}
} // namespace
// A stopped vehicle's bodies and parts counts (update thread); 0 when unreadable.
uint64_t hold_sig_raw(uintptr_t veh)
{
    __try {
        const uint32_t bodies = rd<uint32_t>(veh + 0x10);
        uint64_t sig = bodies;
        for (uint32_t bi = 0; bi < bodies && bi < 4096; bi++) {
            const uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
            sig = sig * 0x100000001b3ull + (body ? rd<uint32_t>(body + g_lay.body_parts + 0x10) : 0);
        }
        return sig | 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
// physics thread (frozen_hold.cpp): this tick's list
const frozen_hold::Want* rel_hold_wants(size_t& n, uint64_t& hash)
{
    const int cur = g_rel_bt_cur.load(std::memory_order_acquire);
    const std::vector<frozen_hold::Want>& w = g_rel_hold[cur];
    n = w.size();
    hash = g_rel_hold_hash[cur];
    return w.data();
}
namespace {

void rel_publish_bodies()
{
    const int next = (g_rel_bt_cur.load(std::memory_order_relaxed) + 1) & 3;
    std::vector<const void*>& out = g_rel_bt[next];
    out.clear();
    std::vector<frozen_hold::Want>& hold = g_rel_hold[next];
    hold.clear();
    const bool hold_on = frozen_hold_publish();
    g_hold_tick++;
    int lists = 0;
    for (size_t v = 0; v < g_rel_frozen_veh.size() && v < g_veh.size(); v++) {
        if (g_rel_frozen_veh[v] != 1) continue; // stopped only (a logic-thinned vehicle still moves physically as a copy)
        const uintptr_t veh = g_veh[v].veh;
        const uint32_t nb = rd<uint32_t>(veh + 0x10);
        for (uint32_t bi = 0; bi < nb; bi++) {
            const uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(veh, bi)) + g_lay.body_scene);
            if (const void* bt = so ? rd<const void*>(so + 0xb8) : nullptr) out.push_back(bt);
        }
        if (hold_on) {
            HoldVeh& h = g_hold_veh[g_veh[v].id];
            const uint64_t sig = hold_sig_raw(veh);
            const bool stale = h.veh != veh || !h.fresh || h.sig != sig || (g_hold_tick + g_veh[v].id) % 120 == 0;
            if (stale && sig && lists < kHoldListsPerTick) {
                frozen_hold::Want buf[256];
                const size_t k = hold_wheels_raw(veh, buf, 256);
                h.want.assign(buf, buf + k);
                h.veh = veh, h.sig = sig, h.fresh = true;
                lists++;
            } else if (stale && (h.veh != veh || h.sig != sig)) {
                h.want.clear(), h.fresh = false; // listed again on a later tick; until then nothing of it is named
            }
            h.seen = g_hold_tick;
            hold.insert(hold.end(), h.want.begin(), h.want.end());
        }
    }
    std::sort(out.begin(), out.end());
    std::sort(hold.begin(), hold.end(), frozen_hold::want_less);
    hold.erase(std::unique(hold.begin(), hold.end(), frozen_hold::want_same), hold.end()); // one sphere named twice
    uint64_t hh = 0xcbf29ce484222325ull;
    for (const frozen_hold::Want& w : hold)
        for (const void* p : {w.body, w.user}) hh = (hh ^ reinterpret_cast<uintptr_t>(p)) * 0x100000001b3ull;
    g_rel_hold_hash[next] = hh;
    // a vehicle that ran (or left) is listed afresh when it stops again; entries not seen for 10 s go
    for (auto it = g_hold_veh.begin(); it != g_hold_veh.end();) {
        if (it->second.seen != g_hold_tick) it->second.fresh = false;
        it = g_hold_tick - it->second.seen > 600 ? g_hold_veh.erase(it) : std::next(it);
    }
    g_rel_bt_cur.store(next, std::memory_order_release);
}
void rel_clear_bodies()
{
    const int next = (g_rel_bt_cur.load(std::memory_order_relaxed) + 1) & 3;
    g_rel_bt[next].clear();
    g_rel_hold[next].clear();
    g_rel_hold_hash[next] = 0xcbf29ce484222325ull; // the empty list's
    g_rel_bt_cur.store(next, std::memory_order_release);
}
bool rel_bodies_published()
{
    const int cur = g_rel_bt_cur.load(std::memory_order_relaxed);
    return !g_rel_bt[cur].empty() || !g_rel_hold[cur].empty();
}

int rel_find(int a)
{
    while (g_rel_parent[a] != a) a = g_rel_parent[a] = g_rel_parent[g_rel_parent[a]];
    return a;
}

struct CenRel {
    uint64_t ticks = 0, vi = 0, vp = 0, vf = 0, box = 0, dist = 0, radio = 0, warm = 0, linked = 0;
} g_cr;
void census_tiers(const std::vector<int>& root, size_t n)
{
    g_cr.ticks++;
    std::vector<uint8_t> tier(n, 1), group_i(n, 0);
    const double reach2 = census_kinds::kReachM * census_kinds::kReachM;
    for (size_t v = 0; v < n; v++) {
        if (g_rel_frozen_veh[v]) {
            g_cr.vf++;
            continue;
        }
        const uintptr_t veh = g_veh[v].veh;
        const uint32_t nb = rd<uint32_t>(veh + 0x10);
        bool box = false, known = false;
        for (uint32_t bi = 0; bi < nb && !box; bi++) {
            const uintptr_t so = rd<uintptr_t>(rd<uintptr_t>(q_at(veh, bi)) + g_lay.body_scene);
            const void* bt = so ? rd<const void*>(so + 0xb8) : nullptr;
            const census_kinds::Kind k = bt ? census_kind_of(bt) : census_kinds::kUnknown;
            known = known || k != census_kinds::kUnknown;
            box = k == census_kinds::kCopyI;
        }
        bool i = false;
        if (box) i = true, g_cr.box++;
        else if (!known && g_rel_d2[v] <= reach2) i = true, g_cr.dist++;
        else if (g_rel_reasons[v] & rel::kRadio) i = true, g_cr.radio++;
        else if (g_rel_reasons[v] & (rel::kNoPosition | rel::kWarmup)) i = true, g_cr.warm++;
        if (i) tier[v] = 0, group_i[root[v]] = 1;
    }
    g_cen_tier.clear();
    for (size_t v = 0; v < n; v++) {
        if (g_rel_frozen_veh[v]) continue;
        if (tier[v] && group_i[root[v]]) tier[v] = 0, g_cr.linked++;
        g_cen_tier[g_veh[v].veh] = tier[v];
        (tier[v] ? g_cr.vp : g_cr.vi)++;
    }
}

void log_census_tiers(double cyc_ms)
{
    class_probe::Acc sum[2];
    {
        std::lock_guard<std::mutex> lock(g_probe_mu);
        for (int t = 0; t < 2; t++)
            for (auto& a : g_cen_accs[t]) {
                sum[t].merge(*a);
                *a = class_probe::Acc{};
            }
    }
    const CenRel r = g_cr;
    const uint64_t sampled = g_cen_sampled;
    g_cr = CenRel{};
    g_cen_sampled = 0;
    if (!r.ticks) return;
    const double rt = double(r.ticks);
    swlog("census tiers 5s: %.1f vehicles per tick: %.1f Tier I (%.1f by box, %.1f by distance, %.1f radio, %.1f no position / warming up, "
          "%.1f linked), %.1f Tier P, %.1f frozen or thinned (Tier F)",
          (r.vi + r.vp + r.vf) / rt, r.vi / rt, r.box / rt, r.dist / rt, r.radio / rt, r.warm / rt, r.linked / rt, r.vp / rt, r.vf / rt);
    if (!sampled) return;
    const double t = double(sampled);
    enum { kGate, kMc, kLua, kCam, kWater, kWeapon, kOther, kG };
    static const char* const gname[kG] = {"logic gates", "MCs", "Lua", "cameras", "water", "weapons", "other"};
    double g[2][kG] = {};
    std::string top[2];
    for (int k = 0; k < 2; k++) {
        for (const class_probe::Cell& c : sum[k].top(class_probe::kCells)) {
            std::string nm = event_class(c.key);
            const char* pre = "c_scene_vehicle_component_";
            if (nm.rfind(pre, 0) == 0) nm = nm.substr(strlen(pre));
            const int b = nm == "logic_gate" ? kGate : nm == "microprocessor" ? kMc : nm.rfind("lua", 0) == 0 ? kLua
                        : nm == "camera" ? kCam : nm == "water" ? kWater : nm == "weapon" ? kWeapon : kOther;
            const double ms = c.cycles / cyc_ms / t;
            g[k][b] += ms;
            if (top[k].size() < 900 && ms >= 0.005) {
                char buf[96];
                snprintf(buf, sizeof buf, "%s%s %.3f (%.0f)", top[k].empty() ? "" : ", ", nm.c_str(), ms, c.calls / t);
                top[k] += buf;
            }
        }
        g[k][kOther] += sum[k].overflow_cycles / cyc_ms / t;
    }
    for (int k = 0; k < 2; k++) {
        const class_probe::Acc& a = sum[k];
        std::string groups;
        for (int b = 0; b < kG; b++) {
            char buf[64];
            snprintf(buf, sizeof buf, "%s%s %.3f", groups.empty() ? "" : ", ", gname[b], g[k][b]);
            groups += buf;
        }
        swlog("  census tier %s (%llu sampled ticks; thread-ms per tick): zone 0x32 body pass %.3f (%.0f bodies), components %s; zone 0x33 "
              "body pass %.3f, water sampling %.3f, output pushes %.3f (%.0f vehicles); classes: %s",
              k ? "P" : "I", static_cast<unsigned long long>(sampled), a.body_cycles / cyc_ms / t, a.bodies / t, groups.c_str(),
              a.z33_body / cyc_ms / t, a.z33_water / cyc_ms / t, a.z33_push / cyc_ms / t, a.z33_vehicles / t,
              top[k].empty() ? "none" : top[k].c_str());
    }
    {
        std::string wk;
        for (int k = 0; k <= kFluidKinds; k++) {
            const uint64_t c = g_wk_cycles[k].exchange(0), n = g_wk_calls[k].exchange(0);
            if (!n) continue;
            char buf[48];
            snprintf(buf, sizeof buf, "%s%s%d %.3f (%.0f)", wk.empty() ? "" : ", ", k == kFluidKinds ? ">=" : "", k,
                     c / cyc_ms / t, n / t);
            wk += buf;
        }
        if (!wk.empty()) swlog("  census tier P water by fluid kind (definition +0xecc; thread-ms per tick (parts)): %s", wk.c_str());
    }
    const double p1 = g[1][kGate] + g[1][kMc] + g[1][kLua] + g[1][kCam] + sum[1].z33_push / cyc_ms / t;
    const double p2 = p1 + g[1][kWater] + sum[1].body_cycles / cyc_ms / t;
    swlog("  census G-C1 (Tier P, upper bounds): P1 skippable %.3f thread-ms per tick (gates, MCs, Lua, cameras, output pushes), P1 + P2 "
          "%.3f (adds water parts and the zone 0x32 body pass; zone 0x31's networks not included); weapons kept %.3f",
          p1, p2, g[1][kWeapon]);
}

struct FeedPrev {
    uint64_t tick = 0;
    uint64_t f_tick = 0; // when f was decided (redone every 600 ticks: links change on edits and damage)
    int8_t f = -1;       // feed set F: 1 output of a logic part linked to a non-logic input, 2 the same only if an unknown
                         // owner is counted as such, 0 not, -1 not decided
    float v[33] = {}; // bool / f32: v[0]; composite: 32 channels + the mask's bits as a float
    // encoding study (F outputs only): the value last "sent" under a deadband, and the biggest message each variant
    // would have needed in the current 4-tick window ([0] every change, [1] deadband)
    float sent[33] = {};
    bool sent_ok = false;
    uint16_t win[2] = {};
    uintptr_t consumer_vt = 0; // class of the first non-logic part it feeds (0: unknown owner)
};
std::unordered_map<uintptr_t, FeedPrev> g_feed_prev; // by output slot
std::unordered_map<uintptr_t, int> g_feed_cls;
struct FeedStats {
    uint64_t ticks = 0, vehicles = 0, far_vehicles = 0, outputs[3] = {}, links = 0, other_slots = 0;
    uint64_t changed[3] = {}, far_changed[3] = {}, edges = 0, far_edges = 0, bytes = 0, far_bytes = 0, max_vehicle_bytes = 0;
    uint64_t max_outputs = 0, cyc = 0;
    // F estimate: slot owners by address (a slot is a member of its component: the nearest component at or below it)
    uint64_t f_outputs = 0, f_changed = 0, f_bytes = 0, f_far_bytes = 0, f_edges = 0, owned = 0, unowned = 0;
    uint64_t f_sure_outputs = 0, f_sure_changed = 0, f_sure_bytes = 0, f_sure_far_bytes = 0; // owners all known
    // encodings for F ([0] F, [1] F with known owners): payload bytes per variant (every change, deadband, 4-tick
    // windows, deadband + 4-tick windows; vehicle headers not included)
    uint64_t enc[2][4] = {};
    uint64_t db_changed = 0;
} g_fs;
std::unordered_map<uintptr_t, int8_t> g_feed_logic;
std::vector<std::pair<uintptr_t, int8_t>> g_feed_comps; // this vehicle's components by address, with "is logic"
std::unordered_map<uint64_t, uint32_t> g_feed_offsets;
uint64_t g_feed_lookups = 0;                              // output owner lookups that found a component
constexpr uintptr_t kOwnerSpan = 0x8000; // a component object is at most this big (else: owner unknown)

int8_t feed_logic(uintptr_t vt)
{
    auto it = g_feed_logic.find(vt);
    if (it != g_feed_logic.end()) return it->second;
    std::string n = event_class(vt);
    const char* pre = "c_scene_vehicle_component_";
    if (n.rfind(pre, 0) == 0) n = n.substr(strlen(pre));
    const int8_t l = n == "logic_gate" || n == "microprocessor" || n.rfind("lua", 0) == 0 ? 1 : 0;
    g_feed_logic[vt] = l;
    return l;
}

// 1 logic, 0 not, -1 owner unknown
int feed_owner_logic(uintptr_t slot, bool output = false)
{
    auto it = std::upper_bound(g_feed_comps.begin(), g_feed_comps.end(), std::make_pair(slot, int8_t(127)));
    if (it == g_feed_comps.begin()) return -1;
    --it;
    if (slot - it->first >= kOwnerSpan) return -1;
    if (output) {
        g_feed_lookups++;
        g_feed_offsets[(uint64_t(rd<uintptr_t>(it->first)) << 16) ^ uint64_t(slot - it->first)]++;
    }
    return it->second;
}

std::vector<std::pair<uintptr_t, uintptr_t>> g_mc_io; // slot -> its MC, sorted
uint64_t g_mc_io_bad = 0;                              // MCs whose rings didn't check out (update thread, 5 s window)
std::unordered_map<uintptr_t, int8_t> g_slot_dir;     // slot class -> 0 input, 1 output, -1 neither
constexpr uintptr_t kMcRings = 0x358;
constexpr int kMcRingCount = 10;
int8_t slot_ring(uintptr_t vt)
{
    auto it = g_slot_dir.find(vt);
    if (it != g_slot_dir.end()) return it->second;
    static const char* const kNames[kMcRingCount] = {
        "c_vehicle_logic_slot_input_bool", "c_vehicle_logic_slot_output_bool", "c_vehicle_logic_slot_input_f32",
        "c_vehicle_logic_slot_output_f32", "c_vehicle_logic_slot_input_composite", "c_vehicle_logic_slot_output_composite",
        "c_vehicle_logic_slot_input_video", "c_vehicle_logic_slot_output_video", "c_vehicle_logic_slot_input_audio",
        "c_vehicle_logic_slot_output_audio"};
    const std::string n = event_class(vt);
    int8_t r = -1;
    for (int i = 0; i < kMcRingCount; i++)
        if (n == kNames[i]) r = int8_t(i);
    g_slot_dir[vt] = r;
    return r;
}
P1Code p1_class_code(uintptr_t vt);
void mc_io_add(uintptr_t mc)
{
    const size_t before = g_mc_io.size();
    for (int k = 0; k < kMcRingCount; k++) {
        const uintptr_t ring = mc + kMcRings + uintptr_t(k) * 0x18;
        const uintptr_t data = rd<uintptr_t>(ring);
        const uint32_t cap = rd<uint32_t>(ring + 8), head = rd<uint32_t>(ring + 0xc), count = rd<uint32_t>(ring + 0x10);
        if (!count) continue;
        bool ok = data && cap && count <= cap && head < cap && count <= 4096;
        for (uint32_t i = 0; ok && i < count; i++) {
            const uintptr_t slot = rd<uintptr_t>(data + size_t((head + i) % cap) * 8);
            ok = slot && slot_ring(rd<uintptr_t>(slot)) == k; // the exact class of this ring: else this MC stays unplaced
            if (ok) g_mc_io.emplace_back(slot, mc);
        }
        if (!ok) {
            g_mc_io.resize(before);
            g_mc_io_bad++;
            return;
        }
    }
}
// A fault reading an MC's rings (a game update moved them) turns the MC slot map off for the session, nothing else.
bool g_mc_io_dead = false;
void mc_io_add_safe(uintptr_t mc)
{
    if (g_mc_io_dead) return;
    const size_t before = g_mc_io.size();
    __try {
        mc_io_add(mc);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_mc_io_dead = true;
        g_mc_io.resize(before);
    }
}
uintptr_t mc_io_owner(uintptr_t slot)
{
    auto it = std::lower_bound(g_mc_io.begin(), g_mc_io.end(), std::make_pair(slot, uintptr_t(0)));
    return it != g_mc_io.end() && it->first == slot ? it->second : 0;
}
bool g_mc_io_on = false; // far_armed_lean or the host's weapon-driver feed wants the MC slot map

bool mc_blocks_raw(uintptr_t mc, uintptr_t* vts, uint32_t room, uint32_t* n, uint32_t* children)
{
    __try {
        const uintptr_t g = mc + 0x1c0;
        *children = rd<uint32_t>(g + 0xd8);
        const uintptr_t data = rd<uintptr_t>(g + 0x98);
        const uint32_t cap = rd<uint32_t>(g + 0xa0), head = rd<uint32_t>(g + 0xa4), count = rd<uint32_t>(g + 0xa8);
        if (count && (!data || !cap || count > cap || head >= cap || count > room)) return false;
        for (uint32_t i = 0; i < count; i++) {
            const uintptr_t b = rd<uintptr_t>(data + size_t((head + i) % cap) * 8);
            if (!b) return false;
            vts[i] = rd<uintptr_t>(b);
        }
        *n = count;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Its output slots (bool / number / composite out rings: ring 1, 3, 5) and whether it has video / audio outputs.
bool mc_outs_raw(uintptr_t mc, uintptr_t* slots, int8_t* kinds, uint32_t room, uint32_t* n, bool* av)
{
    __try {
        uint32_t m = 0;
        for (int k = 1; k < kMcRingCount; k += 2) {
            const uintptr_t ring = mc + kMcRings + uintptr_t(k) * 0x18;
            const uintptr_t data = rd<uintptr_t>(ring);
            const uint32_t cap = rd<uint32_t>(ring + 8), head = rd<uint32_t>(ring + 0xc), count = rd<uint32_t>(ring + 0x10);
            if (!count) continue;
            if (k >= 7) {
                *av = true; // video / audio out
                continue;
            }
            if (!data || !cap || count > cap || head >= cap || m + count > room) return false;
            for (uint32_t i = 0; i < count; i++) {
                slots[m] = rd<uintptr_t>(data + size_t((head + i) % cap) * 8);
                kinds[m++] = int8_t(k / 2); // 0 bool, 1 number, 2 composite
            }
        }
        *n = m;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
std::unordered_map<uintptr_t, mc_skip::Kind> g_mc_kind; // block class -> kind (update thread)
mc_skip::Kind mc_block_kind(uintptr_t vt)
{
    auto it = g_mc_kind.find(vt);
    if (it != g_mc_kind.end()) return it->second;
    std::string n = event_class(vt);
    const char* pre = "c_microprocessor_component_";
    const mc_skip::Kind k = n.rfind(pre, 0) == 0 ? mc_skip::kind_of(n.substr(strlen(pre))) : mc_skip::kUnknown;
    g_mc_kind[vt] = k;
    return k;
}

void feed_vehicle_comps(uintptr_t veh)
{
    g_feed_comps.clear();
    g_mc_io.clear();
    const uint32_t nb = rd<uint32_t>(veh + 0x10);
    for (uint32_t bi = 0; bi < nb; bi++) {
        const uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
        const auto* components = rd<const uintptr_t*>(body + g_lay.body_parts);
        const uint32_t capacity = rd<uint32_t>(body + g_lay.body_parts + 8), head = rd<uint32_t>(body + g_lay.body_parts + 0xc);
        const uint32_t nc = rd<uint32_t>(body + g_lay.body_parts + 0x10);
        if (!components || !nc || head >= capacity || nc > capacity) continue;
        for (const auto part : physics::ring_segments(components, capacity, head, nc))
            for (uintptr_t comp : part)
                if (comp) {
                    g_feed_comps.emplace_back(comp, feed_logic(rd<uintptr_t>(comp)));
                    if (g_mc_io_on && p1_class_code(rd<uintptr_t>(comp)) == kP1Mc) mc_io_add_safe(comp);
                }
    }
    std::sort(g_feed_comps.begin(), g_feed_comps.end());
    std::sort(g_mc_io.begin(), g_mc_io.end());
}

// Whether an output slot is in F: its owner is a logic part and one of its linked inputs isn't (unknown owners count
// as reaching a non-logic part: an upper bound).
uintptr_t g_feed_consumer = 0; // feed_member's answer: the first non-logic input's owner class

// The component owning a slot (the nearest at or below it, within kOwnerSpan), or 0.
uintptr_t feed_owner(uintptr_t slot)
{
    auto it = std::upper_bound(g_feed_comps.begin(), g_feed_comps.end(), std::make_pair(slot, int8_t(127)));
    if (it == g_feed_comps.begin()) return 0;
    --it;
    return slot - it->first < kOwnerSpan ? it->first : 0;
}

int8_t feed_member(uintptr_t slot, int c)
{
    g_feed_consumer = 0;
    const int owner = feed_owner_logic(slot, true);
    (owner < 0 ? g_fs.unowned : g_fs.owned)++;
    if (owner == 0) return 0;
    const bool unsure = owner < 0;
    const size_t ring = c == 2 ? 0xa0 : 0x20;
    const uintptr_t data = rd<uintptr_t>(slot + ring);
    const uint32_t cap = rd<uint32_t>(slot + ring + 8), head = rd<uint32_t>(slot + ring + 0xc), count = rd<uint32_t>(slot + ring + 0x10);
    if (!data || !cap || count > cap || head >= cap || count > 4096) return unsure ? 2 : 0;
    int8_t r = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uintptr_t in = rd<uintptr_t>(data + size_t((head + i) % cap) * 8);
        const int o = in ? feed_owner_logic(in) : 1;
        if (o == 0) {
            const uintptr_t comp = feed_owner(in);
            g_feed_consumer = comp ? rd<uintptr_t>(comp) : 0;
            return unsure ? 2 : 1;
        }
        if (o < 0) r = 2;
    }
    return r;
}
uint64_t g_feed_tick = 0;
struct FeedConsumer {
    uint64_t changes = 0, bytes = 0, db_bytes = 0;
};
std::unordered_map<uintptr_t, FeedConsumer> g_feed_consumers; // by consumer class (5 s window)

int feed_class(uintptr_t vt)
{
    auto it = g_feed_cls.find(vt);
    if (it != g_feed_cls.end()) return it->second;
    const std::string n = event_class(vt);
    const int c = n == "c_vehicle_logic_slot_output_bool" ? 0 : n == "c_vehicle_logic_slot_output_f32" ? 1
                : n == "c_vehicle_logic_slot_output_composite" ? 2 : -1;
    g_feed_cls[vt] = c;
    return c;
}

void census_feed()
{
    const uint64_t t0 = __rdtsc();
    g_feed_tick++;
    double players[kMaxPlayers][3];
    const int np = std::max(0, players_snapshot(players, kMaxPlayers));
    const double reach2 = census_kinds::kReachM * census_kinds::kReachM;
    g_fs.ticks++;
    for (size_t v = 0; v < g_veh.size(); v++) {
        const uintptr_t veh = g_veh[v].veh;
        bool low = true, anchored = false;
        double anchor[3];
        const bool out_of_reach = !(np && vehicle_d2(veh, players, np, low, anchor, anchored) <= reach2);
        const uintptr_t data = rd<uintptr_t>(veh + 0x50);
        const uint32_t cap = rd<uint32_t>(veh + 0x58), head = rd<uint32_t>(veh + 0x5c), count = rd<uint32_t>(veh + 0x60);
        if (!data || !cap || count > cap || head >= cap) continue;
        g_fs.vehicles++;
        g_fs.far_vehicles += out_of_reach;
        feed_vehicle_comps(veh);
        uint64_t bytes = 0, outs = 0, f_bytes = 0, f_sure_bytes = 0;
        for (uint32_t i = 0; i < count; i++) {
            const uintptr_t slot = rd<uintptr_t>(data + size_t((head + i) % cap) * 0x30 + 0x18);
            if (!slot) continue;
            const int c = feed_class(rd<uintptr_t>(slot));
            if (c < 0) {
                g_fs.other_slots++;
                continue;
            }
            outs++;
            g_fs.outputs[c]++;
            const uint32_t links = rd<uint32_t>(slot + (c == 2 ? 0xb0 : 0x30));
            if (links <= 4096) g_fs.links += links;
            FeedPrev& prev = g_feed_prev[slot];
            const bool seen = prev.tick + 1 == g_feed_tick;
            prev.tick = g_feed_tick;
            if (prev.f < 0 || g_feed_tick - prev.f_tick >= 600)
                prev.f = feed_member(slot, c), prev.f_tick = g_feed_tick, prev.consumer_vt = g_feed_consumer;
            g_fs.f_outputs += prev.f >= 1;
            g_fs.f_sure_outputs += prev.f == 1;
            float now[33] = {};
            int nv = 1;
            if (c == 0) now[0] = rd<uint8_t>(slot + 0x18) ? 1.0f : 0.0f;
            else if (c == 1) now[0] = rd<float>(slot + 0x18);
            else {
                nv = 33;
                memcpy(now, reinterpret_cast<const void*>(slot + 0x1c), 32 * sizeof(float));
                now[32] = static_cast<float>(rd<uint32_t>(slot + 0x18));
            }
            int diff = 0;
            for (int k = 0; k < nv; k++) diff += memcmp(&now[k], &prev.v[k], sizeof(float)) != 0;
            memcpy(prev.v, now, sizeof now);
            if (prev.f >= 1 && seen) {
                // deadband: a number counts only past max(0.001, 1% of the value last sent); a bool on any change
                int db = 0;
                if (!prev.sent_ok) {
                    db = nv;
                } else {
                    for (int k = 0; k < nv; k++) {
                        const float a = now[k], b = prev.sent[k];
                        const bool moved = c == 0 || (c == 2 && k == 32) ? a != b
                                                                          : !(std::fabs(a - b) <= std::max(0.001f, 0.01f * std::fabs(b)));
                        if (moved) db++;
                    }
                }
                const uint16_t b_raw = diff ? uint16_t(2 + (c == 1 ? 2 : c == 2 ? 4 + 2 * diff : 0)) : 0;
                const uint16_t b_db = db ? uint16_t(2 + (c == 1 ? 2 : c == 2 ? 4 + 2 * db : 0)) : 0;
                if (db) {
                    memcpy(prev.sent, now, sizeof now), prev.sent_ok = true;
                    g_fs.db_changed++;
                }
                for (int k = 0; k < 2; k++) {
                    if (k == 1 && prev.f != 1) break;
                    g_fs.enc[k][0] += b_raw;
                    g_fs.enc[k][1] += b_db;
                }
                prev.win[0] = std::max(prev.win[0], b_raw);
                prev.win[1] = std::max(prev.win[1], b_db);
                if (diff) {
                    FeedConsumer& fc = g_feed_consumers[prev.consumer_vt];
                    fc.changes++;
                    fc.bytes += b_raw;
                    fc.db_bytes += b_db;
                }
            }
            if (!seen || !diff) continue; // a new slot is part of the admission snapshot, not the stream
            g_fs.changed[c]++;
            if (out_of_reach) g_fs.far_changed[c]++;
            if (c == 0) g_fs.edges++, g_fs.far_edges += out_of_reach;
            const uint64_t b = 2 + (c == 1 ? 2 : c == 2 ? 4 + 2 * diff : 0);
            bytes += b;
            if (prev.f >= 1) {
                f_bytes += b;
                g_fs.f_changed++;
                if (c == 0) g_fs.f_edges++;
            }
            if (prev.f == 1) f_sure_bytes += b, g_fs.f_sure_changed++;
        }
        g_fs.max_outputs = std::max(g_fs.max_outputs, outs);
        if (bytes) bytes += 4;
        g_fs.bytes += bytes;
        if (out_of_reach) g_fs.far_bytes += bytes;
        g_fs.max_vehicle_bytes = std::max(g_fs.max_vehicle_bytes, bytes);
        if (f_bytes) f_bytes += 4;
        g_fs.f_bytes += f_bytes;
        if (out_of_reach) g_fs.f_far_bytes += f_bytes;
        if (f_sure_bytes) f_sure_bytes += 4;
        g_fs.f_sure_bytes += f_sure_bytes;
        if (out_of_reach) g_fs.f_sure_far_bytes += f_sure_bytes;
    }
    if (g_feed_tick % 4 == 0) // end of a 4-tick window: each F output sends once, its biggest message of the window
        for (auto& [slot, fp] : g_feed_prev) {
            if (fp.f < 1) continue;
            for (int k = 0; k < 2; k++) {
                if (k == 1 && fp.f != 1) break;
                g_fs.enc[k][2] += fp.win[0];
                g_fs.enc[k][3] += fp.win[1];
            }
            fp.win[0] = fp.win[1] = 0;
        }
    if (g_feed_tick % 600 == 0)
        for (auto it = g_feed_prev.begin(); it != g_feed_prev.end();)
            it = g_feed_tick - it->second.tick > 600 ? g_feed_prev.erase(it) : std::next(it);
    g_fs.cyc += __rdtsc() - t0;
}

void census_feed_raw()
{
    __try {
        census_feed();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_feed_prev.clear();
    }
}

constexpr uint32_t kP1Chunk = 1100 - 12;                 // network_fixes' packet minus its header
constexpr uint32_t kP1FullEvery = 30, kP1GatherEvery = 4; // gathers per whole vehicle; ticks per gather (~15 / s)
constexpr uintptr_t kP1MemberSpan = 0x1000;               // a slot further into its "owner" than this: owner unknown
std::once_flag g_p1_once;
int g_p1c_mode = 0;
uint64_t g_p1c_period_ms = 60000;
double g_p1c_near_m = 50.0;
bool g_p1h_on = false;       // [host] p1_feed: send the feed to clients that ask
bool g_p1h_radar = true;     // [host] p1_feed_radar: radars' read outputs are fed too (p1_radar clients stop scanning)
bool g_p1h_weapons = true;   // [host] p1_feed_weapon_drivers: outputs driving weapon / rocket parts are fed (far_armed_lean)
bool g_p1h_mc = false;       // [host] p1_feed_mc: microcontrollers' read outputs are fed (far MC skip on clients; off:
int g_p1r_mode = 0;
uint64_t g_p1r_period_ms = 60000;
bool g_p1r_phase = false;
uint64_t g_p1r_fed = 0; // radio-coupled vehicles fed (5 s window)
bool g_p1c_phase = false;
std::atomic<int> g_p1_capable{0};
std::atomic<DWORD> g_p1_capable_at{0};
std::mutex g_p1_mu; // g_p1_store, g_p1_outbox (network thread and update thread)
p1_feed::Store g_p1_store;
std::deque<std::vector<uint8_t>> g_p1_outbox;
std::unordered_map<uintptr_t, uint32_t> g_p1_names;
std::atomic<uint64_t> g_p1_chunks_ok{0}, g_p1_chunks_bad{0}, g_p1_chunks_sent{0}, g_p1_chunks_dropped{0};
bool g_p1_dead = false; // a fault: the feed stays off for the session
struct P1Stats {
    uint64_t ticks = 0, tier_p = 0, fed = 0, fed_off = 0, unfed = 0, mismatch = 0, writes = 0, wrong_class = 0;
    uint64_t compared = 0, agree = 0, bool_differ = 0; // phase off: the host's values against this PC's own gates
    uint64_t gathers = 0, vehicles = 0, outputs = 0, f_outputs = 0, full_entries = 0, delta_entries = 0, bytes = 0, cyc = 0;
} g_p1s;

void p1_settings()
{
    std::call_once(g_p1_once, [] {
        const wchar_t* ini = settings_ini();
        g_p1c_mode = int(GetPrivateProfileIntW(L"client", L"p1", 0, ini));
        if (g_p1c_mode < 0 || g_p1c_mode > 2) g_p1c_mode = 0;
        g_p1c_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"p1_period_s", 60, ini));
        g_p1c_near_m = double(std::clamp(GetPrivateProfileIntW(L"client", L"p1_near_m", 50, ini), 30u, 2000u));
        g_p1h_on = GetPrivateProfileIntW(L"host", L"p1_feed", 0, ini) != 0;
        g_fw_mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"far_wheels_half", 0, ini)));
        g_fw_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"far_wheels_period_s", 60, ini));
        g_p1r_mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"p1_radio", 0, ini)));
        g_rf_mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"p1_radar", 0, ini)));
        g_lean_mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"far_armed_lean", 0, ini)));
        g_lean_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"far_armed_lean_period_s", 60, ini));
        if (g_lean_mode > 0)
            swlog("far logic feed: armed far vehicles lean when every weapon driver comes from the host (%s)",
                  g_lean_mode == 2 ? "A/B" : "on");
        g_rf_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"p1_radar_period_s", 60, ini));
        g_p1h_radar = GetPrivateProfileIntW(L"host", L"p1_feed_radar", 1, ini) != 0;
        g_p1h_weapons = GetPrivateProfileIntW(L"host", L"p1_feed_weapon_drivers", 1, ini) != 0;
        g_p1h_mc = GetPrivateProfileIntW(L"host", L"p1_feed_mc", 0, ini) != 0;
        g_wsk_mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"far_wheels_settle", 0, ini)));
        g_wsk_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"far_wheels_settle_period_s", 60, ini));
        if (g_wsk_mode > 0)
            swlog("far logic feed: settled far wheels don't tick (%s; a real tick every %u at most)",
                  g_wsk_mode == 2 ? "A/B" : "on", wheel_settle::kRefresh);
        g_wf_mode = std::min(3, int(GetPrivateProfileIntW(L"client", L"far_wheels_fed", 0, ini)));
        g_wf_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"far_wheels_fed_period_s", 60, ini));
        g_wfh_on = GetPrivateProfileIntW(L"host", L"far_wheels_feed", 1, ini) != 0;
        if (g_wf_mode > 0)
            swlog("far logic feed: far wheels take the host's spin, steering and travel (%s)",
                  g_wf_mode == 2 ? "A/B" : g_wf_mode == 3 ? "check: every one runs for real and is compared" : "on");
        g_pres_reg.add(pres::kWheels, wheel_feed::kMagic, wf_receive, wf_wants);
        g_mcs_mode = std::min(3, int(GetPrivateProfileIntW(L"client", L"far_mc_skip", 0, ini)));
        g_mcs_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"far_mc_skip_period_s", 60, ini));
        g_mcs_latching = GetPrivateProfileIntW(L"client", L"far_mc_skip_latching", 0, ini) != 0;
        if (g_mcs_mode > 0)
            swlog("far logic feed: far microcontrollers fed by the host don't tick (%s%s)",
                  g_mcs_mode == 2 ? "A/B" : g_mcs_mode == 3 ? "dry run: counted only" : "on", g_mcs_latching ? ", latching ones too" : "");
        g_mc_io_on = g_lean_mode > 0 || g_mcs_mode > 0 || (g_p1h_on && (g_p1h_weapons || g_p1h_mc));
        g_p1r_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"p1_radio_period_s", 60, ini));
        if (g_p1r_mode) swlog("far logic feed: radio-coupled far vehicles fed too (%s)", g_p1r_mode == 2 ? "A/B" : "on");
        if (g_p1c_mode || g_p1h_on)
            swlog("far logic feed: client %s (beyond %.0f m), host feed %s", g_p1c_mode == 2 ? "A/B" : g_p1c_mode ? "on" : "off",
                  g_p1c_near_m, g_p1h_on ? "on" : "off");
    });
}
bool p1_hosting() { return g_server || host_flag() != 0; }

int g_hst_mode = -1;
uint64_t g_hst_period_ms = 45000;
bool g_hst_phase = false; // this tick: the ceiling's ON half
struct HostStill {
    uint64_t ticks = 0, still = 0, asleep = 0, moving = 0, unknown = 0, stopped = 0, stopped_units = 0;
} g_hst;
std::vector<uint8_t> g_hst_tag; // per vehicle index, this tick: 1 still, 0 moving, 2 unknown

int vehicle_still_raw(uintptr_t veh)
{
    __try {
        const uint32_t nb = rd<uint32_t>(veh + 0x10);
        if (!nb || nb > 4096) return -1;
        bool asleep = true;
        for (uint32_t bi = 0; bi < nb; bi++) {
            const uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
            const uintptr_t so = body ? rd<uintptr_t>(body + g_lay.body_scene) : 0;
            const uintptr_t bt = so ? rd<uintptr_t>(so + 0xb8) : 0;
            if (!bt || rd<int>(bt + 0x1f0) != 2) return -1; // CO_RIGID_BODY
            const int act = rd<int>(bt + 0x1b0);
            if (act == 2 || act == 5) continue;
            asleep = false;
            const double* lv = reinterpret_cast<const double*>(bt + 0x390);
            const double* av = reinterpret_cast<const double*>(bt + 0x3b0);
            if (lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2] > 0.0025 || av[0] * av[0] + av[1] * av[1] + av[2] * av[2] > 0.0025)
                return 0;
        }
        return asleep ? 2 : 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool host_still_wanted()
{
    if (g_hst_mode < 0) {
        g_hst_mode = std::min(2, int(GetPrivateProfileIntW(L"lab", L"host_still", 0, settings_ini())));
        g_hst_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"lab", L"host_still_period_s", 45, settings_ini()));
        if (g_hst_mode > 0)
            swlog("host still: %s (lab only; \"host still 5s\" lines)", g_hst_mode == 2 ? "census + ceiling A/B (still link groups"
                  " skip their logic in ON halves: wrong on purpose)" : "census");
    }
    return g_hst_mode > 0 && !g_rel_active && p1_hosting();
}

// vl_run, after the units are built and before any worker starts.
void host_still_decide()
{
    g_hst.ticks++;
    g_cen_tier.clear();
    g_hst_tag.assign(g_veh.size(), 2);
    for (size_t v = 0; v < g_veh.size(); v++) {
        const int s = vehicle_still_raw(g_veh[v].veh);
        if (s < 0) {
            g_hst.unknown++;
            continue;
        }
        g_hst_tag[v] = s == 2 ? 1 : 0;
        g_cen_tier[g_veh[v].veh] = s == 2 ? 1 : 0; // the class probe's split (cen_acc): 1 asleep, 0 the rest
        (s ? g_hst.still : g_hst.moving)++;
        if (s == 2) g_hst.asleep++;
    }
    if (!g_probe_tick && class_probe::sampled(++g_probe_loops)) {
        g_probe_tick = true;
        probe_acc()->ticks++;
    }
    if (g_probe_tick) g_cen_sampled++;
    g_hst_phase = g_hst_mode == 2 && (GetTickCount64() / g_hst_period_ms) % 2 == 1;
    if (!g_hst_phase) return;
    g_rel_frozen_veh.assign(g_veh.size(), 0), g_wb_wheels.clear();
    for (const Unit& u : g_units) {
        bool all = !u.vehicles.empty();
        for (int v : u.vehicles) all = all && size_t(v) < g_hst_tag.size() && g_hst_tag[v] == 1;
        if (!all) continue;
        for (int v : u.vehicles) g_rel_frozen_veh[v] = 1;
        g_rel_any_frozen = true;
        g_hst.stopped += u.vehicles.size();
        g_hst.stopped_units++;
    }
}

void log_host_still(double cyc_ms)
{
    class_probe::Acc sum[2];
    {
        std::lock_guard<std::mutex> lock(g_probe_mu);
        for (int t = 0; t < 2; t++)
            for (auto& a : g_cen_accs[t]) {
                sum[t].merge(*a);
                *a = class_probe::Acc{};
            }
    }
    const HostStill h = g_hst;
    const uint64_t sampled = g_cen_sampled;
    g_hst = HostStill{};
    g_cen_sampled = 0;
    if (!h.ticks) return;
    const double t = double(h.ticks), st = sampled ? double(sampled) : 1.0;
    std::string top[2];
    double z32[2], z33[2];
    for (int k = 0; k < 2; k++) {
        z32[k] = (sum[k].body_cycles + sum[k].class_cycles()) / cyc_ms / st;
        z33[k] = (sum[k].z33_body + sum[k].z33_water + sum[k].z33_push) / cyc_ms / st;
        for (const class_probe::Cell& c : sum[k].top(10)) {
            std::string nm = event_class(c.key);
            const char* pre = "c_scene_vehicle_component_";
            if (nm.rfind(pre, 0) == 0) nm = nm.substr(strlen(pre));
            char buf[96];
            snprintf(buf, sizeof buf, "%s%s %.3f (%.0f)", top[k].empty() ? "" : ", ", nm.c_str(), c.cycles / cyc_ms / st, c.calls / st);
            top[k] += buf;
        }
    }
    swlog("host still 5s: %s, phase %s; %.1f vehicles per tick: %.1f still (%.1f of them asleep), %.1f moving, %.1f unreadable;"
          " stopped %.1f vehicles in %.1f link groups per tick; timed ticks %llu: asleep zone 0x32 %.3f ms (body pass %.3f, %.0f"
          " bodies) + zone 0x33 %.3f ms, the rest zone 0x32 %.3f ms (body pass %.3f) + zone 0x33 %.3f ms (thread-ms per tick)",
          g_hst_mode == 2 ? "A/B" : "census", g_hst_phase ? "ON" : "off", (h.still + h.moving + h.unknown) / t, h.still / t,
          h.asleep / t, h.moving / t, h.unknown / t, h.stopped / t, h.stopped_units / t, static_cast<unsigned long long>(sampled), z32[1],
          sum[1].body_cycles / cyc_ms / st, sum[1].bodies / st, z33[1], z32[0], sum[0].body_cycles / cyc_ms / st, z33[0]);
    swlog("  asleep vehicles' classes (ms, calls per timed tick): %s", top[1].empty() ? "none" : top[1].c_str());
    swlog("  other vehicles' classes (ms, calls per timed tick): %s", top[0].empty() ? "none" : top[0].c_str());
}
void host_still_log(double cyc_ms)
{
    if (g_hst_mode <= 0 || !g_hst.ticks) return;
    log_class_probe(cyc_ms, "host");
    log_host_still(cyc_ms);
}

uint32_t p1_owner_hash(uintptr_t vt)
{
    auto it = g_p1_names.find(vt);
    if (it != g_p1_names.end()) return it->second;
    const uint32_t h = p1_feed::name_hash(event_class(vt).c_str());
    g_p1_names[vt] = h;
    return h;
}
// The component a slot is a member of (feed_vehicle_comps' table for this vehicle), or 0.
uintptr_t p1_owner(uintptr_t slot)
{
    const uintptr_t o = feed_owner(slot);
    return o && slot - o < kP1MemberSpan ? o : 0;
}
struct P1Ring {
    uintptr_t data = 0;
    uint32_t cap = 0, head = 0, count = 0;
    bool read(uintptr_t veh)
    {
        data = rd<uintptr_t>(veh + 0x50), cap = rd<uint32_t>(veh + 0x58), head = rd<uint32_t>(veh + 0x5c), count = rd<uint32_t>(veh + 0x60);
        return data && cap && count && count <= cap && head < cap && count <= p1_feed::kMaxIndex + 1u;
    }
    uintptr_t slot(uint32_t i) const { return rd<uintptr_t>(data + size_t((head + i) % cap) * 0x30 + 0x18); }
};
// Both PCs: the ring's length, each slot's class and each logic output's owner class (feed_vehicle_comps first).
uint32_t p1_fingerprint(const P1Ring& r)
{
    p1_feed::Fingerprint fp;
    fp.add(r.count);
    for (uint32_t i = 0; i < r.count; i++) {
        const uintptr_t slot = r.slot(i);
        const int c = slot ? feed_class(rd<uintptr_t>(slot)) : -2;
        fp.add(c == -2 ? 4u : c < 0 ? 3u : uint32_t(c));
        if (c < 0) continue;
        const uintptr_t o = p1_owner(slot);
        fp.add(o ? p1_owner_hash(rd<uintptr_t>(o)) : 0u);
    }
    return fp.h;
}
// Host: whether a gate output is fed (one of its linked inputs belongs to a part the client still runs, or to no known
// part: microcontroller IO slots live apart from their MC).
bool p1_live_reader(uintptr_t slot, int c);
bool p1_fed_output(uintptr_t slot, int c)
{
    uintptr_t o = p1_owner(slot);
    // an MC's output slots live apart from it (the MC IO map places them): fed like a gate's ([host] p1_feed_mc)
    const uintptr_t mc = g_p1h_mc ? mc_io_owner(slot) : 0;
    if (mc) o = mc;
    if (!o) return false;
    const P1Code oc = p1_class_code(rd<uintptr_t>(o));
    if (oc != kP1Gate && !(oc == kP1Radar && g_p1h_radar) && !(oc == kP1Mc && mc)) return false;
    return p1_live_reader(slot, c);
}
// Host ([host] p1_feed_weapon_drivers): an output with a linked input on a weapon or solid rocket part is fed whatever
// owns it (a seat, an MC, a sensor): a client's armed far vehicle in lean mode stops those producers (far_lean_core.h).
bool p1_drives_weapon(uintptr_t slot, int c)
{
    const size_t ring = c == 2 ? 0xa0 : 0x20;
    const uintptr_t data = rd<uintptr_t>(slot + ring);
    const uint32_t cap = rd<uint32_t>(slot + ring + 8), head = rd<uint32_t>(slot + ring + 0xc), count = rd<uint32_t>(slot + ring + 0x10);
    if (!count || !data || !cap || count > cap || head >= cap || count > 4096) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uintptr_t in = rd<uintptr_t>(data + size_t((head + i) % cap) * 8);
        if (!in) continue;
        uintptr_t o = p1_owner(in);
        if (!o) o = mc_io_owner(in);
        const P1Code k = o ? p1_class_code(rd<uintptr_t>(o)) : kP1Other;
        if (k == kP1Weapon || k == kP1Rocket) return true;
    }
    return false;
}
// One of the slot's linked inputs belongs to a part a client still runs on a fed vehicle (anything but a gate or a
// camera), or to no known part (microcontroller IO slots live apart from their MC); can't tell = yes.
bool p1_live_reader(uintptr_t slot, int c)
{
    const size_t ring = c == 2 ? 0xa0 : 0x20;
    const uintptr_t data = rd<uintptr_t>(slot + ring);
    const uint32_t cap = rd<uint32_t>(slot + ring + 8), head = rd<uint32_t>(slot + ring + 0xc), count = rd<uint32_t>(slot + ring + 0x10);
    if (!count) return false;
    if (!data || !cap || count > cap || head >= cap || count > 4096) return true; // can't tell: feed it
    for (uint32_t i = 0; i < count; i++) {
        const uintptr_t in = rd<uintptr_t>(data + size_t((head + i) % cap) * 8);
        if (!in) continue;
        const uintptr_t io = p1_owner(in);
        if (!io) return true;
        const P1Code k = p1_class_code(rd<uintptr_t>(io));
        if (k != kP1Gate && k != kP1Camera) return true;
    }
    return false;
}
void p1_read(uintptr_t slot, int c, p1_feed::Value& v)
{
    v = p1_feed::Value{};
    v.kind = uint8_t(c);
    if (c == 0) v.mask = rd<uint8_t>(slot + 0x18) ? 1u : 0u;
    else if (c == 1) v.v[0] = rd<float>(slot + 0x18);
    else {
        v.mask = rd<uint32_t>(slot + 0x18);
        memcpy(v.v, reinterpret_cast<const void*>(slot + 0x1c), sizeof v.v);
    }
}
void p1_write(uintptr_t slot, const p1_feed::Value& v)
{
    if (v.kind == 0) *reinterpret_cast<volatile uint8_t*>(slot + 0x18) = uint8_t(v.mask & 1);
    else if (v.kind == 1) *reinterpret_cast<volatile float*>(slot + 0x18) = v.v[0];
    else {
        *reinterpret_cast<volatile uint32_t*>(slot + 0x18) = v.mask;
        memcpy(reinterpret_cast<void*>(slot + 0x1c), v.v, sizeof v.v);
    }
}

// --- host (update thread, start of the vehicle loop: every slot holds last tick's value) ----------------------------
struct P1HostVeh {
    uintptr_t veh = 0, data = 0;
    uint32_t count = 0, fp = 0;
    uint64_t seen = 0;
    std::vector<uint8_t> f, has, repeat;
    std::vector<p1_feed::Value> sent;
};
std::unordered_map<uint32_t, P1HostVeh> g_p1h;
uint64_t g_p1h_tick = 0, g_p1h_gathers = 0;

void p1_host_gather()
{
    const uint64_t t0 = __rdtsc();
    const DWORD now = GetTickCount();
    if (g_p1_capable.load(std::memory_order_relaxed) <= 0 || now - g_p1_capable_at.load(std::memory_order_relaxed) > 3000) {
        if (!g_p1h.empty()) g_p1h.clear();
        return;
    }
    if (++g_p1h_tick % kP1GatherEvery) return;
    const uint64_t g = ++g_p1h_gathers;
    g_p1s.gathers++;
    p1_feed::ChunkWriter w(kP1Chunk, uint32_t(g));
    std::vector<std::vector<uint8_t>> out;
    auto flush = [&] {
        std::vector<uint8_t> c = w.take();
        if (!c.empty()) g_p1s.bytes += c.size(), out.push_back(std::move(c));
    };
    for (const Veh& gv : g_veh) {
        P1Ring r;
        if (!r.read(gv.veh)) continue;
        g_p1s.vehicles++;
        P1HostVeh& h = g_p1h[gv.id];
        h.seen = g;
        const bool changed = h.veh != gv.veh || h.data != r.data || h.count != r.count;
        const bool full = changed || (g + gv.id) % kP1FullEvery == 0;
        if (full) {
            feed_vehicle_comps(gv.veh);
            h.fp = p1_fingerprint(r);
            if (changed) {
                h.veh = gv.veh, h.data = r.data, h.count = r.count;
                h.sent.assign(r.count, p1_feed::Value{}), h.has.assign(r.count, 0), h.repeat.assign(r.count, 0);
            }
            h.f.assign(r.count, 0);
            for (uint32_t i = 0; i < r.count; i++) {
                const uintptr_t slot = r.slot(i);
                const int c = slot ? feed_class(rd<uintptr_t>(slot)) : -1;
                h.f[i] = c >= 0 && (p1_fed_output(slot, c) || (g_p1h_weapons && p1_drives_weapon(slot, c)));
            }
        }
        const uint8_t flags = full ? p1_feed::kFull : 0;
        if (!w.begin(gv.id, flags, uint16_t(r.count), h.fp)) {
            flush();
            w.begin(gv.id, flags, uint16_t(r.count), h.fp);
        }
        for (uint32_t i = 0; i < r.count; i++) {
            if (!h.f[i]) continue;
            g_p1s.outputs++;
            const uintptr_t slot = r.slot(i);
            const int c = slot ? feed_class(rd<uintptr_t>(slot)) : -1;
            if (c < 0) continue;
            g_p1s.f_outputs++;
            p1_feed::Value now_v;
            p1_read(slot, c, now_v);
            p1_feed::Value& sent = h.sent[i];
            const bool first = !h.has[i] || sent.kind != now_v.kind;
            const bool due = full || first || p1_feed::delta_due(now_v, sent) || h.repeat[i];
            if (!due) continue;
            const uint32_t ch = c == 2 ? p1_feed::channels_to_send(now_v, full || first ? nullptr : &sent) : 0;
            if (!w.add(uint16_t(i), now_v, ch)) {
                w.end(full);
                flush();
                w.begin(gv.id, flags, uint16_t(r.count), h.fp);
                w.add(uint16_t(i), now_v, ch);
            }
            (full ? g_p1s.full_entries : g_p1s.delta_entries)++;
            // bools: a change goes out again in the next two gathers (the feed is unreliable)
            const bool edge = c == 0 && !first && (now_v.mask & 1) != (sent.mask & 1);
            if (edge) h.repeat[i] = 2;
            else if (h.repeat[i]) h.repeat[i]--;
            if (c == 2 && !(full || first)) {
                sent.mask = now_v.mask;
                for (int k = 0; k < 32; k++)
                    if (ch & (1u << k)) sent.v[k] = now_v.v[k];
            } else {
                sent = now_v;
            }
            h.has[i] = 1;
        }
        w.end(full);
    }
    flush();
    if (g % 64 == 0)
        for (auto it = g_p1h.begin(); it != g_p1h.end();) it = g - it->second.seen > 64 ? g_p1h.erase(it) : std::next(it);
    {
        std::lock_guard<std::mutex> lock(g_p1_mu);
        for (auto& c : out) g_p1_outbox.push_back(std::move(c));
        while (g_p1_outbox.size() > 512) g_p1_outbox.pop_front(), g_p1_chunks_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    g_p1s.cyc += __rdtsc() - t0;
}

// --- client (update thread, in rel_decide after the link groups: before the workers start) --------------------------
struct RadarSlot {
    uintptr_t comp;
    uint16_t index; // in the vehicle's output ring
    bool live;      // a part this PC still runs reads it: it must come from the host before the radar may hold
};
struct P1ClientVeh {
    uintptr_t veh = 0, data = 0;
    uint32_t count = 0, fp = 0;
    uint64_t fp_tick = 0, seen = 0;
    bool p = false; // Tier P last tick (hysteresis)
    std::vector<RadarSlot> radar; // its radars' output slots (with the fingerprint)
    std::vector<far_lean::Driver> drivers; // output slots linked to its weapon / rocket parts (far_armed_lean)
    struct Mc {
        uintptr_t mc;
        uint8_t why; // 0 may skip, 1 Lua / video / audio / group, 2 an unknown block, 3 latching, 4 unreadable
        std::vector<mc_skip::Out> outs;
    };
    std::vector<Mc> mcs; // its MCs (far_mc_skip)
    bool drivers_bad = false;              // a link ring that couldn't be read: never lean
};
uint64_t g_drv_by_owner[16] = {}, g_drv_in_weapon = 0, g_drv_in_unknown = 0;
std::unordered_map<uintptr_t, uint64_t> g_drv_other; // "other part" producers by class
bool lean_drivers(const P1Ring& r, std::vector<far_lean::Driver>& out)
{
    out.clear();
    for (uint32_t i = 0; i < r.count && i < 0xffff; i++) {
        const uintptr_t slot = r.slot(i);
        const int k = slot ? feed_class(rd<uintptr_t>(slot)) : -1;
        if (k < 0) continue;
        const size_t ring = k == 2 ? 0xa0 : 0x20;
        const uintptr_t data = rd<uintptr_t>(slot + ring);
        const uint32_t cap = rd<uint32_t>(slot + ring + 8), head = rd<uint32_t>(slot + ring + 0xc), count = rd<uint32_t>(slot + ring + 0x10);
        if (!count) continue;
        if (!data || !cap || count > cap || head >= cap || count > 4096) return false;
        for (uint32_t j = 0; j < count; j++) {
            const uintptr_t in = rd<uintptr_t>(data + size_t((head + j) % cap) * 8);
            if (!in) continue;
            uintptr_t o = p1_owner(in);
            if (!o) o = mc_io_owner(in);
            // an input of no known part of this vehicle (another vehicle of its link group) may feed a weapon too:
            // counted, so its output must come from the host as well
            const P1Code oc = o ? p1_class_code(rd<uintptr_t>(o)) : kP1Weapon;
            if (oc == kP1Weapon || oc == kP1Rocket) {
                uintptr_t so = p1_owner(slot);
                if (!so) so = mc_io_owner(slot);
                const P1Code sc = so ? p1_class_code(rd<uintptr_t>(so)) : kP1Other;
                out.push_back(far_lean::Driver{uint16_t(i), int8_t(k), true});
                g_drv_by_owner[so ? std::min<int>(sc, 14) : 15]++;
                (o ? g_drv_in_weapon : g_drv_in_unknown)++;
                if (so && sc == kP1Other) g_drv_other[rd<uintptr_t>(so)]++;
                break;
            }
        }
    }
    return true;
}
std::unordered_map<uint32_t, P1ClientVeh> g_p1c;
uint64_t g_p1c_tick = 0;

// far_mc_skip: this vehicle's MCs (g_feed_comps / g_mc_io hold its parts), with what keeps each one running and its
// output slots by ring index.
void mc_entries(const P1Ring& r, std::vector<P1ClientVeh::Mc>& out)
{
    out.clear();
    std::unordered_map<uintptr_t, int32_t> index;
    for (uint32_t i = 0; i < r.count && i < 0xffff; i++)
        if (const uintptr_t sl = r.slot(i)) index[sl] = int32_t(i);
    static uintptr_t vts[2048], slots[1024];
    static int8_t kinds[1024];
    for (const auto& [comp, logic] : g_feed_comps) {
        (void)logic;
        if (p1_class_code(rd<uintptr_t>(comp)) != kP1Mc) continue;
        P1ClientVeh::Mc m{comp, 0, {}};
        uint32_t nb = 0, children = 0, no = 0;
        bool av = false;
        if (!mc_blocks_raw(comp, vts, 2048, &nb, &children) || !mc_outs_raw(comp, slots, kinds, 1024, &no, &av)) {
            m.why = 4;
        } else if (children || av) {
            m.why = 1;
        } else {
            std::vector<mc_skip::Kind> ks;
            ks.reserve(nb);
            for (uint32_t i = 0; i < nb; i++) ks.push_back(mc_block_kind(vts[i]));
            if (!mc_skip::kinds_allow(ks, true)) {
                bool keep = false;
                for (mc_skip::Kind k : ks) keep |= k == mc_skip::kKeep;
                m.why = keep ? 1 : 2;
            } else if (!g_mcs_latching && !mc_skip::kinds_allow(ks, false)) {
                m.why = 3;
            }
            for (uint32_t i = 0; i < no; i++) {
                auto it = index.find(slots[i]);
                m.outs.push_back(mc_skip::Out{it == index.end() ? -1 : it->second, kinds[i], p1_live_reader(slots[i], kinds[i])});
            }
        }
        out.push_back(std::move(m));
    }
}

void p1_client_tick(const std::vector<int>& root, size_t n)
{
    // g_rf_prev / g_rf_ok / g_rf_fix / g_lean / g_p1c_skip / g_fw_far: reset at the vehicle loop's entry (vl_run)
    g_p1c_skip.clear();
    g_fw_far.clear();
    g_fw_phase = false;
    if (g_p1c_mode <= 0 || g_p1_dead || !g_rel_ids_ok || n != g_veh.size()) return;
    const uint64_t now = GetTickCount64(), t = ++g_p1c_tick;
    g_p1c_phase = g_p1c_mode == 1 || (now / g_p1c_period_ms) % 2 == 0;
    g_p1r_phase = g_p1r_mode == 1 || (g_p1r_mode == 2 && (now / g_p1r_period_ms) % 2 == 0);
    g_lean_phase = g_lean_mode > 0 && !p1_hosting() &&
                   (g_lean_mode == 1 || (g_lean_mode == 2 && (now / g_lean_period_ms) % 2 == 0));
    g_lean_cand.assign(n, 0);
    g_wsk_tick++;
    g_wsk_phase = g_wsk_mode > 0 && !p1_hosting() && (g_wsk_mode == 1 || (now / g_wsk_period_ms) % 2 == 0);
    g_mcs_phase = (g_mcs_mode == 1 || (g_mcs_mode == 2 && (now / g_mcs_period_ms) % 2 == 0)) && !p1_hosting();
    g_rf_phase = g_rf_vt && g_rf_off.counter && !p1_hosting() &&
                 (g_rf_mode == 1 || (g_rf_mode == 2 && (now / g_rf_period_ms) % 2 == 0));
    const uint32_t not_far = rel::kNoPosition | rel::kWarmup | (g_p1r_phase ? 0u : uint32_t(rel::kRadio));
    g_fw_tick = t;
    g_fw_phase = g_fw_mode > 0 && g_fw_state.load(std::memory_order_relaxed) >= 0 && !p1_hosting() &&
                 (g_fw_mode == 1 || (now / g_fw_period_ms) % 2 == 0);
    g_p1s.ticks++;
    const double near2 = g_p1c_near_m * g_p1c_near_m, wake2 = (g_p1c_near_m - 10.0) * (g_p1c_near_m - 10.0);
    std::vector<uint8_t> tp(n, 0), group_near(n, 0);
    for (size_t v = 0; v < n; v++) {
        P1ClientVeh& c = g_p1c[g_veh[v].id];
        c.seen = t;
        if (g_rel_frozen_veh[v]) continue; // doesn't run at all this tick
        const double d2 = g_rel_d2[v];
        bool beyond = std::isfinite(d2) && d2 > (c.p ? wake2 : near2);
        if (g_rel_reasons[v] & not_far) beyond = false;
        tp[v] = beyond;
        if (!beyond && size_t(root[v]) < n) group_near[size_t(root[v])] = 1;
    }
    std::lock_guard<std::mutex> lock(g_p1_mu);
    if (t % 300 == 0) {
        g_p1_store.forget_old(now);
        for (auto it = g_p1c.begin(); it != g_p1c.end();) it = t - it->second.seen > 300 ? g_p1c.erase(it) : std::next(it);
    }
    for (size_t v = 0; v < n; v++) {
        if (tp[v] && size_t(root[v]) < n && group_near[size_t(root[v])]) tp[v] = 0;
        P1ClientVeh& c = g_p1c[g_veh[v].id];
        c.p = tp[v];
        if (!tp[v]) continue;
        if (g_fw_phase) g_fw_far.push_back(g_veh[v].veh);
        g_p1s.tier_p++;
        P1Ring r;
        if (!r.read(g_veh[v].veh)) continue;
        if (c.veh != g_veh[v].veh || c.data != r.data || c.count != r.count || t - c.fp_tick >= 120) {
            feed_vehicle_comps(g_veh[v].veh);
            c.fp = p1_fingerprint(r);
            c.veh = g_veh[v].veh, c.data = r.data, c.count = r.count, c.fp_tick = t;
            if (g_lean_mode > 0) c.drivers_bad = !lean_drivers(r, c.drivers);
            if (g_mcs_mode > 0) mc_entries(r, c.mcs);
            c.radar.clear();
            if (g_rf_mode > 0 && g_rf_vt)
                for (uint32_t i = 0; i < r.count && i < 0xffff; i++) {
                    const uintptr_t slot = r.slot(i);
                    const int k = slot ? feed_class(rd<uintptr_t>(slot)) : -1;
                    const uintptr_t o = k >= 0 ? p1_owner(slot) : 0;
                    if (o && rd<uintptr_t>(o) == g_rf_vt) c.radar.push_back(RadarSlot{o, uint16_t(i), p1_live_reader(slot, k)});
                }
        }
        const p1_feed::Vehicle* fv = g_p1_store.fed(g_veh[v].id, uint16_t(r.count), c.fp, now);
        if (!fv) {
            const p1_feed::Vehicle* any = g_p1_store.find(g_veh[v].id);
            (any && any->ring == r.count && any->fp != c.fp ? g_p1s.mismatch : g_p1s.unfed)++;
            continue;
        }
        if (!g_p1c_phase) {
            g_p1s.fed_off++;
            // check (one tick in 8): this PC's own gates run now; the host's values for the same slots should agree
            // with theirs but for timing (pose stream delay). A wrong ring mapping would make them disagree.
            if (t % 8 == 0)
                for (const auto& [index, val] : fv->values) {
                    const uintptr_t slot = r.slot(index);
                    if (!slot || feed_class(rd<uintptr_t>(slot)) != int(val.kind)) continue;
                    p1_feed::Value mine;
                    p1_read(slot, val.kind, mine);
                    g_p1s.compared++;
                    if (!p1_feed::delta_due(mine, val)) g_p1s.agree++;
                    else if (val.kind == p1_feed::kBool) g_p1s.bool_differ++;
                }
            continue;
        }
        // every slot first: a single one of another class and the vehicle keeps running its gates
        bool ok = true;
        for (const auto& [index, val] : fv->values) {
            const uintptr_t slot = r.slot(index);
            if (!slot || feed_class(rd<uintptr_t>(slot)) != int(val.kind)) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            g_p1s.wrong_class++;
            continue;
        }
        for (const auto& [index, val] : fv->values) p1_write(r.slot(index), val);
        g_p1s.writes += fv->values.size();
        g_p1s.fed++;
        if (g_lean_phase && g_rel_reasons[v] == rel::kArmed) { // far_armed_lean: every weapon driver from the host?
            g_lean_armed_only++;
            g_lean_drivers += c.drivers.size();
            const bool fed = !c.drivers_bad && far_lean::drivers_fed(c.drivers, [&](uint16_t index) {
                auto it = fv->values.find(index);
                const uintptr_t slot = it == fv->values.end() ? 0 : r.slot(index);
                return slot && feed_class(rd<uintptr_t>(slot)) == int(it->second.kind) ? int(it->second.kind) : -1;
            });
            if (far_lean::eligible(g_rel_reasons[v], rel::kArmed, true, fed)) g_lean_cand[v] = 1;
            else g_lean_unfed++;
        }
        if ((g_mcs_phase || g_mcs_mode == 3) && !c.mcs.empty()) { // far_mc_skip
            auto fed_kind = [&](uint16_t index) {
                auto it = fv->values.find(index);
                const uintptr_t slot = it == fv->values.end() ? 0 : r.slot(index);
                return slot && feed_class(rd<uintptr_t>(slot)) == int(it->second.kind) ? int(it->second.kind) : -1;
            };
            for (const auto& m : c.mcs) {
                g_mcs_seen++;
                if (m.why) {
                    g_mcs_why[m.why]++;
                    continue;
                }
                if (!mc_skip::outputs_fed(m.outs, fed_kind)) {
                    g_mcs_unfed++;
                    continue;
                }
                g_mcs_would++;
                if (g_mcs_mode != 3) g_mc_skip.push_back(m.mc);
            }
        }
        if (g_rf_phase && !c.radar.empty()) { // p1_radar: radars whose read outputs all came from the host hold
            const size_t from = g_rf_fix.size();
            std::vector<uintptr_t>& bad = g_rf_bad;
            bad.clear();
            auto is_bad = [&bad](uintptr_t comp) { return std::find(bad.begin(), bad.end(), comp) != bad.end(); };
            for (const RadarSlot& rs : c.radar) {
                if (!rs.live || is_bad(rs.comp)) continue;
                auto it = fv->values.find(rs.index);
                const uintptr_t slot = r.slot(rs.index);
                if (it == fv->values.end() || !slot || feed_class(rd<uintptr_t>(slot)) != int(it->second.kind)) {
                    bad.push_back(rs.comp); // unfed reader: this radar keeps scanning (an older host, or a reader added since)
                    g_rf_unfed++;
                    continue;
                }
                g_rf_fix.push_back(RadarFix{rs.comp, slot, it->second});
            }
            for (const RadarSlot& rs : c.radar)
                if (!is_bad(rs.comp) && (g_rf_ok.empty() || g_rf_ok.back() != rs.comp)) g_rf_ok.push_back(rs.comp);
            if (!bad.empty()) // drop their fixes (they run as before)
                g_rf_fix.erase(std::remove_if(g_rf_fix.begin() + ptrdiff_t(from), g_rf_fix.end(),
                                              [&](const RadarFix& f) { return is_bad(f.comp); }),
                               g_rf_fix.end());
        }
        if (g_rel_reasons[v] & rel::kRadio) g_p1r_fed++;
        g_p1c_skip.push_back(g_veh[v].veh);
    }
    std::sort(g_p1c_skip.begin(), g_p1c_skip.end());
    std::sort(g_fw_far.begin(), g_fw_far.end());
    std::sort(g_rf_ok.begin(), g_rf_ok.end());
    g_rf_ok.erase(std::unique(g_rf_ok.begin(), g_rf_ok.end()), g_rf_ok.end());
    // a link group leans whole or not at all: a running vehicle of the group that isn't a candidate (near, radio, an
    // unfed driver, ...) may read the lean ones' connectors, electric network or anything else they stop (review)
    if (g_lean_phase) {
        far_lean::group_filter(g_lean_cand, g_rel_frozen_veh, root, g_lean_bad, g_lean_ok);
        for (size_t v = 0; v < n; v++)
            if (g_lean_ok[v]) g_lean.push_back(g_veh[v].veh), g_lean_n++;
            else if (g_lean_cand[v]) g_lean_group++;
    }
    std::sort(g_lean.begin(), g_lean.end());
    if (g_sph_census && ++g_sph_snap % 30 == 0) {
        std::lock_guard<std::mutex> lk(g_sph_mu);
        g_sph_state.clear();
        for (size_t v = 0; v < n; v++) {
            const uint8_t fz = v < g_rel_frozen_veh.size() ? g_rel_frozen_veh[v] : 0;
            g_sph_state[g_veh[v].veh] = fz == 1 ? 1 : fz == 2 ? 2 : std::binary_search(g_lean.begin(), g_lean.end(), g_veh[v].veh) ? 3 : 4;
            if (fz == 1) { // a stopped vehicle's wheels don't tick: name their spheres from its parts
                uintptr_t sph[64];
                const size_t k = sph_of_vehicle(g_veh[v].veh, sph, 64);
                for (size_t i = 0; i < k; i++) g_sph_veh[sph[i]] = g_veh[v].veh;
            }
        }
        if (g_sph_veh.size() > 20000) g_sph_veh.clear();
    }
    std::sort(g_mc_skip.begin(), g_mc_skip.end());
    std::stable_sort(g_rf_fix.begin(), g_rf_fix.end(), [](const RadarFix& a, const RadarFix& b) { return a.comp < b.comp; });
}
void p1_client_tick_raw(const std::vector<int>& root, size_t n)
{
    p1_settings();
    __try {
        p1_client_tick(root, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_p1c_skip.clear();
        g_p1_dead = true;
        swlog("far logic feed: a fault on this PC's side; off for the session (vehicles run their logic as before)");
    }
}
void p1_host_gather_raw()
{
    p1_settings();
    if (!g_p1h_on || g_p1_dead || !p1_hosting()) return;
    __try {
        p1_host_gather();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_p1h.clear();
        g_p1_dead = true;
        swlog("far logic feed: a fault while gathering; the host stops sending it for the session");
    }
}
// --- far wheels from the host ([client] far_wheels_fed / [host] far_wheels_feed; wheel_feed_core.h) ----------------
void wf_apply(uintptr_t comp, const wheel_feed::Fields& F, const wheel_feed::Rec& r, const wheel_feed::State& s,
              const double* hull, uintptr_t scene)
{
    *reinterpret_cast<float*>(comp + F.steer) = r.steer;
    *reinterpret_cast<float*>(comp + F.travel) = r.travel;
    *reinterpret_cast<float*>(comp + F.rate) = r.rate;
    float* const angle = reinterpret_cast<float*>(comp + F.angle);
    *angle = wheel_feed::advance_by(*angle, r.step);
    double m[16];
    memcpy(m, reinterpret_cast<const void*>(s.sphere + wheel_settle::kSphereMatrix), sizeof m);
    wheel_feed::predict(hull, s.local, s.travel0, r.travel, m + 12);
    g_body_entry(scene, s.sphere, m);
}
void wf_after_real(uintptr_t comp, const wheel_feed::Fields& F, wheel_feed::State& s, const wheel_settle::State& cap,
                   const double* hull, const float* arg6, uintptr_t scene, const wheel_feed::Rec* check)
{
    g_wf_ran.fetch_add(1, std::memory_order_relaxed);
    const float t = *reinterpret_cast<const float*>(comp + F.travel);
    const bool posted = cap.posts == 1 && cap.layout && cap.scene == scene && cap.sphere == rd<uintptr_t>(comp + F.sphere);
    if (check && s.have && posted) {
        // where the old reference puts the sphere with this tick's own travel: the tick's post, to the millimetre
        double o[3];
        wheel_feed::predict(hull, s.local, s.travel0, t, o);
        const double d = std::sqrt((o[0] - cap.origin[0]) * (o[0] - cap.origin[0]) + (o[1] - cap.origin[1]) * (o[1] - cap.origin[1]) +
                                   (o[2] - cap.origin[2]) * (o[2] - cap.origin[2]));
        g_wf_checks.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(g_wf_cmp_mu);
            g_wf_cmp_n++;
            g_wf_d_origin = std::max(g_wf_d_origin, d);
            g_wf_d_rate += std::fabs(double(check->rate) - *reinterpret_cast<const float*>(comp + F.rate));
            g_wf_d_steer += std::fabs(double(check->steer) - *reinterpret_cast<const float*>(comp + F.steer));
            const double dt = std::fabs(double(check->travel) - t);
            g_wf_d_travel += dt, g_wf_max_travel = std::max(g_wf_max_travel, dt);
        }
        if (!(d < 0.005)) {
            g_wf_check_bad.fetch_add(1, std::memory_order_relaxed);
            if (!g_wf_dead.exchange(true))
                swlog("far wheels fed: a check's real tick posted its sphere %.4f m from the prediction; off for the session", d);
        }
    }
    s.have = posted && wheel_feed::rigid(hull);
    if (s.have) {
        wheel_feed::local_of(hull, cap.origin, s.local);
        s.travel0 = t, s.sphere = cap.sphere, s.scene = cap.scene, s.hull = reinterpret_cast<uintptr_t>(hull);
        memcpy(s.arg6, arg6, sizeof s.arg6);
        s.voxel[0] = rd<int32_t>(comp + 0x18), s.voxel[1] = rd<int32_t>(comp + 0x1c), s.voxel[2] = rd<int32_t>(comp + 0x20);
    }
}

// The vehicle's wheels with their place (body, voxel), unsorted; raw reads under SEH, no destructors here.
struct WfRaw {
    wheel_feed::Key k;
    uintptr_t comp;
};
size_t wf_wheels_raw(uintptr_t veh, uintptr_t wheel_vt, WfRaw* out, size_t cap)
{
    size_t k = 0;
    __try {
        const uint32_t bodies = rd<uint32_t>(veh + 0x10);
        for (uint32_t bi = 0; bi < bodies && bi < 4096; bi++) {
            const uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
            if (!body || !rd<uintptr_t>(body + g_lay.body_scene)) continue;
            const uint32_t n = rd<uint32_t>(body + g_lay.body_parts + 0x10);
            for (uint32_t ci = 0; ci < n && ci < 100000; ci++) {
                const uintptr_t comp = rd<uintptr_t>(q_at(body + g_lay.body_parts, ci));
                if (!comp || rd<uintptr_t>(comp) != wheel_vt) continue;
                if (k == cap) return SIZE_MAX; // more wheels than the list holds: none of them
                out[k++] = WfRaw{wheel_feed::Key{bi, rd<int32_t>(comp + 0x18), rd<int32_t>(comp + 0x1c), rd<int32_t>(comp + 0x20)}, comp};
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return SIZE_MAX;
    }
    return k;
}
// One vehicle's wheel list, sorted by (body, voxel) on every PC, with its fingerprint (and, on a host, what was sent).
struct WfVeh {
    uintptr_t veh = 0;
    uint64_t sig = 0, seen = 0;
    uint32_t fp = 0;
    bool ok = false, fresh = false; // a usable list; just rebuilt
    std::vector<uintptr_t> comps;
    std::vector<wheel_feed::Rec> sent;
    std::vector<uint8_t> has, repeat;
    std::vector<float> prev;
    uint64_t prev_at = 0;    // the host tick prev was read on
};
std::unordered_map<uint32_t, WfVeh> g_wfc, g_wfh; // client, host (update thread), by vehicle id
struct WfStats {
    uint64_t ticks = 0, vehicles = 0, unfed = 0, listed = 0, wheels = 0;              // client
    uint64_t gathers = 0, hveh = 0, hwheels = 0, full = 0, delta = 0, bytes = 0, cyc = 0; // host
} g_wfst;
WfRaw g_wf_raw[512];
void wf_refresh(WfVeh& c, uintptr_t veh, uint32_t id, uint64_t tick, uintptr_t wheel_vt)
{
    c.fresh = false;
    const uint64_t sig = hold_sig_raw(veh);
    if (c.veh == veh && c.sig == sig && (tick + id) % 120 != 0) return;
    c.veh = veh, c.sig = sig, c.fresh = true;
    const size_t n = wf_wheels_raw(veh, wheel_vt, g_wf_raw, std::size(g_wf_raw));
    c.comps.clear(), c.ok = false;
    if (n == SIZE_MAX || n == 0 || !sig) return;
    std::sort(g_wf_raw, g_wf_raw + n, [](const WfRaw& a, const WfRaw& b) { return a.k < b.k; });
    wheel_feed::Key keys[std::size(g_wf_raw)];
    for (size_t i = 0; i < n; i++) keys[i] = g_wf_raw[i].k, c.comps.push_back(g_wf_raw[i].comp);
    if (!wheel_feed::unique_sorted(keys, n)) return c.comps.clear();
    c.fp = wheel_feed::fingerprint(keys, n);
    c.ok = true;
}
// The wheel class's fields, looked up once by whichever side needs them first (a player's own loop only looks the class
// up for the other wheel features; a host's never does).
uintptr_t wf_lookup()
{
    uintptr_t wvt = g_fw_vt.load(std::memory_order_acquire);
    if (!wvt && g_fw_state.load(std::memory_order_acquire) == 0) {
        static bool looked = false;
        if (!looked) {
            looked = true;
            if (const uintptr_t vt = native_find_vtable("c_scene_vehicle_component_wheel_advanced"); vt && fw_wheel(vt))
                wvt = g_fw_vt.load(std::memory_order_acquire);
        }
    }
    return wvt;
}
// Client (update thread, after the far logic feed's tick): this tick's wheels with a host record, on fed vehicles.
void wf_client_tick()
{
    const uint64_t now = GetTickCount64();
    const uintptr_t wvt = wf_lookup();
    g_wf_phase = g_wf_mode > 0 && g_wf_F && wvt && !g_wf_dead.load(std::memory_order_relaxed) && !p1_hosting() &&
                 (g_wf_mode != 2 || (now / g_wf_period_ms) % 2 == 0);
    if (g_wf_mode > 0 && g_wf_F && wvt) g_wfst.ticks++;
    if (!g_wf_phase || g_p1c_skip.empty()) return;
    const uint64_t t = ++g_wfc_tick;
    std::lock_guard<std::mutex> lock(g_wf_mu);
    for (const Veh& gv : g_veh) {
        if (!std::binary_search(g_p1c_skip.begin(), g_p1c_skip.end(), gv.veh)) continue;
        WfVeh& c = g_wfc[gv.id];
        c.seen = t;
        wf_refresh(c, gv.veh, gv.id, t, wvt);
        if (!c.ok) continue;
        g_wfst.vehicles++;
        const wheel_feed::Vehicle* hv = g_wf_store.fresh(gv.id, c.fp, uint16_t(c.comps.size()), now);
        if (!hv) {
            g_wfst.unfed++;
            continue;
        }
        for (size_t i = 0; i < c.comps.size(); i++)
            if (const wheel_feed::Rec* r = hv->at(i)) g_wf_list.push_back(WfItem{c.comps[i], *r});
    }
    std::sort(g_wf_list.begin(), g_wf_list.end(), [](const WfItem& a, const WfItem& b) { return a.comp < b.comp; });
    g_wfst.listed += g_wf_list.size();
    if (t % 600 == 0) {
        for (auto it = g_wfc.begin(); it != g_wfc.end();) it = t - it->second.seen > 600 ? g_wfc.erase(it) : std::next(it);
        // per-wheel states (no worker runs now): dropped whole past 16k; each wheel's next real tick makes its own again
        size_t states = 0;
        for (auto& m : g_wfs) states += m.size();
        if (states > 16384)
            for (auto& m : g_wfs) m.clear();
    }
}
void wf_client_tick_raw()
{
    g_wf_list.clear();
    if (g_wf_mode <= 0) return;
    __try {
        wf_client_tick();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_wf_list.clear();
        g_wf_dead = true;
        swlog("far wheels fed: a fault on this PC's side; off for the session (far wheels tick as before)");
    }
}
// Host (update thread, before the workers: the wheels' fields are last tick's end): every 4 ticks, each vehicle's wheels
// that moved past the deadband (all of them every ~2 s), while some player takes far wheels.
void wf_host_gather()
{
    const uint64_t t0 = __rdtsc();
    const uint64_t now = GetTickCount64();
    bool wanted;
    {
        std::lock_guard<std::mutex> lk(g_pres_mu);
        wanted = g_pres_taken.wants(pres::kWheels, now);
    }
    const uintptr_t wvt = wanted ? wf_lookup() : 0;
    const wheel_feed::Fields* const F = g_wf_F;
    if (!wanted || !wvt || !F) {
        if (!g_wfh.empty()) { // nobody takes it any more: what waits for the network goes too
            g_wfh.clear();
            std::lock_guard<std::mutex> lk(g_pres_mu);
            g_pres_out.drop(pres::kWheels);
        }
        return;
    }
    const uint64_t tk = ++g_wfh_tick;
    if (tk % wheel_feed::kGatherEvery == wheel_feed::kGatherEvery - 1) {
        // the tick before a gather: each listed wheel's angle, so the gather measures the step the tick really took
        for (const Veh& gv : g_veh) {
            auto it = g_wfh.find(gv.id);
            if (it == g_wfh.end() || !it->second.ok || it->second.veh != gv.veh || it->second.sig != hold_sig_raw(gv.veh)) continue;
            WfVeh& h = it->second;
            h.prev.resize(h.comps.size());
            for (size_t i = 0; i < h.comps.size(); i++) h.prev[i] = rd<float>(h.comps[i] + F->angle);
            h.prev_at = tk;
        }
        return;
    }
    if (tk % wheel_feed::kGatherEvery) return;
    const uint64_t g = ++g_wfh_gathers;
    g_wfst.gathers++;
    wheel_feed::ChunkWriter w(kP1Chunk, uint32_t(g));
    std::vector<std::vector<uint8_t>> out;
    auto flush = [&] {
        std::vector<uint8_t> c = w.take();
        if (!c.empty()) g_wfst.bytes += c.size(), out.push_back(std::move(c));
    };
    for (const Veh& gv : g_veh) {
        WfVeh& h = g_wfh[gv.id];
        h.seen = g;
        wf_refresh(h, gv.veh, gv.id, g, wvt);
        if (!h.ok || h.comps.size() > wheel_feed::kMaxIndex) continue;
        const size_t n = h.comps.size();
        if (h.fresh || h.sent.size() != n) h.sent.assign(n, wheel_feed::Rec{}), h.has.assign(n, 0), h.repeat.assign(n, 0);
        g_wfst.hveh++, g_wfst.hwheels += n;
        const bool full = h.fresh || (g + gv.id) % wheel_feed::kFullEvery == 0;
        const bool stepped = !h.fresh && h.prev_at == tk - 1 && h.prev.size() == n;
        const uint8_t flags = full ? wheel_feed::kFull : 0;
        if (!w.begin(gv.id, flags, uint16_t(n), h.fp)) {
            flush();
            w.begin(gv.id, flags, uint16_t(n), h.fp);
        }
        for (size_t i = 0; i < n; i++) {
            const uintptr_t comp = h.comps[i];
            wheel_feed::Rec r;
            r.rate = rd<float>(comp + F->rate), r.steer = rd<float>(comp + F->steer), r.travel = rd<float>(comp + F->travel);
            const float angle = rd<float>(comp + F->angle);
            // the step the tick took (it advances with the rate before its damping); no sample yet: from the rate
            r.step = stepped ? wheel_feed::step_of(h.prev[i], angle) : wheel_feed::step_of(0.0f, wheel_feed::advance(0.0f, r.rate));
            float slip[3] = {rd<float>(comp + F->slip), rd<float>(comp + F->slip + 4), rd<float>(comp + F->slip + 8)};
            r.skid = wheel_feed::skids(slip) || rd<int32_t>(comp + F->sound) != 0;
            // a value no client would take (the decoder rejects the whole chunk): this wheel isn't sent (it runs there)
            if (!(std::fabs(r.rate) <= wheel_feed::kMaxRate) || !(std::fabs(r.travel) <= wheel_feed::kMaxTravel) || !std::isfinite(r.step))
                continue;
            const bool first = !h.has[i];
            const bool changed = first || wheel_feed::due(r, h.sent[i]);
            if (!(full || changed || h.repeat[i])) continue;
            if (!w.add(uint16_t(i), r)) {
                w.end(full);
                flush();
                w.begin(gv.id, flags, uint16_t(n), h.fp);
                w.add(uint16_t(i), r);
            }
            (full ? g_wfst.full : g_wfst.delta)++;
            // a change goes out again in the next two gathers (the feed is unreliable: a stopping car's last values
            // would otherwise wait for the next full block)
            if (changed && !full) h.repeat[i] = 2;
            else if (h.repeat[i]) h.repeat[i]--;
            h.sent[i] = r, h.has[i] = 1;
        }
        w.end(full);
    }
    flush();
    if (g % 64 == 0)
        for (auto it = g_wfh.begin(); it != g_wfh.end();) it = g - it->second.seen > 64 ? g_wfh.erase(it) : std::next(it);
    {
        std::lock_guard<std::mutex> lk(g_pres_mu);
        for (auto& c : out) g_pres_out.push(pres::kWheels, std::move(c));
    }
    g_wfst.cyc += __rdtsc() - t0;
}
void wf_host_gather_raw()
{
    p1_settings();
    if (!g_wfh_on || g_wf_dead.load(std::memory_order_relaxed) || !p1_hosting()) return;
    __try {
        wf_host_gather();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_wfh.clear();
        g_wf_dead = true;
        swlog("far wheels feed: a fault while gathering; the host stops sending it for the session");
    }
}
// The kind is asked for only once this PC can use it: the wheel tick's fields known and the post hooked.
bool wf_wants() { return g_wf_mode > 0 && !g_wf_dead.load(std::memory_order_relaxed) && g_wf_F && g_body_entry; }
bool wf_receive(const uint8_t* data, uint32_t size)
{
    std::vector<wheel_feed::Block> blocks;
    uint32_t tick = 0;
    if (!wheel_feed::decode(data, size, tick, blocks)) {
        g_wf_chunks_bad.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_wf_chunks_ok.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_wf_mu);
    g_wf_store.merge(blocks, tick, GetTickCount64());
    return true;
}
void log_wheels_fed(double cyc_ms)
{
    const WfStats s = g_wfst;
    g_wfst = WfStats{};
    if (g_wf_mode > 0 && s.ticks) {
        const double t = double(s.ticks);
        double dr, ds, dt, mt, mo;
        uint64_t cn;
        {
            std::lock_guard<std::mutex> lk(g_wf_cmp_mu);
            dr = g_wf_d_rate, ds = g_wf_d_steer, dt = g_wf_d_travel, mt = g_wf_max_travel, mo = g_wf_d_origin, cn = g_wf_cmp_n;
            g_wf_d_rate = g_wf_d_steer = g_wf_d_travel = g_wf_max_travel = g_wf_d_origin = 0, g_wf_cmp_n = 0;
        }
        size_t held;
        {
            std::lock_guard<std::mutex> lock(g_wf_mu);
            held = g_wf_store.size();
        }
        swlog("far wheels fed 5s: %s, phase %s; per tick %.1f fed vehicles with a wheel list (%.1f without the host's), %.1f wheels"
              " with a record: %.1f fed, %.1f ticked (%.1f skidding, %.1f sounding / inactive, %.1f no reference yet) | checks %llu:"
              " sphere within %.4f m of the prediction (worst), host vs own: spin %.3f, steering %.4f, travel %.4f m (worst %.4f)"
              " mean | %llu chunks taken, %llu rejected, %zu vehicles held%s",
              g_wf_mode == 2 ? "A/B" : g_wf_mode == 3 ? "check" : "on", g_wf_phase ? "ON" : "off", s.vehicles / t, s.unfed / t,
              s.listed / t, g_wf_fed.exchange(0) / t, g_wf_ran.exchange(0) / t, g_wf_skid.exchange(0) / t,
              g_wf_busy.exchange(0) / t, g_wf_noref.exchange(0) / t, (unsigned long long)g_wf_checks.exchange(0), mo,
              cn ? dr / cn : 0.0, cn ? ds / cn : 0.0, cn ? dt / cn : 0.0, mt, (unsigned long long)g_wf_chunks_ok.exchange(0),
              (unsigned long long)g_wf_chunks_bad.exchange(0), held,
              g_wf_dead.load() ? " (OFF: a check or a fault)" : g_wf_F ? "" : " (off: the wheel tick isn't an audited one)");
    }
    if (s.gathers) {
        uint64_t dropped;
        {
            std::lock_guard<std::mutex> lk(g_pres_mu);
            dropped = g_pres_out.dropped;
            g_pres_out.dropped = 0;
        }
        swlog("far wheels feed 5s: %llu gathers, %.1f vehicles with wheels, %.1f wheels per gather; %llu full entries, %llu"
              " deltas, %.1f KB/s per player, %.3f ms per gather; %llu chunks dropped",
              (unsigned long long)s.gathers, double(s.hveh) / s.gathers, double(s.hwheels) / s.gathers,
              (unsigned long long)s.full, (unsigned long long)s.delta, s.bytes / 5.0 / 1024.0, s.cyc / cyc_ms / s.gathers,
              (unsigned long long)dropped);
    }
}
void log_p1_feed(double cyc_ms)
{
    log_wheels_fed(cyc_ms);
    const P1Stats s = g_p1s;
    g_p1s = P1Stats{};
    const uint64_t ok = g_p1_chunks_ok.exchange(0), bad = g_p1_chunks_bad.exchange(0), sent = g_p1_chunks_sent.exchange(0);
    const uint64_t dropped = g_p1_chunks_dropped.exchange(0), parts = g_p1c_parts.exchange(0);
    if (s.ticks) {
        const double t = double(s.ticks);
        size_t held;
        {
            std::lock_guard<std::mutex> lock(g_p1_mu);
            held = g_p1_store.size();
        }
        swlog("p1 5s: %s, phase %s; per tick %.1f far vehicles: %.1f fed (gates and cameras stopped), %.1f fed but phase off, %.1f"
              " not fed yet, %.1f fingerprint differs, %.2f a slot of another class; %.0f outputs written, %.0f parts skipped |"
              " %llu chunks taken, %llu rejected, %zu vehicles held",
              g_p1c_mode == 2 ? "A/B" : "on", g_p1c_phase ? "ON" : "off", s.tier_p / t, s.fed / t, s.fed_off / t, s.unfed / t,
              s.mismatch / t, s.wrong_class / t, s.writes / t, parts / t, static_cast<unsigned long long>(ok),
              static_cast<unsigned long long>(bad), held);
        if (g_lean_mode > 0)
            swlog("far armed lean 5s: %s, phase %s, %.1f vehicles lean per tick of %.1f armed-only fed ones (%.1f kept running: a"
                  " weapon driver not from the host; %.1f weapon drivers each); %.0f parts skipped, %.0f kept, %.0f body passes"
                  " skipped per tick",
                  g_lean_mode == 2 ? "A/B" : "on", g_lean_phase ? "ON" : "off", g_lean_n / t, g_lean_armed_only / t,
                  g_lean_unfed / t, g_lean_armed_only ? double(g_lean_drivers) / g_lean_armed_only : 0.0,
                  g_lean_parts.exchange(0) / t, g_lean_kept.exchange(0) / t, g_lean_bodies.exchange(0) / t);
        if (g_ws_probe)
            swlog("wheel settle probe 5s: %llu far wheel ticks: %llu with the same inputs as their last tick, %llu changed"
                  " nothing, %llu would skip, %llu of those would have been wrong",
                  (unsigned long long)g_ws_ticks.exchange(0), (unsigned long long)g_ws_hull_same.exchange(0),
                  (unsigned long long)g_ws_unchanged.exchange(0), (unsigned long long)g_ws_would.exchange(0),
                  (unsigned long long)g_ws_mismatch.exchange(0));
        if (g_fire_flag || g_shot_off)
            swlog("fire probe 5s: lean phase %s; on fed far vehicles: gun shots %llu on lean ones, %llu on fully running ones;"
                  " solid rocket ignitions %llu on lean ones (%.1f rockets ticked per tick), %llu on fully running ones (%.1f)",
                  g_lean_phase ? "ON" : "off", (unsigned long long)g_shot_lean.exchange(0), (unsigned long long)g_shot_full.exchange(0),
                  (unsigned long long)g_fire_lean.exchange(0), g_fire_rockets_lean.exchange(0) / t,
                  (unsigned long long)g_fire_full.exchange(0), g_fire_rockets_full.exchange(0) / t);
        if (g_wsk_mode > 0)
            swlog("far wheels settle 5s: %s, phase %s; per tick %.1f far wheels skipped, %.1f ticked; %llu self-checks (%llu found a"
                  " difference)%s",
                  g_wsk_mode == 2 ? "A/B" : "on", g_wsk_phase ? "ON" : "off", g_wsk_skipped.exchange(0) / t,
                  g_wsk_ran.exchange(0) / t, (unsigned long long)g_wsk_checks.exchange(0),
                  (unsigned long long)g_wsk_check_bad.load(), g_ws_hi ? (g_wsk_dead ? " (OFF: a self-check failed)" : "")
                  : g_fw_state.load() == 0 ? " (no wheel seen yet)" : " (off: the wheel tick isn't an audited one)");
        if (g_mcs_mode > 0)
            swlog("far mc skip 5s: %s, phase %s; per tick %.1f MCs on fed far vehicles: %.1f skipped (%.1f could), kept: %.1f"
                  " Lua / video / audio / group, %.1f an unknown block, %.1f latching, %.1f unreadable, %.1f a read output not fed",
                  g_mcs_mode == 2 ? "A/B" : g_mcs_mode == 3 ? "dry run" : "on", g_mcs_phase ? "ON" : "off", g_mcs_seen / t,
                  g_mcs_skipped.exchange(0) / t, g_mcs_would / t, g_mcs_why[1] / t, g_mcs_why[2] / t, g_mcs_why[3] / t,
                  g_mcs_why[4] / t, g_mcs_unfed / t);
        g_mcs_seen = g_mcs_would = g_mcs_unfed = 0;
        for (auto& w : g_mcs_why) w = 0;
        if (g_lean_mode > 0 && g_lean_group)
            swlog("  far armed lean 5s: %.1f candidates per tick kept running because their link group isn't all lean",
                  g_lean_group / t);
        g_lean_group = 0;
        g_lean_n = g_lean_armed_only = g_lean_unfed = g_lean_drivers = 0;
        if (g_lean_mode > 0) {
            static const char* const kOwn[16] = {"other part", "gate", "camera", "MC", "Lua", "wheel", "radar", "weapon",
                                                 "electric", "rocket", "?", "?", "?", "?", "?", "no known part"};
            std::string by;
            for (int i = 0; i < 16; i++)
                if (g_drv_by_owner[i]) by += (by.empty() ? "" : ", ") + std::string(kOwn[i]) + " " + std::to_string(g_drv_by_owner[i]);
            swlog("  far armed lean drivers 5s (found when a vehicle's ring is read): by output owner: %s; driven input on a weapon"
                  " part %llu, on no known part %llu",
                  by.empty() ? "none" : by.c_str(), (unsigned long long)g_drv_in_weapon, (unsigned long long)g_drv_in_unknown);
            std::vector<std::pair<uint64_t, uintptr_t>> top;
            for (const auto& [vt, n] : g_drv_other) top.emplace_back(n, vt);
            std::sort(top.rbegin(), top.rend());
            std::string other;
            for (size_t i = 0; i < top.size() && i < 8; i++) {
                std::string nm = event_class(top[i].second);
                const char* pre = "c_scene_vehicle_component_";
                if (nm.rfind(pre, 0) == 0) nm = nm.substr(strlen(pre));
                other += (other.empty() ? "" : ", ") + nm + " " + std::to_string(top[i].first);
            }
            if (!other.empty() || g_mc_io_bad)
                swlog("  far armed lean drivers 5s: other parts: %s; MCs whose IO rings didn't check out: %llu",
                      other.empty() ? "none" : other.c_str(), (unsigned long long)g_mc_io_bad);
            g_drv_other.clear();
            g_mc_io_bad = 0;
            for (auto& x : g_drv_by_owner) x = 0;
            g_drv_in_weapon = g_drv_in_unknown = 0;
        }
        if (g_rf_mode > 0)
            swlog("p1 radar 5s: %s, phase %s, %.1f radars held per tick (%.0f host values written back), %.1f released, %.2f kept"
                  " scanning (a read output not fed)%s",
                  g_rf_mode == 2 ? "A/B" : "on", g_rf_phase ? "ON" : "off", g_rf_held.exchange(0) / t, g_rf_written.exchange(0) / t,
                  g_rf_released.exchange(0) / t, g_rf_unfed / t, g_rf_off.counter ? "" : " (off: scan counter not found)");
        g_rf_unfed = 0;
        if (g_p1r_mode)
            swlog("p1 radio 5s: %s, phase %s, %.1f radio-coupled far vehicles fed per tick", g_p1r_mode == 2 ? "A/B" : "on",
                  g_p1r_phase ? "ON" : "off", g_p1r_fed / t);
        g_p1r_fed = 0;
        if (s.compared)
            swlog("  p1 check (phase off, this PC's own gates running): %.1f%% of %llu fed outputs agree with the host's within"
                  " the deadband (%llu bools differ: timing)",
                  100.0 * s.agree / s.compared, static_cast<unsigned long long>(s.compared), static_cast<unsigned long long>(s.bool_differ));
    }
    if (g_fw_mode > 0 && s.ticks) {
        const uint64_t sk = g_fw_skipped.exchange(0), ran = g_fw_ran.exchange(0);
        swlog("far wheels 5s: %s, phase %s, per tick %.1f far wheels skipped, %.1f ran%s", g_fw_mode == 2 ? "A/B" : "on",
              g_fw_phase ? "ON" : "off", sk / double(s.ticks), ran / double(s.ticks),
              g_fw_state.load() < 0 ? " (off: spin update not found)" : "");
    }
    if (s.gathers) {
        const double gt = double(s.gathers);
        swlog("p1 host 5s: %llu gathers, %.1f vehicles, %.0f fed outputs each (%.0f whole, %.0f changed entries sent); %.1f KB/s per"
              " client in %llu chunks (%llu dropped unsent); %.3f ms per gather",
              static_cast<unsigned long long>(s.gathers), s.vehicles / gt, s.f_outputs / gt, s.full_entries / gt, s.delta_entries / gt,
              s.bytes / 5.0 / 1024.0, static_cast<unsigned long long>(sent), static_cast<unsigned long long>(dropped), s.cyc / cyc_ms / gt);
    }
}

void log_census_feed(double cyc_ms, double secs)
{
    const FeedStats f = g_fs;
    g_fs = FeedStats{};
    if (!f.ticks) return;
    const double t = double(f.ticks), tps = t / secs;
    auto with_overhead = [](double payload_per_tick) { // 8 + 28 bytes per started 1100-byte message
        return payload_per_tick + 36.0 * std::ceil(payload_per_tick / 1100.0);
    };
    const double all = with_overhead(f.bytes / t) * tps, out_of_reach = with_overhead(f.far_bytes / t) * tps;
    swlog("census feed 5s (%s, upper bounds): %.0f vehicles (%.0f beyond 25 m of every player), logic outputs per tick: %.0f bool, %.0f number, "
          "%.0f composite (%.1f per vehicle, most %llu), %.0f linked inputs, %.0f other slots; changed per tick: %.1f bool, %.1f number, "
          "%.1f composite (beyond 25 m: %.1f / %.1f / %.1f); bool edges %.0f/s (beyond 25 m %.0f/s); feed %.0f B/s for all vehicles, %.0f B/s for vehicles beyond 25 m"
          ", busiest vehicle %.0f B/s; census %.3f ms per tick",
          g_server ? "dedicated server" : "host", f.vehicles / t, f.far_vehicles / t, f.outputs[0] / t, f.outputs[1] / t,
          f.outputs[2] / t, f.vehicles ? double(f.outputs[0] + f.outputs[1] + f.outputs[2]) / f.vehicles : 0.0,
          static_cast<unsigned long long>(f.max_outputs), f.links / t, f.other_slots / t, f.changed[0] / t, f.changed[1] / t,
          f.changed[2] / t, f.far_changed[0] / t, f.far_changed[1] / t, f.far_changed[2] / t, f.edges / secs, f.far_edges / secs, all,
          out_of_reach, double(f.max_vehicle_bytes) * tps, f.cyc / cyc_ms / t);
    const double f_all = with_overhead(f.f_bytes / t) * tps, f_far = with_overhead(f.f_far_bytes / t) * tps;
    swlog("census feed F 5s (estimate: outputs of logic parts linked to a non-logic input; slot owners by address, %.1f%% of "
          "owner lookups found a component; members check: %zu distinct (class, offset) pairs over %llu output lookups so far): "
          "%.0f outputs per tick in F, %.1f changed per tick, bool edges %.0f/s; F %.0f B/s for all vehicles, %.0f B/s for vehicles "
          "beyond 25 m",
          f.owned + f.unowned ? 100.0 * f.owned / double(f.owned + f.unowned) : 0.0, g_feed_offsets.size(),
          static_cast<unsigned long long>(g_feed_lookups), f.f_outputs / t, f.f_changed / t, f.f_edges / secs, f_all, f_far);
    swlog("census feed F known 5s (only outputs whose owners are all known: a lower bound): %.0f outputs per tick, %.1f changed per "
          "tick; %.0f B/s for all vehicles, %.0f B/s for vehicles beyond 25 m",
          f.f_sure_outputs / t, f.f_sure_changed / t, with_overhead(f.f_sure_bytes / t) * tps, with_overhead(f.f_sure_far_bytes / t) * tps);
    // encodings (payload + 4 bytes per vehicle per message is left out; packet overhead per 1100 bytes included)
    auto bps = [&](uint64_t payload) { return with_overhead(payload / t) * tps; };
    swlog("census feed encodings 5s (all vehicles; F | F known owners): every change %.0f | %.0f B/s; deadband (1%%, 0.001) %.0f | %.0f "
          "B/s (%.1f changes per tick pass it); 4-tick windows %.0f | %.0f B/s; deadband + 4-tick %.0f | %.0f B/s",
          bps(f.enc[0][0]), bps(f.enc[1][0]), bps(f.enc[0][1]), bps(f.enc[1][1]), f.db_changed / t, bps(f.enc[0][2]),
          bps(f.enc[1][2]), bps(f.enc[0][3]), bps(f.enc[1][3]));
    std::vector<std::pair<uintptr_t, FeedConsumer>> cons(g_feed_consumers.begin(), g_feed_consumers.end());
    g_feed_consumers.clear();
    std::sort(cons.begin(), cons.end(), [](auto& a, auto& b) { return a.second.bytes > b.second.bytes; });
    std::string top;
    for (size_t i = 0; i < cons.size() && i < 14; i++) {
        std::string n = cons[i].first ? event_class(cons[i].first) : std::string("unknown owner");
        const char* pre = "c_scene_vehicle_component_";
        if (n.rfind(pre, 0) == 0) n = n.substr(strlen(pre));
        char buf[128];
        snprintf(buf, sizeof buf, "%s%s %.1f/tick %.0f B/s (deadband %.0f)", top.empty() ? "" : ", ", n.c_str(),
                 cons[i].second.changes / t, cons[i].second.bytes / t * tps, cons[i].second.db_bytes / t * tps);
        top += buf;
    }
    swlog("census feed consumers 5s (F changes by the class they feed): %s", top.empty() ? "none" : top.c_str());
}

struct WorldBatch {
    int mode = -1;
    uint64_t period_ms = 90000;
    uint64_t inter = 0, full = 0, vehicles = 0;
    double inter_ms = 0, full_ms = 0;
    LARGE_INTEGER last{};
    bool last_inter = false, phase = false, armed = false;
} g_wb;
std::once_flag g_wb_once;
std::atomic<uint64_t> g_wb_effective_ms{0}; // rel_decide: elastic really skips far groups this tick (0 = no)
std::vector<uintptr_t> g_wb_hull;          // sorted: the far groups' vehicles elastic may stop (built every tick)
uint32_t g_wb_hull_tick = 0;
bool wb_phase()
{
    std::call_once(g_wb_once, [] {
        g_wb.mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"elastic", 1, settings_ini())));
        g_wb.period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"elastic_period_s", 90, settings_ini()));
        g_wb.armed = GetPrivateProfileIntW(L"client", L"elastic_armed", 1, settings_ini()) != 0;
        if (g_wb.mode)
            swlog("elastic client: %s (far link groups skip intermediate catch-up ticks%s; \"elastic 5s\" lines)",
                  g_wb.mode == 2 ? "A/B" : "on", g_wb.armed ? ", armed ones too" : "");
    });
    return g_wb.mode == 1 || (g_wb.mode == 2 && (GetTickCount64() / g_wb.period_ms) % 2 == 0);
}

void rel_decide()
{
    wb_phase();                                        // its settings, read once, before anything reads g_wb
    const bool wb_later = catchup_intermediate_tick(); // counts this tick in its catch-up call: first thing, every tick
    bool wb_effective = false;
    struct WbPublish { // whatever path leaves rel_decide: what Network Fixes may rely on this tick
        bool& e;
        ~WbPublish()
        {
            g_wb_effective_ms.store(e ? GetTickCount64() : 0, std::memory_order_relaxed);
            if (!e) g_wb_hull.clear();
        }
    } wb_publish{wb_effective};
    {
        LARGE_INTEGER now, f;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&f);
        if (g_wb.last.QuadPart && g_wb.mode > 0) {
            const double ms = 1000.0 * double(now.QuadPart - g_wb.last.QuadPart) / double(f.QuadPart);
            if (ms < 1000.0) (g_wb.last_inter ? (g_wb.inter++, g_wb.inter_ms += ms) : (g_wb.full++, g_wb.full_ms += ms));
        }
        g_wb.last = now;
        g_wb.last_inter = false;
    }
    g_cen_tier.clear();
    g_rel_hull_skip.clear();
    if (rel_bodies_published()) rel_clear_bodies(); // refilled below if anything freezes
    for (Unit& u : g_units) u.frozen = false;
    g_rel_frozen_veh.assign(g_veh.size(), 0), g_wb_wheels.clear();
    g_rel_active = g_rel_freezing = g_rel_any_frozen = false;
    g_rel_reasons.assign(g_veh.size(), 0);
    g_rel_d2.assign(g_veh.size(), INFINITY);
    g_rel_pos.assign(g_veh.size(), {NAN, NAN, NAN});
    g_rs.calls++;
    if (g_server || host_flag() != 0) {
        g_rs.host++;
        return;
    }
    uint32_t ht = 0;
    if (!host_tick(ht)) {
        g_rs.no_tick++;
        return;
    }
    if (!rel_policy()) {
        g_rs.no_policy++;
        return;
    }
    double me[1][3];
    const void* my_char = nullptr;
    if (!local_player_pos(me[0], &my_char)) {
        g_rs.no_position++;
        return;
    }
    if (ht < g_rel_last_ht) g_rel_state.clear(), g_hold_veh.clear(); // a new session: its vehicles are others
    g_rel_last_ht = ht;
    g_rel_tick++;
    if (g_rel_tick % 60 == 1) g_rel_ids_ok = ids_unique();
    g_rel_active = true;
    g_rs.active++;
    bool freezing = g_rel_mode == rel::Mode::freeze || (g_rel_mode == rel::Mode::ab && rel::ab_freezes(ht, g_rel_opt.ab_period));
    if (freezing && !g_rel_ids_ok) freezing = false, g_rs.ids++;
    if (freezing && g_train_defer) { // a train is split across threads this batch: its chunks aren't whole units
        freezing = false;
        g_rs.trains++;
        if (!g_rel_trains_logged) {
            g_rel_trains_logged = true;
            swlog("lightweight client: a train is split across threads ([trains] enabled); nothing is frozen on such ticks");
        }
    }
    g_rel_freezing = freezing;
    if (freezing) g_rs.freezing++;
    const size_t n = g_veh.size();
    const bool flares_free = flares_free_now(); // [client] flares_arm
    if (g_pc_m < 0) g_pc_m = int(GetPrivateProfileIntW(L"lab", L"parked_ceiling_m", 0, settings_ini()));
    rel::Options opt = g_rel_opt;
    g_pc_on = g_pc_m >= 100 && (GetTickCount64() / 45000) % 2 == 0;
    if (g_pc_on && g_pc_m < opt.far_m) opt.far_m = g_pc_m, opt.near_m = std::max(100.0, 0.8 * g_pc_m);
    // per vehicle: everything but radio (rx_couple below)
    for (size_t v = 0; v < n; v++) {
        rel::Input in;
        bool low = true, anchored = false;
        double anchor[3];
        in.d2 = vehicle_d2(g_veh[v].veh, me, 1, low, anchor, anchored);
        in.positioned = anchored && std::isfinite(in.d2);
        if (in.positioned) {
            g_rel_d2[v] = in.d2;
            g_rel_pos[v] = {anchor[0], anchor[1], anchor[2]};
        }
        // armed by class: only parts that fire, each within its reach; else any weapon part within armed_m (flare
        // launchers count only while [client] flares_arm says so)
        rel::armed_input(in, g_veh[v].armed, g_veh[v].armed_reach, g_veh[v].weapon, g_veh[v].weapon_reach, !flares_free,
                         g_rel_opt.armed_by_class);
        if ((flares_free ? g_veh[v].weapon : g_veh[v].armed) && !in.armed) g_rs.armed_parts_only++;
        if (flares_free && g_veh[v].armed && !g_veh[v].weapon) g_rs.flares_only++;
        RelVeh& rv = g_rel_state[g_veh[v].id];
        if (rv.veh != g_veh[v].veh) rv = RelVeh{}, rv.veh = g_veh[v].veh;
        g_rel_reasons[v] = rel::vehicle_reasons(rv.s, in, g_rel_tick, opt);
        if (g_veh[v].radio) g_rs.radio++;
        if (in.armed) g_rs.armed++;
    }
    g_rs.rx += g_rel_rx.size();
    // link groups: connector / dock / rope links only (grouped radios share an execution unit, not state)
    g_rel_parent.resize(n);
    for (size_t v = 0; v < n; v++) g_rel_parent[v] = int(v);
    vehicle_links::Counts lc;
    vehicle_links::unite_links(
        g_links, g_body_owner, [](uintptr_t part) { return rd<uintptr_t>(part + kPartBody); }, rel_find,
        [](int a, int b) {
            a = rel_find(a), b = rel_find(b);
            if (a != b) g_rel_parent[std::max(a, b)] = std::min(a, b);
        },
        lc);
    std::vector<int> root(n);
    g_rel_grun.assign(n, 0);
    for (size_t v = 0; v < n; v++) {
        root[v] = rel_find(int(v));
        if (g_rel_reasons[v]) g_rel_grun[root[v]] = 1;
    }
    // radio: coupled vehicles (or every vehicle with an antenna when the endpoints can't be read)
    if (g_rel_opt.keep_radio) {
        const bool coupled = rx_couple(root, me[0], my_char);
        if (!coupled) g_rs.radio_fallback++;
        for (size_t v = 0; v < n; v++) {
            if (!g_veh[v].radio) continue;
            const bool keep = coupled ? g_rel_state[g_veh[v].id].radio_until > g_rel_tick : true;
            if (!keep) continue;
            g_rel_reasons[v] |= rel::kRadio;
            if (!g_rel_grun[root[v]]) g_rs.radio_kept++;
            g_rel_grun[root[v]] = 1;
        }
    }
    for (size_t v = 0; v < n; v++) {
        if (g_rel_grun[root[v]]) {
            if (!g_rel_reasons[v]) g_rel_reasons[v] = rel::kLinked;
        } else if (freezing) {
            g_rel_frozen_veh[v] = 1;
            g_rel_any_frozen = true;
            g_rel_hull_skip.push_back(g_veh[v].veh);
            auto f = g_farveh.find(g_veh[v].veh);
            if (f != g_farveh.end()) f->second.stash_ok = false, f->second.stash.clear(); // copies from before are stale
        }
    }
    // logic thinning (while behind): a running link group whose vehicles are all beyond logic_near_m, positioned, warmed up,
    // not armed and not radio-coupled runs its logic one tick in logic_every, all its vehicles on the same ticks
    if (freezing && g_rel_opt.logic_every > 1) {
        const double near2 = g_rel_opt.logic_near_m * g_rel_opt.logic_near_m;
        std::vector<uint8_t> ok(n, 1);
        std::vector<uint32_t> key(n, UINT32_MAX);
        for (size_t v = 0; v < n; v++) {
            const int r = root[v];
            key[r] = std::min(key[r], g_veh[v].id);
            // any antenna: a radio partner near you (or your own radio) would hear it at half rate and miss one-tick pulses
            if (g_rel_frozen_veh[v] || g_veh[v].radio || !(g_rel_d2[v] > near2) ||
                (g_rel_reasons[v] & (rel::kArmed | rel::kRadio | rel::kNoPosition | rel::kWarmup)))
                ok[r] = 0;
        }
        for (size_t v = 0; v < n; v++) {
            const int r = root[v];
            if (!ok[r] || rel::logic_runs(key[r], ht, g_rel_opt.logic_every)) continue;
            g_rel_frozen_veh[v] = 2;
            g_rel_any_frozen = true;
            g_rs.logic_thinned++;
        }
    }
    g_wb.phase = wb_phase();
    if (freezing && g_wb.mode > 0 && g_wb.phase) {
        wb_effective = true;
        g_wb.last_inter = wb_later;
        const double near2 = 50.0 * 50.0;
        std::vector<uint8_t> ok(n, 1);
        const uint32_t keep = rel::kNoPosition | rel::kWarmup | rel::kRadio | (g_wb.armed ? 0u : uint32_t(rel::kArmed));
        for (size_t v = 0; v < n; v++)
            if (!(g_rel_d2[v] > near2) || (g_rel_reasons[v] & keep) || g_veh[v].radio) ok[size_t(root[v])] = 0;
        // 2 = its logic and zone 0x33 pass skip the tick, its bodies stay ordinary host-moved copies (as logic thinning);
        // 1 (the lightweight client's freeze: bodies handed to the narrowphase / solver hooks as stopped) toggled every
        // tick made bodies jump (2,465 jumps > 100 m per 5 s against 313) and frames stall (31 hitches a minute).
        g_wb_hull.clear();
        g_wb_wheels.assign(n, 0);
        for (size_t v = 0; v < n; v++) {
            if (!ok[size_t(root[v])] || g_rel_frozen_veh[v]) continue;
            g_wb_hull.push_back(g_veh[v].veh); // their hull pass skips the next intermediate tick (hull runs before this)
            if (!wb_later) continue;
            g_rel_frozen_veh[v] = 2;
            g_wb_wheels[v] = 1; // its wheels keep their spheres in place (run_unit)
            g_rel_any_frozen = true;
            g_wb.vehicles++;
        }
        std::sort(g_wb_hull.begin(), g_wb_hull.end());
        g_wb_hull_tick = ht;
        wb_effective = !g_wb_hull.empty(); // nothing far to skip: batches would be full-cost ticks
    }
    for (Unit& u : g_units) {
        if (u.vehicles.empty()) continue;
        bool all = true, any = false;
        for (int v : u.vehicles) all = all && g_rel_frozen_veh[v] == 1, any = any || g_rel_frozen_veh[v];
        if (any) u.lod = 0, u.skip = false; // not a decimated unit this tick: nothing captured, nothing replayed
        if (all) u.frozen = true, g_rs.frozen_units++;
    }
    // hull thinning: running vehicles beyond hull_near_m skip their water / air pass on the next tick unless it is theirs
    // (hull_runs); their forces are ignored by the host-moved copy anyway
    if (freezing && g_rel_opt.hull_every > 1) {
        for (size_t v = 0; v < n; v++)
            if (g_rel_frozen_veh[v] != 1 && !rel::hull_runs(g_rel_d2[v], g_veh[v].id, uint64_t(ht) + 1, g_rel_opt)) {
                g_rel_hull_skip.push_back(g_veh[v].veh);
                g_rs.thinned++;
            }
    }
    std::sort(g_rel_hull_skip.begin(), g_rel_hull_skip.end());
    g_rel_hull_tick = ht;
    if (g_dc_m < 0) g_dc_m = lab_census() ? int(GetPrivateProfileIntW(L"lab", L"draw_ceiling_m", 0, settings_ini())) : 0;
    g_dc_skip.clear();
    g_dc_on = g_dc_m >= 50 && (GetTickCount64() / 45000) % 2 == 0;
    if (g_dc_on) {
        const double far2 = double(g_dc_m) * g_dc_m;
        for (size_t v = 0; v < n; v++)
            if (std::isfinite(g_rel_d2[v]) && g_rel_d2[v] > far2) g_dc_skip.push_back(g_veh[v].veh);
        std::sort(g_dc_skip.begin(), g_dc_skip.end());
        g_dc_tick = ht;
        g_dc_vehicles += g_dc_skip.size();
    }
    if (g_dc_m >= 50) g_dc_ticks++;
    // counting only (observe, or the switch off): one tick in 16, so the default mode costs the physics thread ~nothing
    g_rel_copies.store(freezing && g_rel_opt.solver_skip_copies ? 2 : g_rel_tick % 16 == 0 ? 1 : 0, std::memory_order_release);
    rel_publish_bodies();
    if (lab_census()) census_tiers(root, n), p1_tick_begin();
    p1_client_tick_raw(root, n);
    wf_client_tick_raw();
    g_rs.level_max = std::max(g_rs.level_max, g_rel_opt.level);
    g_rs.vehicles += n;
    // hull tasks (the water / air pass, on hull_tasks.cpp's pool) by the same classes
    if (const int64_t hf = hull_tasks_vehicle_times(g_rel_hull); hf > 0) {
        g_rs.hull_freq = hf;
        for (size_t v = 0; v < n && !g_rel_hull.empty(); v++) {
            auto it = g_rel_hull.find(g_veh[v].veh);
            if (it == g_rel_hull.end()) continue;
            g_rs.hull[g_rel_reasons[v] ? 0 : 1] += it->second;
            if (g_rel_reasons[v] && g_rel_d2[v] > g_rel_opt.hull_near_m * g_rel_opt.hull_near_m) g_rs.hull_mid += it->second;
            g_rel_hull.erase(it);
        }
        for (const auto& [ring, t] : g_rel_hull) g_rs.hull_unmatched += uint64_t(t);
    }
    for (size_t v = 0; v < n; v++) {
        bool& was = g_rel_state[g_veh[v].id].was_frozen;
        const bool now = g_rel_frozen_veh[v] == 1;
        if (now && !was) g_rs.froze++;
        if (!now && was) g_rs.woke++;
        was = now;
        if (now) g_rs.frozen_vehicles++;
    }
    if (g_rel_tick % 600 == 0) {
        for (auto it = g_rel_state.begin(); it != g_rel_state.end();) {
            if (g_rel_tick - it->second.s.seen > 3600) {
                it = g_rel_state.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void rel_decide_raw()
{
    __try {
        rel_decide();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_cen_tier.clear();
        for (Unit& u : g_units) u.frozen = false;
        g_rel_frozen_veh.assign(g_veh.size(), 0), g_wb_wheels.clear();
        g_rel_hull_skip.clear();
        g_wb_hull.clear(); // the elastic client's publish (its RAII guard doesn't unwind through SEH)
        g_wb_effective_ms.store(0, std::memory_order_relaxed);
        rel_clear_bodies();
        g_rel_copies.store(0, std::memory_order_relaxed);
        g_rel_active = g_rel_freezing = g_rel_any_frozen = false;
        g_rs.faults++;
    }
}

// After zone 0x32's units ran: their work by why they ran (a unit's time split evenly over its vehicles).
void rel_after32(uint64_t loop)
{
    if (!g_rel_active) return;
    for (const Unit& u : g_units) {
        if (u.vehicles.empty() || rel_unit_frozen(u)) continue; // frozen: counted in rel_decide, no work
        size_t ran = 0;
        for (int v : u.vehicles) ran += !rel_veh_frozen(v);
        if (!ran) continue;
        const uint64_t share = u.cycles / ran;
        for (int v : u.vehicles) {
            if (rel_veh_frozen(v)) continue;
            int k = rel::first_reason(g_rel_reasons[v]);
            if (k < 0) k = kRelFree;
            g_rs.n[k]++;
            g_rs.cyc[k] += share;
        }
    }
    const int s = g_rel_freezing ? 1 : 0;
    g_rs.ab_ticks[s]++;
    g_rs.ab_loop[s] += loop;
    g_rs.ab_work[s] += g_last_work;
}

// After zone 0x33 ran on this loop's units (u.cycles now holds its time).
void rel_after33()
{
    if (!g_rel_active) return;
    g_rs.z33_ticks++;
    for (const Unit& u : g_units) {
        if (u.vehicles.empty()) continue;
        if (rel_unit_frozen(u)) continue;
        size_t ran = 0, kept = 0;
        for (int v : u.vehicles)
            if (!rel_veh_frozen(v)) ran++, kept += v < static_cast<int>(g_rel_reasons.size()) && g_rel_reasons[v] != 0;
        if (!ran) continue;
        g_rs.z33_cyc[0] += u.cycles * kept / ran;
        g_rs.z33_cyc[1] += u.cycles * (ran - kept) / ran;
    }
}

// Install (update thread, before the game loop runs): what this mod needs to follow Network Fixes' lightweight client.
rel::wire::Fn g_rel_fn = nullptr;
void rx_offsets_from_code(); // radio endpoints section
void rel_install()
{
    g_rel_on = false;
    if (g_server) return; // a dedicated server has no copies to stop
    if (g_mode < kGrouped) {
        swlog("lightweight client: needs [multithreading] vehicle_logic (this loop's units); vehicles never stop here");
        return;
    }
    // Network Fixes owns the feature and installs first: without it, or with its [lightweight_client] mode off, nothing of
    // this (no zone 0x33 takeover, no per-tick work) is set up for the session.
    {
        HMODULE m = GetModuleHandleW(L"network_fixes.dll");
        auto fn = m ? reinterpret_cast<rel::wire::Fn>(GetProcAddress(m, "swml_lightweight_client_v1")) : nullptr;
        if (!fn || !fn(nullptr, 0, nullptr, 0)) {
            swlog("lightweight client: %s; off", fn ? "Network Fixes' [lightweight_client] mode is off" :
                                                     "no Network Fixes with it (or an older one)");
            return;
        }
        g_rel_fn = fn;
    }
    g_vt_weapon = native_find_vtable("c_scene_vehicle_component_weapon");
    if (lab_census()) {
        g_ws_probe = GetPrivateProfileIntW(L"lab", L"wheel_settle_probe", 0, settings_ini()) != 0;
        // the firing probe's rocket ignition flag, from the rocket tick's code
        if (const uintptr_t fvt = native_find_vtable("c_scene_vehicle_component_solid_rocket"); fvt && g_lay.tick_slot) {
            const uint8_t* fn = reinterpret_cast<const uint8_t*>(rd<uintptr_t>(fvt + g_lay.tick_slot));
            MEMORY_BASIC_INFORMATION mbi{};
            if (fn && VirtualQuery(fn, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
                const size_t room = static_cast<size_t>(static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - fn);
                g_fire_flag = fire_flag_from_code(fn, std::min<size_t>(room, 0x1000));
                if (g_fire_flag) g_fire_vt = fvt;
            }
            if (g_vt_weapon) {
                const uint8_t* wf = reinterpret_cast<const uint8_t*>(rd<uintptr_t>(g_vt_weapon + g_lay.tick_slot));
                MEMORY_BASIC_INFORMATION wm{};
                if (wf && VirtualQuery(wf, &wm, sizeof wm) && wm.State == MEM_COMMIT) {
                    const size_t room = static_cast<size_t>(static_cast<const uint8_t*>(wm.BaseAddress) + wm.RegionSize - wf);
                    g_shot_off = shot_off_from_code(wf, std::min<size_t>(room, 0x4000));
                }
                swlog("fire probe: gun shot field %s", g_shot_off ? "found" : "not found (no gun probe)");
            }
            swlog("fire probe: solid rocket ignition flag %s", g_fire_flag ? ("at +0x" + [](uint32_t v) {
                char b[16];
                snprintf(b, sizeof b, "%x", v);
                return std::string(b);
            }(g_fire_flag)).c_str() : "not found (no probe)");
        }
        g_vt_water = native_find_vtable("c_scene_vehicle_component_water");
        g_def_fluid_kind = 0;
        if (g_vt_water && g_lay.tick_slot) {
            const uint8_t* fn = reinterpret_cast<const uint8_t*>(rd<uintptr_t>(g_vt_water + g_lay.tick_slot));
            MEMORY_BASIC_INFORMATION mbi{};
            if (fn && VirtualQuery(fn, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
                const size_t room = static_cast<size_t>(static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - fn);
                for (size_t i = 0; i + 10 <= std::min<size_t>(room, 0x200); i++)
                    if (fn[i] == 0x48 && fn[i + 1] == 0x63 && fn[i + 2] == 0x82 && fn[i + 7] == 0x83 && fn[i + 8] == 0xF8) {
                        uint32_t d;
                        memcpy(&d, fn + i + 3, 4);
                        if (d < 0x4000) g_def_fluid_kind = d;
                        break;
                    }
            }
        }
    }
    g_vt_flares = native_find_vtable("c_scene_vehicle_component_flare_launcher"); // its flares are drawn from this PC's copy too
    g_ceil_weapon = g_vt_weapon, g_ceil_flares = g_vt_flares;
    g_sph_census = GetPrivateProfileIntW(L"lab", L"sanity_fallen", 0, settings_ini()) != 0 && !dedicated_server();
    // settled far wheels replay their sphere's post: the post hooked only when they are wanted
    if ((GetPrivateProfileIntW(L"client", L"far_wheels_settle", 0, settings_ini()) > 0 ||
         GetPrivateProfileIntW(L"client", L"far_wheels_fed", 0, settings_ini()) > 0) && !dedicated_server()) {
        g_body_entry = reinterpret_cast<BodyPost_t>(game_live(kBodyTransformPost));
        if (!g_body_entry || !hook_game(kBodyTransformPost, reinterpret_cast<void*>(&body_post_detour), reinterpret_cast<void**>(&g_body_post)))
            g_body_post = nullptr, g_body_entry = nullptr;
        swlog("far wheels settle: the body transform post %s", g_body_entry ? "hooked (sphere replay)" : "not found: off");
    }
    // p1_radar: the radar tick's scan counter, read from its code (radar_feed_core.h); not found = radars run as before
    if (const uintptr_t rvt = native_find_vtable("c_scene_vehicle_component_radar"); rvt && g_lay.tick_slot) {
        const uint8_t* fn = reinterpret_cast<const uint8_t*>(rd<uintptr_t>(rvt + g_lay.tick_slot));
        MEMORY_BASIC_INFORMATION mbi{};
        if (fn && VirtualQuery(fn, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
            const size_t room = static_cast<size_t>(static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - fn);
            if (radar_feed::find(fn, std::min<size_t>(room, 0x800), g_rf_off)) g_rf_vt = rvt;
        }
        if (!g_rf_vt) swlog("far logic feed: the radar tick's scan counter wasn't found; far radars scan as before");
    }
    g_def_weapon_type = game_field("definition", 0x2930);
    g_def_weapon_class = game_field("definition", 0x2934);
    if (!g_def_weapon_type || !g_def_weapon_class) {
        g_def_weapon_type = g_def_weapon_class = 0;
        swlog("lightweight client: weapon type fields aren't known on this build: every weapon part counts as armed, at armed_m");
    }
    rx_offsets_from_code();
    if (!g_vt_radio || !g_vt_weapon)
        swlog("lightweight client: the %s component class wasn't found in this build; vehicles are only measured, none stop while"
              " its rule is on", !g_vt_radio ? "radio (c_scene_vehicle_component_rx)" : "weapon (c_scene_vehicle_component_weapon)");
    g_rel_on = true;
    swlog("lightweight client: ready; Network Fixes' [lightweight_client] decides the mode (detail in \"lightweight client 5s"
          " (vehicles)\" lines)");
}

// Network Fixes' policy for this tick (its export, found at install); hands over a closed 5 s window's report. False: no
// policy (not a client, or nothing usable): nothing happens.
DWORD g_rel_looked = 0;
rel::wire::Report g_rel_report;
bool g_rel_have_report = false;
bool g_rel_policy_logged = false;

bool rel_policy()
{
    if (!g_rel_fn) {
        const DWORD now = GetTickCount();
        if (g_rel_looked && now - g_rel_looked < 1000) return false;
        g_rel_looked = now | 1;
        HMODULE m = GetModuleHandleW(L"network_fixes.dll");
        g_rel_fn = m ? reinterpret_cast<rel::wire::Fn>(GetProcAddress(m, "swml_lightweight_client_v1")) : nullptr;
        if (!g_rel_fn) return false;
    }
    rel::wire::Policy p;
    const rel::wire::Report* report = g_rel_have_report ? &g_rel_report : nullptr;
    const int ok = g_rel_fn(&p, sizeof p, report, report ? sizeof *report : 0);
    g_rel_have_report = false;
    rel::Mode mode;
    rel::Options o;
    if (!ok || !rel::from_wire(p, mode, o)) return false;
    if (mode != rel::Mode::observe && ((o.keep_radio && !g_vt_radio) || (o.keep_armed && !g_vt_weapon))) {
        mode = rel::Mode::observe; // can't tell what must keep running: measure only
        g_rs.downgraded++;
    }
    if (!g_rel_policy_logged || mode != g_rel_mode) {
        g_rel_policy_logged = true;
        swlog("lightweight client: Network Fixes' policy: %s, far %.0f m (near %.0f m), armed %.0f m, radio rule %s, weapon rule %s",
              mode == rel::Mode::observe ? "observe" : mode == rel::Mode::freeze ? "on" : "A/B", o.far_m, o.near_m, o.armed_m,
              o.keep_radio ? "on" : "off", o.keep_armed ? "on" : "off");
    }
    g_rel_mode = mode;
    g_rel_opt = o;
    return true;
}

// The class probe's 5 s window (class_probe.h): every thread's table merged, per timed tick, thread-ms (summed over the
// loop's threads, like "work"). Between batches: no worker is running.
void log_class_probe(double cyc_ms, const char* label = "lightweight client")
{
    class_probe::Acc sum;
    {
        std::lock_guard<std::mutex> lock(g_probe_mu);
        for (auto& a : g_probe_accs) {
            sum.merge(*a);
            *a = class_probe::Acc{};
        }
    }
    if (!sum.ticks) return;
    const double t = double(sum.ticks), cls = double(sum.class_cycles());
    const double body = sum.body_cycles / cyc_ms / t, comps = cls / cyc_ms / t;
    std::string top;
    for (const class_probe::Cell& c : sum.top(12)) {
        std::string n = event_class(c.key);
        const char* pre = "c_scene_vehicle_component_";
        if (n.rfind(pre, 0) == 0) n = n.substr(strlen(pre));
        char buf[128];
        snprintf(buf, sizeof buf, "%s%s %.3f (%.0f, %.2f us)", top.empty() ? "" : ", ", n.c_str(), c.cycles / cyc_ms / t, c.calls / t,
                 1000.0 * c.cycles / cyc_ms / double(c.calls));
        top += buf;
    }
    swlog("%s by class 5s (%llu timed ticks, one in %llu; thread-ms per tick): zone 0x32 %.2f = body pass %.2f (%.0f"
          " bodies, %.1f us each) + component ticks %.2f (%.0f ticked); heaviest classes (ms, calls, us each): %s", label,
          static_cast<unsigned long long>(sum.ticks), static_cast<unsigned long long>(class_probe::kEvery), body + comps, body,
          sum.bodies / t, sum.bodies ? 1000.0 * sum.body_cycles / cyc_ms / double(sum.bodies) : 0.0, comps, sum.ticked / t,
          top.empty() ? "none" : top.c_str());
    if (sum.z33_vehicles)
        swlog("  zone 0x33 (timed ticks, %.0f vehicles): body pass %.2f ms, water sampling %.2f ms, output pushes %.2f ms (%.0f slots)",
              sum.z33_vehicles / t, sum.z33_body / cyc_ms / t, sum.z33_water / cyc_ms / t, sum.z33_push / cyc_ms / t, sum.z33_pushes / t);
}

void log_rel(double cyc_ms, double secs)
{
    if (g_wb.mode > 0) {
        swlog("elastic 5s: %s, phase %s, %llu intermediate catch-up ticks (%.2f ms each, %.1f far vehicles stopped), %llu "
              "other ticks (%.2f ms each)", g_wb.mode == 2 ? "A/B" : "on", g_wb.phase ? "ON" : "off",
              (unsigned long long)g_wb.inter, g_wb.inter ? g_wb.inter_ms / double(g_wb.inter) : 0.0,
              g_wb.inter ? double(g_wb.vehicles) / double(g_wb.inter) : 0.0, (unsigned long long)g_wb.full,
              g_wb.full ? g_wb.full_ms / double(g_wb.full) : 0.0);
        if (const uint64_t wv = g_wb_wheel_vehicles.exchange(0))
            swlog("  elastic wheels: %llu far vehicles ran only their wheels on skipped ticks (%llu wheel ticks)",
                  (unsigned long long)wv, (unsigned long long)g_wb_wheel_parts.exchange(0));
        g_wb.inter = g_wb.full = g_wb.vehicles = 0;
        g_wb.inter_ms = g_wb.full_ms = 0;
    }
    const RelStats& r = g_rs;
    if (!r.calls || r.host == r.calls || r.no_policy == r.calls) { // hosting, alone, or Network Fixes' lightweight client off
        g_rs = RelStats{};
        return;
    }
    const char* mode = g_rel_mode == rel::Mode::observe ? "observe" : g_rel_mode == rel::Mode::freeze ? "on" : "A/B";
    if (!r.active) {
        swlog("lightweight client 5s (vehicles): %s, inactive (%llu ticks: hosting or alone %llu, no host tick %llu, no policy %llu, no"
              " character of yours %llu)",
              mode, static_cast<unsigned long long>(r.calls), static_cast<unsigned long long>(r.host),
              static_cast<unsigned long long>(r.no_tick), static_cast<unsigned long long>(r.no_policy),
              static_cast<unsigned long long>(r.no_position));
    } else {
        const double t = double(r.active);
        double total = 0;
        for (int k = 0; k <= kRelFree; k++) total += r.cyc[k];
        std::string by;
        for (int k = 0; k < rel::kReasonCount; k++) {
            if (!r.n[k]) continue;
            char buf[96];
            snprintf(buf, sizeof buf, "%s%s %.1f (%.2f ms)", by.empty() ? "" : ", ", rel::reason_name(k), r.n[k] / t, r.cyc[k] / cyc_ms / t);
            by += buf;
        }
        swlog("lightweight client 5s (vehicles): %s, %.0f%% of ticks stopping; %.1f vehicles per tick: %.1f frozen (%.1f units), %.1f with no reason"
              " to run but running (%.2f ms/tick of logic work, %.0f%% of the work measured); running because: %s; radio %.1f, armed"
              " %.1f (%.1f more with weapon parts that don't fire); froze %llu, woke %llu; zone 0x33 %s",
              mode, 100.0 * r.freezing / t, r.vehicles / t, r.frozen_vehicles / t, r.frozen_units / t, r.n[kRelFree] / t,
              r.cyc[kRelFree] / cyc_ms / t, total > 0 ? 100.0 * r.cyc[kRelFree] / total : 0.0,
              by.empty() ? "nothing" : by.c_str(), r.radio / t, r.armed / t, r.armed_parts_only / t,
              static_cast<unsigned long long>(r.froze), static_cast<unsigned long long>(r.woke),
              r.z33_ticks ? "measured below" : "on the game's loop (not measured)");
        if (g_flare_mode >= 0 && g_flare_mode != 1)
            swlog("flare launchers 5s: %s, phase %s, %.1f vehicles armed only by flare launchers, not kept running for them",
                  g_flare_mode == 2 ? "A/B" : "on", g_flare_free ? "ON" : "off", r.flares_only / t);
        log_class_probe(cyc_ms);
        if (g_pc_m >= 100)
            swlog("parked ceiling 5s: A/B, phase %s; freezing from %d m in ON halves (off: %.0f m), lab only", g_pc_on ? "ON" : "off",
                  g_pc_m, g_rel_opt.far_m);
        if (g_dc_m >= 50) {
            swlog("draw ceiling 5s: A/B, phase %s; vehicles beyond %d m not drawn in ON halves: %.1f per tick listed, %.1f "
                  "left out of render prep per tick, lab only",
                  g_dc_on ? "ON" : "off", g_dc_m, g_dc_ticks ? double(g_dc_vehicles) / g_dc_ticks : 0.0,
                  g_dc_ticks ? double(g_dc_skipped.exchange(0)) / g_dc_ticks : 0.0);
            g_dc_vehicles = g_dc_ticks = 0;
        }
        if (lab_census()) log_census_tiers(cyc_ms), log_p1(), log_ceiling();
        if (r.z33_ticks)
            swlog("  zone 0x33 (this loop, %llu ticks): kept units %.2f ms/tick, units with no reason to run %.2f ms/tick",
                  static_cast<unsigned long long>(r.z33_ticks), r.z33_cyc[0] / cyc_ms / r.z33_ticks, r.z33_cyc[1] / cyc_ms / r.z33_ticks);
        if (r.hull_freq > 0 && (r.hull[0] || r.hull[1]))
            swlog("  hull passes (water / air, thread time on the pool): running vehicles %.2f ms/tick (%.2f of it beyond %.0f m, %.1f"
                  " vehicles thinned per tick, one pass in %llu), vehicles with no reason to run %.2f ms/tick (%.0f%%), not in the"
                  " list %.2f ms/tick; distance %.0f m (adaptive step %u)",
                  1000.0 * r.hull[0] / r.hull_freq / t, 1000.0 * r.hull_mid / r.hull_freq / t, g_rel_opt.hull_near_m, r.thinned / t,
                  static_cast<unsigned long long>(g_rel_opt.hull_every), 1000.0 * r.hull[1] / r.hull_freq / t,
                  100.0 * r.hull[1] / double(r.hull[0] + r.hull[1]), 1000.0 * double(r.hull_unmatched) / r.hull_freq / t,
                  g_rel_opt.far_m, r.level_max);
        if (g_rel_mode == rel::Mode::ab && r.ab_ticks[0] && r.ab_ticks[1])
            swlog("  A/B: freezing %llu ticks, loop %.3f ms, work %.3f ms per tick | observing %llu ticks, loop %.3f ms, work %.3f ms",
                  static_cast<unsigned long long>(r.ab_ticks[1]), r.ab_loop[1] / cyc_ms / r.ab_ticks[1], r.ab_work[1] / cyc_ms / r.ab_ticks[1],
                  static_cast<unsigned long long>(r.ab_ticks[0]), r.ab_loop[0] / cyc_ms / r.ab_ticks[0], r.ab_work[0] / cyc_ms / r.ab_ticks[0]);
        // the window's summary for Network Fixes' log (handed over with the next policy call)
        rel::wire::Report w;
        w.active_ticks = static_cast<uint32_t>(r.active);
        w.freezing_ticks = static_cast<uint32_t>(r.freezing);
        w.vehicles = r.vehicles / t;
        w.frozen = r.frozen_vehicles / t;
        w.idle_running = r.n[kRelFree] / t;
        w.idle_ms = r.cyc[kRelFree] / cyc_ms / t;
        w.kept_ms = (total - double(r.cyc[kRelFree])) / cyc_ms / t;
        if (r.hull_freq > 0) {
            w.hull_kept_ms = 1000.0 * r.hull[0] / r.hull_freq / t;
            w.hull_idle_ms = 1000.0 * r.hull[1] / r.hull_freq / t;
        }
        w.froze = r.froze;
        w.woke = r.woke;
        w.seconds = secs;
        w.hull_thinned = r.thinned / t;
        if (r.hull_freq > 0) w.hull_mid_ms = 1000.0 * r.hull_mid / r.hull_freq / t;
        g_rel_report = w;
        g_rel_have_report = true;
        {
            const uint64_t pairs = g_rel_pairs.exchange(0), cleared = g_rel_cleared.exchange(0), islands = g_rel_islands.exchange(0),
                           cons = g_rel_constraints.exchange(0);
            if (pairs || islands)
                swlog("  physics of stopped vehicles: %.0f collision pairs/s skipped (%llu had contacts, cleared), %.0f islands/s"
                      " left out of the solver (%.1f joints each)", pairs / secs, static_cast<unsigned long long>(cleared),
                      islands / secs, islands ? double(cons) / islands : 0.0);
            if (r.logic_thinned)
                swlog("  logic thinning (behind): %.1f vehicles per tick beyond %.0f m skipped their logic, one tick in %llu",
                      r.logic_thinned / t, g_rel_opt.logic_near_m, static_cast<unsigned long long>(g_rel_opt.logic_every));
            const uint64_t ci = g_rel_copy_islands.exchange(0), cc = g_rel_copy_cons.exchange(0), cs = g_rel_copy_skipped.exchange(0);
            if (ci)
                swlog("  solver: %.0f islands/s of host-moved copies only (%.1f joints each), %.0f/s left out%s", (cs ? ci : ci * 16.0) / secs,
                      double(cc) / ci, cs / secs, cs ? "" : " (counted one tick in 16, scaled)");
        }
        if (g_rel_opt.keep_radio)
            swlog("  radio: %.1f antennas, %.1f vehicles with one; endpoints %s; %.1f vehicles per tick running only for radio"
                  " coupling; %llu ticks kept every radio vehicle (%llu of them your radio unreadable); %llu antennas not"
                  " refreshed since they moved (their vehicles kept)",
                  r.rx / t, r.radio / t, g_rx_off && g_char_rx_off && !g_rx_bad ? "read" : "not readable (every radio vehicle runs)",
                  r.radio_kept / t, static_cast<unsigned long long>(r.radio_fallback), static_cast<unsigned long long>(r.char_rx_bad),
                  static_cast<unsigned long long>(r.rx_stale));
        if (r.downgraded)
            swlog("  Network Fixes asked to stop vehicles, but a component class a keep rule needs is missing: measured only");
        if (r.ids || r.trains || r.faults || r.no_position || r.no_tick)
            swlog("  not frozen on some ticks: vehicle ids not unique %llu, split trains %llu, faults %llu; inactive: no character %llu, no host tick %llu",
                  static_cast<unsigned long long>(r.ids), static_cast<unsigned long long>(r.trains), static_cast<unsigned long long>(r.faults),
                  static_cast<unsigned long long>(r.no_position), static_cast<unsigned long long>(r.no_tick));
    }
    g_rs = RelStats{};
}

// --- the loop ---------------------------------------------------------------------------------------------------
bool g_frame_bad_logged = false;

// The memory allocation (VirtualAlloc region, as the heap serves blocks this large) holding address a: [lo, hi).
bool allocation_of(uintptr_t a, uintptr_t* lo, uintptr_t* hi)
{
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(reinterpret_cast<const void*>(a), &m, sizeof m) || m.State != MEM_COMMIT) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(m.AllocationBase);
    uintptr_t end = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
    while (VirtualQuery(reinterpret_cast<const void*>(end), &m, sizeof m) && reinterpret_cast<uintptr_t>(m.AllocationBase) == base)
        end = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
    *lo = base, *hi = end;
    return true;
}

// The rings' offsets in the world objects the loop passes (arguments 11 and 12), from the game functions that append to
// them (queue_code.h), once at install before the sinks are wrapped; a ring whose offset can't be read from them isn't
// counted. On a dedicated server the anchors the loader's server data doesn't map are skipped.
void decode_queue_offsets()
{
    for (int i = 0; i < kNumQueues - kQProjectile; i++) g_queues[kQProjectile + i].name = kOldQueueNames[i];
    std::string got, off;
    for (int i = 0; i < queue_code::kNumQueues; i++) {
        const queue_code::Queue& q = queue_code::kQueues[i];
        g_queues[kQDecoded + i].name = q.name;
        auto code_of = [](uintptr_t original, const uint8_t** code, size_t* n, uintptr_t* at) {
            const uintptr_t a = game_live_if_mapped(original);
            if (!a) return false;
            DWORD64 base = 0;
            const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(a, &base, nullptr);
            *at = a;
            if (rf && base + rf->BeginAddress == a) *code = reinterpret_cast<const uint8_t*>(a), *n = rf->EndAddress - rf->BeginAddress;
            return true;
        };
        const char* why = nullptr;
        uint32_t v = 0;
        g_qoff[i] = queue_code::decode_queue(q, code_of, [](uintptr_t original) { return game_live_if_mapped(original); }, &v, &why) ? v : 0;
        char b[192];
        if (g_qoff[i]) {
            snprintf(b, sizeof b, "%s%s +0x%x", got.empty() ? "" : ", ", q.name, g_qoff[i]);
            got += b;
        } else {
            snprintf(b, sizeof b, "%s%s (%s)", off.empty() ? "" : "; ", q.name, why ? why : "?");
            off += b;
        }
    }
    swlog("vehicle logic: unprotected appends are counted in the physics event queue%s%s%s%s", got.empty() ? "" : " and ", got.c_str(),
          off.empty() ? "" : "; not counted: ", off.c_str());
}

void set_queue_headers(const Frame& f, uintptr_t arg10)
{
    uintptr_t headers[kNumQueues] = {f.p5 + 0x30};
    for (int i = 0; i < queue_code::kNumQueues; i++)
        if (g_qoff[i]) headers[kQDecoded + i] = (queue_code::kQueues[i].owner == queue_code::Owner::kArg11 ? f.p11 : f.p12) + g_qoff[i];
    if (arg10 && game_build() < kGameBuild_1_15_28) {
        headers[kQProjectile] = f.p14, headers[kQWeapon18] = f.p14 + 0x18, headers[kQWeapon30] = f.p14 + 0x30;
        headers[kQAudio] = arg10 + 0x10;
    }
    for (int i = 0; i < kNumQueues; i++) {
        g_queues[i].header = headers[i];
        g_queues[i].tracked = 0;
        g_queues[i].before = q_count(g_queues[i]);
    }
}

bool read_frame_server(uintptr_t r13, uintptr_t rdi, uintptr_t r14)
{
    const uintptr_t* a = g_srv_args;
    bool ok = g_srv_args_set && a[0] == r13 && a[11] == rdi && a[5] == r14;
    if (ok && !(r13 - g_srv_world_lo < g_srv_world_hi - g_srv_world_lo)) {
        uintptr_t lo = 0, hi = 0;
        ok = allocation_of(r13, &lo, &hi) && hi - lo >= 0x80000 && hi - lo <= 0x4000000;
        if (ok) {
            g_srv_world_lo = lo, g_srv_world_hi = hi;
            swlog("vehicle logic: world block %llu KB, the object list at +0x%llx", static_cast<unsigned long long>((hi - lo) >> 10),
                  static_cast<unsigned long long>(r13 - lo));
        }
    }
    auto inside = [](uintptr_t x) { return x - g_srv_world_lo < g_srv_world_hi - g_srv_world_lo; };
    ok = ok && inside(a[4]) && inside(a[9]) && inside(a[10]) && inside(a[11]) && inside(a[13]);
    if (!ok) {
        if (!g_frame_bad_logged) {
            g_frame_bad_logged = true;
            swlog("vehicle logic: the vehicle function's arguments don't match the loop's registers or the world block (captured %d,"
                  " list %d rdi %d r14 %d); running the original loop", g_srv_args_set, a[0] == r13, a[11] == rdi, a[5] == r14);
        }
        return false;
    }
    Frame& f = g_f;
    f.list = r13;
    f.p2 = a[1], f.p3 = a[2], f.p4 = a[3], f.p5 = a[4], f.p6 = a[5], f.p7 = a[6], f.p8 = a[7], f.p9 = a[8];
    f.p11 = a[10], f.p12 = a[11], f.p13 = a[12], f.p14 = a[13], f.p15 = a[14], f.p19 = a[18];
    g_world_lo = g_srv_world_lo, g_world_hi = g_srv_world_hi;
    set_queue_headers(f, a[9]);
    return true;
}

bool game_object_of(uintptr_t list, uintptr_t* lo, uintptr_t* hi)
{
    if (!g_vt_game) return false;
    __try {
        for (uintptr_t g = list & ~uintptr_t(0x1f), n = 0; n < 0x40000 / 0x20; g -= 0x20, n++) {
            if (*reinterpret_cast<const uintptr_t*>(g) != g_vt_game) continue;
            const uintptr_t q = *reinterpret_cast<const uintptr_t*>(g - 8);
            if (q > g - 8 || g - q > 8 + 0x1f) return false;
            const HANDLE heap = GetProcessHeap();
            if (!HeapValidate(heap, 0, reinterpret_cast<LPCVOID>(q))) return false;
            const SIZE_T size = HeapSize(heap, 0, reinterpret_cast<LPCVOID>(q));
            if (size == static_cast<SIZE_T>(-1) || q + size <= list + 0x340 || q + size - g < 0x80000 || q + size - g > 0x400000)
                return false;
            *lo = g, *hi = q + size;
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

uintptr_t g_block_list = 0, g_block_lo = 0, g_block_hi = 0; // the last list game_object_of was asked about, its answer
bool g_block_logged = false;

bool read_frame(uintptr_t rbp, uintptr_t r13, uintptr_t rdi, uintptr_t r14)
{
    if (g_server) return read_frame_server(r13, rdi, r14);
    Frame& f = g_f;
    const vehicle_loop::Layout& l = g_lay; // the frame slots the loop reads (the same on every client build so far)
    f.list = r13;
    f.p2 = rd<uintptr_t>(rbp + l.frame(0x38));
    f.p3 = rd<uintptr_t>(rbp + l.frame(-0x38));
    f.p4 = rd<uintptr_t>(rbp + l.frame(-0x10));
    f.p5 = rd<uintptr_t>(rbp + l.frame(-0x30));
    f.p6 = rd<uintptr_t>(rbp + l.frame(-0x68));
    f.p7 = rd<uintptr_t>(rbp + l.frame(-0x28));
    f.p8 = rd<uintptr_t>(rbp + l.frame(-0x18));
    f.p9 = rd<uintptr_t>(rbp + l.frame(0x18));
    f.p11 = rd<uintptr_t>(rbp + l.frame(-0x20));
    f.p12 = rd<uintptr_t>(rbp + l.frame(-0x48));
    f.p13 = rd<uintptr_t>(rbp + l.frame(0x20));
    f.p14 = rd<uintptr_t>(rbp + l.frame(0x30));
    f.p15 = rd<uintptr_t>(rbp + l.frame(0x10));
    f.p19 = rd<uintptr_t>(rbp + l.frame(0x28));
    // the world block: the game state object holding the list, found in memory once per list
    if (r13 != g_block_list) {
        g_block_list = r13;
        if (!game_object_of(r13, &g_block_lo, &g_block_hi)) g_block_lo = g_block_hi = 0;
        g_block_logged = false;
    }
    const bool before_1_15_28 = game_build() < kGameBuild_1_15_28;
    uintptr_t lo = g_block_lo, hi = g_block_hi, arg10 = 0;
    bool ok = rdi == f.p12 && r14 == f.p6;
    if (before_1_15_28) {
        const uintptr_t arg12_off = per_build<uintptr_t>(0xb6568, 0xb6560), arg10_off = per_build<uintptr_t>(0x3668, 0x3670);
        const uintptr_t old_lo = r13 - per_build<uintptr_t>(kWorldFromList, kWorldFromList + 8);
        ok = ok && f.p5 == r13 + 0x1b40 && f.p11 == r13 + 0x358 && f.p12 == r13 + arg12_off && f.p14 == r13 + 0x1668;
        if (ok && !g_block_logged && (lo != old_lo || hi - lo > kWorldSize)) {
            g_block_logged = true;
            if (!hi)
                swlog("vehicle logic: the game state object wasn't found in memory; using this build's offsets");
            else
                swlog("vehicle logic: the game state object found in memory (%llx..%llx) isn't the one this build's offsets give"
                      " (%llx, %u bytes); using the offsets", static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi),
                      static_cast<unsigned long long>(old_lo), static_cast<unsigned>(kWorldSize));
        }
        lo = old_lo, hi = old_lo + kWorldSize;
        arg10 = r13 - arg10_off;
    } else {
        // from 1.15.28 on (the game object and the world shrank and grew in several places): the sub-objects the loop
        // passes must lie in the game state object found in memory
        auto inside = [&](uintptr_t x) { return x - lo < hi - lo; };
        ok = ok && hi && inside(r13) && inside(f.p5) && inside(f.p11) && inside(f.p12) && inside(f.p14);
    }
    if (ok && !g_block_logged && g_block_hi) {
        g_block_logged = true;
        swlog("vehicle logic: world block (the game state object) %llu KB, the object list at +0x%llx",
              static_cast<unsigned long long>((g_block_hi - g_block_lo) >> 10), static_cast<unsigned long long>(r13 - g_block_lo));
    }
    if (!ok && !g_frame_bad_logged) {
        g_frame_bad_logged = true;
        swlog("vehicle logic: the loop's frame isn't laid out as expected (rdi %d r14 %d, world block %s, scene %llx arg11 %llx"
              " arg12 %llx arg14 %llx from the list); running the original loop", rdi == f.p12, r14 == f.p6,
              hi ? "found" : "NOT found", static_cast<unsigned long long>(f.p5 - r13), static_cast<unsigned long long>(f.p11 - r13),
              static_cast<unsigned long long>(f.p12 - r13), static_cast<unsigned long long>(f.p14 - r13));
    }
    if (!ok) return false;
    g_world_lo = lo, g_world_hi = hi;
    set_queue_headers(f, arg10);
    return true;
}

bool read_frame_raw(uintptr_t rbp, uintptr_t r13, uintptr_t rdi, uintptr_t r14)
{
    __try {
        return read_frame(rbp, r13, rdi, r14);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool collect_raw(uintptr_t list)
{
    __try {
        g_veh.clear();
        uint32_t n = rd<uint32_t>(list + 0x330);
        for (uint32_t i = 0; i < n; i++) {
            uintptr_t entry = rd<uintptr_t>(q_at(list + 0x320, i)), v;
            if (eligible(entry, &v)) g_veh.push_back(Veh{entry, v, 0, rd<uint32_t>(entry + 4)});
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// zone 0x33 reuses this tick's units: valid when loop 0x32 ran them and the list is unchanged
bool g_units_ready = false;
uint32_t g_units_list_count = 0, g_units_list_head = 0;

bool train_net_ring(uintptr_t ring, std::vector<uintptr_t>& out)
{
    const uintptr_t data = rd<uintptr_t>(ring);
    const uint32_t cap = rd<uint32_t>(ring + 8), head = rd<uint32_t>(ring + 0xc), count = rd<uint32_t>(ring + 0x10);
    if (count > cap || cap > (1u << 16) || (count && !data)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uintptr_t net = rd<uintptr_t>(data + size_t((head + i) % cap) * 8);
        if (!net) return false;
        out.push_back(net);
    }
    return true;
}
constexpr uintptr_t kRadioGroupKey = 1; // not an address
// Electric couplings may be cut: a pool shared across chunks gets one copy per chunk for the parallel phase
// (train_split_pools / train_merge_pools). Torque couplings: the peer networks are coupled before the loop only.
constexpr bool kTrainCutElectric = true, kTrainCutTorque = true;
// A copy matches the game while it doesn't run dry (a draw takes min(request, what is left)). Shares follow each chunk's
// demand (train_boundary::pool_demand), so a copy that ran dry gets more next batch; when the pool itself is short, the
// chunks share what there is by demand instead of by loop order (the train's total power is the same). Power one chunk
// generates can't reach another in the same batch, so a pool without batteries stays in one chunk.
uint64_t g_train_pool_missed = 0, g_train_pool_short = 0; // copies that ran dry: shares off / the pool itself short
// A pool with no battery (+0 == 0: all of its power is generated during the batch) can't be shared out ahead: power one
// chunk generates can't reach another in the same batch, so its vehicles stay in one chunk. Known before a plan is made,
// so it never drops one.
bool train_pool_splittable(uintptr_t pool)
{
    const float cap = rd<float>(pool), energy = rd<float>(pool + 4);
    return cap > 0.0f && std::isfinite(cap) && std::isfinite(energy);
}
bool train_shared_keys(const std::vector<int>& vehicles, std::vector<std::vector<uintptr_t>>& keys)
{
    keys.assign(vehicles.size(), {});
    std::vector<int> pos(g_veh.size(), -1);
    for (size_t j = 0; j < vehicles.size(); ++j) {
        if (vehicles[j] < 0 || size_t(vehicles[j]) >= g_veh.size()) return false;
        pos[size_t(vehicles[j])] = static_cast<int>(j);
    }
    std::vector<uintptr_t> nets, own_pools, pools;
    for (size_t j = 0; j < vehicles.size(); ++j) {
        const uintptr_t veh = g_veh[size_t(vehicles[j])].veh;
        // antenna vehicles that run as one conservative group ([multithreading] radio_vehicles=0) stay in one chunk, in order
        if (g_group_radios && g_veh[size_t(vehicles[j])].radio) keys[j].push_back(kRadioGroupKey);
        nets.clear();
        if (!train_net_ring(veh + kVehFluidNets, nets) || !train_net_ring(veh + kVehTorqueNets, nets)) return false;
        keys[j].insert(keys[j].end(), nets.begin(), nets.end());
        nets.clear();
        if (!train_net_ring(veh + kVehElectricNets, nets)) return false;
        for (uintptr_t net : nets) {
            const uintptr_t pool = rd<uintptr_t>(net + kElectricPool);
            if (!pool) return false;
            if (!kTrainCutElectric || !train_pool_splittable(pool)) keys[j].push_back(pool);
            pools.push_back(pool);
            own_pools.push_back(net + kPoolInNetwork);
        }
    }
    std::sort(own_pools.begin(), own_pools.end());
    for (uintptr_t pool : pools) if (!std::binary_search(own_pools.begin(), own_pools.end(), pool)) return false;
    // Door docks and rope hooks write into their partner (and a rope's two hooks share one rope object): the two
    // vehicles stay in one chunk. A partner that isn't a ticking dock / rope hook of this group: don't split it.
    for (const Link& l : g_links) {
        if (l.kind == 0 || !l.partner || l.vehicle < 0 || size_t(l.vehicle) >= pos.size() || pos[size_t(l.vehicle)] < 0) continue;
        auto it = std::lower_bound(g_links.begin(), g_links.end(), l.partner, [](const Link& a, uintptr_t c) { return a.comp < c; });
        // a door dock on something that isn't a ticking vehicle (a platform): nothing else runs that partner
        if (l.kind == 1 && (it == g_links.end() || it->comp != l.partner)) continue;
        if (it == g_links.end() || it->comp != l.partner || it->vehicle < 0 || size_t(it->vehicle) >= pos.size() || pos[size_t(it->vehicle)] < 0)
            return false;
        const uintptr_t token = std::min(l.comp, l.partner);
        keys[size_t(pos[size_t(l.vehicle)])].push_back(token);
        keys[size_t(pos[size_t(it->vehicle)])].push_back(token);
    }
    for (const Link& l : g_links) {
        if (l.kind != 0 || !l.partner || l.vehicle < 0 || size_t(l.vehicle) >= pos.size() || pos[size_t(l.vehicle)] < 0) continue;
        const uintptr_t electric = rd<uintptr_t>(l.comp + g_part.electric_peer), torque = rd<uintptr_t>(l.comp + g_part.torque_peer);
        if (electric && electric != l.partner + g_part.electric_slot) return false;
        if (torque && torque != l.partner + g_part.torque_slot) return false;
        // a peered pair that may not be cut: both ends get the same token, even if only one side holds the peer
        if ((electric && !kTrainCutElectric) || (torque && !kTrainCutTorque)) {
            const uintptr_t token = std::min(l.comp, l.partner);
            keys[size_t(pos[size_t(l.vehicle)])].push_back(token);
            auto it = std::lower_bound(g_links.begin(), g_links.end(), l.partner, [](const Link& a, uintptr_t c) { return a.comp < c; });
            if (it != g_links.end() && it->comp == l.partner && it->vehicle >= 0 && size_t(it->vehicle) < pos.size() && pos[size_t(it->vehicle)] >= 0)
                keys[size_t(pos[size_t(it->vehicle)])].push_back(token);
            else return false; // the peer's vehicle isn't in this group: don't split it
        }
    }
    return true;
}
bool train_shared_keys_raw(const std::vector<int>& vehicles, std::vector<std::vector<uintptr_t>>& keys)
{
    __try {
        return train_shared_keys(vehicles, keys);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool g_train_layout_logged = false;
ULONGLONG g_train_keys_bad_since = 0;
uint64_t g_train_batch = 0, g_train_keys_bad_batch = 0; // consecutive batches only
// Where a group (vehicle indices, native order) may be cut: block ends as in train_boundary::blocks. False (with a
// reason) when it can't be cut anywhere or the networks can't be read.
bool train_group_blocks(const std::vector<int>& vehicles, std::vector<size_t>& ends, std::string* reason)
{
    std::vector<std::vector<uintptr_t>> keys;
    if (!train_shared_keys_raw(vehicles, keys)) {
        if (!g_train_layout_logged) {
            g_train_layout_logged = true;
            swlog("train safety guard: a group's networks or connector peers couldn't be read as expected, or reach a vehicle outside the group; such groups stay whole");
        }
        if (reason) *reason = "networks not readable as expected";
        return false;
    }
    ends = train_boundary::blocks(train_boundary::allowed_cuts(keys), vehicles.size());
    if (ends.size() < 2) {
        if (reason) *reason = "every cut separates vehicles sharing an electric pool, a network or a peered connector";
        return false;
    }
    return true;
}

struct TrainPoolCopy { float cap, energy; }; // the game's pool layout
struct TrainPoolSplit { uintptr_t pool; size_t first, count; std::vector<uint32_t> chunk_ids; std::vector<float> shares; };
struct TrainNetRedirect { uintptr_t net, pool; size_t copy; };
std::vector<TrainPoolCopy> g_train_pool_copies; // sized once per batch before any pointer into it is handed out
std::vector<TrainPoolSplit> g_train_pool_splits;
std::vector<TrainNetRedirect> g_train_net_redirects;
std::map<std::pair<uintptr_t, uint32_t>, float> g_train_pool_use; // (pool, chunk's first vehicle id) -> last net use
uint64_t g_train_pools_split = 0;

// chunk[v]: the chunk (unit) of vehicle v when it is in a split group, -1 otherwise; chunk_id[c]: a stable name for chunk
// c (its first vehicle's id). False when the networks don't read as expected; nothing is written before every read and
// check has passed.
bool train_split_pools(const std::vector<int>& chunk, const std::vector<uint32_t>& chunk_id)
{
    g_train_pool_copies.clear();
    g_train_pool_splits.clear();
    g_train_net_redirects.clear();
    struct Net { uintptr_t pool, net; int chunk; };
    std::vector<Net> nets;
    std::vector<uintptr_t> ring;
    for (size_t v = 0; v < chunk.size(); ++v) {
        if (chunk[v] < 0) continue;
        ring.clear();
        if (!train_net_ring(g_veh[v].veh + kVehElectricNets, ring)) return false;
        for (uintptr_t net : ring) {
            const uintptr_t pool = rd<uintptr_t>(net + kElectricPool);
            if (!pool || chunk[v] >= static_cast<int>(chunk_id.size())) return false;
            nets.push_back({pool, net, chunk[v]});
        }
    }
    std::sort(nets.begin(), nets.end(), [](const Net& a, const Net& b) {
        return a.pool != b.pool ? a.pool < b.pool : a.chunk != b.chunk ? a.chunk < b.chunk : a.net < b.net;
    });
    size_t copies = 0;
    std::vector<size_t> copy_of(nets.size(), SIZE_MAX);
    for (size_t i = 0; i < nets.size();) {
        size_t e = i;
        while (e < nets.size() && nets[e].pool == nets[i].pool) ++e;
        size_t distinct = 0;
        for (size_t k = i; k < e; ++k) if (k == i || nets[k].chunk != nets[k - 1].chunk) ++distinct;
        if (distinct >= 2) {
            TrainPoolSplit s{nets[i].pool, copies, distinct, {}, {}};
            size_t c = copies;
            for (size_t k = i; k < e; ++k) {
                if (k != i && nets[k].chunk != nets[k - 1].chunk) ++c;
                if (k == i || nets[k].chunk != nets[k - 1].chunk) s.chunk_ids.push_back(chunk_id[size_t(nets[k].chunk)]);
                copy_of[k] = c;
            }
            g_train_pool_splits.push_back(std::move(s));
            copies += distinct;
        }
        i = e;
    }
    if (!copies) return true;
    g_train_pool_copies.assign(copies, TrainPoolCopy{0, 0}); // fixed from here on: pointers into it stay valid
    for (auto& s : g_train_pool_splits) {
        const float cap = rd<float>(s.pool), energy = rd<float>(s.pool + 4);
        if (!std::isfinite(cap) || !std::isfinite(energy)) return false;
        std::vector<float> use;
        for (uint32_t id : s.chunk_ids) {
            auto it = g_train_pool_use.find({s.pool, id});
            use.push_back(it == g_train_pool_use.end() ? 0.0f : it->second);
        }
        s.shares = train_boundary::pool_shares(energy, use);
        for (size_t k = 0; k < s.count; ++k) g_train_pool_copies[s.first + k] = TrainPoolCopy{cap, s.shares[k]};
    }
    for (size_t i = 0; i < nets.size(); ++i)
        if (copy_of[i] != SIZE_MAX) g_train_net_redirects.push_back({nets[i].net, nets[i].pool, copy_of[i]});
    // every read and check passed: point the networks at their chunk's copy
    for (const auto& r : g_train_net_redirects)
        *reinterpret_cast<uintptr_t*>(r.net + kElectricPool) = reinterpret_cast<uintptr_t>(&g_train_pool_copies[r.copy]);
    g_train_pools_split += g_train_pool_splits.size();
    return true;
}
// After the join, before anything else runs: every network back on its real pool, which holds what the copies have left.
void train_merge_pools()
{
    // only a network still pointing at its copy is written back (one rebuilt meanwhile isn't ours any more)
    for (const auto& r : g_train_net_redirects) {
        const uintptr_t copy = reinterpret_cast<uintptr_t>(&g_train_pool_copies[r.copy]);
        if (rd<uintptr_t>(r.net + kElectricPool) == copy) *reinterpret_cast<uintptr_t*>(r.net + kElectricPool) = r.pool;
    }
    std::vector<float> left;
    for (const auto& s : g_train_pool_splits) {
        left.assign(s.count, 0.0f);
        float pool_start = 0.0f;
        for (float sh : s.shares) pool_start += sh;
        for (size_t k = 0; k < s.count; ++k) {
            left[k] = g_train_pool_copies[s.first + k].energy;
            float& d = g_train_pool_use[{s.pool, s.chunk_ids[k]}];
            d = train_boundary::pool_demand(d, s.shares[k], left[k]);
            d = std::min(d, 2.0f * pool_start); // a short pool can't grow it without bound (it would take ages to decay)
        }
        // A copy that ran dry gets a bigger share next batch (pool_demand); when the pool itself is short, every chunk
        // keeps its fair part of what there is (the game's own order would starve whoever ticks last). Never a reason
        // to drop the plan. Logged at most every 5 s.
        const auto outcome = train_boundary::pool_outcome(s.shares, left);
        if (outcome != train_boundary::PoolOutcome::ok) {
            ++(outcome == train_boundary::PoolOutcome::scarce ? g_train_pool_short : g_train_pool_missed);
            static ULONGLONG last_log = 0;
            const ULONGLONG now = GetTickCount64();
            if (now - last_log >= 5000) {
                last_log = now;
                std::string sh, lf;
                for (size_t k = 0; k < s.count; ++k) {
                    char b[64];
                    snprintf(b, sizeof b, "%s%.3f", k ? "," : "", double(s.shares[k])); sh += b;
                    snprintf(b, sizeof b, "%s%.3f", k ? "," : "", double(left[k])); lf += b;
                }
                swlog("train power: a copy ran dry (%s; %llu share misses, %llu short batches so far): shares [%s] left [%s]",
                      outcome == train_boundary::PoolOutcome::scarce ? "the pool was short: shared out by demand" : "shares adjusted",
                      static_cast<unsigned long long>(g_train_pool_missed), static_cast<unsigned long long>(g_train_pool_short),
                      sh.c_str(), lf.c_str());
            }
        }
        *reinterpret_cast<float*>(s.pool + 4) = train_boundary::pool_merge(left);
    }
    g_train_net_redirects.clear();
    g_train_pool_splits.clear();
}
// A fault while writing the redirects: put back every network written so far (the copies' energy is still the whole).
void train_unsplit_pools()
{
    for (const auto& r : g_train_net_redirects) {
        const uintptr_t copy = reinterpret_cast<uintptr_t>(&g_train_pool_copies[r.copy]);
        if (rd<uintptr_t>(r.net + kElectricPool) == copy) *reinterpret_cast<uintptr_t*>(r.net + kElectricPool) = r.pool;
    }
    g_train_net_redirects.clear();
    g_train_pool_splits.clear();
}
bool train_split_pools_raw(const std::vector<int>& chunk, const std::vector<uint32_t>& chunk_id)
{
    __try {
        if (train_split_pools(chunk, chunk_id)) return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    __try {
        train_unsplit_pools();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}
void train_unsplit_pools_raw()
{
    __try {
        train_unsplit_pools();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_train_net_redirects.clear(); // never retried later against memory the game may have reused
    g_train_pool_splits.clear();
}
bool train_merge_pools_raw()
{
    __try {
        train_merge_pools();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool g_train_enabled=false;
uint64_t g_train_tsc0=0; LARGE_INTEGER g_train_qpc0{}, g_train_qpf{};
double train_cyc_ms()
{
    LARGE_INTEGER now{};
    if (!g_train_tsc0 || g_train_qpf.QuadPart<=0 || !QueryPerformanceCounter(&now)) return 0;
    const double ms=1000.0*double(now.QuadPart-g_train_qpc0.QuadPart)/double(g_train_qpf.QuadPart);
    if (!(ms>=100.0)) return 0;
    const double c=double(__rdtsc()-g_train_tsc0)/ms;
    return std::isfinite(c) && c>0 ? c : 0;
}
std::vector<std::vector<int>> g_train_chunks;
// The native units of a batch that ran split, for zone 0x33 (which runs every vehicle's second pass by native unit).
std::vector<Unit> g_train_native_units;
std::vector<int> g_train_native_order;
bool g_train_native_saved=false;
void train_restore_native_units()
{
    if (!g_train_native_saved) return;
    g_train_native_saved=false;
    g_units.swap(g_train_native_units);
    g_order.swap(g_train_native_order);
}
std::vector<std::array<uintptr_t,5>> g_train_topology;
using TrainOwnerEdge = std::array<uint32_t,3>;
std::vector<TrainOwnerEdge> g_train_owner_topology;
bool g_train_summary_logged=false;
bool g_train_paused=false;
ULONGLONG g_train_pause_started=0;
constexpr ULONGLONG kTrainRecoveryTimeoutMs=5000;
ULONGLONG g_train_worker_last=0;
bool g_train_epoch_armed=false;
unsigned g_train_replan_count=0;
constexpr unsigned g_train_recovery_ms=2000, g_train_sample_ms=250, g_train_required_samples=3, g_train_debounce_ms=500;
ULONGLONG g_train_debounce_until=0;
// Canonical connected membership, independent of native group/vehicle ordering.
// Singleton churn is intentionally excluded. ID, minimum member ID, group size.
using TrainMembership=std::array<uint32_t,3>;
std::vector<TrainMembership> g_train_global_key,g_train_global_scratch;
std::vector<uint8_t> g_train_global_seen;
struct AdaptiveTarget {std::vector<uint32_t> ids,cuts;};
std::vector<AdaptiveTarget> g_train_adaptive_targets;
using AdaptiveIdentity=std::array<uintptr_t,3>;
std::vector<AdaptiveIdentity> g_train_adaptive_selected_identity;
// Retry records hold identity values only; never retain native indices or dereference old pointers.
struct TrainRetryGroup {std::vector<AdaptiveIdentity> identity; unsigned eligible_polls=0;};
std::vector<TrainRetryGroup> g_train_retry_watch;
constexpr ULONGLONG kTrainRetryPollMs=2000, kTrainRetryMaxGapMs=4000, kTrainRetryCooldownMs=15000;
ULONGLONG g_train_retry_last_poll=0,g_train_retry_last_replan=0;
struct AdaptiveSampleGroup {
    std::vector<uint32_t> ids;
    std::vector<AdaptiveIdentity> identity;
    std::vector<size_t> block_ends; // runs of vehicles that may not be cut apart (train_group_blocks); weights are per run
    train_adaptive_shadow::Group weights;
};
std::vector<AdaptiveSampleGroup> g_train_adaptive_samples_key;
std::vector<std::vector<std::vector<double>>> g_train_adaptive_samples;
ULONGLONG g_train_adaptive_selected_at=0;
void train_adaptive_reset_samples() {
    g_train_adaptive_samples_key.clear();g_train_adaptive_samples.clear();
}
std::vector<std::array<uintptr_t,3>> g_train_multi_identity;
unsigned g_train_adaptive_budget_us=4000;
bool g_train_auto_sampled=false;
ULONGLONG g_train_auto_last=0;
std::vector<std::vector<int>> g_train_auto_native;
unsigned g_train_pause_count=0, g_train_resume_count=0;
ULONGLONG g_train_stable = 0, g_train_started = 0, g_train_last_log = 0;
bool g_train_active = false, g_train_stopped = false;
unsigned long long g_train_probe_done=0;
double g_train_probe_ms_sum=0.0, g_train_probe_ms_max=0.0;
unsigned long long g_train_probe_timed=0;
std::string g_train_reason;

void train_status(const char* reason)
{
    if (g_train_reason != reason) {
        g_train_reason = reason;
        swlog("train parallel: %s", reason);
    }
}
void train_probe_summary()
{
    if (!g_train_started || g_train_summary_logged) return;
    g_train_summary_logged=true;
    swlog("train dynamic summary: %u/%u replans; original cumulative tick/time budgets retained",g_train_replan_count,0u);
    swlog("train recovery summary: %u pauses, %u resumes, %llu cumulative experimental ticks",
        g_train_pause_count,g_train_resume_count,g_train_probe_done);
    swlog("train parallel probe summary: %llu/%u ticks dispatched, %llu timed, mean %.3f ms, max %.3f ms; %s; %llu cross-chunk connector ticks deferred",
        g_train_probe_done,0u,g_train_probe_timed,
        g_train_probe_timed?g_train_probe_ms_sum/g_train_probe_timed:0.0,g_train_probe_ms_max,g_train_reason.c_str(),
        static_cast<unsigned long long>(g_train_deferred_ticks));
}

// Read-only diagnostic of the two already-collected snapshots. The original exact
// component/partner comparison remains the gate, even if owner pairs agree.
std::vector<TrainOwnerEdge> train_owner_signature(const std::vector<train_parallel::Edge>& edges)
{
    std::vector<TrainOwnerEdge> result;
    result.reserve(edges.size());
    for (const auto& e:edges) result.push_back({e.from,e.to,static_cast<uint32_t>(e.kind)});
    std::sort(result.begin(),result.end());
    return result;
}

// Input signatures are sorted by train_owner_signature. Compare distinct
// directed owner edges, retaining connector kind; counts may fluctuate.
bool train_same_distinct_owners(std::vector<TrainOwnerEdge> a, std::vector<TrainOwnerEdge> b)
{
    a.erase(std::unique(a.begin(),a.end()),a.end());
    b.erase(std::unique(b.begin(),b.end()),b.end());
    return a==b;
}

template<class T> std::vector<T> train_snapshot_difference(const std::vector<T>& a,const std::vector<T>& b)
{
    std::vector<T> result;
    std::set_difference(a.begin(),a.end(),b.begin(),b.end(),std::back_inserter(result));
    return result;
}

void train_topology_delta(const std::vector<std::array<uintptr_t,5>>& next,
                          const std::vector<train_parallel::Edge>& owner_edges)
{
    const auto owners=train_owner_signature(owner_edges);
    auto old_distinct=g_train_owner_topology, new_distinct=owners;
    old_distinct.erase(std::unique(old_distinct.begin(),old_distinct.end()),old_distinct.end());
    new_distinct.erase(std::unique(new_distinct.begin(),new_distinct.end()),new_distinct.end());
    const auto removed=train_snapshot_difference(g_train_topology,next);
    const auto added=train_snapshot_difference(next,g_train_topology);
    const auto owner_removed=train_snapshot_difference(g_train_owner_topology,owners);
    const auto owner_added=train_snapshot_difference(owners,g_train_owner_topology);
    swlog("train topology delta: raw links %zu -> %zu, removed %zu, added %zu; owner multiset %s, distinct owner edges %s; owner snapshot available=%d",
        g_train_topology.size(),next.size(),removed.size(),added.size(),
        g_train_owner_topology==owners?"unchanged":"changed",
        old_distinct==new_distinct?"unchanged":"changed",1);
    for (size_t i=0;i<removed.size() && i<24;++i) {
        const auto& e=removed[i];
        swlog("train topology removed: from=%u strict_to=%u kind=%u comp=0x%llx partner=0x%llx",
            static_cast<unsigned>(e[0]),static_cast<unsigned>(e[1]),static_cast<unsigned>(e[2]),
            static_cast<unsigned long long>(e[3]),static_cast<unsigned long long>(e[4]));
    }
    for (size_t i=0;i<added.size() && i<24;++i) {
        const auto& e=added[i];
        swlog("train topology added: from=%u strict_to=%u kind=%u comp=0x%llx partner=0x%llx",
            static_cast<unsigned>(e[0]),static_cast<unsigned>(e[1]),static_cast<unsigned>(e[2]),
            static_cast<unsigned long long>(e[3]),static_cast<unsigned long long>(e[4]));
    }
    for (size_t i=0;i<owner_removed.size() && i<24;++i) {
        const auto& e=owner_removed[i];
        swlog("train topology owner removed: from=%u to=%u kind=%u",e[0],e[1],e[2]);
    }
    for (size_t i=0;i<owner_added.size() && i<24;++i) {
        const auto& e=owner_added[i];
        swlog("train topology owner added: from=%u to=%u kind=%u",e[0],e[1],e[2]);
    }
}

void train_stop(const char* reason)
{
    if (g_train_stopped) return; // preserve the first stop reason
    g_train_stopped = true;
    train_status(reason);
    // A pre-dispatch stop will never enter the probe accounting block.
    // Post-dispatch stops are summarized there, after counting the last tick.
    if (!g_train_active) train_probe_summary();
}
// This batch runs the game's grouping; the plan stays, and is dropped only when the condition holds for 5 s of
// consecutive batches (a single odd batch, an addon pausing parallel logic, a vehicle being built somewhere, must not
// cost a fresh plan). Without a plan this is train_missing.
uint64_t g_train_list_changed = 0, g_train_anomalies = 0;
ULONGLONG g_train_cooldown_until = 0; // no new plan before this after an anomaly
void train_stop(const char* reason);
ULONGLONG g_train_skip_since = 0;
uint64_t g_train_skip_batch = 0;
void train_missing(const char* reason);
void train_skip(const char* reason)
{
    if (g_train_adaptive_targets.empty() && !g_train_epoch_armed) {train_missing(reason); return;}
    const ULONGLONG now = GetTickCount64();
    if (g_train_skip_batch + 1 != g_train_batch || !g_train_skip_since) g_train_skip_since = now;
    g_train_skip_batch = g_train_batch;
    if (now - g_train_skip_since >= 5000) {g_train_skip_since = 0; train_missing(reason); return;}
    train_status(reason);
}

// Something a split batch should never produce (an event the re-sort couldn't place, an append outside the lock): the
// plan is dropped and no new one is made for 60 s; the third time in a session the scheduler stops.
void train_anomaly(const char* what)
{
    ++g_train_anomalies;
    if (g_train_anomalies >= 3) {
        const std::string msg = std::string("stopped: ") + what + " (third time this session); original grouping";
        train_stop(msg.c_str());
        return;
    }
    g_train_cooldown_until = GetTickCount64() + 60000;
    swlog("train safety guard: %s in a split batch (%llu this session); plan dropped, no new plan for 60 s", what,
          static_cast<unsigned long long>(g_train_anomalies));
    train_missing("plan dropped: split batch anomaly");
}

// Drops the current plan and every snapshot taken for it: the game's own grouping runs until a fresh plan (new samples,
// new stability wait) is armed. Nothing split has run in the current batch when this is called before dispatch.
void train_reset_plan()
{
    g_train_adaptive_targets.clear();g_train_adaptive_selected_identity.clear();
    g_train_retry_watch.clear();g_train_retry_last_poll=0;
    g_train_adaptive_selected_at=0;g_train_epoch_armed=false;
    g_train_topology.clear();g_train_owner_topology.clear();g_train_multi_identity.clear();
    g_train_global_key.clear();g_train_keys_bad_since=0;g_train_pool_use.clear();
    g_train_stable=0;g_train_paused=false;g_train_pause_started=0;g_train_last_log=0;
    train_adaptive_reset_samples();
    g_train_auto_sampled=false;g_train_auto_native.clear();g_train_auto_last=GetTickCount64();
    g_train_debounce_until=g_train_auto_last+g_train_debounce_ms;
}
// The session isn't suitable right now (not parallel, too few vehicles, ...) or the plan no longer fits
// the world: run native and plan again later. Only failures seen while a split ran stop the scheduler (train_stop).
void train_missing(const char* reason)
{
    if (!g_train_adaptive_targets.empty() || g_train_epoch_armed) {
        swlog("train recovery: plan dropped (%s); native grouping until a fresh plan is armed", reason);
        train_reset_plan();
    } else {
        train_adaptive_reset_samples();
        g_train_stable = 0;
        g_train_topology.clear();
        g_train_owner_topology.clear();
    }
    train_status(reason);
}

// Called only between batches, after conservative groups have been constructed.
// Plan both exact native groups before publishing ANY replacement unit.
// Failure of either plan keeps both groups native. The existing vl_run join,
// event reorder, queue/VM/list guards, tick budget and zone 0x33 fallback are
// shared unchanged. A reciprocal owner graph is NOT native thread safety.
bool train_adaptive_eligible(const std::vector<uint32_t>& ids,bool allow_single=false, std::string* reason=nullptr);
std::string train_auto_csv(const std::vector<uint32_t>& ids);

// Rejection diagnostics run only on a transition, not in the per-tick hot path.
bool train_replan_rejected(const char* reason) {
    swlog("train safety guard: replan rejected: %s",reason);
    return false;
}
// Runs before any experimental replacements, while g_units is still native.
// The old plan is abandoned as a whole; no chunks are carried across the boundary.
// Ineligible groups may stay native during a verified global membership change.
// No eligibility check is removed from experimental dispatch.
bool train_global_capture() {
    if (g_veh.size()>8192 || g_units.size()>1024) return train_replan_rejected("global membership limits exceeded");
    g_train_global_scratch.clear();g_train_global_scratch.reserve(g_veh.size());
    g_train_global_seen.assign(g_veh.size(),0);
    size_t covered=0;
    for (const auto& u:g_units) {
        if (u.skip || u.vehicles.empty()) return train_replan_rejected("global native unit skipped or empty");
        uint32_t least=UINT32_MAX;
        for (int v:u.vehicles) {
            if (v<0 || size_t(v)>=g_veh.size() || g_train_global_seen[v]) return train_replan_rejected("global native unit index invalid or repeated");
            g_train_global_seen[v]=1;++covered;least=std::min(least,g_veh[v].id);
        }
        if (u.vehicles.size()>1) for(int v:u.vehicles)
            g_train_global_scratch.push_back({g_veh[v].id,least,static_cast<uint32_t>(u.vehicles.size())});
    }
    if(covered!=g_veh.size()) return train_replan_rejected("global native membership coverage incomplete");
    std::sort(g_train_global_scratch.begin(),g_train_global_scratch.end());
    return true;
}
bool train_dynamic_replan(bool global_change=false, bool snapshot_timeout=false, bool eligibility_retry=false) {
    if (g_train_stopped || g_train_active)
        return train_replan_rejected("replanning not allowed in current scheduler state");
    if (g_train_adaptive_targets.empty() || g_train_adaptive_selected_identity.empty())
        return train_replan_rejected("no previous selected identity or plan");
    if (g_veh.size()>8192 || g_units.size()>1024) return train_replan_rejected("native membership limits exceeded");
    const bool verified_global_change=global_change && g_train_global_key!=g_train_global_scratch;
    if (global_change && !verified_global_change) return train_replan_rejected("global change not verified");
    // Timeout is permitted only for the validated same-membership recovery path.
    // Recheck the native partition rather than trusting an old snapshot.
    if(snapshot_timeout && (global_change ||
        !g_train_epoch_armed || !g_train_paused || !g_train_pause_started ||
        GetTickCount64()-g_train_pause_started<kTrainRecoveryTimeoutMs ||
        !train_global_capture() || g_train_global_key!=g_train_global_scratch))
        return train_replan_rejected("snapshot timeout prerequisites rejected");
    // Retry is an additional reason to discard an otherwise valid old plan, not a
    // waiver of identity, coverage, eligibility, or cumulative budget checks.
    if(eligibility_retry && (global_change || snapshot_timeout || !g_train_epoch_armed || g_train_paused ||
        !train_global_capture() ||
        g_train_global_key!=g_train_global_scratch))
        return train_replan_rejected("eligibility retry prerequisites rejected");
    size_t unloaded=0;
    for (const auto& id:g_train_adaptive_selected_identity) {
        auto it=std::find_if(g_veh.begin(),g_veh.end(),[&](const auto& v){return v.id==id[0];});
        if(it==g_veh.end()) {
            if(!verified_global_change) return train_replan_rejected("selected vehicle missing without verified global change");
            ++unloaded;continue;
        }
        if(it->entry!=id[1] || it->veh!=id[2]) {
            swlog("train safety guard: selected vehicle %u identity changed",static_cast<unsigned>(id[0]));
            return train_replan_rejected("selected vehicle identity changed");
        }
    }
    std::vector<size_t> unit_of(g_veh.size(),g_units.size());
    std::vector<std::vector<uint32_t>> members;
    members.reserve(g_units.size());
    for(size_t i=0;i<g_units.size();++i) {
        const auto& u=g_units[i];std::vector<uint32_t> ids;
        if(u.vehicles.empty() || u.skip) return train_replan_rejected("native unit empty or skipped");
        for(int v:u.vehicles) {
            if(v<0 || size_t(v)>=g_veh.size() || unit_of[v]!=g_units.size()) return train_replan_rejected("native unit index invalid or repeated");
            unit_of[v]=i;ids.push_back(g_veh[v].id);
        }
        std::sort(ids.begin(),ids.end());members.push_back(std::move(ids));
    }
    if(std::find(unit_of.begin(),unit_of.end(),g_units.size())!=unit_of.end()) return train_replan_rejected("native membership coverage incomplete");
    bool changed=false;std::vector<bool> touched(g_units.size(),false);
    for(const auto& t:g_train_adaptive_targets) {
        auto old=t.ids;std::sort(old.begin(),old.end());
        for(uint32_t id:old) {
            auto it=std::find_if(g_veh.begin(),g_veh.end(),[&](const auto& v){return v.id==id;});
            if(it==g_veh.end()) {
                if(!verified_global_change) return train_replan_rejected("target vehicle missing without verified global change");
                changed=true;continue;
            }
            const size_t u=unit_of[size_t(it-g_veh.begin())];touched[u]=true;
            if(members[u]!=old) changed=true;
        }
    }
    if(global_change) {
        // Include newly connected groups and descendants of old connected groups,
        // even if none of them was selected for experimental execution.
        changed=true;
        for(size_t i=0;i<members.size();++i) {
            const auto& ids=members[i];
            for(uint32_t id:ids) {
                const auto old=std::lower_bound(g_train_global_key.begin(),g_train_global_key.end(),TrainMembership{id,0,0});
                const bool existed=old!=g_train_global_key.end() && (*old)[0]==id;
                if(ids.size()==1 ? existed : (!existed || *old!=TrainMembership{id,ids.front(),static_cast<uint32_t>(ids.size())})) {
                    touched[i]=true;break;
                }
            }
        }
    }
    if(!changed && !snapshot_timeout && !eligibility_retry) return train_replan_rejected("reorder-only mismatch, no membership change");
    if((snapshot_timeout || eligibility_retry) && changed) return train_replan_rejected("same-membership recovery found changed membership");
    size_t ineligible=0;
    for(size_t i=0;i<members.size();++i) if(touched[i]) {
        std::string reason;
        if(train_adaptive_eligible(members[i],true,&reason)) continue;
        ++ineligible;
        if(ineligible<=8 || !verified_global_change) swlog("train safety guard: group [%s] native only: %s",
            train_auto_csv(members[i]).c_str(),reason.c_str());
        if(!verified_global_change) return train_replan_rejected("affected group ineligible without verified global change");
    }
    // Every old chunk is discarded below. Ineligible groups are re-evaluated by
    // train_adaptive_select_sample and can never bypass train_prepare_multi.
    if(verified_global_change) swlog("train recovery: %zu selected vehicles unloaded, %zu affected groups native only (%zu further details suppressed); all groups native until fresh plan",
        unloaded,ineligible,ineligible>8?ineligible-8:0);
    if(snapshot_timeout) swlog("train recovery: snapshot timeout after %llu ms; abandoning old plan; fresh native samples and validation required",
        static_cast<unsigned long long>(GetTickCount64()-g_train_pause_started));
    ++g_train_replan_count;
    if(global_change) swlog("train global topology: connected membership changed (%zu -> %zu connected vehicles); verified native coverage, replanning eligible groups",g_train_global_key.size(),g_train_global_scratch.size());
    g_train_global_key.clear();
    swlog("train dynamic: %s; replan %u (limit %u, zero unlimited); %llu/%u cumulative ticks; native grouping now",
          eligibility_retry?"eligible group retry":(snapshot_timeout?"snapshot recovery timeout":"verified native membership change"),
          g_train_replan_count,0u,g_train_probe_done,0u);
    g_train_adaptive_targets.clear();g_train_adaptive_selected_identity.clear();
    g_train_retry_watch.clear();g_train_retry_last_poll=0;
    // Do not reset retry cooldown across ordinary replans.
    g_train_adaptive_selected_at=0;g_train_epoch_armed=false;
    g_train_topology.clear();g_train_owner_topology.clear();g_train_multi_identity.clear();
    g_train_stable=0;g_train_paused=false;g_train_pause_started=0;g_train_last_log=0;
    train_adaptive_reset_samples();
    // Ignore the capture from the transition tick, even though it ran native.
    g_train_auto_sampled=false;g_train_auto_native.clear();g_train_auto_last=GetTickCount64();
    g_train_debounce_until=g_train_auto_last+g_train_debounce_ms;
    train_status("paused: native regrouping; collecting fresh workload samples");
    return true;
}
// Called only after the original selected groups pass all pre-dispatch checks,
// while all units are still native. A rejected group remains native. Only an
// observed transition to eligibility requests a fresh global plan.
bool train_retry_poll(ULONGLONG now) {
    if(!g_train_epoch_armed || g_train_paused || g_train_stopped || g_train_active) return false;
    if(g_train_retry_last_poll && now-g_train_retry_last_poll<kTrainRetryPollMs) return false;
    const bool consecutive=g_train_retry_last_poll && now-g_train_retry_last_poll<=kTrainRetryMaxGapMs;
    g_train_retry_last_poll=now;
    std::vector<TrainRetryGroup> next;
    std::vector<uint32_t> ready;
    size_t newly_blocked=0;
    // Native coverage, bounds and unique IDs were checked by train_prepare_multi.
    for(const auto& u:g_units) {
        if(u.skip || u.vehicles.size()<2 || u.vehicles.size()>256) continue;
        std::vector<uint32_t> ids;
        std::vector<AdaptiveIdentity> identity;
        for(int v:u.vehicles) {
            const auto& veh=g_veh[v];ids.push_back(veh.id);
            identity.push_back({static_cast<uintptr_t>(veh.id),veh.entry,veh.veh});
        }
        if(std::any_of(g_train_adaptive_targets.begin(),g_train_adaptive_targets.end(),
            [&](const auto& t){return t.ids==ids;})) continue;
        auto old=std::find_if(g_train_retry_watch.begin(),g_train_retry_watch.end(),
            [&](const auto& r){return r.identity==identity;});
        std::string reason;
        std::vector<size_t> runs;
        if(!train_adaptive_eligible(ids,false,&reason) || !train_group_blocks(u.vehicles,runs,&reason)) {
            if(old==g_train_retry_watch.end() && ++newly_blocked<=8)
                swlog("train recovery: retry watching native group [%s]: %s",train_auto_csv(ids).c_str(),reason.c_str());
            next.push_back({std::move(identity),0});
        } else if(old!=g_train_retry_watch.end()) {
            const unsigned polls=consecutive?std::min(2u,old->eligible_polls+1):1u;
            next.push_back({std::move(identity),polls});
            if(polls==2 && ready.empty()) ready=std::move(ids);
        }
    }
    if(newly_blocked>8) swlog("train recovery: retry watching %zu additional native groups (details suppressed)",newly_blocked-8);
    g_train_retry_watch.swap(next);
    if(ready.empty() || (g_train_retry_last_replan && now-g_train_retry_last_replan<kTrainRetryCooldownMs)) return false;
    swlog("train recovery: retry group [%s] eligible on two consecutive checks; requesting fresh native samples",train_auto_csv(ready).c_str());
    if(train_dynamic_replan(false,false,true)) {
        g_train_retry_last_replan=now;
        return true;
    }
    train_missing("plan dropped: eligibility retry replan rejected");
    return true;
}
void train_prepare_multi(Mode mode)
{
    if (g_train_stopped) return;
    if (!g_lua_on || g_lua_kill.load()) {
        train_skip("inactive: multi-probe requires verified unlocked Lua and no Lua conflict"); return;
    }
    const bool epoch_started=g_train_epoch_armed;
    if (!g_train_adaptive_targets.empty() && !epoch_started && GetTickCount64()-g_train_adaptive_selected_at>=60000) {
        train_missing("plan dropped: automatic selection did not arm within 60 seconds; selecting again");return;
    }
    const auto& targets=g_train_adaptive_targets;
    size_t chunks_total=targets.size();
    for(const auto& t:targets) {
        if(t.cuts.empty() || t.cuts.size()>=t.ids.size()) {
            train_stop("stopped: automatic plan has invalid cut count");return;
        }
        chunks_total+=t.cuts.size();
    }
    if (g_threads+1 < static_cast<int>(chunks_total)) {
        train_skip("inactive: multi-probe has fewer logic workers than target chunks"); return;
    }
    // Antenna vehicles: with the verified radio phase they run apart as usual; otherwise ([multithreading] radio_vehicles=0) the
    // native grouping already joins them all, and train_shared_keys keeps them in one chunk.
    if (mode != kParallel || g_lod_logic || g_isolate_s || g_aero_observer.load(std::memory_order_acquire) ||
        (!g_group_radios && !g_radio_native_phase) || !g_vt_conn || !g_vt_dock || !g_vt_rope) {
        train_skip("inactive: requires normal parallel mode, antenna grouping or the verified radio phase, LOD/isolate off, and no aero observer");
        return;
    }
    std::vector<uint32_t> all_ids;
    for (const auto& v : g_veh) all_ids.push_back(v.id);
    if (!train_parallel::unique_nonzero(all_ids)) { train_skip("inactive: invalid vehicle IDs"); return; }

    if (g_train_adaptive_targets.empty()) return;

    // The native partition must read cleanly. Groups changing elsewhere in the world (vehicles streaming in, another
    // train coupling) don't touch the plan: each target's own group is matched exactly below, and a change there
    // drops the plan.
    {
        if(!train_global_capture()) {train_missing("plan dropped: global native membership snapshot not usable");return;}
        if(g_train_global_key!=g_train_global_scratch) g_train_global_key=g_train_global_scratch;
    }

    struct Prepared { size_t selected; std::vector<Unit> chunks; };
    std::vector<Prepared> prepared;
    bool keys_blocked=false; // a chunk boundary would separate a shared pool / network / peered connector this batch
    std::vector<std::array<uintptr_t,5>> topology;
    std::vector<std::array<uintptr_t,3>> identity;
    std::vector<train_parallel::Edge> shadow_edges;
    struct ResolvedLink { train_parallel::Edge owner, strict; uintptr_t comp,partner; };
    std::vector<ResolvedLink> resolved;
    resolved.reserve(g_links.size());
    for (const auto& l:g_links) {
        if (!l.partner) continue;
        auto it=std::lower_bound(g_links.begin(),g_links.end(),l.partner,[](const Link& a,uintptr_t c){return a.comp<c;});
        const bool found=it!=g_links.end() && it->comp==l.partner;
        if (l.kind==1 && !found) continue; // a dock on something that isn't a ticking vehicle (a platform)
        const uint32_t a=g_veh[l.vehicle].id, b=found?g_veh[it->vehicle].id:0;
        const uint32_t strict_b=(l.kind==0 && (!b || it->kind!=0 || it->partner!=l.comp))?0:b;
        resolved.push_back({{a,b,found && it->kind!=l.kind?-1:l.kind},{a,strict_b,l.kind},l.comp,l.partner});
    }
    for (size_t gi=0;gi<targets.size();++gi) {
        const auto& ids=targets[gi].ids;
        size_t selected=g_units.size();
        for (size_t i=0;i<g_units.size();++i) {
            const auto& members=g_units[i].vehicles;
            if (members.size()!=ids.size()) continue;
            bool exact=true;
            for (size_t j=0;j<ids.size();++j) if (g_veh[members[j]].id!=ids[j]) {exact=false;break;}
            if (exact) {selected=i;break;}
        }
        auto reject=[&](const char* reason, bool drop=false) {
            const std::string msg="multi-probe group "+std::to_string(gi+1)+" ["+train_auto_csv(ids)+"]: "+reason;
            if (drop) train_missing(msg.c_str());
            else train_skip(msg.c_str()); // the links don't allow this split right now: native, plan kept for 5 s
        };
        if (selected==g_units.size() || std::any_of(prepared.begin(),prepared.end(),[&](const auto& p){return p.selected==selected;})) {
            if (selected==g_units.size() && train_dynamic_replan()) return;
            reject("exact distinct native group/order not present",true); return;
        }
        const auto& members=g_units[selected].vehicles;
        auto sorted_ids=ids;
        std::sort(sorted_ids.begin(),sorted_ids.end());
        auto target=[&](uint32_t id){return std::binary_search(sorted_ids.begin(),sorted_ids.end(),id);};
        std::vector<train_parallel::Edge> strict, owners;
        for (const auto& l:resolved) {
            if (!target(l.owner.from) && !target(l.owner.to)) continue;
            owners.push_back(l.owner);strict.push_back(l.strict);
            topology.push_back({l.strict.from,l.strict.to,static_cast<uintptr_t>(l.strict.kind),l.comp,l.partner});
        }
        auto owner_plan=train_parallel::plan(ids,ids,targets[gi].cuts,owners);
        if (owner_plan.chunks.empty()) {reject(owner_plan.reason);return;}
        const bool reciprocal=std::all_of(owners.begin(),owners.end(),[&](const auto& e){
            return std::any_of(owners.begin(),owners.end(),[&](const auto& r){
                return e.kind>=0 && r.kind==e.kind && e.from==r.to && e.to==r.from;
            });
        });
        if (!reciprocal) {reject("owner reciprocity rejected");return;}
        auto plan=train_parallel::plan(ids,ids,targets[gi].cuts,strict);
        // every connector across a cut must point straight back at its partner (train_boundary::compute)
        if (plan.chunks.empty()) {reject(plan.reason);return;}
        shadow_edges.insert(shadow_edges.end(),owners.begin(),owners.end());
        for (int v:members) identity.push_back({static_cast<uintptr_t>(g_veh[v].id),g_veh[v].entry,g_veh[v].veh});
        Prepared group{selected,{}};
        size_t cursor=0;
        for (const auto& c:plan.chunks) {
            Unit u{};
            for (auto id:c) {
                if (cursor>=members.size() || g_veh[members[cursor]].id!=id) {
                    reject("chunk coverage/order mismatch");return;
                }
                const int v=members[cursor++];
                u.vehicles.push_back(v);u.cost+=g_veh[v].cost;
            }
            if (u.vehicles.empty()) {reject("empty chunk");return;}
            group.chunks.push_back(std::move(u));
        }
        if (cursor!=members.size()) {reject("incomplete chunk coverage");return;}
        {
            // read fresh this batch: no chunk boundary may separate vehicles sharing an electric pool, a network or a
            // peered connector (the planner's runs already avoid it; links made since then are caught here)
            std::vector<std::vector<uintptr_t>> keys;
            std::vector<int> chunk_of;
            chunk_of.reserve(members.size());
            for (size_t c=0;c<group.chunks.size();++c) chunk_of.insert(chunk_of.end(),group.chunks[c].vehicles.size(),static_cast<int>(c));
            if (!train_shared_keys_raw(members,keys) || !train_boundary::keys_within_chunks(keys,chunk_of)) keys_blocked=true;
        }
        prepared.push_back(std::move(group));
    }
    std::sort(topology.begin(),topology.end());
    const auto now=GetTickCount64();
    const unsigned stable_ms=g_train_started?g_train_recovery_ms:10000;
    // Recovery is deliberately narrower than automatic regrouping. Preserve
    // the original armed snapshot, and run ONLY native units while it differs.
    // A valid owner plan and reciprocal owner pairs are still mandatory.
    if (identity!=g_train_adaptive_selected_identity) {
        train_missing("plan dropped: automatic target identity changed since selection");return;
    }
    if (epoch_started && identity!=g_train_multi_identity) {
        train_missing("plan dropped: multi-probe vehicle identity changed"); return;
    }
    if (epoch_started) {
        // Armed: every batch re-checks the current links before publishing (exact group, owner and strict plans, the
        // rail check, the boundary computation, the shared keys), so a link made or broken inside the train (a door dock
        // on a curve, an extra jumper) needs no pause; the snapshot follows it. A check that fails runs that batch native.
        const auto owners=train_owner_signature(shadow_edges);
        if (topology!=g_train_topology || owners!=g_train_owner_topology) {
            static ULONGLONG last_delta=0;
            if (now-last_delta>=5000) {last_delta=now; train_topology_delta(topology,shadow_edges);}
            g_train_topology=std::move(topology); g_train_owner_topology=owners;
        }
        g_train_paused=false;
    } else if (!g_train_stable || topology!=g_train_topology || identity!=g_train_multi_identity) {
        g_train_owner_topology=train_owner_signature(shadow_edges);
        g_train_topology=std::move(topology); g_train_multi_identity=identity; g_train_stable=now;
    }

    if (!epoch_started && now-g_train_stable<stable_ms) {
        train_status("armed: waiting for stable topology of selected groups"); return;
    }
    // A coupling made since the plan usually shows up as a topology change above (pause, then a fresh plan). If the
    // shared networks still disagree with the plan on an unchanged topology, run native; stop after 5 s of it.
    if (keys_blocked) {
        if (g_train_keys_bad_batch+1!=g_train_batch) g_train_keys_bad_since=0; // not the previous batch: a new episode
        g_train_keys_bad_batch=g_train_batch;
        if (!g_train_keys_bad_since) {
            g_train_keys_bad_since=now;
            swlog("train safety guard: an electric pool, network or peered connector would be split across chunks; native grouping");
        } else if (now-g_train_keys_bad_since>=5000) {
            train_missing("plan dropped: shared electric pool, network or peered connector across chunks for 5 s");return;
        }
        train_status("paused: shared network across a planned cut");
        return;
    }
    g_train_keys_bad_since=0;
    if (g_lua_kill.load()) {train_missing("plan dropped: Lua conflict before multi-dispatch");return;}
    if (epoch_started && train_retry_poll(now)) return;
    // Allocate all scratch space before changing native units. No worker is
    // running here; neither group's units are modified on a rejected plan.
    size_t extra=0;
    for (const auto& group:prepared) extra+=group.chunks.size()-1;
    // Every connector whose partner lands in another chunk ticks after the join, on this thread (train_run_deferred):
    // two connected vehicles never tick at the same time. Anything else crossing a chunk refuses the split.
    {
        std::vector<int> owner(g_veh.size(),-1);
        for (size_t i=0;i<g_units.size();++i) for (int v:g_units[i].vehicles) owner[size_t(v)]=static_cast<int>(i);
        int next_unit=static_cast<int>(g_units.size());
        for (const auto& group:prepared) for (size_t c=0;c<group.chunks.size();++c) {
            const int unit=c==0?static_cast<int>(group.selected):next_unit++;
            for (int v:group.chunks[c].vehicles) owner[size_t(v)]=unit;
        }
        std::vector<train_boundary::Link> links;
        links.reserve(g_links.size());
        for (const auto& l:g_links) links.push_back({l.comp,l.partner,l.vehicle,l.kind});
        // a connector whose partner isn't a ticking connector (a rail root, grouped by the body it sits in) has no pair
        // to defer: a group holding one is never split (eligibility refuses it too: an unresolved owner edge)
        {
            std::vector<bool> in_split(g_veh.size(),false);
            for (const auto& group:prepared) for (const auto& c:group.chunks) for (int v:c.vehicles) in_split[size_t(v)]=true;
            for (const auto& l:g_links) {
                if (l.kind!=0 || !l.partner || l.vehicle<0 || size_t(l.vehicle)>=in_split.size() || !in_split[size_t(l.vehicle)]) continue;
                auto it=std::lower_bound(g_links.begin(),g_links.end(),l.partner,[](const Link& a,uintptr_t c){return a.comp<c;});
                if (it==g_links.end() || it->comp!=l.partner) {
                    g_train_boundary.clear();
                    train_skip("inactive: split refused: a connector in the group points at a part that isn't a connector");return;
                }
            }
        }
        const auto result=train_boundary::compute(links,owner,g_train_boundary);
        if (result!=train_boundary::Result::ok || g_train_boundary.empty()) {
            g_train_boundary.clear();
            const std::string msg=std::string("inactive: split refused: ")+(result==train_boundary::Result::ok?"no connector across chunks":train_boundary::name(result));
            train_skip(msg.c_str());return;
        }
        // electric pools shared across chunks: one copy per chunk for this batch (merged back in train_merge_pools). The
        // last step before publishing: no return after this but through the dispatch and the merge
        {
            std::vector<int> chunk(g_veh.size(),-1);
            std::vector<uint32_t> chunk_id(size_t(next_unit),0);
            for (const auto& group:prepared) for (size_t c=0;c<group.chunks.size();++c) {
                const auto& vs=group.chunks[c].vehicles;
                if (vs.empty()) continue;
                const int unit=owner[size_t(vs.front())];
                chunk_id[size_t(unit)]=g_veh[size_t(vs.front())].id;
                for (int v:vs) chunk[size_t(v)]=unit;
            }
            if (!train_split_pools_raw(chunk,chunk_id)) {
                g_train_boundary.clear();
                train_skip("inactive: split refused: electric networks not readable as expected");return;
            }
        }
    }
    // zone 0x33 runs the native grouping as usual (train_restore_native_units puts it back after this batch)
    g_train_native_units=g_units;
    g_train_native_order=g_order;
    for (auto& u:g_train_native_units) u.deferred.clear();
    g_train_native_saved=true;
    g_units.reserve(g_units.size()+extra);
    std::vector<int> order(g_units.size()+extra);
    for (const auto& group:prepared) for (const auto& chunk:group.chunks)
        g_train_chunks.push_back(chunk.vehicles);
    for (auto& group:prepared) {
        g_units[group.selected]=std::move(group.chunks.front());
        for (size_t i=1;i<group.chunks.size();++i) g_units.push_back(std::move(group.chunks[i]));
    }
    for (size_t i=0;i<order.size();++i) order[i]=static_cast<int>(i);
    std::sort(order.begin(),order.end(),[](int a,int b){return g_units[a].cost>g_units[b].cost;});
    g_order.swap(order);
    if (!epoch_started) {
        if (!g_train_started) g_train_started=now; // never reset the session clock
        {
            g_train_epoch_armed=true;
            swlog("train dynamic: epoch %u armed; %llu/%u cumulative ticks; session deadline unchanged",g_train_replan_count+1,g_train_probe_done,0u);
        }
        swlog("train adaptive execute: armed %zu groups, %zu chunks, %d logic workers; %zu connectors across chunks deferred",targets.size(),chunks_total,g_threads+1,g_train_boundary.size());
    }
    g_train_active=true;
    g_train_defer=true;
    for (auto& u:g_units) u.deferred.clear();
    train_status("split active: connectors across chunks run after the join; the second vehicle pass runs the native groups");
}

void train_log_sample()
{
    if ((!g_train_active && g_train_stopped) || g_train_chunks.empty() || g_vehicle_cycles.size()!=g_veh.size()) return;
    auto now=GetTickCount64();
    if (now-g_train_last_log<5000) return;
    g_train_last_log=now;
    const double cyc_ms=train_cyc_ms();
    if (!(cyc_ms>0)) return;
    double total=0, longest=0;
    for (size_t i=0;i<g_train_chunks.size();++i) {
        double ms=0; std::string s;
        for (int v:g_train_chunks[i]) {ms+=g_vehicle_cycles[v]/cyc_ms; s+=(s.empty()?"":",")+std::to_string(g_veh[v].id);}
        total+=ms; longest=std::max(longest,ms);
        swlog("train parallel %s chunk %zu: %.3f thread-ms ids [%s]",g_train_active?"active":"shadow",i+1,ms,s.c_str());
    }
    swlog("train parallel %s: target sum %.3f ms, largest chunk %.3f ms (ideal target-only bound, not a TPS prediction)",
        g_train_active?"active":"shadow",total,longest);
}

// Sample actual unit ownership after all workers have joined. These are per-tick
// work totals, not OS CPU utilisation or permanent worker-to-chunk assignments.
void train_log_workers()
{
    const auto now=GetTickCount64();
    (void)now;
    const double cyc_ms=train_cyc_ms();
    if(!(cyc_ms>0) || !std::isfinite(cyc_ms)) return;
    struct WorkerSample {DWORD id; bool update; size_t units=0,vehicles=0; uint64_t cycles=0; std::string chunks;};
    std::vector<WorkerSample> workers;
    workers.reserve(g_workers.size()+1);
    workers.push_back({GetCurrentThreadId(),true});
    for(HANDLE h:g_workers) {const DWORD id=GetThreadId(h);if(id) workers.push_back({id,false});}
    // Fail closed for the telemetry sample only; do not infer missing assignments.
    if(workers.size()!=g_workers.size()+1) return;
    for(const auto& u:g_units) {
        auto it=std::find_if(workers.begin(),workers.end(),[&](const auto& w){return w.id==u.sampled_worker;});
        if(it==workers.end()) return;
        ++it->units;it->vehicles+=u.vehicles.size();it->cycles+=u.cycles;
        for(size_t i=0;i<g_train_chunks.size();++i) if(u.vehicles==g_train_chunks[i]) {
            it->chunks+=(it->chunks.empty()?"":",")+std::to_string(i+1);break;
        }
    }
    swlog("train worker sample: %zu workers, %zu units, %s",workers.size(),g_units.size(),g_train_active?"experimental":"native");
    for(const auto& w:workers) swlog("train worker: id=%lu role=%s units=%zu vehicles=%zu work=%.3f thread-ms chunks=[%s]",
        static_cast<unsigned long>(w.id),w.update?"update":"background",w.units,w.vehicles,w.cycles/cyc_ms,w.chunks.c_str());
    swlog("train worker sample end");
}

// Capture native groups BEFORE any experimental split, on sampled batches only.
// Indices are consumed in the same batch after all workers join, never across ticks.
void train_auto_capture(Mode mode)
{
    g_train_auto_native.clear();
    g_train_auto_sampled=false;
    if (!g_train_enabled || g_train_stopped || !g_train_adaptive_targets.empty() ||
        mode!=kParallel || g_lod_logic || g_isolate_s ||
        g_aero_observer.load(std::memory_order_acquire) || g_threads<1) return;
    const auto now=GetTickCount64();
    if (now<g_train_debounce_until) return;
    if (g_train_auto_last && now-g_train_auto_last>3ull*g_train_sample_ms) train_adaptive_reset_samples();
    if (now-g_train_auto_last<g_train_sample_ms) return;
    g_train_auto_last=now;
    g_train_auto_sampled=true;
    for (const auto& u:g_units) if (!u.skip) g_train_auto_native.push_back(u.vehicles);
}
std::string train_auto_csv(const std::vector<uint32_t>& ids)
{
    std::string out;
    for (auto id:ids) out+=(out.empty()?"":",")+std::to_string(id);
    return out;
}
bool train_adaptive_eligible(const std::vector<uint32_t>& ids,bool allow_single, std::string* reason) {
    auto fail=[&](const char* message) {if(reason) *reason=message;return false;};
    if (ids.empty() || (!allow_single && ids.size()<2) || ids.size()>256) return fail("group size outside eligibility limits");
    auto sorted_ids=ids;
    std::sort(sorted_ids.begin(),sorted_ids.end());
    auto target=[&](uint32_t id){return std::binary_search(sorted_ids.begin(),sorted_ids.end(),id);};
    std::vector<train_parallel::Edge> owners;
    for (const auto& l:g_links) {
        if (!l.partner) continue;
        auto it=std::lower_bound(g_links.begin(),g_links.end(),l.partner,[](const Link& a,uintptr_t c){return a.comp<c;});
        const auto a=g_veh[l.vehicle].id;
        const bool found=it!=g_links.end() && it->comp==l.partner;
        if (l.kind==1 && !found) continue; // a dock on something that isn't a ticking vehicle (a platform)
        const uint32_t b=found?g_veh[it->vehicle].id:0;
        if (!target(a) && !target(b)) continue;
        // a connector whose partner doesn't point straight back can't be deferred cleanly (train_boundary::compute)
        if (l.kind==0 && found && (it->kind!=0 || it->partner!=l.comp)) {
            if(reason) *reason="connector partner does not point back: from="+std::to_string(a)+" to="+std::to_string(b);
            return false;
        }
        owners.push_back({a,b,found && it->kind!=l.kind?-1:l.kind});
    }
    if (ids.size()==1) return (allow_single && owners.empty()) || fail("singleton has linked owner");
    // docks and ropes inside the group are fine (their two vehicles stay in one chunk, train_shared_keys); a link to a
    // vehicle outside it, one whose partner isn't known, or a kind mismatch is not
    for(const auto& e:owners) if(e.kind<0 || !target(e.from) || !target(e.to)) {
        if(reason) *reason="external or unresolved link: from="+std::to_string(e.from)+
            " to="+std::to_string(e.to)+" kind="+std::to_string(e.kind);
        return false;
    }
    const auto plan=train_parallel::plan(ids,ids,{ids.front()},owners);
    if(plan.chunks.empty()) return fail(plan.reason);
    for(const auto& e:owners) if(!std::any_of(owners.begin(),owners.end(),[&](const auto& r){
        return r.kind==e.kind && e.from==r.to && e.to==r.from;
    })) {
        if(reason) *reason="owner reciprocity rejected: from="+std::to_string(e.from)+" to="+std::to_string(e.to);
        return false;
    }
    return true;
}
void train_adaptive_select_sample(double cyc_ms) {
    if (g_train_stopped || !g_train_adaptive_targets.empty()) return;
    if (GetTickCount64() < g_train_cooldown_until) {train_adaptive_reset_samples();return;}
    if (!g_lua_on || g_lua_kill.load() || (!g_group_radios && !g_radio_native_phase) || !g_vt_conn || !g_vt_dock || !g_vt_rope ||
        g_lod_logic || g_isolate_s || g_aero_observer.load() || g_threads<1 || g_train_auto_native.size()>1024 || g_veh.size()>8192) {
        train_adaptive_reset_samples();return;
    }
    std::vector<AdaptiveSampleGroup> sample;
    std::vector<bool> seen(g_veh.size(),false);
    std::vector<uint32_t> all_ids;
    for (const auto& unit:g_train_auto_native) {
        if (unit.empty()) {train_adaptive_reset_samples();return;}
        AdaptiveSampleGroup g;
        for (int v:unit) {
            if (v<0 || size_t(v)>=g_veh.size() || seen[v] || !g_vehicle_cycles[v]) {train_adaptive_reset_samples();return;}
            seen[v]=true;const auto& veh=g_veh[v];const double ms=g_vehicle_cycles[v]/cyc_ms;
            if (!std::isfinite(ms) || ms<=0) {train_adaptive_reset_samples();return;}
            all_ids.push_back(veh.id);g.ids.push_back(veh.id);
            g.identity.push_back({static_cast<uintptr_t>(veh.id),veh.entry,veh.veh});
            g.weights.ms.push_back(ms);g.weights.cost.push_back(veh.cost);
        }
        g.weights.eligible=train_adaptive_eligible(g.ids);
        // the planner cuts only between runs that share no electric pool, network or peered connector
        if (g.weights.eligible && !train_group_blocks(unit,g.block_ends,nullptr)) g.weights.eligible=false;
        if (!g.weights.eligible || g.block_ends.empty()) g.block_ends={g.ids.size()};
        {
            train_adaptive_shadow::Group runs; runs.eligible=g.weights.eligible;
            size_t start=0;
            for (size_t end:g.block_ends) {
                double ms=0,cost=0;
                for (size_t j=start;j<end;++j) {ms+=g.weights.ms[j];cost+=g.weights.cost[j];}
                runs.ms.push_back(ms);runs.cost.push_back(cost);start=end;
            }
            g.weights=std::move(runs);
        }
        sample.push_back(std::move(g));
    }
    if (!train_parallel::unique_nonzero(all_ids) || std::find(seen.begin(),seen.end(),false)!=seen.end()) {train_adaptive_reset_samples();return;}
    std::sort(sample.begin(),sample.end(),[](const auto& a,const auto& b){return a.ids<b.ids;});
    // Candidates (groups the planner could cut) first. Only they must stay the same across the samples: a vehicle
    // spawning, despawning or changing anywhere else doesn't restart sampling (those groups count with this batch's time).
    const size_t nc=size_t(std::stable_partition(sample.begin(),sample.end(),[](const auto& g){
        return g.weights.eligible && g.ids.size()>=2;
    })-sample.begin());
    bool same=nc==g_train_adaptive_samples_key.size();
    if (same) for(size_t i=0;i<nc;++i) {
        const auto& a=sample[i];const auto& b=g_train_adaptive_samples_key[i];
        if(a.ids!=b.ids || a.identity!=b.identity || a.block_ends!=b.block_ends || a.weights.cost!=b.weights.cost || a.weights.eligible!=b.weights.eligible) {same=false;break;}
    }
    if(!same) {
        const bool changed=!g_train_adaptive_samples_key.empty();
        train_adaptive_reset_samples();g_train_adaptive_samples_key.assign(sample.begin(),sample.begin()+nc);
        if(changed && g_train_started) {
            g_train_debounce_until=GetTickCount64()+g_train_debounce_ms;
            swlog("train dynamic: sampling membership changed; debounce restarted");return;
        }
    }
    std::vector<std::vector<double>> weights;
    for(size_t i=0;i<nc;++i) weights.push_back(sample[i].weights.ms);
    g_train_adaptive_samples.push_back(std::move(weights));
    swlog("train adaptive execute: %zu/%u consecutive native samples (%zu groups)",g_train_adaptive_samples.size(),g_train_required_samples,sample.size());
    if(g_train_adaptive_samples.size()<g_train_required_samples) return;
    std::vector<train_adaptive_shadow::Group> groups;
    for(size_t i=0;i<sample.size();++i) {
        auto g=sample[i].weights;
        if (i>=nc) {groups.push_back(std::move(g));continue;} // not a candidate: this batch's time
        for(size_t j=0;j<g.ms.size();++j) {
            std::array<double,5> w{};for(size_t k=0;k<g_train_required_samples;++k) w[k]=g_train_adaptive_samples[k][i][j];
            std::sort(w.begin(),w.begin()+g_train_required_samples);g.ms[j]=w[g_train_required_samples/2];
        }
        groups.push_back(std::move(g));
    }
    // Every 30 s: the heaviest multi-vehicle group, and whether it could be cut (and where not, why).
    {
        static ULONGLONG last=0;
        const ULONGLONG t=GetTickCount64();
        size_t best=sample.size(); double best_ms=0;
        for (size_t i=0;i<groups.size();++i) if (sample[i].ids.size()>=2) {
            double ms=0; for (double m:groups[i].ms) ms+=m;
            if (ms>best_ms) {best_ms=ms;best=i;}
        }
        if (best<sample.size() && t-last>=30000) {
            last=t;
            const auto& g=sample[best];
            std::vector<int> unit;
            for (const auto& u:g_train_auto_native) {
                bool match=u.size()==g.ids.size();
                for (size_t j=0;match && j<u.size();++j) match=g_veh[size_t(u[j])].id==g.ids[j];
                if (match) {unit=u;break;}
            }
            std::string reason;
            std::vector<size_t> runs;
            bool cuttable=train_adaptive_eligible(g.ids,false,&reason) && !unit.empty() && train_group_blocks(unit,runs,&reason);
            if (!cuttable && reason.empty()) reason="not found in this batch's groups";
            swlog("train candidates: heaviest group %.3f ms, %zu vehicles [%s]; %s%s; target %.3f ms (splits only above it, groups from 2 ms)",
                  best_ms,g.ids.size(),train_auto_csv(g.ids).c_str(),cuttable?"can be cut into up to ":"can't be cut: ",
                  cuttable?(std::to_string(runs.size())+" parts").c_str():reason.c_str(),g_train_adaptive_budget_us/1000.0);
        }
    }
    LARGE_INTEGER pf{},ps{},pe{};
    const bool timed=QueryPerformanceFrequency(&pf) && pf.QuadPart>0 && QueryPerformanceCounter(&ps);
    const auto p=train_adaptive_shadow::plan(groups,size_t(g_threads+1),g_train_adaptive_budget_us/1000.0,0.10,0.05,true);
    if(timed && QueryPerformanceCounter(&pe)) swlog("train adaptive planner: %.3f ms; %zu extra search evaluations",1000.0*double(pe.QuadPart-ps.QuadPart)/pf.QuadPart,p.search_evals);
    train_adaptive_reset_samples();
    if(!p.valid || !p.extra) {
        // A fresh sample set is required after this bounded idle retry delay.
        g_train_debounce_until=GetTickCount64()+2000;
        swlog("train adaptive execute: no beneficial valid plan; native scheduling retained");return;
    }
    std::vector<AdaptiveTarget> targets;
    std::vector<AdaptiveIdentity> identity;
    size_t chunks=0;
    for(size_t i=0;i<p.ends.size();++i) if(p.ends[i].size()>1) {
        const auto& g=sample[i];
        if(!g.weights.eligible) return;
        AdaptiveTarget t{g.ids,{}};
        // plan ends count runs; a cut goes after the last vehicle of the run
        for(size_t j=0;j+1<p.ends[i].size();++j) t.cuts.push_back(g.ids[g.block_ends[p.ends[i][j]-1]-1]);
        chunks+=p.ends[i].size();targets.push_back(std::move(t));
        identity.insert(identity.end(),g.identity.begin(),g.identity.end());
    }
    if(targets.empty() || chunks>size_t(g_threads+1)) {swlog("train adaptive execute: plan exceeds worker cap; native scheduling retained");return;}
    {
        g_train_global_key.clear();g_train_global_key.reserve(g_veh.size());
        for(const auto& g:sample) if(g.ids.size()>1) {
            const uint32_t least=*std::min_element(g.ids.begin(),g.ids.end());
            for(uint32_t id:g.ids) g_train_global_key.push_back({id,least,static_cast<uint32_t>(g.ids.size())});
        }
        std::sort(g_train_global_key.begin(),g_train_global_key.end());
    }
    // Seed from the accepted native sampling epoch, so a rejected group that
    // becomes eligible during arming is still observed by the retry poll.
    g_train_retry_watch.clear();g_train_retry_last_poll=0;
    {
        for(const auto& g:sample) if(!g.weights.eligible && g.ids.size()>=2 && g.ids.size()<=256)
            g_train_retry_watch.push_back({g.identity,0});
        if(!g_train_retry_watch.empty()) swlog("train recovery: retry watching %zu ineligible native groups from planner samples",g_train_retry_watch.size());
    }
    g_train_adaptive_targets=std::move(targets);g_train_adaptive_selected_identity=std::move(identity);
    g_train_adaptive_selected_at=GetTickCount64();
    swlog("train adaptive execute: selected %s %zu groups / %zu chunks; modeled %.3f -> %.3f ms; %u-sample medians; guards still required","for new epoch",g_train_adaptive_targets.size(),chunks,p.original,p.predicted,g_train_required_samples);
    for(const auto& t:g_train_adaptive_targets) swlog("train adaptive target: vehicle_ids=%s cuts_after=%s",train_auto_csv(t.ids).c_str(),train_auto_csv(t.cuts).c_str());
}
void train_auto_finish(bool valid_batch)
{
    // a native batch with an anomaly is no sample to plan from; it says nothing about a split
    if (!g_train_active && !valid_batch) {train_adaptive_reset_samples();return;}
    if (!g_train_auto_sampled || g_train_active) return;
    if (!valid_batch || g_vehicle_cycles.size()!=g_veh.size()) {
        train_adaptive_reset_samples();return;
    }
    const double cyc_ms=train_cyc_ms();
    if (!(cyc_ms>0) || !std::isfinite(cyc_ms)) {train_adaptive_reset_samples();return;}
    train_adaptive_select_sample(cyc_ms);
}

void train_config(const std::wstring& ini)
{
    const auto config=train_config_options::read(ini.c_str());
    if(!config.valid) {
        swlog("train configuration: invalid settings; disabled. Remove old [train_parallel] sections from defaults and overrides. Use [trains] enabled=0 or 1; optional logic_delay_budget=1..20 ms");
        return;
    }
    if(!config.enabled) return;
    g_train_enabled=true;
    g_profile_groups=true;
    QueryPerformanceFrequency(&g_train_qpf);QueryPerformanceCounter(&g_train_qpc0);g_train_tsc0=__rdtsc();
    g_train_adaptive_budget_us=config.budget_us;
    swlog("train configuration: [trains] enabled; experimental; single player, multiplayer (host and clients) and dedicated servers");
    swlog("train recovery: automatic eligibility retries enabled; 2000 ms checks, two consecutive eligible observations, 15000 ms replan cooldown; global fallback retained");
    swlog("train global topology: monitoring all connected native memberships every batch; singleton churn ignored; global fallback retained");
    swlog("train dynamic: replanning; limit %u (zero unlimited), %u samples at %u ms, initial 10000 ms / recovery %u ms stable topology, debounce %u ms; cumulative budgets unchanged",0u,g_train_required_samples,g_train_sample_ms,g_train_recovery_ms,g_train_debounce_ms);
    if(config.legacy_chunks) swlog("train configuration: legacy auto_chunks ignored; remove it from overrides");
    swlog("train adaptive execute: no fixed per-group chunk cap; actual logic worker cap and logic budget retained");
    swlog("train adaptive execute: continuous replanning; %u native samples, %.3f ms logic budget; connectors across chunks tick after the join",g_train_required_samples,g_train_adaptive_budget_us/1000.0);

}

extern "C" int __fastcall vl_run(uintptr_t rbp, uintptr_t r13, uintptr_t rdi, uintptr_t r14)
{
    struct AdaptiveSlowScope {
        LARGE_INTEGER start{},freq{};bool valid=false;
        AdaptiveSlowScope() {if(g_train_enabled) valid=QueryPerformanceFrequency(&freq) && freq.QuadPart>0 && QueryPerformanceCounter(&start);}
        ~AdaptiveSlowScope() {LARGE_INTEGER end{};if(valid && QueryPerformanceCounter(&end)) {
            const double ms=1000.0*double(end.QuadPart-start.QuadPart)/freq.QuadPart;
            if(ms>=25.0) {
                static ULONGLONG last=0; static unsigned quiet=0;
                const ULONGLONG now=GetTickCount64();
                if(now-last<5000) ++quiet;
                else {
                    swlog("train slow vehicle pass: %.3f ms total vl_run; active=%d cumulative=%llu (%u more slow passes not logged)",ms,int(g_train_active),g_train_probe_done,quiet);
                    last=now;quiet=0;
                }
            }
        }}
    } slow_scope;
    g_units_ready = false;
    g_probe_tick = false;
    g_rel_any_frozen = g_rel_active = g_rel_freezing = false;
    g_rel_hull_skip.clear(); // refilled by rel_decide when this loop's units run; a fallback tick skips nothing
    g_wb_hull.clear();       // the same for the elastic client's list (this tick's hull pass has run already)
    // the far logic feed's per-tick lists: refilled by p1_client_tick (inside rel_decide); a tick that doesn't run it
    // (the serial path, a fallback) must not use last tick's (a vehicle address can be reused). Last tick's held
    // radars become this tick's to release.
    g_p1c_skip.clear();
    g_fw_far.clear();
    g_lean.clear();
    g_wf_list.clear();
    g_mc_skip.clear();
    {   // settled wheels' states: dropped now and then (vehicles come and go; a dropped state only costs a real tick)
        size_t total = 0;
        for (auto& m : g_wsk) total += m.size();
        if (total > 8192) // ~2 KB a state
            for (int i = 0; i < kWsShards; i++) {
                std::lock_guard<std::mutex> lk(g_wsk_mu[i]);
                g_wsk[i].clear();
            }
        total = 0;
        for (auto& m : g_ws) total += m.size();
        if (total > 8192)
            for (int i = 0; i < kWsShards; i++) {
                std::lock_guard<std::mutex> lk(g_ws_mu[i]);
                g_ws[i].clear();
            }
    }
    g_rf_fix.clear();
    g_rf_prev.swap(g_rf_ok);
    g_rf_ok.clear();
    g_rel_frozen_veh.clear();
    if (rel_bodies_published()) rel_clear_bodies();
    g_rel_copies.store(0, std::memory_order_relaxed);
    g_train_active = false;
    g_train_defer = false;
    g_train_boundary.clear();
    g_train_chunks.clear();
    g_train_native_saved = false; // every batch restores before it returns; never carry one over
    ++g_train_batch;
    if (!g_train_net_redirects.empty()) train_unsplit_pools_raw(); // merged after every split batch; never carry one over
    if (g_lua_on && (g_lua_kill.load() || !lua_post_check())) {
        // between ticks: no unit runs, so no onTick is inside an unlocked frame; later entries take the locked path
        g_lua_on = false;
        if (g_lua_kill.load()) swlog("vehicle logic: Lua unlocked: off (a VM conflict that couldn't be serialized, see above)");
    }
    hull_rays_join(HullJoin::loop); // the hull water rays cast on the pool (hull_rays.cpp) are read in this loop's zone 0x33
    if (g_lod_logic == 3) {
        uint64_t now = __rdtsc();
        if (g_ab_prev >= 0 && g_ab_last) g_ab[g_ab_prev].period += now - g_ab_last;
        g_ab_last = now;
        g_ab_prev = -1;
        g_ab_now = -1;
        g_ab_skipped = 0;
        g_last_work = 0;
    }
    Mode mode = g_mode;
    if (mode == kParallel) {
        if (!g_parallel_from) g_parallel_from = GetTickCount64() + ULONGLONG(std::max(0, g_grouped_first_s)) * 1000; // first world tick
        if (GetTickCount64() < g_parallel_from) mode = kGrouped;
    }
    if (g_isolate_s > 0 && g_mode == kParallel) {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        const uint64_t secs = ((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000000ull;
        const int stage = static_cast<int>((secs / uint64_t(g_isolate_s)) % kIsoStages);
        if (stage != g_iso_stage) {
            g_iso_stage = stage;
            swlog("vehicle logic ISOLATE: now stage %s", kIso[stage].name);
        }
        mode = kIso[stage].mode;
        g_snap_on = g_snap_cfg && kIso[stage].sensor_copies;
        g_iso_lock_rays = kIso[stage].lock_rays;
    }
    if (addon_parallel_suspended(0)) mode = kOff; // an addon script asked for the game's own path (addon_api.cpp)
    const uint32_t fallback = mode==kOff?1:!read_frame_raw(rbp,r13,rdi,r14)?2:!collect_raw(r13)?3:0;
    if (fallback) {
        if (g_train_enabled) train_skip("inactive: native loop fallback");
        trace_batch(r13,0,fallback,0,0);
        g_st.original++;
        maybe_log(mode);
        return 0;
    }
    if (static_cast<int>(g_veh.size()) < g_min_vehicles) {
        if (g_train_enabled) train_skip("inactive: below minimum vehicles");
        if (!g_aero_observer.load(std::memory_order_acquire)) {
            trace_batch(r13,0,4,uint32_t(g_veh.size()),0);
            g_st.original++;
            maybe_log(mode);
            return 0;
        }
        // Keep a batch boundary for a single player aircraft, without waking workers.
        mode = kSerial;
    }
    uint64_t t0 = __rdtsc();
    uint32_t list_count = rd<uint32_t>(r13 + 0x330), list_head = rd<uint32_t>(r13 + 0x32c);
    g_bp_pass_no++;
    if (g_bp_mode == 2) {
        uint32_t ht = 0;
        const uint64_t period = g_rel_mode == rel::Mode::ab && g_rel_opt.ab_period ? g_rel_opt.ab_period : 1800;
        g_bp_half_on = host_tick(ht) ? rel::ab_freezes(ht, period) : ((GetTickCount64() / 30000) & 1) != 0;
    }
    if (mode == kSerial) {
        if (g_train_enabled) train_skip("inactive: serial mode");
        trace_batch(r13,1,0,uint32_t(g_veh.size()),uint32_t(g_veh.size()));
        tl_trace_unit=UINT32_MAX;
        for (const Veh& v : g_veh) run_vehicle(v.entry, v.veh);
        g_st.vehicles += g_veh.size();
    } else {
        uint64_t tg = __rdtsc();
        if (!build_units_raw()) {
            if (g_train_enabled) train_skip("inactive: native grouping failed");
            trace_batch(r13,0,5,uint32_t(g_veh.size()),0);
            g_st.original++;
            return 0;
        }
        train_auto_capture(mode);
        if (g_train_enabled) train_prepare_multi(mode);
        const bool by_time = g_longest_turn.on() && mode == kParallel && !g_train_active; // (a split train has its own order)
        if (by_time) order_by_time();
        g_st.group_cycles += __rdtsc() - tg;
        if (g_profile_groups) g_vehicle_cycles.assign(g_veh.size(), 0);
        trace_batch(r13,uint32_t(mode),0,uint32_t(g_veh.size()),uint32_t(g_units.size()));
        lod_decide_raw();
        if (lab_census() && (g_server || host_flag() != 0)) census_feed_raw();
        g_p1c_skip.clear();
        g_wf_list.clear();
        p1_host_gather_raw();
        wf_host_gather_raw();
        if (g_rel_on) rel_decide_raw();
        g_probe_tick = g_rel_active && (g_rel_opt.class_probe || lab_census()) && class_probe::sampled(++g_probe_loops);
        if (g_probe_tick) probe_acc()->ticks++;
        if (g_probe_tick && !g_cen_tier.empty()) g_cen_sampled++;
        if (host_still_wanted()) host_still_decide();
        lod_publish_physics();
        g_posted.clear();
        snapshot_sensor_lists();
        mc_plan(by_time && g_isolate_s <= 0 && !g_probe_tick && !g_logic_trace && !g_p1_on && !g_ceil_on);
        const bool probe=g_train_active;
        const bool watch_vm=probe || (g_train_started && !g_train_stopped);
        const uint64_t vm_waits_before=watch_vm?g_lua_conflicts.load():0;
        const uint64_t vm_conflicts_before=watch_vm?g_lua_other_conflicts.load():0;
        LARGE_INTEGER probe_start{}, probe_end{}, probe_frequency{};
        const bool probe_clock=probe && QueryPerformanceFrequency(&probe_frequency) &&
            probe_frequency.QuadPart>0 && QueryPerformanceCounter(&probe_start);
        const auto worker_now=GetTickCount64();
        g_train_capture_workers=g_train_enabled && mode==kParallel &&
            (!g_train_worker_last || worker_now-g_train_worker_last>=2000);
        if(g_train_capture_workers) {
            g_train_worker_last=worker_now;
            for(auto& u:g_units) u.sampled_worker=0;
        }
        tl_par = true;
        if (mode == kGrouped) {
            for (int u : g_order) run_unit(g_units[u]);
        } else {
            g_mxcsr = _mm_getcsr();
            g_next.store(0);
            g_done.store(0);
            {
                std::lock_guard<std::mutex> lock(g_mu);
                g_gen++;
            }
            g_cv.notify_all();
            run_units();
            wait_for_workers("vehicle logic", [] { return g_done.load(std::memory_order_acquire) == g_threads; });
        }
        if (g_train_defer) {
            // every worker is idle: electric pools back to one, then the cross-chunk connectors one at a time
            if (!train_merge_pools_raw()) {
                train_unsplit_pools_raw();
                train_stop("stopped: electric pools could not be merged back");
            }
            train_run_deferred();
        }
        mc_after();
        mc_sums();
        tl_par = false;
        const bool probe_clock_ok=probe_clock && QueryPerformanceCounter(&probe_end);
        if(g_train_capture_workers) {
            g_train_capture_workers=false;
            train_log_workers();
        }
        check_sensor_lists();
        g_nsnaps = 0;
        uint64_t unprotected_before = 0;
        for (int i = 0; i < kNumQueues; i++) unprotected_before += g_st.unprotected[i];
        for (int i = 0; i < kNumQueues; i++) {
            Queue& q = g_queues[i];
            uint32_t now = q_count(q);
            if (now > q.before && now - q.before > q.tracked) g_st.unprotected[i] += now - q.before - q.tracked;
        }
        uint64_t unprotected_after = 0;
        for (int i = 0; i < kNumQueues; i++) unprotected_after += g_st.unprotected[i];
        const bool batch_unprotected = unprotected_after != unprotected_before; // appends outside the lock, this batch
        bool reordered = reorder_raw();
        if (reordered) g_st.reorder_ok++;
        else g_st.reorder_skipped++;
        if (g_train_active) {
            if (!reordered || batch_unprotected)
                train_anomaly(!reordered ? "physics events couldn't be put back in order" : "queue appends outside the lock");
            if (g_lua_kill.load()) train_stop("stopped: Lua conflict; original grouping next tick");
            // objects appended during the batch (spawns; normal parallel mode counts them too): the next batch re-checks
            if (rd<uint32_t>(r13+0x330)!=list_count || rd<uint32_t>(r13+0x32c)!=list_head) ++g_train_list_changed;
        }
        if (probe) {
            ++g_train_probe_done;
            // a conflict (unlocked Lua switches off) stops; a wait was serialised but means two chunks wanted one VM
            if (g_lua_other_conflicts.load()!=vm_conflicts_before)
                train_stop("stopped: Lua VM conflict during a split batch; original grouping next tick");
            else if (g_lua_conflicts.load()!=vm_waits_before) {
                // serialised by the VM token, as between any two units in parallel mode: noted, not a reason to stop
                static ULONGLONG last=0;
                if (GetTickCount64()-last>=5000) {last=GetTickCount64();swlog("train parallel: a Lua VM was waited for during a split batch (serialised)");}
            }
            // Keep all checks and timing samples, but reduce logging during long probes.
            const bool report_probe_tick=g_train_probe_done<=10 ||
                g_train_probe_done%120==0 || g_train_stopped;
            if (probe_clock_ok) {
                const double ms=1000.0*double(probe_end.QuadPart-probe_start.QuadPart)/double(probe_frequency.QuadPart);
                g_train_probe_ms_sum+=ms;
                g_train_probe_ms_max=std::max(g_train_probe_ms_max,ms);
                ++g_train_probe_timed;
                if (report_probe_tick) swlog("train parallel probe tick %llu/%u: all-unit dispatch and join %.3f ms; checks %s",
                    g_train_probe_done,0u,ms,g_train_stopped?"STOPPED":"no tracked failure");
            } else {
                if (report_probe_tick) swlog("train parallel probe tick %llu/%u: timer unavailable; checks %s",
                    g_train_probe_done,0u,g_train_stopped?"STOPPED":"no tracked failure");
            }
            if (report_probe_tick) {g_train_last_log=0; train_log_sample();}
            if (g_train_stopped) train_probe_summary();
        }
        if (g_train_enabled) {
            bool valid_auto=reordered && !g_lua_kill.load() &&
                rd<uint32_t>(r13+0x330)==list_count && rd<uint32_t>(r13+0x32c)==list_head;
            if (batch_unprotected) valid_auto=false;
            if (watch_vm && g_lua_other_conflicts.load()!=vm_conflicts_before) valid_auto=false;
            train_auto_finish(valid_auto);
        }
        if (g_train_enabled) train_log_sample();
        lod_after_raw(reordered);
        uint64_t work = 0;
        size_t largest = 0;
        for (const Unit& u : g_units) work += u.cycles, largest = std::max(largest, u.vehicles.size());
        g_st.unit_cycles += work;
        g_last_work = work;
        if (by_time && !g_mcj_compared) note_unit_times();
        count_rings();
        count_far_work();
        g_st.vehicles += g_veh.size();
        g_st.units += g_units.size();
        g_st.largest += largest;
        for (int k = 0; k < 3; k++) g_st.unions[k] += g_link_unions[k];
        g_st.rope_unresolved += g_rope_unresolved;
        g_st.link_by_body += g_link_by_body;
        g_st.radio_vehicles += g_radio_vehicles;
        g_st.damaged += g_damaged;
        g_st.damaged_mc += g_damaged_mc;
        g_units_ready = true; // a split is undone before this returns (train_restore_native_units): zone 0x33 gets native units
        g_units_list_count = rd<uint32_t>(r13 + 0x330), g_units_list_head = rd<uint32_t>(r13 + 0x32c);
    }
    if (rd<uint32_t>(r13 + 0x330) != list_count || rd<uint32_t>(r13 + 0x32c) != list_head) g_st.list_changed++;
    uint64_t loop = __rdtsc() - t0;
    g_st.cycles += loop;
    g_st.ticks++;
    if (g_bp_mode) {
        const int h = g_bp_mode == 1 || g_bp_half_on;
        g_bp.loop_cyc[h] += loop, g_bp.loops[h]++;
    }
    if (g_rel_on && mode >= kGrouped) rel_after32(loop);
    if (g_lod_logic == 3 && g_ab_now >= 0) {
        AbState& a = g_ab[g_ab_now];
        a.ticks++;
        a.loop += loop;
        a.work += g_last_work;
        a.skipped += g_ab_skipped;
        g_ab_prev = g_ab_now;
    }
    maybe_log(mode);
    train_restore_native_units();
    return 1;
}

// --- zone 0x33 runner ---------------------------------------------------------------------------------------
Mode g_z33_mode = kOff;
bool g_z33_frame_bad_logged = false;
struct Z33Stats {
    uint64_t ticks = 0, original = 0, cycles = 0, entries = 0, unprotected = 0, reorder_skipped = 0, dropped = 0;
};
Z33Stats g_z33;
ULONGLONG g_z33_last_log = 0, g_z33_last_classes = 0;
double g_cyc_per_ms = 0;

bool z33_read_frame(uintptr_t rbp, uintptr_t r13)
{
    Z33Frame& z = g_z;
    const vehicle_loop::Zone33& l = g_z33l; // the slots the game's loop reads (the server's are laid out differently)
    z.list = r13;
    z.p2 = rd<U64>(rbp + l.frame(-0x10)), z.p3 = rd<U64>(rbp + l.frame(-0x30)), z.p4 = rd<U64>(rbp + l.frame(0x00));
    z.p5 = rd<U64>(rbp + l.frame(-0x68)), z.p7 = rd<U64>(rbp + l.frame(-0x28)), z.p8 = rd<U64>(rbp + l.frame(0x48));
    z.p9 = rd<U64>(rbp + l.frame(0x18)), z.p10 = rd<U64>(rbp + l.frame(-0x20)), z.p12 = rd<U64>(rbp + l.frame(-0x48));
    z.p13 = rd<U64>(rbp + l.frame(-0x38)), z.p19 = rd<U64>(rbp + l.frame(0x40)), z.p20 = rd<U64>(rbp + l.frame(0x10));
    z.q18 = rd<U64>(rbp + l.frame(-0x18));
    // the same frame slots loop 0x32 read (read_frame): they must not have changed
    const Frame& f = g_f;
    bool ok = z.list == f.list && z.p2 == f.p4 && z.p3 == f.p5 && z.p5 == f.p6 && z.p7 == f.p7 && z.p9 == f.p9 && z.p10 == f.p11 &&
              z.p12 == f.p12 && z.p13 == f.p3 && z.p20 == f.p15 && z.q18 == f.p8;
    if (!ok && !g_z33_frame_bad_logged) {
        g_z33_frame_bad_logged = true;
        swlog("zone 0x33: the frame doesn't match loop 0x32's reads; running the original loop");
    }
    return ok;
}

bool z33_read_frame_raw(uintptr_t rbp, uintptr_t r13)
{
    __try {
        return z33_read_frame(rbp, r13);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void z33_merge(Ring32* dst)
{
    for (size_t v = 0; v < g_veh.size(); v++) {
        const Ring32& s = g_acc[v];
        const uint32_t left = z33::append(*dst, s, [](Ring32* r, uint32_t capacity) { g_grow32(r, capacity); });
        g_z33.entries += s.count - left;
        if (left && !g_z33.dropped++)
            swlog("zone 0x33: %u fire record(s) of vehicle #%zu not appended (ring %u / %u, the game's resize left no room)",
                  left, v, dst->count, dst->cap);
    }
}

void z33_log()
{
    ULONGLONG now = GetTickCount64();
    if (!g_z33_last_log) g_z33_last_log = now;
    if (now - g_z33_last_log < 5000) return;
    g_z33_last_log = now;
    if (g_z33_mode == kSerial && !g_z33.ticks) { // the lightweight client froze nothing: the game's loop ran, nothing to say
        g_z33 = Z33Stats{};
        return;
    }
    double t = g_z33.ticks ? double(g_z33.ticks) : 1.0;
    if (g_z33_ab) swlog("zone 0x33 ab 5s: A/B, phase %s (lab only)", g_z33_ab_on ? "ON" : "off");
    swlog("zone 0x33 5s: %s, %llu ticks taken over, %llu original; loop %.3f ms per tick, %.1f queue entries per tick, %llu unprotected "
          "appends, %llu reorders skipped",
          mode_name(g_z33_mode), static_cast<unsigned long long>(g_z33.ticks), static_cast<unsigned long long>(g_z33.original),
          g_z33.cycles / g_cyc_per_ms / t, g_z33.entries / t, static_cast<unsigned long long>(g_z33.unprotected),
          static_cast<unsigned long long>(g_z33.reorder_skipped));
    g_z33 = Z33Stats{};
    if (now - g_z33_last_classes >= 60000) {
        g_z33_last_classes = now;
        std::string s;
        for (int i = 0; i < kZ33Vts; i++) {
            uintptr_t vt = g_z33_vt[i].load(std::memory_order_relaxed);
            if (!vt) break;
            s += ' ';
            s += event_class(vt);
        }
        swlog("zone 0x33: classes in the vehicles' +0x50 lists:%s", s.empty() ? " none yet" : s.c_str());
    }
}

extern "C" int __fastcall vl_run33(uintptr_t rbp, uintptr_t r13)
{
    if (g_z33_ab) g_z33_ab_on = (GetTickCount64() / 45000) % 2 == 1;
    // far_body_parts: fed vehicles this tick (the far logic feed's list, filled by this tick's loop 0x32) are taken over too
    g_fb_tick = g_z33_mode != kOff && far_body_tick(!g_p1c_skip.empty() && !p1_hosting());
    if (g_z33_mode == kOff || (g_z33_mode == kSerial && !g_rel_any_frozen && !g_probe_tick && !g_fb_tick) || !g_units_ready ||
        rd<uint32_t>(r13 + 0x330) != g_units_list_count || rd<uint32_t>(r13 + 0x32c) != g_units_list_head || !g_z33_ab_on ||
        !z33_read_frame_raw(rbp, r13)) {
        g_z33.original++;
        z33_log();
        if (g_fb_tick) far_body_tick_done();
        return 0;
    }
    uint64_t t0 = __rdtsc();
    auto* acc = reinterpret_cast<Ring32*>(rbp - 0x60); // what the original loop's start zeroes (decode: the same slots)
    *reinterpret_cast<uint64_t*>(rbp - 0x60) = 0;
    *reinterpret_cast<uint64_t*>(rbp + g_z33l.frame(-0x58)) = 0;
    *reinterpret_cast<uint32_t*>(rbp + g_z33l.frame(-0x50)) = 0;
    if (g_acc.size() < g_veh.size()) g_acc.resize(g_veh.size(), Ring32{});
    for (size_t v = 0; v < g_veh.size(); v++) g_acc[v].head = g_acc[v].count = 0;
    for (int i = 0; i < kNumQueues; i++) {
        g_queues[i].tracked = 0;
        g_queues[i].before = q_count(g_queues[i]);
    }
    g_posted.clear();
    snapshot_sensor_lists();
    g_z33_defer_vcalls = g_z33_mode == kParallel;
    g_job = 0x33;
    const bool serial = g_z33_mode == kSerial;
    tl_par = !serial;
    if (serial) {
        // the game's loop in its order, minus frozen units: every other vehicle exactly as the game runs it
        for (size_t v = 0; v < g_veh.size(); v++) {
            uintptr_t veh = 0;
            if (!eligible(g_veh[v].entry, &veh) || veh != g_veh[v].veh) continue; // as the game's loop: its filter, now
            if (rel_veh_frozen(int(v))) rel_frozen33(veh, g_rel_frozen_veh[v]);
            else run_vehicle33(g_veh[v].entry, veh, &g_acc[v]);
        }
    } else if (g_z33_mode == kGrouped) {
        for (int u : g_order) run_unit(g_units[u]);
    } else {
        g_mxcsr = _mm_getcsr();
        g_next.store(0);
        g_done.store(0);
        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_gen++;
        }
        g_cv.notify_all();
        run_units();
        wait_for_workers("vehicle zone 0x33", [] { return g_done.load(std::memory_order_acquire) == g_threads; });
    }
    tl_par = false;
    g_job = 0;
    check_sensor_lists();
    g_nsnaps = 0;
    for (int i = 0; i < kNumQueues; i++) {
        Queue& q = g_queues[i];
        uint32_t now = q_count(q);
        if (!serial && now > q.before && now - q.before > q.tracked) g_z33.unprotected += now - q.before - q.tracked;
    }
    if (!serial && !reorder_raw()) g_z33.reorder_skipped++; // serial: already in the game's order
    if (g_z33_defer_vcalls) {
        // in vehicle order; a frozen vehicle's output slots don't push this tick
        for (size_t v = 0; v < g_veh.size(); v++)
            if (!rel_veh_frozen(int(v))) z33_vcalls(g_veh[v].veh);
    }
    z33_merge(acc);
    if (g_rel_on && !serial) rel_after33();
    g_z33.cycles += __rdtsc() - t0;
    g_z33.ticks++;
    z33_log();
    if (g_fb_tick) far_body_tick_done(); // its ON ticks' whole cost (the upkeep and this loop)
    return 1;
}


struct ServerLoop {
    uintptr_t patch = 0, body = 0, done = 0;
};
ServerLoop g_srv_loop;

const uint8_t* find_bytes(const uint8_t* from, const uint8_t* to, const uint8_t* what, size_t n, int* count)
{
    const uint8_t* hit = nullptr;
    *count = 0;
    for (const uint8_t* q = from; q + n <= to; q++)
        if (!memcmp(q, what, n)) {
            if (!hit) hit = q;
            ++*count;
        }
    return hit;
}

const char* find_server_loop(uintptr_t fn, uintptr_t body_update)
{
    DWORD64 image = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(fn, &image, nullptr);
    if (!rf || image + rf->BeginAddress != fn) return "the vehicle function isn't a function start";
    const uint8_t* b = reinterpret_cast<const uint8_t*>(fn);
    const uint8_t* e = reinterpret_cast<const uint8_t*>(image + rf->EndAddress);
    static const uint8_t head[] = {0x33, 0xC9, 0x89, 0x4D, 0x84, 0x85, 0xC0, 0x0F, 0x84};
    int n = 0;
    const uint8_t* at = find_bytes(b, e, head, sizeof head, &n);
    if (n != 1 || at + 13 > e) return "the loop's start isn't there once";
    int32_t rel = 0;
    memcpy(&rel, at + 9, 4);
    const uint8_t* done = at + 13 + rel;
    if (done <= at || done > e) return "the loop's end is outside the function";
    static const uint8_t first[] = {0x41, 0x8B, 0x85, 0x2C, 0x03, 0x00, 0x00};
    const uint8_t* loop = find_bytes(at + 13, std::min(at + 13 + 16 + sizeof first, done), first, sizeof first, &n);
    if (!loop || n != 1) return "the loop's first instruction isn't there";
    vehicle_loop::Layout lay;
    if (done - loop != static_cast<ptrdiff_t>(sizeof vehicle_loop::kLoop)) return "the loop isn't the audited loop's length";
    if (const char* why = vehicle_loop::decode(loop, done - loop, reinterpret_cast<uintptr_t>(loop), lay)) return why;
    if (lay.body_update != body_update) return "the loop calls another body update";
    g_lay = lay;
    g_srv_loop.patch = reinterpret_cast<uintptr_t>(at);
    g_srv_loop.body = g_srv_loop.patch + 5;
    g_srv_loop.done = reinterpret_cast<uintptr_t>(done);
    return nullptr;
}

using VehFn_t = uintptr_t(__fastcall*)(U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64);
VehFn_t g_srv_vehicle_fn = nullptr;

// Entry of the server's vehicle function: keeps this call's arguments for vl_run (update thread only).
uintptr_t __fastcall srv_vehicle_fn(U64 a1, U64 a2, U64 a3, U64 a4, U64 a5, U64 a6, U64 a7, U64 a8, U64 a9, U64 a10, U64 a11, U64 a12,
                                    U64 a13, U64 a14, U64 a15, U64 a16, U64 a17, U64 a18, U64 a19)
{
    const U64 a[19] = {a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17, a18, a19};
    memcpy(g_srv_args, a, sizeof a);
    g_srv_args_set = true;
    const uintptr_t r = g_srv_vehicle_fn(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17, a18, a19);
    g_srv_args_set = false;
    return r;
}


uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(gran - 1);
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return static_cast<uint8_t*>(p);
        }
    return nullptr;
}

// The link partners (connector / door dock from the link function, rope hook from its tick) and the connector's network
// slots (connector link / unlink), from the game's code (vehicle_loop_code.h); g_lay must be set (the tick slot). Before
// 1.15.28 the values checked by hand stand where a function can't be read; from 1.15.28 on, nullptr only when all three
// partners were read (the network slots switch split trains off when missing). SEH only: no unwinding objects here.
const char* read_links_raw(vehicle_loop::Links* out, bool* peers)
{
    __try {
        const auto* link = reinterpret_cast<const uint8_t*>(live(kLinkFn));
        if (!link) return "the link function isn't mapped";
        if (const char* why = vehicle_loop::decode_link(link, vehicle_loop::code_extent(link, 0x800), *out)) return why;
        if (!g_vt_rope) return "the rope hook class isn't mapped";
        const auto* rope = reinterpret_cast<const uint8_t*>(reinterpret_cast<const uintptr_t*>(g_vt_rope)[g_lay.tick_slot / 8]);
        if (const char* why = vehicle_loop::decode_rope(rope, vehicle_loop::code_extent(rope, 0x2000), *out)) return why;
        // the network slots: only the split-train scheduler needs them (on a dedicated server these may not be mapped)
        const auto* clink = reinterpret_cast<const uint8_t*>(game_live_if_mapped(kConnectorLink));
        const auto* unlink = reinterpret_cast<const uint8_t*>(game_live_if_mapped(kConnectorUnlink));
        *peers = clink && unlink &&
                 !vehicle_loop::decode_connector_networks(clink, vehicle_loop::code_extent(clink, 0x4000), unlink,
                                                          vehicle_loop::code_extent(unlink, 0x600), *out);
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "reading the game's code faulted";
    }
}

const char* read_links()
{
    vehicle_loop::Links k = g_part; // the values checked by hand, kept where the code doesn't give one
    bool peers = false;
    const char* why = read_links_raw(&k, &peers);
    if (game_build() < kGameBuild_1_15_28) {
        // what the code gives must be what was checked by hand; a difference is logged and the checked values used
        const vehicle_loop::Links& h = g_part;
        if (why || k.connector != h.connector || k.dock != h.dock || k.rope_a != h.rope_a || k.rope_b != h.rope_b ||
            (peers && (k.electric_slot != h.electric_slot || k.electric_peer != h.electric_peer || k.torque_slot != h.torque_slot ||
                       k.torque_peer != h.torque_peer)))
            swlog("vehicle logic: the link partners read from the code (%s) aren't this build's checked ones; using those",
                  why ? why : "different offsets");
        g_train_peers = true;
        return nullptr;
    }
    if (why) return why;
    g_part = k;
    g_train_peers = peers;
    return nullptr;
}

const radio_phase::Audited* verified_radio_phase_row()
{
    if (!g_vt_radio) return nullptr;
    __try {
        const uintptr_t base = game_base();
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
        const auto loop = game_ptr<const uint8_t*>(0x140549240);
        if (!loop || reinterpret_cast<uintptr_t>(loop) < base) return nullptr;
        for (int pass = 0; pass < 2; ++pass) // the build's own row first
        for (const radio_phase::Audited& row : radio_phase::audited) {
            if ((row.build == game_build()) != (pass == 0)) continue;
            // the loop's tail and its mixer call where this row has them (a dedicated server's are elsewhere)
            if (reinterpret_cast<uintptr_t>(loop) + row.tail_at + row.tail_bytes > end) continue;
            const uint8_t* call = loop + row.call_at;
            if (*call != 0xe8) continue;
            int32_t displacement = 0;
            memcpy(&displacement, call + 1, sizeof displacement);
            const uintptr_t mixer = reinterpret_cast<uintptr_t>(call + 5) + displacement;
            if (mixer < base || mixer > end) continue;
            const uintptr_t antenna = reinterpret_cast<const uintptr_t*>(g_vt_radio)[row.antenna_slot];
            if (row.mixer_bytes > end - mixer || antenna < base || antenna > end || radio_phase::antenna_size > end - antenna) continue;
            if (!radio_phase::matches(row, loop + row.tail_at, reinterpret_cast<const uint8_t*>(mixer),
                                      reinterpret_cast<const uint8_t*>(antenna))) continue;
            if (row.build == game_build()) return &row;
            // another build's row: everything its loop tail, mixer and antenna reach must be unchanged too
            const uint32_t changed = gate_closure::first_changed("radio_phase", row.build, reinterpret_cast<const uint8_t*>(base),
                                                                 nt->OptionalHeader.SizeOfImage);
            if (!changed) return &row;
            swlog("vehicle logic: radio phase: the code audited on %08x matches, but a function it reaches differs (+0x%x); not used",
                  row.build, changed);
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

bool verified_radio_phase()
{
    const radio_phase::Audited* row = verified_radio_phase_row();
    if (row && row->build != game_build())
        swlog("vehicle logic: radio phase: build %08x runs the code audited on %08x", game_build(), row->build);
    return row != nullptr;
}

bool install()
{
    // [vehicle_logic] lua_unlocked: the checked code is hashed before this mod patches or hooks anything (lua_tick below
    // rewrites part of the onTick caller, the sink wrappers hook it and the HTTP tail)
    // [multithreading] lua (the old hidden [vehicle_logic] lua_unlocked only when that key is missing)
    const bool lua_wanted =
        mt_area(L"lua", static_cast<int>(GetPrivateProfileIntW(L"vehicle_logic", L"lua_unlocked", 0, std::wstring(settings_ini()).c_str())));
    const bool lua_verified = lua_wanted && lua_gate::verify();
    lua_tick::install();
    std::wstring ini = settings_ini();
    g_profile_groups = GetPrivateProfileIntW(L"probes", L"enabled", 0, ini.c_str()) != 0;
    g_profile_waits = g_profile_groups;
    train_config(ini);
    if (g_profile_waits) swlog("vehicle logic: per-function lock-wait profiling on; waits attributed to the requesting function");
    wchar_t mode[32];
    GetPrivateProfileStringW(L"vehicle_logic", L"mode", L"parallel", mode, 32, ini.c_str());
    g_mode = !_wcsicmp(mode, L"serial") ? kSerial : !_wcsicmp(mode, L"grouped") ? kGrouped : !_wcsicmp(mode, L"parallel") ? kParallel : kOff;
    if (!mt_area(L"vehicle_logic")) g_mode = kOff; // [multithreading] vehicle_logic=0
    if (g_mode == kOff) {
        swlog("vehicle logic: off (multithreaded vehicle logic off, or [vehicle_logic] mode=off); the game's loop");
        return true;
    }
    g_min_vehicles = static_cast<int>(GetPrivateProfileIntW(L"vehicle_logic", L"min_vehicles", 8, ini.c_str()));
    g_reader_lock = GetPrivateProfileIntW(L"vehicle_logic", L"reader_lock", 0, ini.c_str()) != 0;
    g_snap_on = g_snap_cfg = GetPrivateProfileIntW(L"vehicle_logic", L"snapshot_sensors", 1, ini.c_str()) != 0;
    g_isolate_s = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"vehicle_logic", L"isolate_s", 0, ini.c_str())), 0, 3600);
    if (g_isolate_s && g_mode != kParallel) g_isolate_s = 0;
    if (g_isolate_s)
        swlog("vehicle logic ISOLATE: on, a new stage every %d s by this PC's clock, %d stages (%d s for all of them): the game's own"
              " loop, this mod's loop on one thread, groups on one thread, then several threads with raycasts / sensor scans"
              " locked or not. Note the time a vehicle misbehaves; the \"ISOLATE: now stage\" lines say what ran then",
              g_isolate_s, kIsoStages, g_isolate_s * kIsoStages);
    g_vt_mc = native_find_vtable("c_scene_vehicle_component_microprocessor");
    for (int i = 0; i < kFirstServerSink; i++)
        if (kSinks[i].addr == kSensorScan) g_sensor_sink = i;
        else if (kSinks[i].addr == kRadarScan) g_radar_sink = i;
    InitializeCriticalSectionAndSpinCount(&g_world_cs, kLockSpin);
    g_grouped_first_s = static_cast<int>(GetPrivateProfileIntW(L"vehicle_logic", L"grouped_first_s", 0, ini.c_str()));
    g_lod_logic = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"lod", L"logic", 0, ini.c_str())), 0, 3);
    g_lod_n = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"lod", L"logic_n", 3, ini.c_str())), 2, 8);
    double far_m = std::max(100, static_cast<int>(GetPrivateProfileIntW(L"lod", L"far_m", 1200, ini.c_str())));
    double near_m = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"lod", L"near_m", 1000, ini.c_str())), 50, int(far_m));
    g_lod_far2 = far_m * far_m;
    g_lod_near2 = near_m * near_m;
    if (g_lod_logic)
        swlog("vehicle logic: distant AI logic %s, every %d ticks for AI-crewed vehicles at sea level farther than %.0f m from every"
              " player (near again at %.0f m); their impulses are replayed on the other ticks",
              g_lod_logic == 2   ? "in compare mode (each unit alternates between decimated and full every 30 s)"
              : g_lod_logic == 3 ? "in A/B mode (on 30 s, off 30 s, running totals per state)"
                                 : "on",
              g_lod_n, far_m, near_m);
    int threads = static_cast<int>(GetPrivateProfileIntW(L"vehicle_logic", L"threads", 0, ini.c_str()));
    if (threads <= 0) threads = auto_threads(6);
    g_threads = std::max(0, threads - 1); // the update thread takes part
    if (g_mode == kParallel && g_threads == 0) g_mode = kGrouped;

    // every address the patches below write at or jump to, before the first write
    g_server = dedicated_server();
    uintptr_t loop_patch = 0, loop_body = 0, loop_done = 0, ray_load = 0;
    uint8_t ray_reg = 0xC6;
    if (g_server) {
        const uintptr_t fn = live(kVehicleFn), update = live(kBodyUpdate);
        if (!fn || !update) {
            g_mode = kOff;
            return false; // logged and counted: not ported to this server build
        }
        if (const char* why = find_server_loop(fn, update)) {
            swlog("vehicle logic: the server's vehicle loop: %s", why);
            game_code_missing("the vehicle loop in the server's vehicle function (not the audited code)");
            g_mode = kOff;
            return false;
        }
        loop_patch = g_srv_loop.patch, loop_body = g_srv_loop.body, loop_done = g_srv_loop.done;
        if (const uintptr_t rt = bullet_rtti::slot_of("btDbvtBroadphase", 5)) {
            static const uint8_t load[7] = {0x48, 0x8B, 0xA9, 0xF8, 0x00, 0x00, 0x00};
            int n = 0;
            const uint8_t* q = find_bytes(reinterpret_cast<const uint8_t*>(rt), reinterpret_cast<const uint8_t*>(rt) + 0x40, load, sizeof load, &n);
            if (q && n == 1) ray_load = reinterpret_cast<uintptr_t>(q), ray_reg = 0xC5;
        }
        swlog("vehicle logic: dedicated server: the vehicle loop found in the server's own code; frame values from the function's"
              " arguments");
    } else {
        for (uintptr_t a : {kLoopPatch, kLoopBody, kLoopDone, kRayStackLoad})
            if (!game_live_if_mapped(a)) return live(a) != 0; // logs and counts the miss
        loop_patch = live(kLoopPatch), loop_body = live(kLoopBody), loop_done = live(kLoopDone), ray_load = live(kRayStackLoad);
        if (memcmp(reinterpret_cast<const uint8_t*>(loop_patch), kPatchBytes, sizeof kPatchBytes) != 0) {
            swlog("vehicle logic: the loop isn't the expected code at %llx; off", static_cast<unsigned long long>(kLoopPatch));
            g_mode = kOff;
            return true;
        }
        // the loop itself (after its empty-list test and alignment padding) up to its done label: the audited loop, its
        // fields, tick slot and frame slots read from it
        const char* why = "the loop's first instruction isn't where expected";
        static const uint8_t first[] = {0x41, 0x8B, 0x85, 0x2C, 0x03, 0x00, 0x00};
        for (uintptr_t at = loop_body; at < loop_body + 0x20; at++)
            if (!memcmp(reinterpret_cast<const void*>(at), first, sizeof first)) {
                why = loop_done - at != sizeof vehicle_loop::kLoop
                          ? "the loop isn't the audited loop's length"
                          : vehicle_loop::decode(reinterpret_cast<const uint8_t*>(at), loop_done - at, at, g_lay);
                if (!why && g_lay.body_update != live(kBodyUpdate)) why = "the loop calls another body update";
                break;
            }
        if (why) {
            swlog("vehicle logic: the vehicle loop: %s; off", why);
            game_code_missing("the vehicle loop (not the audited code)");
            g_mode = kOff;
            return true;
        }
    }
    g_body_update = reinterpret_cast<BodyUpdate_t>(live(kBodyUpdate));
    g_vt_conn = live(kVtConnector), g_vt_dock = live(kVtDoorDock), g_vt_rope = live(kVtRopeHook);
    g_vt_game = native_find_vtable("c_application_state_game");
    if (const char* why = read_links()) {
        swlog("vehicle logic: %s; off", why);
        game_code_missing("the vehicle link partners (not the audited code)");
        g_mode = kOff;
        return true;
    }
    swlog("vehicle logic: loop layout from its code: vehicle flag +0x%x, body scene +0x%x, components +0x%x, tick arguments"
          " +0x%x / +0x%x / +0x%x / +0x%x / +0x%x, tick slot +0x%x; partners: connector +0x%x, door dock +0x%x, rope hook +0x%x /"
          " +0x%x%s", g_lay.veh_flag, g_lay.body_scene, g_lay.body_parts, g_lay.body_arg6, g_lay.body_arg10, g_lay.body_arg12,
          g_lay.body_arg13, g_lay.body_arg14, g_lay.tick_slot, g_part.connector, g_part.dock, g_part.rope_a, g_part.rope_b,
          g_train_peers ? "" : "; connector network peers not found (split trains off)");
    if (g_train_enabled && !g_train_peers) {
        swlog("train configuration: [trains] enabled, but the connector network slots weren't found in this build's code;"
              " trains stay whole");
        g_train_enabled = false;
    }
    g_bp_mode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"cpu", L"body_pass_parts", 1, ini.c_str())), 0, 2);
    if (g_bp_mode) {
        if (const char* why = check_body_pass(reinterpret_cast<uintptr_t>(g_body_update), g_bp_ring)) {
            swlog("body pass part filter: %s; off", why);
            g_bp_mode = 0;
        } else {
            swlog("body pass part filter: %s (part ring at body +0x%x; \"body pass 5s\" lines)", g_bp_mode == 2 ? "A/B, halves of the host tick" : "on",
                  g_bp_ring);
        }
    }
    g_vt_radio = native_find_vtable("c_scene_vehicle_component_rx");
    g_longest_turn.read(L"vehicle_logic", L"longest_first", L"longest_first_period_s", 1);
    g_longest_first = g_longest_turn.mode != 0;
    if (!g_longest_first) swlog("vehicle logic: [vehicle_logic] longest_first=0: the units go by their number of parts");
    rel_install();
    // [multithreading] radio_vehicles: vehicles with antennas run apart when the game's radio code is the checked code, on
    // clients, hosts and dedicated servers alike and whatever [trains] says (an antenna on a carriage then doesn't keep a
    // train whole). Otherwise they stay one group, and train_shared_keys keeps them in one chunk. The two flags are set
    // here only.
    const bool radio_wanted = mt_area(kRadioVehicles);
    g_radio_native_phase = radio_wanted && verified_radio_phase();
    g_group_radios = !g_radio_native_phase;
    if (!radio_wanted) {
        swlog("vehicle logic: [multithreading] radio_vehicles=0: vehicles with radio antennas run together on one thread");
    } else if (!g_radio_native_phase) {
        swlog("vehicle logic: native radio phase could not be verified on this game build; vehicles with radio antennas run"
              " together on one thread, everything else is unaffected");
    } else {
        swlog("vehicle logic: native radio phase verified; independent antenna vehicles run in parallel; serial signal"
              " exchange retained");
        if (GetPrivateProfileIntW(L"multithreading", L"radio", 1, ini.c_str()) == 0)
            swlog("vehicle logic: the old [multithreading] radio=0 is no longer read (every settings file was made with it);"
                  " radio_vehicles=0 keeps vehicles with radio antennas on one thread");
    }
    if (!g_vt_radio && g_mode >= kGrouped) {
        // No way to tell which vehicles talk over radio: units would run them apart. One thread in list order instead.
        swlog("vehicle logic: the radio antenna class wasn't found on this build; running serial (the game's order on one thread)"
              " instead of %s",
              g_mode == kParallel ? "parallel" : "grouped");
        g_mode = kSerial;
    }
    g_posted.reserve(8192);
    decode_queue_offsets(); // reads sinks' code: before they are wrapped

    // The block: the loop stub, zone 0x33's stub (written below if used), the ray stub, the post stub, then one sink stub
    // per wrapped function (at most kNumSinks, kSinkStride apart). Its last 32 KB hold the stubs' unwind data
    // (vehicle_stubs.h), registered before any stub can be reached; the sink slots are described before they're used.
    constexpr size_t kBlock = 256 * 1024, kUnwindAt = kBlock - 32 * 1024;
    uint8_t* mem = alloc_near(game_base(), kBlock); // ~670 sink stubs of 112 bytes
    if (!mem) {
        swlog("vehicle logic: no memory within 2 GB of the game; off");
        return true;
    }
    using vehicle_stubs::Made;
    const uint64_t run = reinterpret_cast<uint64_t>(&vl_run);
    const Made loop = g_server ? vehicle_stubs::server_loop_stub(mem, run, loop_done, loop_body)
                               : vehicle_stubs::loop_stub(mem, run, loop_done, loop_body);
    uint8_t* loop_stub = mem;
    uint8_t* z33_slot = loop.end;
    uint8_t* p = z33_slot + vehicle_stubs::kZ33StubSize;
    swml4::patch::unwind::Table unwind(mem, mem + kUnwindAt, mem + kBlock, kNumSinks + 4);
    const uint8_t* frame_info = stub_frame::frame_info(unwind);
    unwind.add(loop.frame, loop.frame_end, frame_info);
    {
        uint8_t shape[vehicle_stubs::kZ33StubSize]; // the zone 0x33 stub's frame sits at the same offsets whatever it calls
        const Made z = vehicle_stubs::z33_stub(shape, 0, 0, 0);
        unwind.add(z33_slot + (z.frame - shape), z33_slot + (z.frame_end - shape), frame_info);
    }
    uint8_t* ray_stub = nullptr;
    if (g_mode >= kGrouped) {
        const uint8_t* ray = reinterpret_cast<const uint8_t*>(ray_load);
        if (GetPrivateProfileIntW(L"vehicle_logic", L"parallel_raycasts", 1, ini.c_str()) && ray &&
            (g_server || memcmp(ray, kRayStackBytes, 7) == 0)) {
            ray_stub = p;
            const Made r = vehicle_stubs::ray_stub(p, reinterpret_cast<uint64_t>(&vl_ray_stack), ray_reg);
            unwind.add(r.frame, r.frame_end, vehicle_stubs::ray_info(unwind));
            p = r.end;
        }
        g_post_stub = p;
        p = vehicle_stubs::post_stub(p, reinterpret_cast<uint64_t>(&vl_sink_leave));
        uint8_t shape[vehicle_stubs::kSinkStride];
        const Made one = vehicle_stubs::sink_stub(shape, 0, 0, nullptr);
        const uint8_t* sink_info = vehicle_stubs::sink_info(unwind);
        if (p + kNumSinks * vehicle_stubs::kSinkStride > mem + kUnwindAt) {
            swlog("vehicle logic: no room for %d sink stubs; off", kNumSinks);
            return true;
        }
        for (int k = 0; k < kNumSinks; k++)
            unwind.add(p + k * vehicle_stubs::kSinkStride + (one.frame - shape),
                       p + k * vehicle_stubs::kSinkStride + (one.frame_end - shape), sink_info);
    }
    if (!unwind.commit())
        swlog("vehicle logic: the stubs' unwind data couldn't be registered (a fault under them would end the game "
              "without a log line)");

    if (g_mode >= kGrouped) {
        if (ray_stub) {
            int64_t rr = reinterpret_cast<intptr_t>(ray_stub) - static_cast<intptr_t>(ray_load + 5);
            if (rr >= INT32_MIN && rr <= INT32_MAX) {
                uint8_t call[7] = {0xE8, 0, 0, 0, 0, 0x90, 0x90}; // call stub; nop; nop
                int32_t r32 = static_cast<int32_t>(rr);
                memcpy(call + 1, &r32, 4);
                DWORD old;
                if (VirtualProtect(reinterpret_cast<void*>(ray_load), 7, PAGE_EXECUTE_READWRITE, &old)) {
                    memcpy(reinterpret_cast<void*>(ray_load), call, 7); // mod init: before any world exists
                    VirtualProtect(reinterpret_cast<void*>(ray_load), 7, old, &old);
                    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(ray_load), 7);
                    g_ray_patched = true;
                }
            }
        }
        if (!g_ray_patched)
            swlog("vehicle logic: raycasts stay under the lock (parallel_raycasts=0 or unexpected code at %llx)", static_cast<unsigned long long>(kRayStackLoad));
        int hooked = 0, skipped = 0, gone = 0, server_listed = 0, server_dup = 0, own_stacks = 0;
        const bool ported = game_build_ported();
        std::unordered_set<uintptr_t> wrapped; // dedicated server: a function both lists name is wrapped once
        for (int i = 0; i < kNumSinks; i++) {
            const Sink& s = kSinks[i];
            const bool server_entry = i >= kFirstServerSink;
            if (server_entry && !g_server) continue; // server entries only on a server
            if (s.new_build && !ported) continue;
            // the ported list stands in for original-build sinks a later client build no longer has; on a server the
            // server list (from the server's own code) carries its versions
            if (g_server && s.new_build) continue;
            uintptr_t a = 0;
            if (server_entry) {
                a = game_live_server_native(kServerSinkBuild, s.addr);
                if (!a) {
                    // the list is the server's whole set beside the mapped client sinks: without one, nothing in parallel
                    swlog("vehicle logic: server sink %llx %s isn't found on this server build; running serial",
                          static_cast<unsigned long long>(s.addr), s.name);
                    g_mode = kSerial;
                    break;
                }
                server_listed++;
            } else {
                // original-build sinks that a ported build no longer has are replaced in vehicle_sinks_ported.inc
                a = s.new_build ? game_live_native(s.addr) : game_live_if_mapped(s.addr);
            }
            if (g_server && a) {
                if (!wrapped.insert(a).second) {
                    server_dup++;
                    continue;
                }
            }
            if (!a && g_server && !server_entry) {
                gone++;
                continue;
            }
            if (!a) {
                if (s.required) {
                    swlog("vehicle logic: required %s unavailable; running serial", s.name);
                    g_mode = kSerial;
                    break;
                }
                gone++;
                continue;
            }
            if (!server_entry && std::find(std::begin(kRaySinks), std::end(kRaySinks), s.addr) != std::end(kRaySinks)) {
                // normally left alone once the ray stack is per thread; wrapped for isolate_s so a stage can lock them
                if (g_ray_patched && g_isolate_s <= 0) continue;
                g_sink_is_ray[i] = true;
            }
            if (!is_function_start(a)) {
                if (s.required) {
                    swlog("vehicle logic: required %s isn't a function start; running serial", s.name);
                    g_mode = kSerial;
                    break;
                }
                skipped++;
                swlog("vehicle logic: %s%llx %s isn't a function start; not wrapped", s.new_build ? "new:" : "",
                      static_cast<unsigned long long>(s.addr), s.name);
                continue;
            }
            if (formula_stacks_on() && formula_evaluator(a)) { // every thread has a stack of its own: nothing shared
                own_stacks++;
                continue;
            }
            uint8_t* stub = p;
            p = vehicle_stubs::sink_stub(p, i, reinterpret_cast<uint64_t>(&vl_sink_enter), &g_tramps[i]).end;
            if (!hook_address(a, stub, &g_tramps[i])) {
                swlog("vehicle logic: wrapping %llx %s FAILED; parallel mode off", static_cast<unsigned long long>(kSinks[i].addr), kSinks[i].name);
                g_mode = kSerial;
                break;
            }
            hooked++;
            g_sink_live[i] = a;
            g_sink_stub[i] = stub;
            if (lua_verified && !s.new_build && !server_entry) {
                // the signatures' address must be the unit lua_gate found by pattern, or the two disagree: off
                if (s.addr == kLuaCaller) g_lua_sink = a == lua_gate::caller() ? i : -2;
                else if (s.addr == kLuaHttpTail) g_http_tail_sink = a == lua_gate::http_tail() ? i : -2;
                else
                    for (const LuaObs& o : kLuaObs)
                        if (s.addr == o.addr) g_lua_obs_off[i] = o.l_offset;
            }
        }
        if (lua_verified) {
            const char* why = g_mode < kGrouped ? "the sink wrappers aren't active" : g_isolate_s > 0 ? "isolate_s is on"
                            : g_lua_sink < 0 || g_http_tail_sink < 0 ? "the onTick caller / HTTP tail wrappers don't match the verified code"
                            : nullptr;
            if (!why) {
                g_lua_hook = lua_gate::timeout_hook();
                g_lua_alloc = lua_gate::alloc_fn();
                if (!g_lua_hook || !g_lua_alloc || !lua_gate::patch(&vl_lua_cfunc, &g_lua_active)) why = "the Lua C-function call couldn't be patched";
            }
            if (!why && !(g_core_module = module_of(reinterpret_cast<uintptr_t>(swml()))))
                why = "the SWML core module isn't known (its clock hook can't be told from another one)";
            g_lua_on = !why;
            if (why) {
                std::fill(std::begin(g_lua_obs_off), std::end(g_lua_obs_off), uint16_t(0));
                swlog("vehicle logic: Lua unlocked: off (%s); microcontroller Lua stays under the lock", why);
            } else {
                swlog("vehicle logic: Lua unlocked: %zu audited code units verified (build %08x); onTick runs without the lock, any"
                      " other C function takes it, every Lua entry holds its VM's token; the code is compared again each tick once"
                      " hooks are on (fail closed)", lua_gate::unit_count(), game_build());
            }
        } else if (lua_wanted) {
            swlog("vehicle logic: Lua unlocked: off (verification failed, see above); microcontroller Lua stays under the lock");
        }
        FlushInstructionCache(GetCurrentProcess(), mem, p - mem);
        if (g_server)
            swlog("vehicle logic: %d shared-system functions wrapped (%d from the server's own list, %d named by both), %d skipped,"
                  " %d client ones the server data doesn't map (the server's list covers them, or the server lacks that code)",
                  hooked, server_listed, server_dup, skipped, gone);
        else
            swlog("vehicle logic: %d shared-system functions wrapped, %d skipped, %d original-build ones gone in this build "
                  "(vehicle_sinks_ported.inc stands in for them)", hooked, skipped, gone);
        if (own_stacks) swlog("vehicle logic: %d formula evaluators need no lock (a stack for every thread)", own_stacks);
    }

    if (g_server && !hook_address(live(kVehicleFn), reinterpret_cast<void*>(&srv_vehicle_fn), reinterpret_cast<void**>(&g_srv_vehicle_fn))) {
        swlog("vehicle logic: the server's vehicle function couldn't be hooked; off");
        return true;
    }
    int64_t rel = reinterpret_cast<intptr_t>(loop_stub) - static_cast<intptr_t>(loop_patch + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        swlog("vehicle logic: stub out of jump range; off");
        return true;
    }
    uint8_t jmp[5] = {0xE9};
    int32_t r = static_cast<int32_t>(rel);
    memcpy(jmp + 1, &r, 4);
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(loop_patch), 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(reinterpret_cast<void*>(loop_patch), jmp, 5); // mod init runs before the game loop starts
    VirtualProtect(reinterpret_cast<void*>(loop_patch), 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(loop_patch), 5);
    hull_rays_loop_join_ready(); // vl_run now runs at every vehicle loop's start

    // zone 0x33's loop 1 on the same units ([vehicle_logic] zone33=off | grouped | parallel)
    wchar_t z33[32];
    GetPrivateProfileStringW(L"vehicle_logic", L"zone33", L"off", z33, 32, ini.c_str());
    g_z33_mode = !_wcsicmp(z33, L"grouped") ? kGrouped : !_wcsicmp(z33, L"parallel") ? kParallel : kOff;
    if (g_z33_mode == kParallel && g_mode != kParallel) g_z33_mode = kGrouped;
    if (g_mode < kGrouped) g_z33_mode = kOff;
    // relevance client: frozen units skip zone 0x33 too, through this loop; serial = the game's order on its thread, taken
    // over only on ticks with a frozen unit
    if (g_rel_on && g_z33_mode == kOff && g_mode >= kGrouped && !g_server) g_z33_mode = kSerial;
    g_z33_ab = g_z33_mode != kOff ? int(GetPrivateProfileIntW(L"lab", L"z33_ab", 0, ini.c_str())) : 0;
    if (g_z33_mode != kOff) {
        uintptr_t site = 0, body = 0, done = 0;
        const char* z33_why = nullptr;
        if (g_server) {
            int n = 0;
            const uint8_t* from = reinterpret_cast<const uint8_t*>(g_srv_loop.done);
            const uint8_t* hit = from ? find_bytes(from, from + 0x100, kZ33Bytes, sizeof kZ33Bytes, &n) : nullptr;
            if (!hit || n != 1) z33_why = "its first instructions aren't after loop 0x32 once";
            else site = reinterpret_cast<uintptr_t>(hit), body = site + sizeof kZ33Bytes, done = body + sizeof vehicle_loop::kZone33;
            g_grow32 = reinterpret_cast<Grow_t>(game_live_if_mapped(kRingGrow32));
        } else {
            site = live(kZ33Patch), body = live(kZ33Body), done = live(kZ33Done);
            g_body_pass = reinterpret_cast<BodyPass_t>(live(kBodyPass));
            g_water = reinterpret_cast<Water_t>(live(kWaterSample));
            g_grow32 = reinterpret_cast<Grow_t>(live(kRingGrow32));
            if (!site || memcmp(reinterpret_cast<const uint8_t*>(site), kZ33Bytes, sizeof kZ33Bytes) != 0) z33_why = "its first instructions differ";
            else if (body != site + sizeof kZ33Bytes || done - body != sizeof vehicle_loop::kZone33) z33_why = "its loop isn't the audited loop's length";
        }
        LARGE_INTEGER fq, q0, q1;
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&q0);
        uint64_t c0 = __rdtsc();
        Sleep(20);
        QueryPerformanceCounter(&q1);
        g_cyc_per_ms = double(__rdtsc() - c0) / (double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(fq.QuadPart));
        uint8_t* z33_stub = z33_slot;
        int64_t zr = reinterpret_cast<intptr_t>(z33_stub) - static_cast<intptr_t>(site + 5);
        // its loop after the patched bytes: the audited loop with loop 0x32's vehicle flag and frame slots, calling the
        // body pass and the water sampling it stands in for (vehicle_loop::decode_zone33)
        vehicle_loop::Zone33 zl{};
        if (!z33_why) z33_why = vehicle_loop::decode_zone33(reinterpret_cast<const uint8_t*>(body), sizeof vehicle_loop::kZone33, body, g_lay, zl);
        if (!z33_why && g_server) {
            g_body_pass = reinterpret_cast<BodyPass_t>(zl.body_pass);
            g_water = reinterpret_cast<Water_t>(zl.water);
        }
        if (!z33_why && (zl.body_pass != reinterpret_cast<uintptr_t>(g_body_pass) || zl.water != reinterpret_cast<uintptr_t>(g_water)))
            z33_why = "it calls other functions";
        if (z33_why || !g_body_pass || !g_water || !g_grow32 || zr < INT32_MIN || zr > INT32_MAX) {
            swlog("zone 0x33: not the expected code (%s, or out of jump range); its loop stays serial",
                  z33_why ? z33_why : !g_grow32 ? "the frame ring's grow function isn't mapped" : "missing calls");
            g_z33_mode = kOff;
        } else {
            g_z33l = zl;
            vehicle_stubs::z33_stub(z33_stub, reinterpret_cast<uint64_t>(&vl_run33), done, body);
            FlushInstructionCache(GetCurrentProcess(), z33_stub, vehicle_stubs::kZ33StubSize);
            uint8_t zj[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90}; // jmp stub; nop; nop
            int32_t z32 = static_cast<int32_t>(zr);
            memcpy(zj + 1, &z32, 4);
            DWORD zold;
            if (VirtualProtect(reinterpret_cast<void*>(site), 7, PAGE_EXECUTE_READWRITE, &zold)) {
                memcpy(reinterpret_cast<void*>(site), zj, 7);
                VirtualProtect(reinterpret_cast<void*>(site), 7, zold, &zold);
                FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 7);
                if (g_server)
                    swlog("zone 0x33: dedicated server: its loop found in the server's own code (frame slots p4 rbp%+d, p8 rbp%+d,"
                          " p19 rbp%+d)%s", zl.frame(0x00), zl.frame(0x48), zl.frame(0x40), g_z33_ab ? "; [lab] z33_ab: A/B" : "");
                swlog("zone 0x33: loop 1 %s on vehicle logic's units (\"zone 0x33 5s\" lines)",
                      g_z33_mode == kParallel ? "parallel (the +0x50 list calls run serially after)" :
                      g_z33_mode == kSerial ? "serial in the game's order, only on ticks the relevance client froze a unit" :
                                              "grouped (one thread, wrappers on)");
                if (!g_server) far_body_install(reinterpret_cast<uintptr_t>(g_body_pass)); // [client] far_body_parts
            } else {
                g_z33_mode = kOff;
            }
        }
    }

    mc_install(ini);
    mc_sums_install(ini);
    if (g_mode == kParallel) {
        g_seed_random = reinterpret_cast<decltype(g_seed_random)>(game_live(kSeedRandom));
        swlog("vehicle logic: %s", g_seed_random ? "each thread has random numbers of its own"
                                                 : "the game's srand wasn't found: vehicles on different threads can draw the same random numbers");
        int prio = GetThreadPriority(GetCurrentThread());
        for (int i = 0; i < g_threads; i++) {
            HANDLE h = CreateThread(nullptr, 8 << 20, worker_main, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
            if (!h) {
                swlog("vehicle logic: worker thread FAILED; grouped mode");
                g_mode = kGrouped;
                break;
            }
            SetThreadPriority(h, prio == THREAD_PRIORITY_ERROR_RETURN ? THREAD_PRIORITY_NORMAL : prio);
            g_workers.push_back(h);
        }
        g_threads = static_cast<int>(g_workers.size());
    }
    g_aero_observer_ready.store(true, std::memory_order_release);
    swlog("vehicle logic: mode %s%s, %d threads, min %d vehicles, %s (\"vehicle logic 5s\" lines)", mode_name(g_mode),
          g_mode == kParallel ? " (grouped for the first grouped_first_s seconds)" : "", g_mode == kParallel ? g_threads + 1 : 1, g_min_vehicles,
          g_reader_lock ? "reader / writer lock (reader_lock=1)" : "one exclusive lock");
    return true;
}

HookRegistrar reg{{"parallel vehicle logic", /*needs_known_build=*/true, &install}};

} // namespace

const char* vehicle_logic_mode_name() { return mode_name(g_mode); } // addon_api.cpp

bool lab_draw_skip(uintptr_t body_ring)
{
    if (g_dc_skip.empty() || !std::binary_search(g_dc_skip.begin(), g_dc_skip.end(), body_ring)) return false;
    uint32_t t = 0;
    if (!host_tick(t) || t - g_dc_tick > 1 || host_flag() != 0) return false;
    g_dc_skipped.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool lightweight_client_hull_skip(uintptr_t body_ring)
{
    // elastic client: a far group's hull pass skips the tick it runs in when that tick is an intermediate one
    if (!g_wb_hull.empty() && catchup_intermediate_next() &&
        std::binary_search(g_wb_hull.begin(), g_wb_hull.end(), body_ring)) {
        uint32_t t = 0;
        if (host_tick(t) && t - g_wb_hull_tick <= 1 && host_flag() == 0) return true;
    }
    if (g_rel_hull_skip.empty() || !std::binary_search(g_rel_hull_skip.begin(), g_rel_hull_skip.end(), body_ring)) return false;
    // only on the tick it was built for, and only on a client (the list can't outlive a session or a role change)
    uint32_t t = 0;
    return host_tick(t) && t - g_rel_hull_tick <= 1 && host_flag() == 0;
}

// narrowphase.cpp (any thread): a pair of two frozen vehicles' bodies, or one and a static object (terrain, buildings).
bool lightweight_client_pair(const void* a, const void* b)
{
    const std::vector<const void*>& s = g_rel_bt[g_rel_bt_cur.load(std::memory_order_acquire)];
    if (s.empty()) return false;
    const bool fa = std::binary_search(s.begin(), s.end(), a), fb = std::binary_search(s.begin(), s.end(), b);
    if (!fa && !fb) return false;
    if (!(fa && fb)) {
        // the other one: a static rigid object (internal type 2, static flag, not kinematic) or nothing to skip
        const uint8_t* o = static_cast<const uint8_t*>(fa ? b : a);
        const int type = *reinterpret_cast<const int*>(o + 0x1f0), flags = *reinterpret_cast<const int*>(o + 0x1a0);
        if (!(type == 2 && (flags & 1) && !(flags & 2))) return false;
    }
    g_rel_pairs.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void lightweight_client_note_cleared() { g_rel_cleared.fetch_add(1, std::memory_order_relaxed); }

// solver_log.cpp (physics thread): every dynamic body of the island is a frozen vehicle's (at least one).
bool lightweight_client_island(void* const* bodies, int n, bool (*is_dynamic)(const void*))
{
    const std::vector<const void*>& s = g_rel_bt[g_rel_bt_cur.load(std::memory_order_acquire)];
    if (s.empty()) return false;
    int dynamic = 0;
    for (int i = 0; i < n; i++) {
        if (!is_dynamic(bodies[i])) continue;
        if (!std::binary_search(s.begin(), s.end(), static_cast<const void*>(bodies[i]))) return false;
        dynamic++;
    }
    return dynamic > 0;
}
int lightweight_client_copies_mode() { return g_rel_copies.load(std::memory_order_acquire); }

int census_vehicle_tier(uintptr_t veh)
{
    auto it = g_cen_tier.find(veh);
    return it == g_cen_tier.end() ? -1 : it->second;
}
void lightweight_client_note_copies(int nconstraints, bool skipped)
{
    g_rel_copy_islands.fetch_add(1, std::memory_order_relaxed);
    g_rel_copy_cons.fetch_add(uint64_t(nconstraints), std::memory_order_relaxed);
    if (skipped) g_rel_copy_skipped.fetch_add(1, std::memory_order_relaxed);
}
void lightweight_client_note_island(int nconstraints)
{
    g_rel_islands.fetch_add(1, std::memory_order_relaxed);
    g_rel_constraints.fetch_add(uint64_t(nconstraints), std::memory_order_relaxed);
}

// Distant AI logic in multiplayer: network_fixes (redundancy.cpp lod_poll, game network thread) calls these.
extern "C" __declspec(dllexport) uint32_t __cdecl swml_lod_net_version() { return g_lod_logic ? 1u : 0u; }

extern "C" __declspec(dllexport) void __cdecl swml_lod_net_peers(int connected, int capable)
{
    g_net_connected.store(connected, std::memory_order_relaxed);
    g_net_capable.store(capable, std::memory_order_relaxed);
    g_net_report_at.store(GetTickCount() | 1u, std::memory_order_relaxed);
}

extern "C" __declspec(dllexport) uint32_t __cdecl swml_lod_net_host_payload(uint8_t* out, uint32_t cap)
{
    if (!g_lod_logic || !out || !host_flag()) return 0;
    std::lock_guard<std::mutex> lock(g_set_mu);
    if (!g_pub_ms || GetTickCount() - g_pub_ms > 1000 || !g_pub.mode) return 0;
    return far_logic::set_encode(g_pub, out, cap);
}

extern "C" __declspec(dllexport) void __cdecl swml_lod_net_client_payload(const uint8_t* data, uint32_t size)
{
    if (!g_lod_logic || !data || host_flag()) return;
    far_logic::FarSet set;
    if (!far_logic::set_decode(data, size, set)) return;
    std::lock_guard<std::mutex> lock(g_set_mu);
    g_recv = std::move(set);
    g_recv_ms = GetTickCount() | 1u;
}

// Far logic feed: network_fixes (redundancy.cpp p1_poll / on_packet, game network thread) calls these. Version bits: 1 this
// PC takes the feed (a client with [client] p1), 2 it sends it (a host or dedicated server with [host] p1_feed).
extern "C" __declspec(dllexport) uint32_t __cdecl swml_p1_net_version()
{
    p1_settings();
    if (g_p1_dead) return 0;
    const bool host = p1_hosting();
    return (g_p1c_mode > 0 && !host && g_rel_on ? 1u : 0u) | (g_p1h_on && host ? 2u : 0u);
}

extern "C" __declspec(dllexport) void __cdecl swml_p1_net_peers(int connected, int capable)
{
    (void)connected;
    g_p1_capable.store(capable, std::memory_order_relaxed);
    g_p1_capable_at.store(GetTickCount(), std::memory_order_relaxed);
}

extern "C" __declspec(dllexport) uint32_t __cdecl swml_p1_net_host_payload(uint8_t* out, uint32_t cap)
{
    if (!out) return 0;
    std::lock_guard<std::mutex> lock(g_p1_mu);
    while (!g_p1_outbox.empty()) {
        std::vector<uint8_t> c = std::move(g_p1_outbox.front());
        g_p1_outbox.pop_front();
        if (c.size() > cap) {
            g_p1_chunks_dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        memcpy(out, c.data(), c.size());
        g_p1_chunks_sent.fetch_add(1, std::memory_order_relaxed);
        return uint32_t(c.size());
    }
    return 0;
}

extern "C" __declspec(dllexport) void __cdecl swml_p1_net_client_payload(const uint8_t* data, uint32_t size)
{
    if (!data || g_p1c_mode <= 0 || g_p1_dead || p1_hosting()) return;
    if (pres::magic_of(data, size) != p1_feed::kMagic) { // a presentation kind (pres_channel.h): its own receiver
        if (g_pres_reg.dispatch(data, size) < 0) g_p1_chunks_bad.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::vector<p1_feed::Block> blocks;
    uint32_t tick = 0;
    if (!p1_feed::decode(data, size, tick, blocks)) {
        g_p1_chunks_bad.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_p1_chunks_ok.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_p1_mu);
    g_p1_store.merge(blocks, tick, GetTickCount64());
}

// Presentation channel (pres_channel.h): network_fixes (redundancy.cpp p1_poll / on_packet) calls these when it has them.
// Client: the kinds this PC takes (sent after kP1Cap's header). Host: the kinds some fresh player takes, and the next
// chunk with its kind (network_fixes sends it only to players whose mask has that kind).
extern "C" __declspec(dllexport) uint32_t __cdecl swml_pres_net_kinds()
{
    if (!(swml_p1_net_version() & 1)) return 0;
    return g_pres_reg.kinds();
}
extern "C" __declspec(dllexport) void __cdecl swml_pres_net_peers(uint32_t taken)
{
    std::lock_guard<std::mutex> lk(g_pres_mu);
    g_pres_taken.report(taken, GetTickCount64());
}
extern "C" __declspec(dllexport) uint32_t __cdecl swml_pres_net_host_payload(uint8_t* out, uint32_t cap, uint32_t* kind)
{
    if (!out || !kind) return 0;
    std::lock_guard<std::mutex> lk(g_pres_mu);
    return g_pres_out.pop(out, cap, *kind);
}

extern "C" __declspec(dllexport) bool __cdecl swml_register_vehicle_aero_observer(uint32_t version, VehicleAeroObserver observer)
{
    if (version != kVehicleAeroObserverVersion || !g_aero_observer_ready.load(std::memory_order_acquire)) return false;
    if (!observer) { g_aero_observer.store(nullptr, std::memory_order_release); return true; }
    VehicleAeroObserver expected = nullptr;
    return g_aero_observer.compare_exchange_strong(expected, observer, std::memory_order_acq_rel) || expected == observer;
}

// catchup_skip.cpp: the elastic client skips far groups this tick (rel_decide published it within 500 ms)
bool elastic_effective_now()
{
    const uint64_t at = g_wb_effective_ms.load(std::memory_order_relaxed);
    return at && GetTickCount64() - at <= 500;
}

// Network Fixes (playout.cpp, [net] elastic_ticks): whether a slow frame's owed host ticks may play in one update now,
// i.e. this PC's elastic client is on in this phase and can make the intermediate ones cheap. 1 yes, 0 no.
extern "C" __declspec(dllexport) uint32_t __cdecl swml_elastic_v1()
{
    if (!wb_phase() || !catchup_hook_on() || g_server) return 0;
    // only while rel_decide really stops far groups (the lightweight client freezing, a position, the parallel loop
    // running): otherwise batched ticks would be full ones
    const uint64_t at = g_wb_effective_ms.load(std::memory_order_relaxed);
    if (!at || GetTickCount64() - at > 500) return 0;
    return host_flag() == 0 ? 1u : 0u;
}

const char* lab_sphere_state(const void* owner)
{
    if (!g_sph_census) return "";
    std::lock_guard<std::mutex> lk(g_sph_mu);
    const auto it = g_sph_veh.find(reinterpret_cast<uintptr_t>(owner));
    if (it == g_sph_veh.end()) return "; not a wheel sphere seen ticking";
    const auto st = g_sph_state.find(it->second);
    if (st == g_sph_state.end()) return "; wheel sphere of a vehicle no longer listed";
    switch (st->second) {
    case 1: return "; wheel sphere of a FROZEN vehicle";
    case 2: return "; wheel sphere of a THINNED vehicle";
    case 3: return "; wheel sphere of a LEAN vehicle";
    default: return "; wheel sphere of a RUNNING vehicle";
    }
}
