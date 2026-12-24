
#include "connector_skip_core.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <intrin.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <utility>
#include <vector>

#pragma intrinsic(_ReturnAddress)

namespace {

constexpr uintptr_t kLinkRequest = 0x140547d10, kLink = 0x1403d19f0, kRelease = 0x140548050, kUnlink = 0x1403d1450,
                    kPass = 0x14054c050, kFindVehicle = 0x140549fc0;
constexpr size_t kPartner = 0x950, kAttracting = 0x971, kCountdown = 0x97c, kInputOn = 0x1b0, kInputBool = 0x1d0, kState = 0x8;
constexpr size_t kSceneXform = 0x18, kSceneVel = 0x98;
constexpr uintptr_t kBodyPass = 0x1404995b0;
size_t g_body_scene = 0;

using U = uint64_t;
using LinkReq_t = void(__fastcall*)(U, U, int, U, int, U);
using Link_t = void(__fastcall*)(U, U, U, U, U, U, U);
using Release_t = void(__fastcall*)(U, U, int, U);
using Unlink_t = void(__fastcall*)(uint8_t*, U);
using Pass_t = void(__fastcall*)(U, U, U, U);
using Find_t = uint8_t*(__fastcall*)(const uint8_t* table, int id);
LinkReq_t g_orig_req = nullptr;
Link_t g_orig_link = nullptr;
Release_t g_orig_release = nullptr;
Unlink_t g_orig_unlink = nullptr;
Pass_t g_orig_pass = nullptr;
Find_t g_find = nullptr;

constexpr uintptr_t kIsHost = 0x140ceb6ff;
const volatile uint8_t* g_is_host = nullptr;
int g_skip_mode = 0;        // [client] skip_connector_pass
uint64_t g_skip_period_ms = 60000;
bool g_log_on = true;       // [diagnostics] connector_log
uint64_t g_passes = 0, g_skipped = 0, g_pass_ticks = 0; // update thread only
double g_skip_win = 0;
int g_hc_mode = 0;
uint64_t g_hc_period_ms = 45000;
uint64_t g_hc_passes = 0, g_hc_skipped = 0, g_hc_ticks = 0;
double g_hc_win = 0;
struct RecordSums {
    uint64_t connectors = 0, allocated = 0, cap = 0, count = 0;
};
RecordSums g_hc_before, g_hc_after;
bool record_sums_raw(U list, RecordSums& out)
{
    __try {
        const uintptr_t data = *reinterpret_cast<const uintptr_t*>(list + 0x10);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(list + 0x18), head = *reinterpret_cast<const uint32_t*>(list + 0x1c),
                       n = *reinterpret_cast<const uint32_t*>(list + 0x20);
        if (!data || !cap || n > cap || n > 200000) return false;
        for (uint32_t i = 0; i < n; i++) {
            const uintptr_t c = *reinterpret_cast<const uintptr_t*>(data + size_t((head + i) % cap) * 8);
            if (!c) continue;
            out.connectors++;
            out.allocated += *reinterpret_cast<const uintptr_t*>(c + 0x9e8) != 0;
            out.cap += *reinterpret_cast<const uint32_t*>(c + 0x9f0);
            out.count += *reinterpret_cast<const uint32_t*>(c + 0x9f8);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool skip_now()
{
    return connector_skip::decide(g_skip_mode, g_is_host ? int(*g_is_host != 0) : -1, GetTickCount64(), g_skip_period_ms);
}

LARGE_INTEGER g_freq{};
double now_s()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / double(g_freq.QuadPart);
}

// The game calls all of these on the update thread; the lock only guards against a client message handler elsewhere.
SRWLOCK g_lock = SRWLOCK_INIT;
thread_local bool tl_linked = false;
thread_local int tl_release_id = 0;
thread_local bool tl_in_request = false;
uint64_t g_links_elsewhere = 0;
int g_elsewhere_logged = 0;
const uint8_t* g_table = nullptr;

std::set<std::pair<int, int>> g_linked_pairs, g_refused_pairs;
std::map<int, int> g_partner; // vehicle id -> the vehicle it was last linked with
uint64_t g_req = 0, g_links = 0, g_refused = 0, g_released = 0, g_torn = 0;
double g_win = 0;

struct Follow {
    int id;
    double t0;
    double pos0[3];
    int step; // 0: wait 1 s, 1: wait 3 s
};
std::vector<Follow> g_follow;

struct Pose {
    double pos[3];
    float vel[3];
};

bool vehicle_pose(int id, Pose& out)
{
    if (!g_table || !g_find || !g_body_scene) return false;
    __try {
        const uint8_t* v = g_find(g_table, id);
        if (!v) return false;
        const uint8_t* ring = *reinterpret_cast<const uint8_t* const*>(v + 8);
        if (!ring || !*reinterpret_cast<const uint32_t*>(ring + 0x10)) return false;
        auto data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), first = *reinterpret_cast<const uint32_t*>(ring + 0xc);
        if (!cap) return false;
        const uint8_t* body = data[first % cap];
        const uint8_t* so = body ? *reinterpret_cast<const uint8_t* const*>(body + g_body_scene) : nullptr;
        if (!so) return false;
        const double* m = reinterpret_cast<const double*>(so + kSceneXform);
        for (int i = 0; i < 3; i++) out.pos[i] = m[12 + i];
        memcpy(out.vel, so + kSceneVel, sizeof out.vel);
        return std::isfinite(out.pos[0]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int vehicle_state(int id)
{
    if (!g_table || !g_find) return -2;
    __try {
        const uint8_t* v = g_find(g_table, id);
        return v ? *reinterpret_cast<const int*>(v + 0x10) : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -3;
    }
}

struct ConnState {
    bool ok = false;
    uint8_t attracting = 0, on = 0, input_bool = 0;
    int countdown = 0, state = 0;
};

ConnState read_conn(const uint8_t* c)
{
    ConnState s;
    if (!c) return s;
    __try {
        s.attracting = c[kAttracting];
        s.on = c[kInputOn];
        s.input_bool = c[kInputBool];
        s.countdown = *reinterpret_cast<const int*>(c + kCountdown);
        s.state = *reinterpret_cast<const int*>(c + kState);
        s.ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return s;
}

const uint8_t* read_partner(const uint8_t* c)
{
    __try {
        return *reinterpret_cast<const uint8_t* const*>(c + kPartner);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

double speed(const float v[3]) { return std::sqrt(double(v[0]) * v[0] + double(v[1]) * v[1] + double(v[2]) * v[2]); }

void forget_other_world(const uint8_t* table)
{
    AcquireSRWLockExclusive(&g_lock);
    if (table != g_table) {
        g_follow.clear();
        g_partner.clear();
        g_linked_pairs.clear();
        g_refused_pairs.clear();
        g_table = table;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void __fastcall link_req_detour(U table, U scene, int a, U pa, int b, U pb)
{
    if (reinterpret_cast<const uint8_t*>(table) != g_table) forget_other_world(reinterpret_cast<const uint8_t*>(table));
    tl_linked = false;
    tl_in_request = true;
    g_orig_req(table, scene, a, pa, b, pb);
    tl_in_request = false;
    bool linked = tl_linked;
    tl_linked = false;
    AcquireSRWLockExclusive(&g_lock);
    g_req++;
    auto key = std::make_pair(std::min(a, b), std::max(a, b));
    if (linked) {
        g_links++;
        g_partner[a] = b;
        g_partner[b] = a;
        g_refused_pairs.erase(key);
        if (g_linked_pairs.insert(key).second) swlog("connectors: linked vehicle %d <-> %d", a, b);
    } else {
        g_refused++;
        if (g_refused_pairs.insert(key).second)
            swlog("connectors: link of vehicle %d and %d refused (table states %d / %d; 5 = in the world; or a connector already "
                  "linked / not found)",
                  a, b, vehicle_state(a), vehicle_state(b));
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void __fastcall link_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7)
{
    g_orig_link(a1, a2, a3, a4, a5, a6, a7);
    tl_linked = true;
    if (!tl_in_request) {
        void* ret = _ReturnAddress();
        AcquireSRWLockExclusive(&g_lock);
        g_links_elsewhere++;
        if (g_elsewhere_logged < 20) {
            g_elsewhere_logged++;
            swlog("connectors: a link made outside a link request (returns to %p, game address %p)", ret,
                  reinterpret_cast<void*>(game_ghidra(reinterpret_cast<uintptr_t>(ret))));
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
}

void __fastcall release_detour(U table, U scene, int id, U pos)
{
    int outer = tl_release_id;
    tl_release_id = id;
    if (reinterpret_cast<const uint8_t*>(table) != g_table) forget_other_world(reinterpret_cast<const uint8_t*>(table));
    g_orig_release(table, scene, id, pos);
    tl_release_id = outer;
}

void __fastcall unlink_detour(uint8_t* c, U scene)
{
    const uint8_t* partner = c ? read_partner(c) : nullptr;
    if (partner) {
        ConnState mine = read_conn(c), theirs = read_conn(partner);
        int id = tl_release_id;
        AcquireSRWLockExclusive(&g_lock);
        int other = 0;
        if (id) {
            auto it = g_partner.find(id);
            other = it != g_partner.end() ? it->second : 0;
            g_released++;
            Pose p{};
            if (vehicle_pose(id, p)) g_follow.push_back({id, now_s(), {p.pos[0], p.pos[1], p.pos[2]}, 0});
            swlog("connectors: released vehicle %d from %d by a release request: this connector attracting %u (inputs on/off %u, "
                  "bool %u; countdown %d; state %d), its partner attracting %u (on/off %u, bool %u, countdown %d, state %d); "
                  "returns to %p",
                  id, other, mine.attracting, mine.on, mine.input_bool, mine.countdown, mine.state, theirs.attracting, theirs.on,
                  theirs.input_bool, theirs.countdown, theirs.state, _ReturnAddress());
        } else {
            g_torn++;
            swlog("connectors: a link released outside a release request (vehicle teardown or other; returns to %p): this "
                  "connector attracting %u state %d, partner attracting %u state %d",
                  _ReturnAddress(), mine.attracting, mine.state, theirs.attracting, theirs.state);
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    g_orig_unlink(c, scene);
}

void __fastcall pass_detour(U a1, U a2, U a3, U a4)
{
    if (reinterpret_cast<const uint8_t*>(a1) != g_table) forget_other_world(reinterpret_cast<const uint8_t*>(a1));
    const bool skip = skip_now();
    const bool hc = g_hc_mode && !skip && (dedicated_server() || (g_is_host && *g_is_host != 0));
    const bool hc_skip = hc && g_hc_mode == 2 && (GetTickCount64() / g_hc_period_ms) % 2 == 1;
    LARGE_INTEGER c0{}, c1{};
    if (hc && !hc_skip) record_sums_raw(a1, g_hc_before);
    if (g_skip_mode || hc) QueryPerformanceCounter(&c0);
    if (!skip && !hc_skip) g_orig_pass(a1, a2, a3, a4);
    double t = now_s();
    if (hc) {
        QueryPerformanceCounter(&c1);
        if (!hc_skip) record_sums_raw(a1, g_hc_after);
        g_hc_passes++, g_hc_skipped += hc_skip, g_hc_ticks += hc_skip ? 0 : uint64_t(c1.QuadPart - c0.QuadPart);
        if (g_hc_win == 0) g_hc_win = t;
        if (t - g_hc_win >= 5.0) {
            swlog("host connector pass 5s: %s, phase %s, %llu passes, %llu skipped, %.3f ms per pass run (lab only)",
                  g_hc_mode == 2 ? "A/B" : "timed", hc_skip ? "ON" : "off", static_cast<unsigned long long>(g_hc_passes),
                  static_cast<unsigned long long>(g_hc_skipped),
                  g_hc_passes > g_hc_skipped ? 1000.0 * double(g_hc_ticks) / double(g_freq.QuadPart) / double(g_hc_passes - g_hc_skipped) : 0.0);
            const double np = g_hc_passes > g_hc_skipped ? double(g_hc_passes - g_hc_skipped) : 1.0;
            swlog("  magnet records per pass: %.0f connectors; before the pass %.0f rings allocated, capacity %.0f, records %.0f;"
                  " after it %.0f allocated, capacity %.0f, records %.0f",
                  g_hc_before.connectors / np, g_hc_before.allocated / np, g_hc_before.cap / np, g_hc_before.count / np,
                  g_hc_after.allocated / np, g_hc_after.cap / np, g_hc_after.count / np);
            g_hc_before = g_hc_after = RecordSums{};
            g_hc_passes = g_hc_skipped = g_hc_ticks = 0;
            g_hc_win = t;
        }
    }
    if (g_skip_mode) {
        QueryPerformanceCounter(&c1);
        g_passes++, g_skipped += skip, g_pass_ticks += uint64_t(c1.QuadPart - c0.QuadPart);
        if (g_skip_win == 0) g_skip_win = t;
        if (t - g_skip_win >= 5.0) {
            swlog("connector skip 5s: %s, phase %s, %llu passes, %llu skipped, %.3f ms per pass run%s",
                  g_skip_mode == 2 ? "A/B" : "on", skip ? "ON" : "off", static_cast<unsigned long long>(g_passes),
                  static_cast<unsigned long long>(g_skipped),
                  g_passes > g_skipped ? 1000.0 * double(g_pass_ticks) / double(g_freq.QuadPart) / double(g_passes) : 0.0,
                  g_is_host && *g_is_host ? " (hosting: the pass runs)" : "");
            g_passes = g_skipped = g_pass_ticks = 0;
            g_skip_win = t;
        }
    }
    if (!g_log_on) return;
    AcquireSRWLockExclusive(&g_lock);
    for (auto it = g_follow.begin(); it != g_follow.end();) {
        double wait = it->step == 0 ? 1.0 : 3.0;
        if (t - it->t0 < wait) {
            ++it;
            continue;
        }
        Pose p{};
        if (!vehicle_pose(it->id, p)) {
            swlog("connectors: released vehicle %d is gone after %.0f s", it->id, wait);
            it = g_follow.erase(it);
            continue;
        }
        double dx = p.pos[0] - it->pos0[0], dy = p.pos[1] - it->pos0[1], dz = p.pos[2] - it->pos0[2];
        swlog("connectors: released vehicle %d after %.0f s: moved %.1f m (height %+.1f m), %.1f m/s now", it->id, wait,
              std::sqrt(dx * dx + dy * dy + dz * dz), dy, speed(p.vel));
        if (++it->step > 1) it = g_follow.erase(it);
        else ++it;
    }
    if (g_win == 0) g_win = t;
    if (t - g_win >= 10.0) {
        if (g_req || g_released || g_torn || g_links_elsewhere)
            swlog("connectors 10s: %llu link requests, %llu links made, %llu refused, %llu links made elsewhere, %llu released "
                  "by request, %llu released otherwise",
                  static_cast<unsigned long long>(g_req), static_cast<unsigned long long>(g_links),
                  static_cast<unsigned long long>(g_refused), static_cast<unsigned long long>(g_links_elsewhere),
                  static_cast<unsigned long long>(g_released), static_cast<unsigned long long>(g_torn));
        g_req = g_links = g_refused = g_released = g_torn = g_links_elsewhere = 0;
        g_win = t;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

size_t body_scene_offset()
{
    const auto* p = reinterpret_cast<const uint8_t*>(game_live_if_mapped(kBodyPass));
    if (!p) return 0;
    __try {
        for (int i = 0; i < 0x30; i++) {
            if (p[i] != 0x48 || p[i + 1] != 0x83 || p[i + 2] != 0xB9 || p[i + 7] != 0) continue;
            uint32_t v;
            memcpy(&v, p + i + 3, 4);
            return v >= 0x400 && v < 0x1000 && v % 8 == 0 ? v : 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

bool install()
{
    QueryPerformanceFrequency(&g_freq);
    g_log_on = GetPrivateProfileIntW(L"diagnostics", L"connector_log", 1, settings_ini()) != 0;
    g_skip_mode = std::min(2, int(GetPrivateProfileIntW(L"client", L"skip_connector_pass", 1, settings_ini())));
    g_skip_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"skip_connector_period_s", 60, settings_ini()));
    if (g_skip_mode && dedicated_server()) g_skip_mode = 0; // a server always runs the pass (it makes every link)
    g_hc_mode = std::min(2, int(GetPrivateProfileIntW(L"lab", L"host_connector", 0, settings_ini())));
    g_hc_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"lab", L"host_connector_period_s", 45, settings_ini()));
    if (g_hc_mode && !dedicated_server()) g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    if (g_hc_mode) swlog("host connector pass: %s (lab only)", g_hc_mode == 2 ? "timed, skipped in ON halves (wrong on purpose)" : "timed");
    if (g_skip_mode) {
        g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
        if (!g_is_host) {
            swlog("connector skip: the is-host byte isn't found on this build; off");
            g_skip_mode = 0;
        }
    }
    if (!g_log_on && !g_skip_mode) {
        swlog("connector log: off in settings");
        return true;
    }
    g_body_scene = body_scene_offset();
    g_find = game_ptr<Find_t>(kFindVehicle);
    if (!g_find) {
        swlog("connector log: vehicle lookup not found; off");
        return true;
    }
    // The dedicated server's own copies (its unlink differs, the others read moved world fields around the table;
    // offsets used here checked equal in the server's code). On a client these are 0 and the ported addresses are used.
    struct Target {
        uintptr_t client, server;
        void* detour;
        void** orig;
        const char* name;
    } targets[] = {
        {kLink, game_live_server_native(0x6afb8253, 0x1402e44b0), reinterpret_cast<void*>(&link_detour),
         reinterpret_cast<void**>(&g_orig_link), "link"},
        {kLinkRequest, game_live_server_native(0x6afb8253, 0x140456f30), reinterpret_cast<void*>(&link_req_detour),
         reinterpret_cast<void**>(&g_orig_req), "link request"},
        {kUnlink, game_live_server_native(0x6afb8253, 0x1402e3ed0), reinterpret_cast<void*>(&unlink_detour),
         reinterpret_cast<void**>(&g_orig_unlink), "unlink"},
        {kRelease, game_live_server_native(0x6afb8253, 0x140457270), reinterpret_cast<void*>(&release_detour),
         reinterpret_cast<void**>(&g_orig_release), "release request"},
        {kPass, game_live_server_native(0x6afb8253, 0x14045b0d0), reinterpret_cast<void*>(&pass_detour),
         reinterpret_cast<void**>(&g_orig_pass), "connection pass"},
    };
    bool server = false;
    for (const Target& t : targets) server |= t.server != 0;
    if (!g_log_on) { // only the skip: a client's pass hook alone (a server never skips)
        if (server) {
            swlog("connector skip: a dedicated server hosts: off");
            return true;
        }
        if (!hook_game(kPass, reinterpret_cast<void*>(&pass_detour), reinterpret_cast<void**>(&g_orig_pass))) {
            swlog("connector skip: connection pass not found on this build; off");
            return false;
        }
        swlog("connector skip: %s (a client skips the connection pass; links come from the host)",
              g_skip_mode == 2 ? "A/B" : "on");
        return true;
    }
    for (const Target& t : targets) {
        bool ok = server ? t.server && hook_address(t.server, t.detour, t.orig) : hook_game(t.client, t.detour, t.orig);
        if (!ok) {
            swlog("connector log: %s not found on this build; off", t.name);
            return !server; // a client build without it is a port fault; a server just lacks the log
        }
    }
    swlog("connector log: links between vehicles' connectors (hardpoints), releases with their reason, where a released "
          "vehicle goes (\"connectors\" lines)%s", g_body_scene ? "" : "; released vehicles aren't followed on this build");
    if (g_skip_mode)
        swlog("connector skip: %s (a client skips the connection pass; links come from the host)",
              g_skip_mode == 2 ? "A/B" : "on");
    return true;
}

HookRegistrar reg{{"connector log", /*needs_known_build=*/true, &install}};

} // namespace
