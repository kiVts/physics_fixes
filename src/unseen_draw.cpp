
#include "unseen_draw_core.h"
#include "unseen_draw_shapes.h"
#include "unseen_draw_stubs.h"
#include "mt_settings.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

using namespace unseen;
namespace S = unseen_shapes;

constexpr uintptr_t kRenderPrep = 0x1406bb400;
constexpr uintptr_t kLoopEntry = 0x1406c797c, kLoopExit = 0x1406c97a8; // its vehicle loop (render_mt.cpp)
constexpr uintptr_t kCamBuild = 0x140717460;                       // camera controller: builds the four cameras
constexpr uintptr_t kCamStatus = 0x140719180;                      // camera controller: status event to logic

int g_mode = 0;
uint64_t g_period_ms = 45000;
Params g_par;
bool g_ready = false;           // installed

// what the code says
struct Layout : CodeLayout {
    uint32_t cams[4] = {}; // the controller's cameras
    int ncams = 0;
} g_L;

double now_s()
{
    static const double inv = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return double(q.QuadPart) * inv;
}

// a value one thread publishes and others read whole (sequence lock; readers retry)
template <class T> struct Seq {
    std::atomic<uint32_t> seq{0};
    T v{};
    void put(const T& x)
    {
        const uint32_t q = seq.load(std::memory_order_relaxed);
        seq.store(q + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        v = x;
        seq.store(q + 2, std::memory_order_release);
    }
    bool get(T& out) const
    {
        for (int tries = 0; tries < 8; tries++) {
            const uint32_t a = seq.load(std::memory_order_acquire);
            if (a & 1) {
                _mm_pause();
                continue;
            }
            out = v;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_relaxed) == a) return a != 0;
        }
        return false;
    }
};

// --- the main thread's cameras (camera status event, every frame) ------------------------------------------------------
struct RtSnap {
    double t = 0;
    int n = 0;
    FrameCam cam[4] = {};
    float fov_ctrl = 0;
    double aspect = NAN;                       // the renderer's, which the main cull uses (NaN: not seen yet)
    double omega = INFINITY, speed = INFINITY; // the frames' fastest recent turn and move (FrameMotion)
};
Seq<RtSnap> g_rt;
using CamStatus_t = void(__fastcall*)(void*, void*);
CamStatus_t g_orig_status = nullptr;
using CamBuild_t = void(__fastcall*)(void*, void*, float, uint64_t);
CamBuild_t g_orig_build = nullptr;
std::atomic<uintptr_t> g_renderer{0}; // the camera build's renderer (main thread, every frame, before the status event)
FrameMotion g_motion; // main thread only

// the newest main-view packet's cover (published at its tick's end), against which every frame is checked
struct Published {
    bool armed = false;
    Cover k;
    double t = 0;
};
Seq<Published> g_pub;
std::atomic<double> g_frames_cool{-1};                       // the frames' cool-down (a frame past its packet's cover)
std::atomic<uint64_t> g_frames_seen{0}, g_frames_past{0};    // frames checked against a cover younger than 2 s; past it
std::atomic<double> g_last_prep{-1};                         // the last tick begun at render_mt's loop entry (any list)
void watch_active(double t);                                 // main thread: says when the install is inert

bool read_frame(const uint8_t* c, RtSnap& s)
{
    __try {
        for (int i = 0; i < g_L.ncams; i++) {
            const uint8_t* cam = c + g_L.cams[i];
            const double* m = reinterpret_cast<const double*>(cam + 8);
            for (int k = 0; k < 3; k++) s.cam[i].fwd[k] = m[8 + k], s.cam[i].pos[k] = m[12 + k];
            s.cam[i].fov = *reinterpret_cast<const float*>(cam + g_L.camfov);
        }
        s.n = g_L.ncams;
        s.fov_ctrl = *reinterpret_cast<const float*>(c + g_L.fovc);
        if (const uintptr_t r = g_renderer.load(std::memory_order_relaxed)) s.aspect = *reinterpret_cast<const float*>(r + g_L.app_aspect);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

void capture_cams(const uint8_t* c)
{
    RtSnap s;
    if (!read_frame(c, s)) return;
    s.t = now_s();
    watch_active(s.t);
    g_motion.add(s.t, s.cam, s.n, g_par);
    s.omega = g_motion.omega_max(s.t, g_par), s.speed = g_motion.speed_max(s.t, g_par);
    g_rt.put(s);
    // this frame against the newest packet's cover: past it, that packet's skipped bodies may be missing here
    Published pb;
    if (!g_pub.get(pb) || !pb.armed) return;
    bool covered = true;
    for (int i = 0; i < s.n; i++) covered = covered && frame_covered(s.cam[i], s.aspect, pb.k);
    if (s.t - pb.t < 2) {
        g_frames_seen.fetch_add(1, std::memory_order_relaxed);
        if (!covered) g_frames_past.fetch_add(1, std::memory_order_relaxed);
    }
    if (!covered && g_frames_cool.load(std::memory_order_relaxed) < s.t + g_par.cool_s)
        g_frames_cool.store(s.t + g_par.cool_s, std::memory_order_relaxed);
}

void __fastcall status_detour(void* controller, void* events)
{
    if (controller) capture_cams(static_cast<const uint8_t*>(controller));
    g_orig_status(controller, events);
}

// the camera build (controller, renderer, alpha, flag byte): only its renderer is kept, for the aspect it holds
void __fastcall build_detour(void* controller, void* renderer, float alpha, uint64_t extra)
{
    g_renderer.store(reinterpret_cast<uintptr_t>(renderer), std::memory_order_relaxed);
    g_orig_build(controller, renderer, alpha, extra);
}

// --- per tick ------------------------------------------------------------------------------------------------------------
enum NotArmed { kNaFrames, kNaCamera, kNaSpots, kNaPrev, kNaWindow, kNaHitch, kNaStale, kNaCount };
const char* const kNaNames[] = {"no recent frame", "camera", "spots", "previous tick", "aspect", "hitch", "stale"};

struct Ctx {
    bool armed = false, skipping = false;
    View view;
    std::vector<Box> spots;
    Cover cover;
} g_ctx;

std::vector<Box> g_prev_spots;
Pace g_pace;
double g_prev_cam[16];
bool g_prev_cam_ok = false;
WindowMax g_fov_win, g_aspect_win; // the frames' widest FOV and aspect over Params::fov_window_s

struct Stats {
    uint64_t preps = 0, armed = 0, other_views = 0, na[kNaCount] = {}, spots = 0;
    double cone = 0, fov = 0, aspect = 0, turn = 0, slack = 0, hold = 0, omega = 0, hold_max = 0, omega_max = 0;
    uint64_t on_preps = 0;
    float cam_fov[4] = {}, cam_angle[4] = {}, cam_dist[4] = {}; // largest per controller camera (which one is the view)
} g_st;

uint64_t g_tsc_per_ms = 3000000;

bool main_view(uintptr_t list) { return main_view_flags(*reinterpret_cast<const uint32_t*>(list + g_L.flags)); }

struct Mem {
    bool read(uint64_t a, void* out, size_t n) const
    {
        std::memcpy(out, reinterpret_cast<const void*>(a), n);
        return true;
    }
};

bool read_spots_seh(uintptr_t list, std::vector<Box>& out)
{
    __try {
        return read_spot_ring(Mem{}, list, g_L.spot_queue, g_L.spot_rec, g_L.spot_box, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool read_spots(uintptr_t list, std::vector<Box>& out)
{
    const size_t n = out.size();
    if (read_spots_seh(list, out)) return true;
    out.resize(n);
    return false;
}

// --- counters (per participant thread) ----------------------------------------------------------------------------------
#pragma warning(push)
#pragma warning(disable : 4324) // padded to its own cache line on purpose
struct alignas(64) Slot {
    uint64_t verdict[kVerdicts];
    uint64_t skipped, unarmed, other; // other: bodies of other views (camera monitors, editors), never touched
    uint64_t b1[2], b2[2]; // block cycles: [1] bodies the rule would skip, [0] the others
    uint64_t decide;       // cycles deciding
};
#pragma warning(pop)
constexpr int kSlots = 32;
Slot g_slots[kSlots];

// every 2 s on the main thread: bodies went through the stubs but no tick began at render_mt's loop entry for a while
// (its loop isn't running ours: nothing is armed or skipped), said once, and once again when it comes back
void watch_active(double t)
{
    static double next = 0;
    static uint64_t bodies_then = 0;
    static bool inactive = false;
    if (t < next) return;
    next = t + 2;
    uint64_t bodies = 0;
    for (const Slot& x : g_slots) {
        bodies += x.unarmed + x.other;
        for (int k = 0; k < kVerdicts; k++) bodies += x.verdict[k];
    }
    const bool ran = bodies != bodies_then;
    bodies_then = bodies;
    const double last = g_last_prep.load(std::memory_order_relaxed);
    if (!inactive && prep_missing(ran, t, last, g_par.inactive_s)) {
        inactive = true;
        swlog("unseen far: inactive (render prep draws vehicles, but its loop entry hasn't begun a tick for %.0f s: render_mt's "
              "loop isn't running it; nothing is skipped)", g_par.inactive_s);
    } else if (inactive && last >= 0 && t - last < 2) {
        inactive = false;
        swlog("unseen far: active again (render prep's loop entry begins its ticks)");
    }
}
Slot g_slots_last; // sums at the last log
std::atomic<int> g_next_slot{0};
thread_local int tl_slot = -1;
Slot& slot()
{
    if (tl_slot < 0) tl_slot = std::min(kSlots - 1, g_next_slot.fetch_add(1));
    return g_slots[tl_slot];
}

struct Tl {
    uint64_t body = 0, ta = 0, tb = 0;
    uint8_t skip = 0, would = 0;
};
thread_local Tl tl;

Verdict judge(uint64_t body, uintptr_t frame)
{
    const double* m = reinterpret_cast<const double*>(frame + g_L.mat);
    for (int i = 0; i < 16; i++)
        if (!std::isfinite(m[i])) return kBad;
    if (origin_near(m, g_ctx.view)) return kNear; // most near bodies: no walk
    Mem mem;
    Walker<Mem> w{mem, g_L.walk};
    bool ok = false;
    __try {
        ok = w.run(body, true, true);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (!ok) return kBad;
    if (!w.boxes) return kEmpty;
    Box wb;
    if (!transform_box(m, w.u, wb)) return kBad;
    return decide(wb, g_ctx.view);
}

} // namespace

// --- render_mt.cpp's loop entry / end (update thread) -------------------------------------------------------------------
void unseen_prep_begin(uintptr_t list)
{
    if (!g_ready) return;
    g_last_prep.store(now_s(), std::memory_order_relaxed);
    g_ctx.armed = false;
    if (!list || !main_view(list)) {
        g_st.other_views++;
        return;
    }
    g_st.preps++;
    const double t = now_s();
    const uint64_t now = GetTickCount64();
    // how long the last packet was on screen, this one's hold, and whether this tick may skip at all
    const PaceVerdict pace = g_pace.begin(t, g_par, g_frames_cool.load(std::memory_order_relaxed));
    ViewInput in;
    std::memcpy(in.cam, reinterpret_cast<const void*>(list + g_L.cam), sizeof in.cam);
    // this tick's camera against the last main-view tick's (every tick)
    if (g_prev_cam_ok) camera_turn(g_prev_cam, in.cam, in.turn, in.move);
    else in.turn = 10; // unknown: refused below
    std::memcpy(g_prev_cam, in.cam, sizeof g_prev_cam);
    g_prev_cam_ok = true;
    // the frames' cameras: FOV (the widest of the window, so zooming out shows nothing late), how far they are ahead
    // of this tick's camera, and how fast they turn and move
    RtSnap rt;
    Lead lead;
    if (!g_rt.get(rt) || !(t - rt.t < 0.5) || !frames_lead(rt.cam, rt.n, rt.fov_ctrl, in.cam, lead)) {
        g_st.na[kNaFrames]++;
        return;
    }
    for (int i = 0; i < rt.n; i++) {
        const double ang = angle_between(rt.cam[i].fwd, in.cam + 8), dist = len(v3(rt.cam[i].pos) - v3(in.cam + 12));
        g_st.cam_fov[i] = std::max(g_st.cam_fov[i], rt.cam[i].fov), g_st.cam_angle[i] = std::max(g_st.cam_angle[i], float(ang)),
        g_st.cam_dist[i] = std::max(g_st.cam_dist[i], float(dist));
    }
    g_fov_win.add(t, lead.fov);
    in.fov_v = g_fov_win.max(t);
    in.lead_angle = lead.angle, in.lead_move = lead.move;
    in.hold = g_pace.hold, in.omega = rt.omega, in.speed = rt.speed;
    // the main cull's aspect: the renderer's (as the frames saw it), or the list's own when it carries one
    double aspect = rt.aspect;
    if (*reinterpret_cast<const uint8_t*>(list + g_L.aspect_flag)) aspect = maxn(aspect, *reinterpret_cast<const float*>(list + g_L.aspect_list));
    if (!(aspect > 0.2 && aspect < 8)) {
        g_st.na[kNaWindow]++;
        return;
    }
    g_aspect_win.add(t, aspect);
    in.aspect = g_aspect_win.max(t);
    // (the windows above are fed every tick, so a zoom during a cool-down still counts after it)
    if (pace != kPaceOk) {
        g_st.na[pace == kPaceHitch ? kNaHitch : pace == kPaceStale ? kNaStale : kNaPrev]++;
        return;
    }
    const float* lr = reinterpret_cast<const float*>(list + g_L.light);
    {
        const double r0[3] = {lr[0], lr[1], lr[2]}, r1[3] = {lr[3], lr[4], lr[5]}, r2[3] = {lr[6], lr[7], lr[8]};
        in.light_ok = orthonormal(r0, r1, r2, 1e-2);
        in.light = {r2[0], r2[1], r2[2]};
    }
    in.aux_size = *reinterpret_cast<const float*>(list + g_L.aux_size);
    // the rain ortho's rotation must be a rotation too (its offset is read from the same setup code)
    {
        const float* a = reinterpret_cast<const float*>(list + g_L.aux_rot);
        const double r0[3] = {a[0], a[1], a[2]}, r1[3] = {a[3], a[4], a[5]}, r2[3] = {a[6], a[7], a[8]};
        if (!orthonormal(r0, r1, r2, 1e-2)) in.aux_size = 1e9; // refused below
    }
    g_ctx.spots = g_prev_spots;
    if (!read_spots(list, g_ctx.spots)) { // this tick's spots so far (characters' lights, before the vehicles)
        g_st.na[kNaSpots]++;
        return;
    }
    in.spots = g_ctx.spots.data();
    in.nspots = int(g_ctx.spots.size());
    View v;
    if (!build_view(in, g_par, v)) {
        g_st.na[kNaCamera]++;
        return;
    }
    g_ctx.view = v;
    g_ctx.view.spots = g_ctx.spots.data();
    g_ctx.cover = cover_of(v, g_par);
    g_ctx.armed = true;
    g_ctx.skipping = g_mode == 1 || (g_mode == 2 && (now / g_period_ms) % 2 == 0);
    g_st.armed++;
    g_st.on_preps += g_ctx.skipping;
    g_st.spots += g_ctx.spots.size();
    g_st.cone += v.cone, g_st.fov += in.fov_v, g_st.aspect += in.aspect, g_st.turn += in.turn + in.lead_angle, g_st.slack += v.slack;
    g_st.hold += in.hold, g_st.omega += std::min(in.omega, 100.0);
    g_st.hold_max = std::max(g_st.hold_max, in.hold), g_st.omega_max = maxn(g_st.omega_max, in.omega);
}

void unseen_prep_end(uintptr_t list)
{
    if (!g_ready || !list || !main_view(list)) return;
    g_prev_spots.clear();
    if (read_spots(list, g_prev_spots)) g_pace.end(now_s()); // else the next tick doesn't skip
    // the frames are checked against this packet's cover from now on (armed or not)
    Published pb;
    pb.armed = g_ctx.armed, pb.k = g_ctx.cover, pb.t = now_s();
    g_pub.put(pb);
    g_ctx.armed = false;
    static uint64_t last = 0;
    const uint64_t now = GetTickCount64();
    if (!last) last = now;
    if (now - last < 5000) return;
    last = now;
    Slot s{}, d{};
    for (const Slot& x : g_slots) {
        for (int k = 0; k < kVerdicts; k++) s.verdict[k] += x.verdict[k];
        s.skipped += x.skipped, s.unarmed += x.unarmed, s.other += x.other, s.decide += x.decide;
        for (int k = 0; k < 2; k++) s.b1[k] += x.b1[k], s.b2[k] += x.b2[k];
    }
    for (int k = 0; k < kVerdicts; k++) d.verdict[k] = s.verdict[k] - g_slots_last.verdict[k];
    d.skipped = s.skipped - g_slots_last.skipped, d.unarmed = s.unarmed - g_slots_last.unarmed, d.decide = s.decide - g_slots_last.decide;
    d.other = s.other - g_slots_last.other;
    for (int k = 0; k < 2; k++) d.b1[k] = s.b1[k] - g_slots_last.b1[k], d.b2[k] = s.b2[k] - g_slots_last.b2[k];
    g_slots_last = s;
    const double t = double(std::max<uint64_t>(1, g_st.preps)), a = double(std::max<uint64_t>(1, g_st.armed));
    const double ms = double(g_tsc_per_ms);
    uint64_t bodies = d.unarmed;
    for (int k = 0; k < kVerdicts; k++) bodies += d.verdict[k];
    char na[160] = "";
    int o = 0;
    for (int k = 0; k < kNaCount; k++)
        if (g_st.na[k]) o += snprintf(na + o, sizeof na - o, "%s%s %llu", o ? ", " : "", kNaNames[k], (unsigned long long)g_st.na[k]);
    constexpr double kDeg = 180 / 3.14159265358979323846;
    static uint64_t seen_last = 0, past_last = 0;
    const uint64_t seen = g_frames_seen.load(std::memory_order_relaxed), past = g_frames_past.load(std::memory_order_relaxed);
    const uint64_t d_seen = seen - seen_last, d_past = past - past_last;
    seen_last = seen, past_last = past;
    char cams[200] = "";
    int co = 0;
    for (int i = 0; i < g_L.ncams; i++)
        co += snprintf(cams + co, sizeof cams - co, "%s+0x%x %.0f deg / %.1f deg / %.1f m", i ? ", " : "", g_L.cams[i],
                       g_st.cam_fov[i] * kDeg, g_st.cam_angle[i] * kDeg, g_st.cam_dist[i]);
    swlog("unseen far 5s: %s, phase %s, %llu main-view ticks (%llu armed, %llu skipping; not armed: %s), %.1f bodies per tick: "
          "skipped %.1f, would skip %.1f, kept by near %.1f, view %.1f, sun %.1f, spot %.1f, empty %.1f, bad %.1f, unarmed %.1f "
          "(other views %.1f); "
          "mesh blocks %.3f + %.3f ms/tick (would-skip bodies' share %.3f + %.3f), deciding %.3f ms/tick; %.1f spot boxes, "
          "cone %.1f deg (fov %.1f, aspect %.2f, turn %.2f deg/tick), slack %.1f m; hold %.0f ms (longest %.0f), frames' turn "
          "%.0f deg/s (fastest %.0f); frames past their packet's cover %llu of %llu; frames' cameras (largest FOV / off this "
          "tick's view / away): %s",
          g_mode == 1 ? "on" : g_mode == 2 ? "A/B" : "count only",
          g_mode == 1 || (g_mode == 2 && (now / g_period_ms) % 2 == 0) ? "ON" : "off",
          (unsigned long long)g_st.preps, (unsigned long long)g_st.armed, (unsigned long long)g_st.on_preps, o ? na : "none",
          bodies / t, d.skipped / t, d.verdict[kSkip] / t, d.verdict[kNear] / t, d.verdict[kView] / t, d.verdict[kSun] / t,
          d.verdict[kSpot] / t, d.verdict[kEmpty] / t, d.verdict[kBad] / t, d.unarmed / t, d.other / t,
          (d.b1[0] + d.b1[1]) / ms / t, (d.b2[0] + d.b2[1]) / ms / t, d.b1[1] / ms / t, d.b2[1] / ms / t, d.decide / ms / t,
          g_st.spots / a, g_st.cone / a * kDeg, g_st.fov / a * kDeg, g_st.aspect / a, g_st.turn / a * kDeg, g_st.slack / a,
          g_st.hold / a * 1000, g_st.hold_max * 1000, g_st.omega / a * kDeg, std::min(g_st.omega_max, 1e5) * kDeg,
          (unsigned long long)d_past, (unsigned long long)d_seen, cams);
    g_st = Stats{};
}

// --- the stubs' calls (any participant thread) -----------------------------------------------------------------------
// block 1's entry: 1 = skip both blocks of this body
extern "C" uint64_t __fastcall unseen_block1(uint64_t body, uintptr_t frame, uintptr_t list)
{
    Slot& s = slot();
    const uint64_t t0 = __rdtsc();
    tl.body = body, tl.ta = t0, tl.tb = 0, tl.skip = 0, tl.would = 0;
    if (!main_view(list)) {
        s.other++;
        return 0;
    }
    if (!g_ctx.armed) {
        s.unarmed++;
        return 0;
    }
    const Verdict v = judge(body, frame);
    s.verdict[v]++;
    tl.would = v == kSkip;
    tl.skip = tl.would && g_ctx.skipping;
    s.skipped += tl.skip;
    const uint64_t t1 = __rdtsc();
    s.decide += t1 - t0;
    tl.ta = t1;
    return tl.skip;
}

// block 2's entry (block 1 ended): 1 = skip block 2
extern "C" uint64_t __fastcall unseen_block2(uint64_t body)
{
    if (tl.body != body) return 0;
    const uint64_t t = __rdtsc();
    slot().b1[tl.would] += t - tl.ta;
    tl.tb = t;
    return tl.skip;
}

// block 2's end
extern "C" void __fastcall unseen_block2_end(uint64_t body)
{
    if (tl.body != body || !tl.tb) return;
    slot().b2[tl.would] += __rdtsc() - tl.tb;
    tl.body = 0;
}

namespace {

// --- install -------------------------------------------------------------------------------------------------------------
uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(gran - 1);
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
                return static_cast<uint8_t*>(p);
        }
    return nullptr;
}

bool write_jump(uint8_t* site, size_t n, const uint8_t* to)
{
    const int64_t rel = reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX || n < 5) return false;
    uint8_t code[16];
    code[0] = 0xE9;
    const int32_t r = int32_t(rel);
    std::memcpy(code + 1, &r, 4);
    for (size_t i = 5; i < n; i++) code[i] = 0x90;
    DWORD old;
    if (!VirtualProtect(site, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(site, code, n); // mod init: before the game's loop runs
    VirtualProtect(site, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, n);
    return true;
}

// the unique place in [lo, hi) where a shape matches, or 0
uintptr_t find_in(uintptr_t lo, uintptr_t hi, const uint8_t* bytes, const uint8_t* mask, size_t n)
{
    uintptr_t found = 0;
    for (uintptr_t p = lo; p + n <= hi; p++)
        if (shape_match(reinterpret_cast<const uint8_t*>(p), bytes, mask, n)) {
            if (found) return 0;
            found = p;
        }
    return found;
}

uintptr_t call_target(uintptr_t call_at)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(call_at);
    return p[0] == 0xE8 ? call_at + 5 + intptr_t(i32_at(p + 1)) : 0;
}

bool fail(const char* what)
{
    swlog("unseen far: off (%s isn't the expected code on this game build)", what);
    return true;
}

bool install()
{
    g_mode = std::min(3, int(GetPrivateProfileIntW(L"render", L"unseen_far", 0, settings_ini())));
    if (g_mode <= 0) return true;
    if (dedicated_server()) return true;
    {
        // the tick's view is built at render_mt.cpp's loop entry and its spots kept at its merge
        wchar_t pm[32];
        GetPrivateProfileStringW(L"render", L"parallel_prep", L"parallel", pm, 32, settings_ini());
        if (!mt_area(L"rendering") || (_wcsicmp(pm, L"single") && _wcsicmp(pm, L"parallel"))) {
            swlog("unseen far: off (it needs render prep's loop machinery: [render] parallel_prep=single or parallel)");
            return true;
        }
    }
    g_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"render", L"unseen_far_period_s", 45, settings_ini()));
    g_par.near_m = std::max(100u, GetPrivateProfileIntW(L"render", L"unseen_far_near_m", 250, settings_ini()));
    g_par.margin_deg = std::max(5u, GetPrivateProfileIntW(L"render", L"unseen_far_margin_deg", 20, settings_ini()));
    g_fov_win.reset(g_par.fov_window_s);
    g_aspect_win.reset(g_par.fov_window_s);
    g_pace = Pace(g_par.hold_window_s);
    g_motion = FrameMotion(g_par.omega_window_s);

    const uintptr_t prep = game_live(kRenderPrep), entry = game_live(kLoopEntry), exit = game_live(kLoopExit);
    if (!prep || !entry || !exit || !(prep < entry && entry < exit && exit - entry < 0x10000)) return fail("render prep's vehicle loop");
    // the per-body code
    const uintptr_t blk = find_in(entry, exit, S::kBlockBytes, S::kBlockMask, sizeof S::kBlockBytes);
    if (!blk) return fail("the per-body mesh code");
    const uint8_t* b = reinterpret_cast<const uint8_t*>(blk);
    // the ring helpers' code at one call each, and every other call of the block reaching the same callee as the
    // audited builds' calls of its group (so each list walks its rings through those helpers)
    for (const S::Helper& h : S::kHelpers) {
        const uintptr_t t = call_target(blk + h.call_at);
        if (!t || std::memcmp(reinterpret_cast<const void*>(t), h.code, h.size) != 0) return fail("a ring helper");
    }
    if (!calls_consistent(b, blk, S::kCalls)) return fail("the per-body code's calls");
    if (!read_block<S::Block>(b, g_L)) return fail("the mesh lists");
    if (!read_strides(reinterpret_cast<const uint8_t*>(call_target(blk + S::kHelpers[S::kDeref58].call_at)),
                      reinterpret_cast<const uint8_t*>(call_target(blk + S::kHelpers[S::kDeref60].call_at)), g_L.walk))
        return fail("block 2's element helpers");
    // render prep's setup: camera, light, rain ortho
    const uintptr_t setup = find_in(prep, entry, S::kSetupBytes, S::kSetupMask, sizeof S::kSetupBytes);
    const uintptr_t light = find_in(prep, entry, S::kLightBytes, S::kLightMask, sizeof S::kLightBytes);
    if (!setup || !light) return fail("render prep's setup");
    read_setup(reinterpret_cast<const uint8_t*>(setup), g_L);
    read_light(reinterpret_cast<const uint8_t*>(light), g_L);
    // the spot push: a call in the vehicle loop
    uintptr_t spot = 0;
    for (uintptr_t p = entry; p + 5 <= exit && !spot; p++) {
        const uintptr_t t = call_target(p);
        // a function's start (.pdata; an E8 byte inside another instruction points anywhere): the shape runs on through
        // its chained fragments, within .text
        uintptr_t f0 = 0, f1 = 0;
        if (t && native_function_bounds(t, &f0, &f1) && f0 == t &&
            shape_match(reinterpret_cast<const uint8_t*>(t), S::kSpotBytes, S::kSpotMask, sizeof S::kSpotBytes))
            spot = t;
    }
    if (!spot || !read_spot(reinterpret_cast<const uint8_t*>(spot), g_L)) return fail("the spot light push");
    // the camera controller: the FOV copy (unique in .text on every build since the original), and the four cameras
    // built through the function holding it
    const uintptr_t send = native_find_pattern("8B 81 ?? ?? ?? ?? 49 8B C8 41 89 80 ?? ?? ?? ??");
    if (!send || !shape_match(reinterpret_cast<const uint8_t*>(send), S::kCamsendBytes, S::kCamsendMask, sizeof S::kCamsendBytes))
        return fail("the camera's FOV copy");
    read_camsend(reinterpret_cast<const uint8_t*>(send), g_L);
    // the aspect: the renderer's as the camera build hands it to each camera, the same field the main cull reads
    if (!read_send_aspect(reinterpret_cast<const uint8_t*>(send), g_L)) return fail("the camera's aspect");
    const uintptr_t cull = native_find_pattern(kCullAspectPattern);
    if (!cull || !read_cull_aspect(reinterpret_cast<const uint8_t*>(cull), g_L)) return fail("the main cull's aspect");
    // the view flags' meaning, from the list builder's own writes
    const uintptr_t main_w = native_find_pattern(kMainFlagsPattern), mon_w = native_find_pattern(kMonitorFlagsPattern);
    if (!main_w || !mon_w || !view_flag_writes(reinterpret_cast<const uint8_t*>(main_w), reinterpret_cast<const uint8_t*>(mon_w), g_L.flags))
        return fail("the render lists' view flags");
    const uintptr_t build = game_live(kCamBuild);
    if (!build) return fail("the camera build");
    for (uintptr_t p = build; p < build + 0x1800 && g_L.ncams < 4; p++) {
        const uint8_t* q = reinterpret_cast<const uint8_t*>(p);
        if (q[0] != 0x4C || q[1] != 0x8D || q[2] != 0x87 || std::memcmp(q + 7, "\x49\x8B\xD4\x48\x8B\xCF\xE8", 7) != 0) continue;
        const uintptr_t t = call_target(p + 13);
        if (t && t <= send && send < t + 0x400) g_L.cams[g_L.ncams++] = u32_at(q + 3);
    }
    if (g_L.ncams < 1) return fail("the camera build");
    // the three sites: unpatched by anyone else
    const uintptr_t site_a = blk + S::Block::kSiteA, site_b = blk + S::Block::kSiteB, site_c = blk + S::Block::kBlock2End;
    if (!game_code_unpatched(site_a, 14) || !game_code_unpatched(site_b, 14) || !game_code_unpatched(site_c, 7))
        return fail("render prep's mesh blocks (changed by another mod)");
    uint8_t* mem = alloc_near(game_base(), 4096);
    if (!mem) {
        swlog("unseen far: off (no memory within 2 GB of the game)");
        return true;
    }
    const Stubs st = build_stubs(mem, StubInput{site_a, blk + S::Block::kBlock1End, site_b, site_c,
                                                reinterpret_cast<const uint8_t*>(site_a), reinterpret_cast<const uint8_t*>(site_b),
                                                reinterpret_cast<const uint8_t*>(site_c), reinterpret_cast<uint64_t>(&unseen_block1),
                                                reinterpret_cast<uint64_t>(&unseen_block2), reinterpret_cast<uint64_t>(&unseen_block2_end)});
    FlushInstructionCache(GetCurrentProcess(), mem, st.end - mem);
    {
        LARGE_INTEGER f, q0, q1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&q0);
        const uint64_t t0 = __rdtsc();
        Sleep(20);
        QueryPerformanceCounter(&q1);
        const double ms = double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(f.QuadPart);
        if (ms > 0) g_tsc_per_ms = uint64_t(double(__rdtsc() - t0) / ms);
    }
    if (!hook_game(kCamBuild, reinterpret_cast<void*>(&build_detour), reinterpret_cast<void**>(&g_orig_build)))
        return fail("the camera build");
    if (!hook_game(kCamStatus, reinterpret_cast<void*>(&status_detour), reinterpret_cast<void**>(&g_orig_status)))
        return fail("the camera status event");
    if (!write_jump(reinterpret_cast<uint8_t*>(site_c), 7, st.c) || !write_jump(reinterpret_cast<uint8_t*>(site_b), 14, st.b) ||
        !write_jump(reinterpret_cast<uint8_t*>(site_a), 14, st.a)) {
        swlog("unseen far: patching render prep FAILED; off");
        return true;
    }
    g_ready = true;
    swlog("unseen far: %s (far bodies nobody can see skip their mesh pushes; main view only; works through render_mt's "
          "loop entry, an \"inactive\" line says when that doesn't run it; \"unseen far 5s\" lines; "
          "%d cameras, beyond %.0f m, view margin %.0f deg)",
          g_mode == 1 ? "on" : g_mode == 2 ? "A/B" : "count only", g_L.ncams, g_par.near_m, g_par.margin_deg);
    return true;
}

HookRegistrar reg{{"unseen far draw", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace
