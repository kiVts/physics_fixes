
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

#pragma intrinsic(_ReturnAddress)

namespace {

constexpr uintptr_t kApply = 0x14085aeb0, kSetTarget = 0x1402dbc80, kFindVehicle = 0x140549fc0;
constexpr uint32_t kEvCorrection = 0x81;
constexpr uint32_t kBodyPhys = 0x718, kBodyBack = 0x260, kPhysOwner = 0xc0, kPhysXform = 0x18, kPhysVel = 0x98;
constexpr double kStuckM = 2.0, kStuckS = 3.0, kBackM = 0.5;
constexpr uint32_t kBodyPose = 0x98;
constexpr double kTwistDeg = 15.0, kSpinDegS = 90.0, kSplitM = 1.0, kSplitDeg = 10.0, kSeatDriftM = 0.5;
constexpr double kCarryFindM = 8.0, kCarrySameM = 0.3, kOffM = 1.0, kOnM = 0.3;
constexpr int kCarryObs = 3;
constexpr size_t kMaxPairs = 400;

using U = uint64_t;
using Apply_t = void(__fastcall*)(U, U, U, U, U, U);
using SetTarget_t = void(__fastcall*)(uint8_t* obj, uint32_t reach, const double* xform);
using Find_t = uint8_t*(__fastcall*)(const uint8_t* table, int id);
Apply_t g_orig_apply = nullptr;
SetTarget_t g_orig_set = nullptr;
Find_t g_find = nullptr;
size_t g_vehicles_off = 0;

LARGE_INTEGER g_freq{};
double now_s()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / double(g_freq.QuadPart);
}

// --- one apply call (update thread) ------------------------------------------------------------------------------
struct Ev {
    int id = 0;
    uint32_t reach = 0, poses = 0;
    const uint8_t* vehicle = nullptr;
    uint32_t bodies = 0;
    const uint8_t* body0 = nullptr;
    char modes[24] = {};
};
struct Call {
    uint8_t* obj;
    uint32_t reach;
    double host[3];
    double client[3];
    double host_m[16];   // the target matrix (translation at 12..14)
    double client_m[16];
    double game_m[16];
    bool game;
    float vel[3];
    bool body;
};
thread_local bool tl_recording = false;
thread_local std::vector<Call> tl_calls;
std::vector<Ev> g_events; // update thread only

// --- state across ticks (update thread) ------------------------------------------------------------------------
struct BodyRec {
    int vehicle = 0, index = -1;
    double err = 0, host[3] = {}, client[3] = {}, host_prev[3] = {}, host_prev_t = 0, host_speed = 0, client_speed = 0;
    double client_vel[3] = {};
    // rotation: error between the host's target and the client's pose, and how fast each turns between corrections
    double host_rot[16] = {}, client_rot[16] = {}, rot_t = 0;
    double rot_err = 0, host_spin = 0, client_spin = 0;
    double twist_since = 0, spin_since = 0;
    bool twist_logged = false, spin_logged = false;
    double split_m = 0, split_deg = 0, split_since = 0;
    bool split_logged = false;
    double over_since = 0; // first correction over kStuckM in this run (0 = not over)
    bool stuck_logged = false;
    double last_t = 0;
};
struct VehRec {
    double first_t = 0;  // first 0x81 seen
    double loaded_t = 0; // first one the client had the vehicle for
    uint64_t applied = 0, dropped = 0, missing = 0; // this window
    uint64_t drop_run = 0;
    double drop_since = 0;
    double last_t = 0;
    int lag = 0; // reach tick - the host tick it was sent at, last correction
    uint32_t bodies = 0;
};
std::unordered_map<uint8_t*, BodyRec> g_bodies;
std::unordered_map<int, VehRec> g_vehicles;
uint64_t g_win_applied = 0, g_win_dropped = 0, g_win_missing = 0, g_unmatched = 0;
double g_win_start = 0;

// carried vehicles (a missile on a hardpoint): its place on the carrier's body, from the host's corrections
struct Pair {
    int carrier = 0, carrier_index = -1, index = 0;
    double ref[3] = {}; // the carried body's position in the carrier body's frame on the host
    int obs = 0;
    double off_since = 0, max_dev = 0, dev = 0, last_seen = 0;
    bool off_logged = false;
    int lag_at_max = 0, carrier_lag_at_max = 0;
};
std::unordered_map<int, Pair> g_pairs; // by carried vehicle id
const uint8_t* g_game = nullptr;       // update thread: the game the last apply ran for

// launch detector: the character's position per host tick
struct PosAt {
    uint32_t tick;
    double pos[3];
};
PosAt g_pos_ring[16] = {};
size_t g_pos_n = 0;
double g_last_launch = 0;

