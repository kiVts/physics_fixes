
#include "hull_rays.h"
#include "game.h"
#include "ring_segments.h"
#include "join_wait.h"
#include "hooks.h"
#include "log.h"
#include "mt_settings.h"
#include "sdk.h"
#include "vehicle_aero.h"
#include "sensor_sources.h"
#include "world.h"
#include "far_logic.h"
#include "logic_trace_bridge.h"
#include "resolve.h"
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
#include "vehicle_links.h"
#include "vehicle_loop_code.h"

#include <windows.h>
#include <intrin.h>
#include <xmmintrin.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <array>
#include <iterator>
#include <map>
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

bool addon_parallel_suspended(int phase); // addon_api.cpp

namespace {

constexpr uintptr_t kLoopPatch = 0x1405496e9, kLoopBody = 0x1405496ee, kLoopDone = 0x14054991a;
constexpr uint8_t kPatchBytes[5] = {0x33, 0xC9, 0x89, 0x4D, 0x84}; // xor ecx,ecx; mov [rbp-0x7c],ecx
constexpr uintptr_t kBodyUpdate = 0x14049d7b0;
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
    kQueue,  // push helper: locked when rcx points into the world object, until the current tick returns (it may
             // hand its caller a slot to fill)
    kResize, // resize: locked when rcx points into the world object; until the tick returns only when called from
             // unlocked code (a locked caller fills the slot before it returns itself)
    kWriter,
    kReader, // only reads world state: shared lock for the call when rcx..r9 points into the world object;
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

// Dedicated server (find_server_loop below): the server's vehicle function is the client's without the profiler zones,
// with its own frame and world layout. vl_run gets the frame values from the function's arguments there (an entry hook:
// argument k is frame value p<k> on both builds, the prologue stores them unchanged) and the world block from the
// allocation holding the object list.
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

// One vehicle, exactly as the original loop does it (re-reads counts the same way).
void run_vehicle(uintptr_t entry, uintptr_t veh)
{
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
        g_body_update(body, f.p12, f.p6, f.p7, f.p11, f.p8, f.list);
        if (trace) trace->body(body,2);
        release_sticky();
        if (rd<uintptr_t>(body + lay.body_scene)) {
            uint32_t n = rd<uint32_t>(body + lay.body_parts + 0x10);
            for (uint32_t ci = 0; ci != n; ci++) {
                uintptr_t comp = rd<uintptr_t>(q_at(body + lay.body_parts, ci));
                const uintptr_t vt=rd<uintptr_t>(comp);
                auto tick = rd<Tick_t>(vt + lay.tick_slot);
                if (tl_defer && vt == g_vt_conn && train_boundary::deferred(g_train_boundary, comp)) {
                    // its partner ticks on another thread right now: run it after the join (train_run_deferred)
                    tl_defer->push_back(train_boundary::Deferred{comp, reinterpret_cast<uintptr_t>(tick), tl_defer_vehicle,
                        static_cast<uint32_t>(tl_defer->size()), tl_trace_unit, trace_order, rd<uintptr_t>(body + lay.body_scene),
                        body + lay.body_arg6, body + lay.body_arg10, body + lay.body_arg12, s30, rd<uint32_t>(body + lay.body_arg13),
                        rd<uint32_t>(body + lay.body_arg14), sa0, sa8});
                    ++trace_order;
                    continue;
                }
                if (trace) trace->component(comp,1,tl_trace_unit,trace_order);
                tick(comp, f.p2, f.p4, f.p6, rd<uintptr_t>(body + lay.body_scene), body + lay.body_arg6, s30, f.p5, f.p7,
                     body + lay.body_arg10, f.p8, body + lay.body_arg12, rd<uint32_t>(body + lay.body_arg13),
                     rd<uint32_t>(body + lay.body_arg14), f.p11, f.p12, f.p13, f.p14, f.p15, f.p9, sa0, sa8, f.p3, f.list, f.p19);
                if (trace) trace->component(comp,2,tl_trace_unit,trace_order);
                ++trace_order;
                release_sticky();
            }
        }
        bi++;
    } while (bi < rd<uint32_t>(veh + 0x10));
    if (observer) {
        observer(veh, false);
        // Aero can post its collected forces here through our usual queue wrappers.
        release_sticky();
    }
}

constexpr uintptr_t kZ33Patch = 0x14054993a, kZ33Body = 0x140549941, kZ33Done = 0x140549aed;
constexpr uint8_t kZ33Bytes[7] = {0x45, 0x33, 0xF6, 0x4C, 0x89, 0x75, 0xA0}; // xor r14d,r14d; mov [rbp-0x60],r14
constexpr uintptr_t kBodyPass = 0x1404baf80, kWaterSample = 0x1404cb790, kRingGrow32 = 0x1408dd1f0;
using U64 = uintptr_t;
using BodyPass_t = void(__fastcall*)(U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64, U64);
using Water_t = void(__fastcall*)(U64, U64, U64, U64, U64, U64, U64, U64);
using Grow_t = void(__fastcall*)(void* ring);
using Vcall_t = void(__fastcall*)(U64);
BodyPass_t g_body_pass = nullptr;
Water_t g_water = nullptr;
Grow_t g_grow32 = nullptr;
struct Ring32 {
    uint8_t* data;
    uint32_t cap, head, count, pad;
};
std::vector<Ring32> g_acc; // per vehicle index (g_veh), reused across ticks
struct Z33Frame {
    U64 list, p2, p3, p4, p5, p7, p8, p9, p10, p12, p13, p19, p20, q18;
};
Z33Frame g_z;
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
    for (uint32_t i = 0; i < rd<uint32_t>(veh + 0x60); i++) {
        uintptr_t obj = rd<uintptr_t>(rd<uintptr_t>(veh + 0x50) + size_t((rd<uint32_t>(veh + 0x5c) + i) % rd<uint32_t>(veh + 0x58)) * 0x30 + 0x18);
        if (!obj) continue;
        uintptr_t vt = rd<uintptr_t>(obj);
        z33_note_vt(vt);
        reinterpret_cast<Vcall_t>(rd<uintptr_t>(vt + 0x28))(obj);
        release_sticky();
    }
}

void run_vehicle33(uintptr_t entry, uintptr_t veh, Ring32* acc)
{
    const Z33Frame& f = g_z;
    g_body_pass(veh, f.p2, f.p3, f.p4, f.p5, veh + 0x190, f.p7, f.p8, f.p9, f.p10, veh + 0x30, f.p12, f.p13, rd<uint8_t>(veh + g_lay.veh_flag),
                rd<uint8_t>(entry + 0x48), f.list + 0x70, reinterpret_cast<U64>(acc), rd<uint32_t>(veh + 0x178), f.p19, f.p20);
    release_sticky();
    for (int k = 0; k < 4; k++) *reinterpret_cast<uint64_t*>(veh + 0x140 + 8 * k) = 0;
    g_water(veh, f.p12, f.p7, f.p5, f.q18, f.p10, f.p7, f.list);
    release_sticky();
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
enum { kQPhysics, kQEngine, kQWeapon, kQProjectile, kQWeapon98, kQWeapon28, kQAudio, kQEffect20, kQEffect38, kQEffect68, kQEffect80, kQEffectC8, kNumQueues };
Queue g_queues[kNumQueues] = {{"physics events"}, {"engine (arg11+0x1178)"}, {"weapon (arg11+0x11f0)"}, {"projectile (arg14)"},
                              {"weapon (arg14+0x18)"}, {"weapon (arg14+0x30)"}, {"audio (arg10+0x10)"}, {"effect (arg12+0x20)"},
                              {"effect (arg12+0x38)"}, {"effect (arg12+0x68)"}, {"effect (arg12+0x80)"}, {"effect (arg12+0xc8)"}};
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
std::vector<uintptr_t> g_snap_known; // list addresses seen by the scan (guarded by g_snap_mx)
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
    for (uintptr_t a : g_snap_known)
        if (g_nsnaps < kMaxSnaps && in_world(a) && copy_ring(a, g_snaps[g_nsnaps])) drop_dead_sources(g_snaps[g_nsnaps++]);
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
        if (g_snap_known.size() < kMaxSnaps && std::find(g_snap_known.begin(), g_snap_known.end(), list) == g_snap_known.end())
            g_snap_known.push_back(list);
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

// Before every Lua C function call while g_lua_active != 0 (lua_gate::patch)
extern "C" void __fastcall vl_lua_cfunc(uintptr_t L, uintptr_t f)
{
    if (!tl_lua || tl_mode != kUnlocked) return; // not an unlocked onTick, or the lock is held already
    if (L == tl_lua_L && lua_gate::allowed(f)) return;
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
        if (g_snap_known.size() < kMaxSnaps && std::find(g_snap_known.begin(), g_snap_known.end(), list) == g_snap_known.end())
            g_snap_known.push_back(list);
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

// Entry stub per sink: saves the argument registers, calls vl_sink_enter(&return address, sink), restores
// them and jumps to the MinHook trampoline.
uint8_t* make_sink_stub(uint8_t* mem, int sink, void** tramp_slot)
{
    uint8_t code[] = {
        0x51, 0x52, 0x41, 0x50, 0x41, 0x51,
        0x48, 0x83, 0xEC, 0x68,                   // sub rsp, 0x68
        0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20,
        0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30,
        0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40,
        0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50,
        0x48, 0x8D, 0x8C, 0x24, 0x88, 0, 0, 0,
        0xBA, 0, 0, 0, 0,                         // mov edx, sink
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, vl_sink_enter
        0xFF, 0xD0,                               // call rax
        0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20,
        0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30,
        0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40,
        0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50,
        0x48, 0x83, 0xC4, 0x68,                   // add rsp, 0x68
        0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, tramp_slot
        0xFF, 0x20,                               // jmp qword ptr [rax]
    };
    int32_t s = sink;
    memcpy(&code[43], &s, 4);
    uintptr_t enter = reinterpret_cast<uintptr_t>(&vl_sink_enter), slot = reinterpret_cast<uintptr_t>(tramp_slot);
    memcpy(&code[49], &enter, 8);
    memcpy(&code[sizeof code - 10], &slot, 8);
    memcpy(mem, code, sizeof code);
    return mem + ((sizeof code + 15) & ~size_t(15));
}

uint8_t* make_post_stub(uint8_t* mem)
{
    uint8_t code[] = {
        0x48, 0x83, 0xEC, 0x08,                   // sub rsp, 8        (slot for the real return address)
        0x50, 0x52,
        0x48, 0x83, 0xEC, 0x48,                   // sub rsp, 0x48     (rsp 16-aligned for the call)
        0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20,
        0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, vl_sink_leave
        0xFF, 0xD0,                               // call rax          -> rax = real return address
        0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20,
        0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30,
        0x48, 0x83, 0xC4, 0x48,                   // add rsp, 0x48
        0x48, 0x89, 0x44, 0x24, 0x10,
        0x5A, 0x58,
        0xC3,                                     // ret
    };
    uintptr_t leave = reinterpret_cast<uintptr_t>(&vl_sink_leave);
    memcpy(&code[24], &leave, 8);
    memcpy(mem, code, sizeof code);
    return mem + ((sizeof code + 15) & ~size_t(15));
}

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

// Called from the patched load: returns this thread's stack in rsi (the server's rayTest keeps it in rbp: modrm 0xC5),
// every other register kept.
uint8_t* make_ray_stub(uint8_t* mem, uint8_t mov_modrm = 0xC6)
{
    uint8_t code[] = {
        0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,
        0x48, 0x83, 0xEC, 0x20,                                           // sub rsp, 0x20 (16-aligned: call + 7 pushes = 64)
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                               // mov rax, vl_ray_stack
        0xFF, 0xD0,                                                       // call rax
        0x48, 0x83, 0xC4, 0x20,                                           // add rsp, 0x20
        0x48, 0x89, 0xC6,                                                 // mov rsi, rax
        0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58,
        0xC3,                                                             // ret
    };
    uintptr_t fn = reinterpret_cast<uintptr_t>(&vl_ray_stack);
    memcpy(&code[17], &fn, 8);
    code[33] = mov_modrm; // mov rsi / rbp, rax
    memcpy(mem, code, sizeof code);
    return mem + ((sizeof code + 15) & ~size_t(15));
}

// --- units ------------------------------------------------------------------------------------------------------
struct Veh {
    uintptr_t entry, veh;
    int cost;    // components
    uint32_t id; // the game's vehicle id (object list entry +4): the same on every PC
    bool radio = false; // has a radio antenna (build_units, when antennas are looked for)
};
std::vector<Veh> g_veh;
std::vector<int> g_parent;
using vehicle_links::Link;
uint64_t g_link_unions[3], g_rope_unresolved, g_link_by_body; // this tick
std::vector<Link> g_links;
std::vector<vehicle_links::BodyOwner> g_body_owner; // this tick's bodies, sorted
// Conservative antenna grouping remains the default. On the verified native build, antenna ticks update their own
// endpoints; the world exchanges signals after the vehicle loops have finished. The opt-in phase contract permits
// separate antenna units while leaving that serial exchange untouched. Connector, dock and rope unions still apply.
uintptr_t g_vt_radio = 0;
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
    DWORD sampled_worker = 0; // written only by the worker owning this unit during a sampled batch
    std::vector<train_boundary::Deferred> deferred; // split trains: this unit's cross-chunk connector ticks, this batch
};
bool g_train_defer = false; // a train split is published for this batch: cross-chunk connectors are deferred
std::vector<Unit> g_units;
std::vector<int> g_order; // units, costliest first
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
    g_links.clear();
    g_body_owner.clear();
    g_parent.resize(g_veh.size());
    int radio_first = -1;
    const uintptr_t vt_radio = g_group_radios || g_radio_native_phase ? g_vt_radio : 0, vt_mc = g_vt_mc;
    g_radio_vehicles = 0;
    g_damaged = g_damaged_mc = 0;
    for (int v = 0; v < static_cast<int>(g_veh.size()); v++) {
        g_parent[v] = v;
        uintptr_t veh = g_veh[v].veh;
        int cost = 0;
        bool radio = false;
        uint32_t nb = rd<uint32_t>(veh + 0x10);
        for (uint32_t bi = 0; bi < nb; bi++) {
            uintptr_t body = rd<uintptr_t>(q_at(veh, bi));
            g_body_owner.push_back(vehicle_links::BodyOwner{body, v});
            const auto* components = rd<const uintptr_t*>(body + g_lay.body_parts);
            const uint32_t capacity = rd<uint32_t>(body + g_lay.body_parts + 8), head = rd<uint32_t>(body + g_lay.body_parts + 0xc);
            uint32_t nc = rd<uint32_t>(body + g_lay.body_parts + 0x10);
            cost += 1 + nc;
            if (nc && (!components || head >= capacity || nc > capacity)) return false;
            for (const auto part : physics::ring_segments(components, capacity, head, nc)) for (uintptr_t comp : part) {
                uintptr_t vt = rd<uintptr_t>(comp);
                if (rd<uint32_t>(comp + kComponentState)) {
                    g_damaged++;
                    if (vt == vt_mc) g_damaged_mc++;
                }
                if (vt == vt_conn) g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.connector), v, 0});
                else if (vt == vt_dock) g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.dock), v, 1});
                else if (vt == vt_rope) {
                    g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.rope_a), v, 2});
                    g_links.push_back(Link{comp, rd<uintptr_t>(comp + g_part.rope_b), v, 2});
                } else if (vt_radio && vt == vt_radio) radio = true;
            }
        }
        g_veh[v].cost = cost;
        g_veh[v].radio = radio;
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
    if (u.skip && g_job != 0x33) { // distant AI logic decimates zone 0x32 only
        u.cycles = 0;
        return;
    }
    uint64_t t0 = __rdtsc();
    tl_defer = g_train_defer && g_job != 0x33 ? &u.deferred : nullptr;
    for (int v : u.vehicles) {
        tl_vehicle = v;
        tl_defer_vehicle = v;
        const uint64_t vehicle_start = g_profile_groups && g_job != 0x33 ? __rdtsc() : 0;
        if (g_job == 0x33) run_vehicle33(g_veh[v].entry, g_veh[v].veh, &g_acc[v]);
        else run_vehicle(g_veh[v].entry, g_veh[v].veh);
        if (vehicle_start) g_vehicle_cycles[v] = __rdtsc() - vehicle_start;
    }
    release_sticky();
    tl_defer = nullptr;
    tl_defer_vehicle = -1;
    tl_vehicle = -1;
    u.cycles = __rdtsc() - t0;
}

// --- worker pool ------------------------------------------------------------------------------------------------
std::mutex g_mu;
std::condition_variable g_cv;
uint64_t g_gen = 0;
std::atomic<int> g_next{0}, g_done{0};
unsigned g_mxcsr = 0;
std::vector<HANDLE> g_workers;
// Set before waking workers, cleared after join; never changed during a batch.
bool g_train_capture_workers=false;

void run_units()
{
    const DWORD worker=g_train_capture_workers?GetCurrentThreadId():0;
    for (;;) {
        int i = g_next.fetch_add(1, std::memory_order_relaxed);
        if (i >= static_cast<int>(g_order.size())) return;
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

DWORD WINAPI worker_main(void*)
{
    tl_par = true;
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
    bool host = *game_ptr<const volatile uint8_t*>(kIsHost) != 0;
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
    if (*game_ptr<const volatile uint8_t*>(kIsHost)) {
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

void set_queue_headers(const Frame& f, uintptr_t arg10)
{
    const uintptr_t arg11 = f.p11, arg12 = f.p12, arg14 = f.p14;
    const uintptr_t headers[kNumQueues] = {f.p5 + 0x30,  arg11 + 0x1178, arg11 + 0x11f0, arg14,         arg14 + 0x18, arg14 + 0x30,
                                           arg10 + 0x10, arg12 + 0x20,   arg12 + 0x38,   arg12 + 0x68, arg12 + 0x80, arg12 + 0xc8};
    const bool others = arg10 && game_build() < kGameBuild_1_15_28;
    for (int i = 0; i < kNumQueues; i++) {
        g_queues[i].header = i == kQPhysics || others ? headers[i] : 0;
        g_queues[i].tracked = 0;
        g_queues[i].before = q_count(g_queues[i]);
    }
}

// Dedicated server: the frame values from the vehicle function's arguments. The registers the loop keeps them in must
// be this call's (the list, argument 12 in rdi, argument 6 in r14), and the world sub-objects in the world block.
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

// Train scheduler ([trains] enabled, off by default; single player, multiplayer and dedicated servers): splits a large group of vehicles joined by connectors
// into chunks that run on different threads. Only the update thread writes this state. Connectors whose partner lands in
// another chunk are left out of the parallel phase and tick after the join (train_boundary.h), so two connected vehicles
// never tick at the same time; groups with docks, ropes or one-sided connector links are never split.
// Shared networks (constants at the top): keys[j] = what vehicles[j] shares state through during the loop. False when the
// layout isn't what the network pass builds (a ring out of bounds, a null network, a pool that is no network's own, a
// connector peer that isn't its partner's slot): then nothing is split.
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
        // antenna vehicles that run as one conservative group ([multithreading] radio=0) stay in one chunk, in order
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
    // Antenna vehicles: with the verified radio phase they run apart as usual; otherwise ([multithreading] radio=0) the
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
        g_st.group_cycles += __rdtsc() - tg;
        if (g_profile_groups) g_vehicle_cycles.assign(g_veh.size(), 0);
        trace_batch(r13,uint32_t(mode),0,uint32_t(g_veh.size()),uint32_t(g_units.size()));
        lod_decide_raw();
        lod_publish_physics();
        g_posted.clear();
        snapshot_sensor_lists();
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
    uint64_t ticks = 0, original = 0, cycles = 0, entries = 0, unprotected = 0, reorder_skipped = 0;
};
Z33Stats g_z33;
ULONGLONG g_z33_last_log = 0, g_z33_last_classes = 0;
double g_cyc_per_ms = 0;

bool z33_read_frame(uintptr_t rbp, uintptr_t r13)
{
    Z33Frame& z = g_z;
    z.list = r13;
    z.p2 = rd<U64>(rbp - 0x10), z.p3 = rd<U64>(rbp - 0x30), z.p4 = rd<U64>(rbp), z.p5 = rd<U64>(rbp - 0x68);
    z.p7 = rd<U64>(rbp - 0x28), z.p8 = rd<U64>(rbp + 0x48), z.p9 = rd<U64>(rbp + 0x18), z.p10 = rd<U64>(rbp - 0x20);
    z.p12 = rd<U64>(rbp - 0x48), z.p13 = rd<U64>(rbp - 0x38), z.p19 = rd<U64>(rbp + 0x40), z.p20 = rd<U64>(rbp + 0x10);
    z.q18 = rd<U64>(rbp - 0x18);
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
        Ring32& s = g_acc[v];
        for (uint32_t k = 0; k < s.count; k++) {
            const uint8_t* src = s.data + size_t((s.head + k) % s.cap) * 0x20;
            if (dst->count == dst->cap) g_grow32(dst);
            memcpy(dst->data + size_t((dst->head + dst->count) % dst->cap) * 0x20, src, 0x20);
            dst->count++;
        }
        g_z33.entries += s.count;
    }
}

void z33_log()
{
    ULONGLONG now = GetTickCount64();
    if (!g_z33_last_log) g_z33_last_log = now;
    if (now - g_z33_last_log < 5000) return;
    g_z33_last_log = now;
    double t = g_z33.ticks ? double(g_z33.ticks) : 1.0;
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
    if (g_z33_mode == kOff || !g_units_ready || rd<uint32_t>(r13 + 0x330) != g_units_list_count ||
        rd<uint32_t>(r13 + 0x32c) != g_units_list_head || !z33_read_frame_raw(rbp, r13)) {
        g_z33.original++;
        z33_log();
        return 0;
    }
    uint64_t t0 = __rdtsc();
    auto* acc = reinterpret_cast<Ring32*>(rbp - 0x60); // what the original loop's start zeroes
    *reinterpret_cast<uint64_t*>(rbp - 0x60) = 0;
    *reinterpret_cast<uint64_t*>(rbp - 0x58) = 0;
    *reinterpret_cast<uint32_t*>(rbp - 0x50) = 0;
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
    tl_par = true;
    if (g_z33_mode == kGrouped) {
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
        if (now > q.before && now - q.before > q.tracked) g_z33.unprotected += now - q.before - q.tracked;
    }
    if (!reorder_raw()) g_z33.reorder_skipped++;
    if (g_z33_defer_vcalls)
        for (const Veh& v : g_veh) z33_vcalls(v.veh);
    z33_merge(acc);
    g_z33.cycles += __rdtsc() - t0;
    g_z33.ticks++;
    z33_log();
    return 1;
}

uint8_t* make_z33_stub(uint8_t* mem, uintptr_t done, uintptr_t body)
{
    uint8_t code[] = {
        0x48, 0x89, 0xE9,                         // mov rcx, rbp
        0x4C, 0x89, 0xEA,
        0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 0x20
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, vl_run33
        0xFF, 0xD0,                               // call rax
        0x48, 0x83, 0xC4, 0x20,                   // add rsp, 0x20
        0x85, 0xC0,                               // test eax, eax
        0x74, 0x14,                               // jz original
        0x41, 0x8B, 0x85, 0x30, 0x03, 0x00, 0x00,
        0x49, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,
        0x41, 0xFF, 0xE2,                         // jmp r10
        // original: the 7 bytes the jump replaced, then the loop
        0x45, 0x33, 0xF6,                         // xor r14d, r14d
        0x4C, 0x89, 0x75, 0xA0,                   // mov [rbp-0x60], r14
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xE0,                               // jmp rax
    };
    uintptr_t run = reinterpret_cast<uintptr_t>(&vl_run33);
    memcpy(&code[12], &run, 8);
    memcpy(&code[39], &done, 8);
    memcpy(&code[59], &body, 8);
    memcpy(mem, code, sizeof code);
    return mem + ((sizeof code + 15) & ~size_t(15));
}

// Dedicated server: the loop in the server's vehicle function, found in its own code. Its start is "xor ecx,ecx;
// mov [rbp-0x7c],ecx; test eax,eax; je after" (eax = the list count loaded just before: the stub's original path loads
// it again); after alignment padding the loop itself, which must be the audited loop (vehicle_loop::decode: the body /
// vehicle fields, the tick slot and the frame slots come from it) ending right at the je's target.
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
    static const uint8_t head[] = {0x33, 0xC9, 0x89, 0x4D, 0x84, 0x85, 0xC0, 0x0F, 0x84}; // xor ecx,ecx; mov [rbp-0x7c],ecx; test eax,eax; je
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

// The server's loop stub: as make_loop_stub, and the original path loads eax (the list count the loop tests) again.
uint8_t* make_server_loop_stub(uint8_t* mem, uintptr_t done, uintptr_t body)
{
    uint8_t code[] = {
        0x48, 0x89, 0xE9,                         // mov rcx, rbp
        0x4C, 0x89, 0xEA,
        0x49, 0x89, 0xF8,
        0x4D, 0x89, 0xF1,                         // mov r9, r14
        0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 0x20
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, vl_run
        0xFF, 0xD0,                               // call rax
        0x48, 0x83, 0xC4, 0x20,                   // add rsp, 0x20
        0x85, 0xC0,                               // test eax, eax
        0x74, 0x0C,                               // jz original
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, after the loop
        0xFF, 0xE0,                               // jmp rax
        // original: the 5 bytes the jump replaced, the list count, then the loop. The loop's test reads eax, so the
        // jump there must not go through rax (a `mov rax, target` here made the empty-list test see the address and
        // the loop divide by the empty ring's zero capacity).
        0x33, 0xC9,                               // xor ecx, ecx
        0x89, 0x4D, 0x84,                         // mov [rbp-0x7c], ecx
        0x41, 0x8B, 0x85, 0x30, 0x03, 0x00, 0x00,
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,       // jmp [rip+0]: the loop's test
        0, 0, 0, 0, 0, 0, 0, 0,
    };
    uintptr_t run = reinterpret_cast<uintptr_t>(&vl_run);
    memcpy(&code[18], &run, 8);
    memcpy(&code[38], &done, 8);
    memcpy(&code[66], &body, 8);
    memcpy(mem, code, sizeof code);
    return mem + ((sizeof code + 15) & ~size_t(15));
}

uint8_t* make_loop_stub(uint8_t* mem, uintptr_t done, uintptr_t body)
{
    uint8_t code[] = {
        0x48, 0x89, 0xE9,                         // mov rcx, rbp
        0x4C, 0x89, 0xEA,
        0x49, 0x89, 0xF8,
        0x4D, 0x89, 0xF1,                         // mov r9, r14
        0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 0x20
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, vl_run
        0xFF, 0xD0,                               // call rax
        0x48, 0x83, 0xC4, 0x20,                   // add rsp, 0x20
        0x85, 0xC0,                               // test eax, eax
        0x74, 0x0C,                               // jz original
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xE0,                               // jmp rax
        // original: the 5 bytes the jump replaced, then the loop
        0x33, 0xC9,                               // xor ecx, ecx
        0x89, 0x4D, 0x84,                         // mov [rbp-0x7c], ecx
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xE0,                               // jmp rax
    };
    uintptr_t run = reinterpret_cast<uintptr_t>(&vl_run);
    memcpy(&code[18], &run, 8);
    memcpy(&code[38], &done, 8);
    memcpy(&code[55], &body, 8);
    memcpy(mem, code, sizeof code);
    return mem + ((sizeof code + 15) & ~size_t(15));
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

bool verified_radio_phase()
{
    const radio_phase::Audited* audited = radio_phase::audited_for(game_build());
    if (!audited || !g_vt_radio) return false;
    __try {
        const uintptr_t base = game_base();
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
        const auto loop = game_ptr<const uint8_t*>(0x140549240);
        if (!loop || reinterpret_cast<uintptr_t>(loop) < base ||
            reinterpret_cast<uintptr_t>(loop) + radio_phase::tail_offset + radio_phase::tail_size > end) return false;
        const uint8_t* call = loop + radio_phase::call_offset;
        if (*call != 0xe8) return false;
        int32_t displacement = 0;
        memcpy(&displacement, call + 1, sizeof displacement);
        const uintptr_t mixer = reinterpret_cast<uintptr_t>(call + 5) + displacement;
        const uintptr_t antenna = reinterpret_cast<const uintptr_t*>(g_vt_radio)[audited->antenna_slot];
        if (mixer < base || mixer > end || audited->mixer_bytes > end - mixer ||
            antenna < base || antenna > end || radio_phase::antenna_size > end - antenna) return false;
        return radio_phase::matches(*audited, loop + radio_phase::tail_offset,
                                    reinterpret_cast<const uint8_t*>(mixer), reinterpret_cast<const uint8_t*>(antenna));
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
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
    if (threads <= 0) threads = std::min(6, std::max(1, static_cast<int>(std::thread::hardware_concurrency()) - 2));
    g_threads = std::max(0, threads - 1); // the update thread takes part
    if (g_mode == kParallel && g_threads == 0) g_mode = kGrouped;

    // every address the patches below write at or jump to, before the first write
    g_server = dedicated_server();
    uintptr_t loop_patch = 0, loop_body = 0, loop_done = 0, ray_load = 0;
    uint8_t ray_reg = 0xC6; // mov rsi, rax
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
    g_group_radios = GetPrivateProfileIntW(L"vehicle_logic", L"group_radios", 1, ini.c_str()) != 0;
    g_vt_radio = native_find_vtable("c_scene_vehicle_component_rx");
    // [multithreading] radio (the old hidden [vehicle_logic] radio_phase_parallel only when that key is missing)
    if (mt_area(L"radio", static_cast<int>(GetPrivateProfileIntW(L"vehicle_logic", L"radio_phase_parallel", 0, ini.c_str())))) {
        g_radio_native_phase = verified_radio_phase();
        g_group_radios = !g_radio_native_phase;
        swlog(g_radio_native_phase ?
              "vehicle logic: native radio phase verified; independent antenna vehicles run in parallel; serial signal exchange retained" :
              "vehicle logic: native radio phase could not be verified; antenna vehicles remain grouped");
    }
    // [trains] enabled: antenna vehicles run apart on a build whose native radio phase verifies (as with radio=1), so an
    // antenna on a carriage doesn't keep a train whole; otherwise they stay grouped (train_shared_keys keeps them in one
    // chunk).
    if (g_train_enabled && g_group_radios && !g_radio_native_phase && g_vt_radio) {
        g_radio_native_phase = verified_radio_phase();
        if (g_radio_native_phase) {
            g_group_radios = false;
            swlog("vehicle logic: [trains] enabled: native radio phase verified; antenna vehicles run in parallel as with [multithreading] radio=1");
        }
    }
    if (!g_group_radios && !g_radio_native_phase) {
        swlog("vehicle logic: antenna grouping disabled without a verified native radio phase ([vehicle_logic] group_radios=0)");
    } else if (!g_vt_radio && g_mode >= kGrouped) {
        // No way to tell which vehicles talk over radio: units would run them apart. One thread in list order instead.
        swlog("vehicle logic: the radio antenna class wasn't found on this build; running serial (the game's order on one thread)"
              " instead of %s",
              g_mode == kParallel ? "parallel" : "grouped");
        g_mode = kSerial;
    }
    g_posted.reserve(8192);

    uint8_t* mem = alloc_near(game_base(), 256 * 1024); // ~670 sink stubs of 112 bytes
    if (!mem) {
        swlog("vehicle logic: no memory within 2 GB of the game; off");
        return true;
    }
    uint8_t* p = g_server ? make_server_loop_stub(mem, loop_done, loop_body) : make_loop_stub(mem, loop_done, loop_body);
    uint8_t* loop_stub = mem;

    if (g_mode >= kGrouped) {
        const uint8_t* ray = reinterpret_cast<const uint8_t*>(ray_load);
        if (GetPrivateProfileIntW(L"vehicle_logic", L"parallel_raycasts", 1, ini.c_str()) && ray &&
            (g_server || memcmp(ray, kRayStackBytes, 7) == 0)) {
            uint8_t* stub = p;
            p = make_ray_stub(p, ray_reg);
            int64_t rr = reinterpret_cast<intptr_t>(stub) - static_cast<intptr_t>(ray_load + 5);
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
        g_post_stub = p;
        p = make_post_stub(p);
        int hooked = 0, skipped = 0, gone = 0, server_listed = 0, server_dup = 0;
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
            uint8_t* stub = p;
            p = make_sink_stub(p, i, &g_tramps[i]);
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
    }

    if (g_server && !hook_address(live(kVehicleFn), reinterpret_cast<void*>(&srv_vehicle_fn), reinterpret_cast<void**>(&g_srv_vehicle_fn))) {
        swlog("vehicle logic: the server's vehicle function couldn't be hooked; off");
        return true;
    }
    // jmp rel32 at the loop start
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
    if (g_server && g_z33_mode != kOff) {
        // its loop reads frame values that aren't the function's arguments (the server's frame has other offsets)
        swlog("zone 0x33: not ported to dedicated servers yet; its loop stays serial");
        g_z33_mode = kOff;
    }
    if (g_z33_mode != kOff) {
        const uint8_t* z33_site = reinterpret_cast<const uint8_t*>(live(kZ33Patch));
        g_body_pass = reinterpret_cast<BodyPass_t>(live(kBodyPass));
        g_water = reinterpret_cast<Water_t>(live(kWaterSample));
        g_grow32 = reinterpret_cast<Grow_t>(live(kRingGrow32));
        LARGE_INTEGER fq, q0, q1;
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&q0);
        uint64_t c0 = __rdtsc();
        Sleep(20);
        QueryPerformanceCounter(&q1);
        g_cyc_per_ms = double(__rdtsc() - c0) / (double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(fq.QuadPart));
        uint8_t* z33_stub = p;
        int64_t zr = reinterpret_cast<intptr_t>(z33_stub) - static_cast<intptr_t>(live(kZ33Patch) + 5);
        // its loop after the patched bytes: the audited loop with loop 0x32's vehicle flag, calling the body pass and the
        // water sampling it stands in for (vehicle_loop::decode_zone33)
        uintptr_t pass_call = 0, water_call = 0;
        const char* z33_why = !z33_site || memcmp(z33_site, kZ33Bytes, sizeof kZ33Bytes) != 0 ? "its first instructions differ"
                              : live(kZ33Body) != live(kZ33Patch) + sizeof kZ33Bytes ||
                                      live(kZ33Done) - live(kZ33Body) != sizeof vehicle_loop::kZone33
                                  ? "its loop isn't the audited loop's length"
                                  : vehicle_loop::decode_zone33(reinterpret_cast<const uint8_t*>(live(kZ33Body)), sizeof vehicle_loop::kZone33,
                                                                live(kZ33Body), g_lay, &pass_call, &water_call);
        if (!z33_why && (pass_call != reinterpret_cast<uintptr_t>(g_body_pass) || water_call != reinterpret_cast<uintptr_t>(g_water)))
            z33_why = "it calls other functions";
        if (z33_why || !g_body_pass || !g_water || !g_grow32 || zr < INT32_MIN || zr > INT32_MAX) {
            swlog("zone 0x33: not the expected code (%s, or out of jump range); its loop stays serial", z33_why ? z33_why : "missing calls");
            g_z33_mode = kOff;
        } else {
            p = make_z33_stub(p, live(kZ33Done), live(kZ33Body));
            FlushInstructionCache(GetCurrentProcess(), z33_stub, p - z33_stub);
            uint8_t zj[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90}; // jmp stub; nop; nop
            int32_t z32 = static_cast<int32_t>(zr);
            memcpy(zj + 1, &z32, 4);
            DWORD zold;
            if (VirtualProtect(reinterpret_cast<void*>(live(kZ33Patch)), 7, PAGE_EXECUTE_READWRITE, &zold)) {
                memcpy(reinterpret_cast<void*>(live(kZ33Patch)), zj, 7);
                VirtualProtect(reinterpret_cast<void*>(live(kZ33Patch)), 7, zold, &zold);
                FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(live(kZ33Patch)), 7);
                swlog("zone 0x33: loop 1 %s on vehicle logic's units (\"zone 0x33 5s\" lines)",
                      g_z33_mode == kParallel ? "parallel (the +0x50 list calls run serially after)" : "grouped (one thread, wrappers on)");
            } else {
                g_z33_mode = kOff;
            }
        }
    }

    if (g_mode == kParallel) {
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
    if (!g_lod_logic || !out || !*game_ptr<const volatile uint8_t*>(kIsHost)) return 0;
    std::lock_guard<std::mutex> lock(g_set_mu);
    if (!g_pub_ms || GetTickCount() - g_pub_ms > 1000 || !g_pub.mode) return 0;
    return far_logic::set_encode(g_pub, out, cap);
}

extern "C" __declspec(dllexport) void __cdecl swml_lod_net_client_payload(const uint8_t* data, uint32_t size)
{
    if (!g_lod_logic || !data || *game_ptr<const volatile uint8_t*>(kIsHost)) return;
    far_logic::FarSet set;
    if (!far_logic::set_decode(data, size, set)) return;
    std::lock_guard<std::mutex> lock(g_set_mu);
    g_recv = std::move(set);
    g_recv_ms = GetTickCount() | 1u;
}

extern "C" __declspec(dllexport) bool __cdecl swml_register_vehicle_aero_observer(uint32_t version, VehicleAeroObserver observer)
{
    if (version != kVehicleAeroObserverVersion || !g_aero_observer_ready.load(std::memory_order_acquire)) return false;
    if (!observer) { g_aero_observer.store(nullptr, std::memory_order_release); return true; }
    VehicleAeroObserver expected = nullptr;
    return g_aero_observer.compare_exchange_strong(expected, observer, std::memory_order_acq_rel) || expected == observer;
}