bool read_events(const uint8_t* game, const uint8_t* ring)
{
    g_events.clear();
    __try {
        auto data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), first = *reinterpret_cast<const uint32_t*>(ring + 0xc),
                 n = *reinterpret_cast<const uint32_t*>(ring + 0x10);
        if (!data || !cap || n > 1000000) return false;
        const uint8_t* table = game + g_vehicles_off;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* ev = data[(first + i) % cap];
            if (!ev || *reinterpret_cast<const uint32_t*>(ev + 8) != kEvCorrection) continue;
            Ev e;
            e.id = *reinterpret_cast<const int*>(ev + 0x10);
            e.reach = *reinterpret_cast<const uint32_t*>(ev + 0x14);
            const uint8_t* poses = *reinterpret_cast<const uint8_t* const*>(ev + 0x18);
            e.poses = *reinterpret_cast<const uint32_t*>(ev + 0x20);
            for (uint32_t k = 0; k < e.poses && k + 1 < sizeof e.modes && poses; k++) e.modes[k] = char('0' + poses[k * 0x30 + 0x28]);
            const uint8_t* v = g_find(table, e.id);
            if (v && *reinterpret_cast<const int*>(v + 0x10) == 5 && *v == 0) {
                const uint8_t* br = *reinterpret_cast<const uint8_t* const*>(v + 8);
                if (br && *reinterpret_cast<const uint32_t*>(br + 0x10) != 0) {
                    e.vehicle = v;
                    e.bodies = *reinterpret_cast<const uint32_t*>(br + 0x10);
                    auto bdata = *reinterpret_cast<const uint8_t* const* const*>(br);
                    uint32_t bcap = *reinterpret_cast<const uint32_t*>(br + 8), bfirst = *reinterpret_cast<const uint32_t*>(br + 0xc);
                    e.body0 = bcap ? bdata[bfirst % bcap] : nullptr;
                }
            }
            g_events.push_back(e);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_events.clear();
        return false;
    }
}

int body_index(const uint8_t* vehicle, const uint8_t* body)
{
    __try {
        const uint8_t* br = *reinterpret_cast<const uint8_t* const*>(vehicle + 8);
        auto bdata = *reinterpret_cast<const uint8_t* const* const*>(br);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(br + 8), first = *reinterpret_cast<const uint32_t*>(br + 0xc),
                 n = *reinterpret_cast<const uint32_t*>(br + 0x10);
        for (uint32_t i = 0; i < n && cap; i++)
            if (bdata[(first + i) % cap] == body) return int(i);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return -1;
}

bool read_client(const uint8_t* body, double pos[3], float vel[3], double matrix[16] = nullptr)
{
    __try {
        const uint8_t* phys = *reinterpret_cast<const uint8_t* const*>(body + kBodyPhys);
        if (!phys || *reinterpret_cast<const uint8_t* const*>(phys + kPhysOwner) != body + kBodyBack) return false;
        const double* m = reinterpret_cast<const double*>(phys + kPhysXform);
        pos[0] = m[12];
        pos[1] = m[13];
        pos[2] = m[14];
        if (matrix) memcpy(matrix, m, 16 * sizeof(double));
        memcpy(vel, phys + kPhysVel, 3 * sizeof(float));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

double dist(const double a[3], const double b[3])
{
    double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

// p in the frame of rigid matrix m (rows/columns of the basis at 0..2, 4..6, 8..10, translation at 12..14; the same
// formula on both machines, so the comparison holds whichever way the basis is stored)
void to_local(const double m[16], const double p[3], double out[3])
{
    double d[3] = {p[0] - m[12], p[1] - m[13], p[2] - m[14]};
    for (int i = 0; i < 3; i++) out[i] = d[0] * m[4 * i] + d[1] * m[4 * i + 1] + d[2] * m[4 * i + 2];
}

bool read_game_pose(const uint8_t* body, double m[16])
{
    __try {
        memcpy(m, body + kBodyPose, 16 * sizeof(double));
        return std::isfinite(m[12]) && std::isfinite(m[13]) && std::isfinite(m[14]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// angle in degrees between the rotations of two rigid matrices (basis at 0..2, 4..6, 8..10, stored alike on both)
double angle_deg(const double a[16], const double b[16])
{
    double tr = 0;
    for (int i = 0; i < 3; i++) tr += a[4 * i] * b[4 * i] + a[4 * i + 1] * b[4 * i + 1] + a[4 * i + 2] * b[4 * i + 2];
    double c = std::clamp((tr - 1.0) * 0.5, -1.0, 1.0);
    return std::acos(c) * 57.29577951308232;
}

// the vehicle's body i through the game's own table (update thread), or null
uint8_t* body_of(int vehicle_id, int index)
{
    if (!g_game || index < 0) return nullptr;
    __try {
        const uint8_t* v = g_find(g_game + g_vehicles_off, vehicle_id);
        if (!v || *reinterpret_cast<const int*>(v + 0x10) != 5 || *v != 0) return nullptr;
        const uint8_t* br = *reinterpret_cast<const uint8_t* const*>(v + 8);
        if (!br) return nullptr;
        auto bdata = *reinterpret_cast<uint8_t* const* const*>(br);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(br + 8), first = *reinterpret_cast<const uint32_t*>(br + 0xc),
                 n = *reinterpret_cast<const uint32_t*>(br + 0x10);
        if (!cap || uint32_t(index) >= n) return nullptr;
        return bdata[(first + uint32_t(index)) % cap];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void __fastcall set_target_detour(uint8_t* obj, uint32_t reach, const double* xform)
{
    if (tl_recording && tl_calls.size() < 200000) {
        Call c{};
        c.obj = obj;
        c.reach = reach;
        if (xform) {
            c.host[0] = xform[12];
            c.host[1] = xform[13];
            c.host[2] = xform[14];
            memcpy(c.host_m, xform, sizeof c.host_m);
        }
        c.body = read_client(obj, c.client, c.vel, c.client_m);
        c.game = c.body && read_game_pose(obj, c.game_m);
        tl_calls.push_back(c);
    }
    g_orig_set(obj, reach, xform);
}

void body_update(const Call& c, const Ev& e, int index, double t)
{
    BodyRec& b = g_bodies[c.obj];
    b.vehicle = e.id;
    b.index = index;
    if (b.host_prev_t > 0 && t > b.host_prev_t) b.host_speed = dist(c.host, b.host_prev) / (t - b.host_prev_t);
    memcpy(b.host_prev, c.host, sizeof b.host_prev);
    b.host_prev_t = t;
    memcpy(b.host, c.host, sizeof b.host);
    memcpy(b.client, c.client, sizeof b.client);
    b.client_speed = std::sqrt(double(c.vel[0]) * c.vel[0] + double(c.vel[1]) * c.vel[1] + double(c.vel[2]) * c.vel[2]);
    for (int i = 0; i < 3; i++) b.client_vel[i] = c.vel[i];
    b.err = dist(c.host, c.client);
    b.last_t = t;
    const VehRec& v = g_vehicles[e.id];

    // rotation: error now, and how far each side turned since the last correction
    b.rot_err = angle_deg(c.host_m, c.client_m);
    if (b.rot_t > 0 && t > b.rot_t) {
        double dt = t - b.rot_t;
        b.host_spin = angle_deg(b.host_rot, c.host_m) / dt;
        b.client_spin = angle_deg(b.client_rot, c.client_m) / dt;
    }
    memcpy(b.host_rot, c.host_m, sizeof b.host_rot);
    memcpy(b.client_rot, c.client_m, sizeof b.client_rot);
    b.rot_t = t;
    if (b.rot_err > kTwistDeg) {
        if (b.twist_since == 0) b.twist_since = t;
        if (!b.twist_logged && t - b.twist_since >= kStuckS) {
            b.twist_logged = true;
            swlog("desync: vehicle %d body %d TWISTED %.0f deg from the host's rotation for %.1f s while corrected (position %.1f m off); "
                  "turning: host %.0f deg/s, client %.0f deg/s; lag %d ticks, loaded here %.1f s ago",
                  e.id, index, b.rot_err, t - b.twist_since, b.err, b.host_spin, b.client_spin, v.lag,
                  v.loaded_t > 0 ? t - v.loaded_t : -1.0);
        }
    } else if (b.rot_err < kTwistDeg * 0.3 && b.twist_since != 0) {
        if (b.twist_logged)
            swlog("desync: vehicle %d body %d rotation back in step after %.1f s (%.1f deg)", e.id, index, t - b.twist_since, b.rot_err);
        b.twist_since = 0;
        b.twist_logged = false;
    }
    // spinning here but not on the host (a blend the long way round, or a pose going back and forth)
    bool spin = b.client_spin > kSpinDegS && b.client_spin > 2.0 * b.host_spin + 30.0;
    if (spin) {
        if (b.spin_since == 0) b.spin_since = t;
        if (!b.spin_logged && t - b.spin_since >= 0.5) {
            b.spin_logged = true;
            swlog("desync: vehicle %d body %d SPINS here: client %.0f deg/s, host %.0f deg/s between corrections; %.0f deg / %.1f m from "
                  "the host's pose; lag %d ticks",
                  e.id, index, b.client_spin, b.host_spin, b.rot_err, b.err, v.lag);
        }
    } else if (b.spin_since != 0 && b.client_spin < kSpinDegS * 0.5) {
        if (b.spin_logged) swlog("desync: vehicle %d body %d stopped spinning after %.1f s", e.id, index, t - b.spin_since);
        b.spin_since = 0;
        b.spin_logged = false;
    }
    // two poses of one body on this PC: what the blend moves vs the physics object (contacts, rays, buttons)
    if (c.game) {
        b.split_m = dist(c.game_m + 12, c.client);
        b.split_deg = angle_deg(c.game_m, c.client_m);
        if (b.split_m > kSplitM || b.split_deg > kSplitDeg) {
            if (b.split_since == 0) b.split_since = t;
            if (!b.split_logged && t - b.split_since >= 0.5) {
                b.split_logged = true;
                swlog("desync: vehicle %d body %d SPLIT here: its own pose and its physics object differ by %.2f m / %.1f deg (host "
                      "target %.1f m from the physics object); lag %d ticks",
                      e.id, index, b.split_m, b.split_deg, b.err, v.lag);
            }
        } else if (b.split_since != 0 && b.split_m < kSplitM * 0.3 && b.split_deg < kSplitDeg * 0.3) {
            if (b.split_logged) swlog("desync: vehicle %d body %d split closed after %.1f s", e.id, index, t - b.split_since);
            b.split_since = 0;
            b.split_logged = false;
        }
    }
    if (b.err > kStuckM) {
        if (b.over_since == 0) b.over_since = t;
        if (!b.stuck_logged && t - b.over_since >= kStuckS) {
            b.stuck_logged = true;
            swlog("desync: vehicle %d body %d (%p) STUCK %.1f m from the host's pose for %.1f s while corrected: host (%.1f %.1f %.1f) "
                  "%.1f m/s, client (%.1f %.1f %.1f) %.1f m/s; vehicle loaded here %.1f s ago, %u bodies / %u poses, lag %d ticks",
                  e.id, index, c.obj, b.err, t - b.over_since, c.host[0], c.host[1], c.host[2], b.host_speed, c.client[0],
                  c.client[1], c.client[2], b.client_speed, v.loaded_t > 0 ? t - v.loaded_t : -1.0, e.bodies, e.poses, v.lag);
        }
    } else if (b.err < kBackM && b.over_since != 0) {
        if (b.stuck_logged)
            swlog("desync: vehicle %d body %d back in step after %.1f s (%.2f m)", e.id, index, t - b.over_since, b.err);
        b.over_since = 0;
        b.stuck_logged = false;
    }
}

// One apply's corrections all left the host in one tick: a small vehicle's body next to another vehicle's body in the same
// apply gives the host's offset between them. The same offset 3 times in a row = carried.
struct Applied {
    int vehicle, index;
    uint32_t bodies;
    const Call* c;
};

void find_carriers(const std::vector<Applied>& applied)
{
    for (const Applied& s : applied) {
        if (s.bodies > 2 || s.index != 0) continue;
        const Applied* best = nullptr;
        double best_d = kCarryFindM;
        for (const Applied& o : applied) {
            if (o.vehicle == s.vehicle || o.bodies < 2) continue;
            double d = dist(s.c->host, o.c->host);
            if (d < best_d) {
                best_d = d;
                best = &o;
            }
        }
        auto it = g_pairs.find(s.vehicle);
        if (!best) continue;
        double local[3];
        to_local(best->c->host_m, s.c->host, local);
        if (it == g_pairs.end()) {
            if (g_pairs.size() >= kMaxPairs) continue;
            Pair p;
            p.carrier = best->vehicle;
            p.carrier_index = best->index;
            p.index = s.index;
            memcpy(p.ref, local, sizeof p.ref);
            p.obs = 1;
            g_pairs.emplace(s.vehicle, p);
            continue;
        }
        Pair& p = it->second;
        if (p.carrier == best->vehicle && p.carrier_index == best->index && dist(p.ref, local) < kCarrySameM) {
            if (p.obs < kCarryObs) {
                for (int i = 0; i < 3; i++) p.ref[i] = (p.ref[i] * p.obs + local[i]) / (p.obs + 1);
                p.obs++;
            }
        } else if (p.obs < kCarryObs || (p.carrier == best->vehicle && p.carrier_index == best->index)) {
            // not (yet) stable, or the host moved it on its carrier (launched, released): start over
            p = Pair{};
            p.carrier = best->vehicle;
            p.carrier_index = best->index;
            p.index = s.index;
            memcpy(p.ref, local, sizeof p.ref);
            p.obs = 1;
        }
    }
}

// Every carried vehicle against its carrier, as the client shows them now (update thread, after an apply)
void check_carried(double t)
{
    double me[3];
    bool have_me = local_player_pos(me);
    for (auto& [id, p] : g_pairs) {
        if (p.obs < kCarryObs) continue;
        uint8_t* sb = body_of(id, p.index);
        uint8_t* cb = body_of(p.carrier, p.carrier_index);
        if (!sb || !cb) continue;
        double sp[3], cp[3], cm[16], local[3];
        float sv[3], cv[3];
        if (!read_client(sb, sp, sv) || !read_client(cb, cp, cv, cm)) continue;
        to_local(cm, sp, local);
        p.dev = dist(local, p.ref);
        p.last_seen = t;
        const VehRec& sv_rec = g_vehicles[id];
        const VehRec& cv_rec = g_vehicles[p.carrier];
        if (p.dev > kOffM) {
            if (p.off_since == 0) {
                p.off_since = t;
                p.max_dev = 0;
            }
            if (p.dev > p.max_dev) {
                p.max_dev = p.dev;
                p.lag_at_max = sv_rec.lag;
                p.carrier_lag_at_max = cv_rec.lag;
            }
            if (!p.off_logged) {
                p.off_logged = true;
                double speed = std::sqrt(double(cv[0]) * cv[0] + double(cv[1]) * cv[1] + double(cv[2]) * cv[2]);
                swlog("desync: vehicle %d OFF its carrier vehicle %d body %d by %.2f m here: lags %d / %d ticks (diff %d), carrier "
                      "%.1f m/s, %.0f m from this PC, loaded here %.1f s ago",
                      id, p.carrier, p.carrier_index, p.dev, sv_rec.lag, cv_rec.lag, sv_rec.lag - cv_rec.lag, speed,
                      have_me ? dist(me, cp) : -1.0, sv_rec.loaded_t > 0 ? t - sv_rec.loaded_t : -1.0);
            }
        } else if (p.dev < kOnM && p.off_since != 0) {
            if (p.off_logged)
                swlog("desync: vehicle %d back on its carrier vehicle %d after %.1f s (max %.2f m at lags %d / %d ticks; now %d / %d)", id,
                      p.carrier, t - p.off_since, p.max_dev, p.lag_at_max, p.carrier_lag_at_max, sv_rec.lag, cv_rec.lag);
            p.off_since = 0;
            p.off_logged = false;
        }
    }
}

void attribute(double t, uint32_t tick, bool have_tick)
{
    size_t cur = 0;
    std::vector<Applied> done;
    for (const Ev& e : g_events) {
        VehRec& v = g_vehicles[e.id];
        if (v.first_t == 0) v.first_t = t;
        v.last_t = t;
        if (!e.vehicle) {
            v.missing++;
            g_win_missing++;
            continue;
        }
        if (v.loaded_t == 0) v.loaded_t = t;
        bool applied = cur < tl_calls.size() && tl_calls[cur].obj == e.body0 && tl_calls[cur].reach == e.reach;
        if (!applied) {
            v.dropped++;
            g_win_dropped++;
            if (v.drop_run++ == 0) {
                v.drop_since = t;
                swlog("desync: vehicle %d corrections DROPPED: the host sent %u poses (modes %s), the client has %u bodies "
                      "(plus its parts that take a pose); loaded here %.1f s ago, reach tick %u",
                      e.id, e.poses, e.modes, e.bodies, t - v.loaded_t, e.reach);
            }
            continue;
        }
        if (v.drop_run) {
            swlog("desync: vehicle %d corrections applied again after %llu drops (%.1f s)", e.id,
                  static_cast<unsigned long long>(v.drop_run), t - v.drop_since);
            v.drop_run = 0;
        }
        v.applied++;
        g_win_applied++;
        v.bodies = e.bodies;
        if (have_tick) v.lag = int(e.reach - tick);
        for (uint32_t k = 0; k < e.poses && cur < tl_calls.size(); k++, cur++) {
            const Call& c = tl_calls[cur];
            if (k < e.bodies && c.body) {
                body_update(c, e, int(k), t);
                done.push_back({e.id, int(k), e.bodies, &c});
            }
        }
    }
    g_unmatched += tl_calls.size() > cur ? tl_calls.size() - cur : 0;
    find_carriers(done);
}

// the position n ticks ago (the newest sample at or before tick - n), or false
bool pos_ago(uint32_t tick, uint32_t n, PosAt& out)
{
    for (size_t i = 0; i < g_pos_n && i < std::size(g_pos_ring); i++) {
        const PosAt& p = g_pos_ring[(g_pos_n - 1 - i) % std::size(g_pos_ring)];
        if (p.tick <= tick - n) {
            if (tick - p.tick > n + 2) return false; // a gap (loading, menu)
            out = p;
            return true;
        }
    }
    return false;
}

void launch_check(double t)
{
    double pos[3];
    uint32_t tick = 0;
    if (!local_player_pos(pos) || !host_tick(tick)) {
        g_pos_n = 0;
        return;
    }
    if (g_pos_n && g_pos_ring[(g_pos_n - 1) % std::size(g_pos_ring)].tick >= tick) {
        if (g_pos_ring[(g_pos_n - 1) % std::size(g_pos_ring)].tick > tick) g_pos_n = 0; // went back: start over
        else return;                                                                       // same tick again
    }
    PosAt now{tick, {pos[0], pos[1], pos[2]}};
    g_pos_ring[g_pos_n++ % std::size(g_pos_ring)] = now;
    PosAt a, pa;
    if (!pos_ago(tick, 4, a) || !pos_ago(a.tick, 4, pa) || a.tick == pa.tick || tick == a.tick) return;
    double v_now[3], v_prev[3];
    for (int i = 0; i < 3; i++) {
        v_now[i] = (pos[i] - a.pos[i]) / (double(tick - a.tick) / 60.0);
        v_prev[i] = (a.pos[i] - pa.pos[i]) / (double(a.tick - pa.tick) / 60.0);
    }
    // relative to the nearest corrected body (standing on a moving ship is not a launch)
    const BodyRec* under = nullptr;
    double under_d = 15.0;
    for (const auto& [obj, br] : g_bodies) {
        if (t - br.last_t > 2.0) continue;
        double d = dist(br.client, pos);
        if (d < under_d) {
            under_d = d;
            under = &br;
        }
    }
    double rn = 0, rp = 0;
    for (int i = 0; i < 3; i++) {
        double base = under ? under->client_vel[i] : 0.0;
        rn += (v_now[i] - base) * (v_now[i] - base);
        rp += (v_prev[i] - base) * (v_prev[i] - base);
    }
    double speed = std::sqrt(rn), prev_speed = std::sqrt(rp);
    if (speed > 500.0) return; // a teleport
    {
        if (speed > 20.0 && prev_speed < 8.0 && t - g_last_launch > 2.0) {
            g_last_launch = t;
            std::vector<std::pair<double, const BodyRec*>> close_by;
            for (const auto& [obj, b] : g_bodies) {
                if (t - b.last_t > 2.0) continue;
                double d = std::min(dist(b.client, pos), dist(b.host, pos));
                if (d < 15.0) close_by.push_back({d, &b});
            }
            std::sort(close_by.begin(), close_by.end(), [](auto& a, auto& b) { return a.first < b.first; });
            std::string list;
            char buf[256];
            for (size_t i = 0; i < close_by.size() && i < 12; i++) {
                const BodyRec& b = *close_by[i].second;
                const VehRec& v = g_vehicles[b.vehicle];
                snprintf(buf, sizeof buf, " | vehicle %d body %d %.1f m away: %.1f m from the host's pose, client %.1f m/s", b.vehicle,
                         b.index, close_by[i].first, b.err, b.client_speed);
                list += buf;
                if (b.over_since) {
                    snprintf(buf, sizeof buf, " [over 2 m for %.1f s]", t - b.over_since);
                    list += buf;
                }
                if (v.drop_run) {
                    snprintf(buf, sizeof buf, " [vehicle's corrections dropped for %.1f s]", t - v.drop_since);
                    list += buf;
                }
            }
            swlog("desync: LAUNCH of this PC's character at host tick %u: %.1f -> %.1f m/s relative to %s at (%.1f %.1f %.1f); %zu "
                  "corrected bodies within 15 m%s",
                  tick, prev_speed, speed, under ? "the nearest corrected body" : "the world", pos[0], pos[1], pos[2],
                  close_by.size(), list.c_str());
        }
    }
}

// This PC's character in a seat: sitting down / standing up, and drifting from where it sat on the vehicle's body
struct SeatState {
    const void* seat = nullptr;
    int vehicle = 0, index = -1;
    double ref[3] = {};
    int settle = 0;
    double since = 0, drift = 0, drift_since = 0, max_drift = 0;
    bool logged = false;
};
SeatState g_seat;
size_t g_seat_off = 0;

std::string body_state(int vehicle, int index)
{
    char buf[256];
    for (const auto& [obj, b] : g_bodies)
        if (b.vehicle == vehicle && b.index == index) {
            snprintf(buf, sizeof buf, "%.2f m / %.1f deg from the host's pose, turning host %.0f / client %.0f deg/s, split %.2f m / %.1f deg, lag %d",
                     b.err, b.rot_err, b.host_spin, b.client_spin, b.split_m, b.split_deg, g_vehicles[vehicle].lag);
            return buf;
        }
    return "not corrected recently";
}

bool read_seat(const void* ch, const void*& seat)
{
    __try {
        seat = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(ch) + g_seat_off);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void seat_check(double t, uint32_t tick)
{
    if (!g_seat_off) return;
    double pos[3];
    const void* ch = nullptr;
    if (!local_player_pos(pos, &ch) || !ch) return;
    const void* seat = nullptr;
    if (!read_seat(ch, seat)) return;
    if (seat != g_seat.seat) {
        if (g_seat.seat)
            swlog("desync: SEAT this PC's character left its seat at host tick %u after %.1f s (vehicle %d body %d: %s; drift from where it "
                  "sat: now %.2f m, max %.2f m)",
                  tick, t - g_seat.since, g_seat.vehicle, g_seat.index, body_state(g_seat.vehicle, g_seat.index).c_str(), g_seat.drift,
                  g_seat.max_drift);
        g_seat = SeatState{};
        g_seat.seat = seat;
        g_seat.since = t;
        if (seat) {
            double best = 15.0;
            for (const auto& [obj, b] : g_bodies) {
                if (t - b.last_t > 2.0) continue;
                double d = dist(b.client, pos);
                if (d < best) {
                    best = d;
                    g_seat.vehicle = b.vehicle;
                    g_seat.index = b.index;
                }
            }
            swlog("desync: SEAT this PC's character sat down at host tick %u (%.1f %.1f %.1f); nearest corrected body: vehicle %d body %d",
                  tick, pos[0], pos[1], pos[2], g_seat.vehicle, g_seat.index);
        }
        return;
    }
    if (!seat || g_seat.index < 0) return;
    uint8_t* body = body_of(g_seat.vehicle, g_seat.index);
    double bp[3], bm[16], local[3];
    float bv[3];
    if (!body || !read_client(body, bp, bv, bm)) return;
    to_local(bm, pos, local);
    if (++g_seat.settle == 30) memcpy(g_seat.ref, local, sizeof local);
    if (g_seat.settle <= 30) return;
    g_seat.drift = dist(local, g_seat.ref);
    if (g_seat.drift > kSeatDriftM) {
        if (g_seat.drift_since == 0) g_seat.drift_since = t;
        g_seat.max_drift = std::max(g_seat.max_drift, g_seat.drift);
        if (!g_seat.logged) {
            g_seat.logged = true;
            swlog("desync: SEAT DRIFT this PC's character is %.2f m from where it sat on vehicle %d body %d (still seated, host tick %u); "
                  "body: %s",
                  g_seat.drift, g_seat.vehicle, g_seat.index, tick, body_state(g_seat.vehicle, g_seat.index).c_str());
        }
    } else if (g_seat.drift < kSeatDriftM * 0.4 && g_seat.drift_since != 0) {
        if (g_seat.logged)
            swlog("desync: SEAT back in place after %.1f s (max %.2f m)", t - g_seat.drift_since, g_seat.max_drift);
        g_seat.drift_since = 0;
        g_seat.logged = false;
    }
}

void window_log(double t)
{
    if (g_win_start == 0) g_win_start = t;
    if (t - g_win_start < 10) return;
    g_win_start = t;
    if (g_win_applied || g_win_dropped || g_win_missing) {
        std::string dropping;
        char buf[160];
        for (auto& [id, v] : g_vehicles) {
            if (v.drop_run && v.dropped) {
                snprintf(buf, sizeof buf, " %d (%.0f s)", id, t - v.drop_since);
                dropping += buf;
            }
            v.applied = v.dropped = v.missing = 0;
        }
        std::vector<std::pair<double, std::pair<uint8_t*, const BodyRec*>>> worst;
        for (auto& [obj, b] : g_bodies)
            if (t - b.last_t < 10) worst.push_back({b.err, {obj, &b}});
        std::sort(worst.begin(), worst.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string top;
        for (size_t i = 0; i < worst.size() && i < 8; i++) {
            const BodyRec& b = *worst[i].second.second;
            auto vit = g_vehicles.find(b.vehicle);
            snprintf(buf, sizeof buf, " %d/%d %.1fm lag %d%s", b.vehicle, b.index, b.err, vit != g_vehicles.end() ? vit->second.lag : -1,
                     b.stuck_logged ? "(stuck)" : "");
            top += buf;
        }
        size_t carried = 0, off = 0;
        const Pair* worst_pair = nullptr;
        int worst_id = 0;
        for (const auto& [id, p] : g_pairs) {
            if (p.obs < kCarryObs || t - p.last_seen > 10) continue;
            carried++;
            if (p.dev > kOffM) off++;
            if (!worst_pair || p.dev > worst_pair->dev) {
                worst_pair = &p;
                worst_id = id;
            }
        }
        std::string carry = " none";
        if (worst_pair) {
            snprintf(buf, sizeof buf, " %zu tracked, %zu off > %.0f m now, worst %d on %d: %.2f m (lags %d / %d)", carried, off, kOffM,
                     worst_id, worst_pair->carrier, worst_pair->dev, g_vehicles[worst_id].lag, g_vehicles[worst_pair->carrier].lag);
            carry = buf;
        }
        swlog("desync 10s: corrections %llu applied, %llu DROPPED (count mismatch), %llu for vehicles not loaded here, %llu calls "
              "unmatched | vehicles being dropped:%s | worst bodies (vehicle/body error, vehicle's lag in ticks):%s | carried "
              "vehicles:%s",
              static_cast<unsigned long long>(g_win_applied), static_cast<unsigned long long>(g_win_dropped),
              static_cast<unsigned long long>(g_win_missing), static_cast<unsigned long long>(g_unmatched),
              dropping.empty() ? " none" : dropping.c_str(), top.empty() ? " -" : top.c_str(), carry.c_str());
    }
    g_win_applied = g_win_dropped = g_win_missing = g_unmatched = 0;
    // forget what hasn't been corrected for a minute (despawned, out of range)
    for (auto it = g_bodies.begin(); it != g_bodies.end();) it = t - it->second.last_t > 60 ? g_bodies.erase(it) : std::next(it);
    for (auto it = g_vehicles.begin(); it != g_vehicles.end();) it = t - it->second.last_t > 60 ? g_vehicles.erase(it) : std::next(it);
    for (auto it = g_pairs.begin(); it != g_pairs.end();) {
        auto v = g_vehicles.find(it->first);
        it = v == g_vehicles.end() || g_vehicles.find(it->second.carrier) == g_vehicles.end() ? g_pairs.erase(it) : std::next(it);
    }
}

void __fastcall apply_detour(U a1, U a2, U a3, U a4, U a5, U a6)
{
    const uint8_t* game = reinterpret_cast<const uint8_t*>(a1);
    bool listed = game && a5 && read_events(game, reinterpret_cast<const uint8_t*>(a5)) && !g_events.empty();
    bool outer = !tl_recording;
    uint32_t tick = 0;
    bool have_tick = host_tick(tick); // the tick this apply plays: the one the host sent its corrections at
    if (listed && outer) {
        tl_calls.clear();
        tl_recording = true;
    }
    g_orig_apply(a1, a2, a3, a4, a5, a6);
    if (outer && game) g_game = game;
    if (listed && outer) {
        tl_recording = false;
        attribute(now_s(), tick, have_tick);
    }
    if (outer) {
        double t = now_s();
        check_carried(t);
        if (have_tick) seat_check(t, tick);
        launch_check(t);
        window_log(t);
    }
}

bool install()
{
    if (!GetPrivateProfileIntW(L"diagnostics", L"mp_desync", 1, settings_ini())) {
        swlog("desync tracker: off in settings");
        return true;
    }
    if (game_build() >= kGameBuild_1_15_28) {
        swlog("desync tracker: not on this game version (v1.15.28 replaced the host's vehicle corrections with a delayed "
              "transform stream; nothing here to track)");
        return true;
    }
    QueryPerformanceFrequency(&g_freq);
    g_vehicles_off = game_field("game", 0x16a48);
    g_find = game_ptr<Find_t>(kFindVehicle);
    if (!g_vehicles_off || !g_find) {
        swlog("desync tracker: vehicle table not found; off");
        return true;
    }
    g_seat_off = game_field("character", 0x2100);
    if (!g_seat_off) swlog("desync tracker: character seat field not found; seat lines off");
    if (!hook_game(kSetTarget, reinterpret_cast<void*>(&set_target_detour), reinterpret_cast<void**>(&g_orig_set)) ||
        !hook_game(kApply, reinterpret_cast<void*>(&apply_detour), reinterpret_cast<void**>(&g_orig_apply)))
        return false;
    swlog("desync tracker: every host vehicle correction checked (applied / dropped for a count mismatch / vehicle missing), bodies "
          "over 2 m or 15 deg for 3 s, bodies spinning here only, own pose vs physics object splits, carried vehicles off their "
          "carrier, seat changes and drift, launches of this PC's character (\"desync\" lines)");
    return true;
}

HookRegistrar reg{{"multiplayer desync tracker", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace
