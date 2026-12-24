
#include "bullet_rtti.h"
#include "sdk_v2.hpp"
#include "trunk_sync_core.h"
#include "game.h"
#include "mesh_pairs.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>

namespace {

constexpr uintptr_t kTreeFall = 0x14055b500; // c_tree_manager: add a fallen tree (7+ arguments: 4 + stack 5..7)
constexpr uintptr_t kSpinReply = 0x14022eb30; // c_server_to_client_event_sync_tree_velocity (queue, ID, float[3])
constexpr size_t kRecord = 0xc8, kRecId = 0x00, kRecObject = 0x98, kRecTag = 0xa0, kObjTag = 0xc0;
constexpr size_t kObjBody = 0xb8, kBodyType = 0x1f0, kBodyUser = 0x1f8, kBodyAngVel = 0x3b0;
constexpr int kRigidBody = 2;
constexpr uint32_t kMaxFallen = 0x32;
constexpr double kMaxSpin = 20.0; // rad/s: a falling or rolling trunk stays well below

using Fall_t = void(__fastcall*)(void*, void*, void*, void*, void*, void*, void*, void*);
using SpinReply_t = void(__fastcall*)(void*, uint32_t, const float*);
Fall_t g_orig = nullptr;
SpinReply_t g_spin_orig = nullptr;
size_t g_count = 0; // manager offset of the ring's count; data / capacity / head are at -0x10 / -8 / -4
// 1.15.28: the ring holds pointers to heap records (new 0xc8, sized delete), which never move: nothing to re-point.
bool g_pointer_ring = false;

// Record i of the ring (head-relative): in place (0xc8-byte entries) or through the pointer ring; null if the pointer is.
uint8_t* ring_record(uint8_t* data, uint32_t cap, uint32_t head, uint32_t i)
{
    const size_t slot = size_t((head + i) % cap);
    return g_pointer_ring ? *reinterpret_cast<uint8_t**>(data + slot * sizeof(void*)) : data + slot * kRecord;
}
bool g_fix_tags = true;
bool g_log_falls = false;
constexpr size_t kGroupKey = 0x50, kGroupBase = 0xb8, kRecPos = 0x68;
std::atomic<uint8_t*> g_manager{nullptr}; // the tree manager of the last fall (the one answering spin requests)
std::atomic<uint64_t> g_fixed{0}, g_calls{0}, g_spin_live{0}, g_spin_stock{0};
std::atomic<int> g_logged{0}, g_spin_logged{0};
std::atomic<bool> g_unreadable{false};

// --- launch limit ---
constexpr uintptr_t kIntegrate = 0x140136210;
constexpr size_t kWorldBodiesCount = 0x1c4, kWorldBodiesData = 0x1d0, kBodyFlags = 0x1a0, kBodyLinVel = 0x390;
constexpr double kLaunchHorizontal = 1.5, kLaunchUp = 1.0, kLaunchSpin = 4.0; // m/s, m/s, rad/s
constexpr int kMaxTracked = 64;
using Integrate_t = void(__fastcall*)(void*, double);
Integrate_t g_integrate_orig = nullptr;
bool g_launch = false;
ULONGLONG g_launch_ms = 4000;
struct Tracked {
    const void* obj; // the trunk's scene object: compared with bodies' back-pointers, never dereferenced
    ULONGLONG until;     // launch cap ends
    ULONGLONG fell;
    ULONGLONG log_until; // contact log ends (fallen_tree_log; else == until)
    uint32_t id;
    bool limited;
};
constexpr ULONGLONG kContactLogMs = 10000; // a pushed host trunk was still sliding 8.5 s after its fall
ULONGLONG keep_until(const Tracked& t) { return t.log_until > t.until ? t.log_until : t.until; }
SRWLOCK g_tracked_lock = SRWLOCK_INIT;
Tracked g_tracked[kMaxTracked];
std::atomic<int> g_tracked_n{0};
std::atomic<uint64_t> g_launch_limited{0}, g_launch_trunks{0};

void track_fall(const void* obj, uint32_t id, ULONGLONG now)
{
    AcquireSRWLockExclusive(&g_tracked_lock);
    int n = g_tracked_n.load(std::memory_order_relaxed), w = 0;
    for (int i = 0; i < n; i++)
        if (keep_until(g_tracked[i]) > now) g_tracked[w++] = g_tracked[i];
    if (w == kMaxTracked) { // full of live entries: drop the oldest
        for (int i = 1; i < w; i++) g_tracked[i - 1] = g_tracked[i];
        w--;
    }
    g_tracked[w++] = Tracked{obj, now + g_launch_ms, now, g_log_falls ? now + kContactLogMs : now + g_launch_ms, id, false};
    g_tracked_n.store(w, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_tracked_lock);
}

// Caps one body's velocities; true if anything was capped.
bool limit_body(uint8_t* body)
{
    double* v = reinterpret_cast<double*>(body + kBodyLinVel);
    double* w = reinterpret_cast<double*>(body + kBodyAngVel);
    bool capped = false;
    const double h = std::sqrt(v[0] * v[0] + v[2] * v[2]); // Y is up
    if (h > kLaunchHorizontal) {
        v[0] *= kLaunchHorizontal / h;
        v[2] *= kLaunchHorizontal / h;
        capped = true;
    }
    if (v[1] > kLaunchUp) {
        v[1] = kLaunchUp;
        capped = true;
    }
    const double s = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (s > kLaunchSpin) {
        for (int k = 0; k < 3; k++) w[k] *= kLaunchSpin / s;
        capped = true;
    }
    return capped;
}

// --- contact log (fallen_tree_log): what touches a fresh trunk, read from the dispatcher's manifolds after the solver
// ran and before integration. Layouts as solver_log.cpp / cut_probes.cpp use them.
constexpr ULONGLONG kContactLogEveryMs = 250;
constexpr size_t kWorldDispatcher = 0x28;               // btCollisionWorld::m_dispatcher1
constexpr int kDispNumManifolds = 8, kDispManifold = 9;
constexpr size_t kManBody0 = 0x5d0, kManBody1 = 0x5d8, kManCount = 0x5e0, kManPoints = 0x10, kPointStride = 0x170,
                 kPointNormalOnB = 0x80, kPointDistance = 0xa0; // btPersistentManifold, btManifoldPoint (doubles)
constexpr size_t kObjXform = 0x10, kObjInterpXform = 0x90, kObjOrigin = 0x70, kObjShape = 0x188, kObjActivation = 0x1b0;
constexpr int kShapeCompound = 31, kMaxContactsLogged = 6;

const char* body_kind(const uint8_t* body)
{
    const int flags = *reinterpret_cast<const int*>(body + kBodyFlags);
    if (flags & 1) return "static";
    if (flags & 2) return "kinematic";
    if (*reinterpret_cast<const int*>(body + kBodyType) != kRigidBody) return "other";
    const uint8_t* shape = *reinterpret_cast<const uint8_t* const*>(body + kObjShape);
    return shape && *reinterpret_cast<const int*>(shape + 8) == kShapeCompound ? "vehicle" : "dynamic";
}

struct ContactSeen {
    const void* obj;
    ULONGLONG at;
};
ContactSeen g_contact_seen[kMaxTracked]; // the physics thread's own: when each trunk's contacts were last logged

// One line per tracked trunk every kContactLogEveryMs: its own velocity, then each body touching it (kind, address,
// position, velocity, deepest point, the direction that contact pushes the trunk).
void log_contacts(uint8_t* world, const Tracked* live, int n, ULONGLONG now)
{
    bool due[kMaxTracked] = {};
    int any = 0;
    for (int t = 0; t < n; t++) {
        int s = 0;
        while (s < kMaxTracked && g_contact_seen[s].obj != live[t].obj) s++;
        if (s < kMaxTracked && now - g_contact_seen[s].at < kContactLogEveryMs) continue;
        if (s == kMaxTracked) { // a new trunk: reuse the oldest slot
            s = 0;
            for (int i = 1; i < kMaxTracked; i++)
                if (g_contact_seen[i].at < g_contact_seen[s].at) s = i;
        }
        g_contact_seen[s] = ContactSeen{live[t].obj, now};
        due[t] = true;
        any++;
    }
    if (!any) return;
    __try {
        void* disp = *reinterpret_cast<void**>(world + kWorldDispatcher);
        if (!disp) return;
        const uintptr_t* vt = *reinterpret_cast<const uintptr_t* const*>(disp);
        const int count = reinterpret_cast<int(__fastcall*)(void*)>(vt[kDispNumManifolds])(disp);
        auto manifold = reinterpret_cast<const uint8_t*(__fastcall*)(void*, int)>(vt[kDispManifold]);
        for (int t = 0; t < n; t++) {
            if (!due[t]) continue;
            char line[1024];
            int len = 0, found = 0;
            const uint8_t* trunk = nullptr;
            for (int i = 0; i < count; i++) {
                const uint8_t* m = manifold(disp, i);
                const int points = m ? *reinterpret_cast<const int*>(m + kManCount) : 0;
                if (points <= 0 || points > 4) continue;
                const uint8_t* b0 = *reinterpret_cast<const uint8_t* const*>(m + kManBody0);
                const uint8_t* b1 = *reinterpret_cast<const uint8_t* const*>(m + kManBody1);
                const bool first = b0 && *reinterpret_cast<const void* const*>(b0 + kBodyUser) == live[t].obj;
                if (!first && !(b1 && *reinterpret_cast<const void* const*>(b1 + kBodyUser) == live[t].obj)) continue;
                trunk = first ? b0 : b1;
                const uint8_t* other = first ? b1 : b0;
                if (!other) continue;
                // deepest point; normalWorldOnB points from body1 towards body0, so it pushes body0 along it
                int deepest = 0;
                for (int p = 1; p < points; p++)
                    if (*reinterpret_cast<const double*>(m + kManPoints + p * kPointStride + kPointDistance) <
                        *reinterpret_cast<const double*>(m + kManPoints + deepest * kPointStride + kPointDistance))
                        deepest = p;
                const uint8_t* point = m + kManPoints + deepest * kPointStride;
                const double* nb = reinterpret_cast<const double*>(point + kPointNormalOnB);
                const double sign = first ? 1.0 : -1.0;
                const double* at = reinterpret_cast<const double*>(other + kObjOrigin);
                const bool rigid = *reinterpret_cast<const int*>(other + kBodyType) == kRigidBody;
                const double* v = reinterpret_cast<const double*>(other + kBodyLinVel);
                if (found++ >= kMaxContactsLogged) continue;
                const int w = snprintf(line + len, sizeof line - len,
                                       "; %s %p at %.1f,%.1f,%.1f v %.2f,%.2f,%.2f, %d pts, depth %.3f, pushes %.2f,%.2f,%.2f",
                                       body_kind(other), static_cast<const void*>(other), at[0], at[1], at[2],
                                       rigid ? v[0] : 0.0, rigid ? v[1] : 0.0, rigid ? v[2] : 0.0, points,
                                       *reinterpret_cast<const double*>(point + kPointDistance), sign * nb[0] + 0.0,
                                       sign * nb[1] + 0.0, sign * nb[2] + 0.0); // + 0.0: no "-0.00"
                if (w > 0 && w < int(sizeof line) - len) len += w;
            }
            if (!trunk) {
                swlog("fallen trees: trunk %u at +%.2f s: no contacts", live[t].id, (now - live[t].fell) / 1000.0);
                continue;
            }
            const double* p = reinterpret_cast<const double*>(trunk + kObjOrigin);
            const double* v = reinterpret_cast<const double*>(trunk + kBodyLinVel);
            swlog("fallen trees: trunk %u at +%.2f s at %.1f,%.1f,%.1f v %.2f,%.2f,%.2f, %d contacts%s%s", live[t].id,
                  (now - live[t].fell) / 1000.0, p[0], p[1], p[2], v[0], v[1], v[2], found, line,
                  found > kMaxContactsLogged ? " (more not shown)" : "");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        swlog("fallen trees: contact log stopped (unreadable manifold)");
        g_log_falls = false;
    }
}

// Before a sub-step's integration: caps the tracked trunks' bodies among the world's moving bodies. Returns how many
// bodies were capped.
int limit_launches(uint8_t* world, ULONGLONG now)
{
    Tracked live[kMaxTracked];
    int n = 0;
    AcquireSRWLockShared(&g_tracked_lock);
    const int total = g_tracked_n.load(std::memory_order_relaxed);
    for (int i = 0; i < total; i++)
        if (keep_until(g_tracked[i]) > now) live[n++] = g_tracked[i];
    ReleaseSRWLockShared(&g_tracked_lock);
    if (n != total) { // some expired: drop them so an idle world goes back to costing nothing
        AcquireSRWLockExclusive(&g_tracked_lock);
        int m = g_tracked_n.load(std::memory_order_relaxed), w = 0;
        for (int i = 0; i < m; i++)
            if (keep_until(g_tracked[i]) > now) g_tracked[w++] = g_tracked[i];
        g_tracked_n.store(w, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_tracked_lock);
    }
    if (!n) return 0;
    if (g_log_falls) log_contacts(world, live, n, now); // before the cap: the velocities the solver left
    int capped = 0;
    __try {
        const int count = *reinterpret_cast<int*>(world + kWorldBodiesCount);
        auto* const* bodies = *reinterpret_cast<uint8_t* const* const*>(world + kWorldBodiesData);
        if (!bodies || count <= 0 || count > 1000000) return 0;
        for (int b = 0; b < count; b++) {
            uint8_t* body = bodies[b];
            if (!body) continue;
            const void* obj = *reinterpret_cast<void* const*>(body + kBodyUser);
            int t = 0;
            while (t < n && live[t].obj != obj) t++;
            if (t == n || !g_launch || live[t].until <= now || *reinterpret_cast<int*>(body + kBodyType) != kRigidBody ||
                (*reinterpret_cast<uint8_t*>(body + kBodyFlags) & 3) != 0)
                continue;
            if (limit_body(body)) {
                capped++;
                if (!live[t].limited) {
                    live[t].limited = true;
                    g_launch_trunks.fetch_add(1, std::memory_order_relaxed);
                    AcquireSRWLockExclusive(&g_tracked_lock);
                    const int m = g_tracked_n.load(std::memory_order_relaxed);
                    for (int i = 0; i < m; i++)
                        if (g_tracked[i].obj == obj) g_tracked[i].limited = true;
                    ReleaseSRWLockExclusive(&g_tracked_lock);
                    if (g_log_falls) swlog("fallen trees: trunk %u's launch limited", live[t].id);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return capped;
    }
    g_launch_limited.fetch_add(uint64_t(capped), std::memory_order_relaxed);
    return capped;
}

constexpr size_t kWorldBroadphase = 0x78, kBpPairCache = 0xa0, kCacheFilter = 0x28, kProxyObject = 0x00,
                 kProxyGroup = 0x08, kProxyMask = 0x0c;
constexpr int kTagTrunk = 0xb, kTagVehicle = 1;
bool g_vehicle_filter = false;
std::atomic<uint64_t> g_vehicle_pairs_refused{0};
uintptr_t g_bp_vtable = 0, g_cache_vtable = 0;
const void* g_filtered_cache = nullptr;
bool g_filter_conflict_logged = false;

int proxy_tag(const uint8_t* proxy, const uint8_t** body_out, const uint8_t** scene_out, const uint8_t** tag_out)
{
    const auto* body = *reinterpret_cast<const uint8_t* const*>(proxy + kProxyObject);
    if (!body) return -1;
    const auto* scene = *reinterpret_cast<const uint8_t* const*>(body + kBodyUser);
    if (!scene) return -1;
    const auto* tag = *reinterpret_cast<const uint8_t* const*>(scene + kObjTag);
    if (!tag) return -1;
    *body_out = body;
    *scene_out = scene;
    *tag_out = tag;
    return *reinterpret_cast<const int*>(tag);
}

bool is_fallen_trunk(const uint8_t* proxy)
{
    const uint8_t *body, *scene, *tag;
    return proxy_tag(proxy, &body, &scene, &tag) == kTagTrunk &&
           *reinterpret_cast<const uint8_t* const*>(tag - kRecTag + kRecObject) == scene;
}

bool is_vehicle(const uint8_t* proxy)
{
    const uint8_t *body, *scene, *tag;
    if (proxy_tag(proxy, &body, &scene, &tag) != kTagVehicle) return false;
    if (*reinterpret_cast<const int*>(body + kBodyType) != kRigidBody || (*reinterpret_cast<const int*>(body + kBodyFlags) & 3))
        return false;
    const auto* shape = *reinterpret_cast<const uint8_t* const*>(body + kObjShape);
    return shape && *reinterpret_cast<const int*>(shape + 8) == kShapeCompound;
}

// True: the pair is a fallen trunk and a vehicle body (either order). Unreadable objects: false (stock answer).
bool trunk_and_vehicle(const uint8_t* a, const uint8_t* b)
{
    __try {
        return (is_fallen_trunk(a) && is_vehicle(b)) || (is_fallen_trunk(b) && is_vehicle(a));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct VehicleTrunkFilter {
    virtual ~VehicleTrunkFilter() = default;
    virtual bool need_broadphase_collision(const uint8_t* p0, const uint8_t* p1) const
    {
        // the stock test (needsBroadphaseCollision without a callback)
        if (!(*reinterpret_cast<const int*>(p0 + kProxyGroup) & *reinterpret_cast<const int*>(p1 + kProxyMask)) ||
            !(*reinterpret_cast<const int*>(p1 + kProxyGroup) & *reinterpret_cast<const int*>(p0 + kProxyMask)))
            return false;
        if (trunk_and_vehicle(p0, p1)) {
            g_vehicle_pairs_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }
};
VehicleTrunkFilter g_vehicle_trunk_filter;

// Physics thread, before each sub-step's integration: put the filter on the world's pair cache if it has none.
void ensure_vehicle_filter(uint8_t* world)
{
    __try {
        auto* bp = *reinterpret_cast<uint8_t**>(world + kWorldBroadphase);
        if (!bp || *reinterpret_cast<uintptr_t*>(bp) != g_bp_vtable) return;
        auto* cache = *reinterpret_cast<uint8_t**>(bp + kBpPairCache);
        if (!cache || *reinterpret_cast<uintptr_t*>(cache) != g_cache_vtable) return;
        void*& slot = *reinterpret_cast<void**>(cache + kCacheFilter);
        if (slot == &g_vehicle_trunk_filter) return;
        // The filter that leaves out pairs of two meshes (mesh_pairs.cpp) takes this place and asks this one for the others.
        if (mesh_pairs::Filter* outer = mesh_pairs::filter()) {
            outer->next.store(&g_vehicle_trunk_filter, std::memory_order_release);
            if (slot == outer) return;
        }
        if (slot) {
            if (!g_filter_conflict_logged) {
                g_filter_conflict_logged = true;
                swlog("fallen trees: the pair cache already has an overlap filter (%p); vehicles keep moving trunks", slot);
            }
            return;
        }
        slot = &g_vehicle_trunk_filter;
        if (g_filtered_cache != cache) {
            g_filtered_cache = cache;
            swlog("fallen trees: vehicles no longer move fallen trunks (overlap filter on pair cache %p), as on vanilla clients",
                  static_cast<void*>(cache));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall integrate_launch_detour(void* world, double dt)
{
    if (g_vehicle_filter) ensure_vehicle_filter(static_cast<uint8_t*>(world));
    if (g_tracked_n.load(std::memory_order_acquire)) limit_launches(static_cast<uint8_t*>(world), GetTickCount64());
    g_integrate_orig(world, dt);
}

// The live angular velocity of fallen trunk `id` in manager `m`'s ring; false = not found / not trustworthy.
bool live_spin(uint8_t* m, uint32_t id, float out[3])
{
    __try {
        auto* data = *reinterpret_cast<uint8_t**>(m + g_count - 0x10);
        const uint32_t cap = *reinterpret_cast<uint32_t*>(m + g_count - 8);
        const uint32_t head = *reinterpret_cast<uint32_t*>(m + g_count - 4);
        const uint32_t count = *reinterpret_cast<uint32_t*>(m + g_count);
        if (!data || !cap || count > cap || count > 4 * kMaxFallen) return false;
        for (uint32_t i = 0; i < count; i++) {
            uint8_t* rec = ring_record(data, cap, head, i);
            if (!rec || *reinterpret_cast<uint32_t*>(rec + kRecId) != id) continue;
            auto* obj = *reinterpret_cast<uint8_t**>(rec + kRecObject);
            if (!obj) return false;
            auto* body = *reinterpret_cast<uint8_t**>(obj + kObjBody);
            if (!body || *reinterpret_cast<uint8_t**>(body + kBodyUser) != obj ||
                *reinterpret_cast<int*>(body + kBodyType) != kRigidBody)
                return false;
            double w[3];
            memcpy(w, body + kBodyAngVel, sizeof w);
            if (!std::isfinite(w[0]) || !std::isfinite(w[1]) || !std::isfinite(w[2])) return false;
            const double mag = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
            const double scale = mag > kMaxSpin ? kMaxSpin / mag : 1.0;
            for (int k = 0; k < 3; k++) out[k] = static_cast<float>(w[k] * scale);
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

void __fastcall spin_reply_detour(void* queue, uint32_t id, const float* stock)
{
    float live[3];
    uint8_t* m = g_manager.load(std::memory_order_acquire);
    if (m && live_spin(m, id, live)) {
        const uint64_t n = g_spin_live.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_log_falls || g_spin_logged.fetch_add(1, std::memory_order_relaxed) < 5)
            swlog("fallen trees: trunk %u's spin answered with the host's %.2f, %.2f, %.2f rad/s (%llu live, %llu stock)",
                  id, live[0], live[1], live[2], static_cast<unsigned long long>(n),
                  static_cast<unsigned long long>(g_spin_stock.load(std::memory_order_relaxed)));
        g_spin_orig(queue, id, live);
        return;
    }
    g_spin_stock.fetch_add(1, std::memory_order_relaxed);
    if (g_log_falls) swlog("fallen trees: trunk %u's spin answered with the stock vector (not found / not trustworthy)", id);
    g_spin_orig(queue, id, stock);
}

// The scene object of the ring's newest record if it is trunk `id` (the fall just added it), else null.
const void* newest_trunk(uint8_t* m, uint32_t id)
{
    __try {
        auto* data = *reinterpret_cast<uint8_t**>(m + g_count - 0x10);
        const uint32_t cap = *reinterpret_cast<uint32_t*>(m + g_count - 8);
        const uint32_t head = *reinterpret_cast<uint32_t*>(m + g_count - 4);
        const uint32_t count = *reinterpret_cast<uint32_t*>(m + g_count);
        if (!data || !cap || !count || count > cap) return nullptr;
        uint8_t* rec = ring_record(data, cap, head, count - 1);
        if (!rec || *reinterpret_cast<uint32_t*>(rec + kRecId) != id) return nullptr;
        return *reinterpret_cast<void**>(rec + kRecObject);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// One line per fall: what the host broadcasts (group key, index, ID), where its standing tree was, where the trunk
// record starts. Returns false if anything wasn't readable (logged as such).
bool describe_fall(uint8_t* m, uint8_t* group, uint32_t index, uint32_t id, char* out, size_t size)
{
    __try {
        int32_t key[2];
        memcpy(key, group + kGroupKey, sizeof key);
        double base[3];
        memcpy(base, group + kGroupBase, sizeof base);
        auto* tdata = *reinterpret_cast<uint8_t**>(group);
        const uint32_t tcap = *reinterpret_cast<uint32_t*>(group + 8);
        const uint32_t thead = *reinterpret_cast<uint32_t*>(group + 0xc);
        const uint32_t tcount = *reinterpret_cast<uint32_t*>(group + 0x10);
        double tree[3] = {base[0], base[1], base[2]};
        if (tdata && tcap && index < tcount) {
            const float* t = reinterpret_cast<const float*>(tdata + size_t((thead + index) % tcap) * 0x10);
            for (int k = 0; k < 3; k++) tree[k] += t[k];
        }
        double rec_pos[3] = {};
        bool found = false;
        auto* data = *reinterpret_cast<uint8_t**>(m + g_count - 0x10);
        const uint32_t cap = *reinterpret_cast<uint32_t*>(m + g_count - 8);
        const uint32_t head = *reinterpret_cast<uint32_t*>(m + g_count - 4);
        const uint32_t count = *reinterpret_cast<uint32_t*>(m + g_count);
        if (data && cap && count && count <= cap) {
            uint8_t* rec = ring_record(data, cap, head, count - 1);
            if (rec && *reinterpret_cast<uint32_t*>(rec + kRecId) == id) {
                memcpy(rec_pos, rec + kRecPos, sizeof rec_pos);
                found = true;
            }
        }
        snprintf(out, size,
                 "fell id=%u key=%d,%d index=%u/%u tree=%.2f,%.2f,%.2f record=%s%.2f,%.2f,%.2f ring=%u", id, key[0],
                 key[1], index, tcount, tree[0], tree[1], tree[2], found ? "" : "(not added) ", rec_pos[0], rec_pos[1],
                 rec_pos[2], count);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        snprintf(out, size, "fell id=%u index=%u: group or ring not readable", id, index);
        return false;
    }
}

int fix(uint8_t* m)
{
    int fixed = 0;
    __try {
        auto* data = *reinterpret_cast<uint8_t**>(m + g_count - 0x10);
        const uint32_t cap = *reinterpret_cast<uint32_t*>(m + g_count - 8);
        const uint32_t head = *reinterpret_cast<uint32_t*>(m + g_count - 4);
        const uint32_t count = *reinterpret_cast<uint32_t*>(m + g_count);
        if (!data || !cap || count > cap || count > 4 * kMaxFallen) return 0;
        for (uint32_t i = 0; i < count; i++) {
            uint8_t* rec = ring_record(data, cap, head, i);
            if (!rec) continue;
            auto* obj = *reinterpret_cast<uint8_t**>(rec + kRecObject);
            if (!obj) continue;
            auto*& tag = *reinterpret_cast<uint8_t**>(obj + kObjTag);
            if (tag != rec + kRecTag) {
                tag = rec + kRecTag;
                fixed++;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (!g_unreadable.exchange(true)) swlog("fallen trees: the tree manager's ring wasn't readable; left as it was");
        return 0;
    }
    return fixed;
}

// --- trunk sync ---
constexpr const char* kTrunkTopic = "physics_fixes.trunks";
constexpr uintptr_t kIsHost = 0x140ceb6ff;
constexpr ULONGLONG kTrunkReapplyMs = 5000, kTrunkResendAllMs = 10000;
ULONGLONG g_trunk_settle_ms = 3000; // a client trunk at rest this long (and this old) may be moved
constexpr int kKnownMax = 256, kHostPosesMax = 512;
struct Known {
    const uint8_t* rec;
    trunk_sync::Key key;
    ULONGLONG made, rest_since, applied_at;
    trunk_sync::Pose sent;    // host: the pose last sent
    trunk_sync::Pose applied; // client: the host pose last applied
    bool has_sent, has_applied;
};
struct HostPose {
    trunk_sync::Key key;
    trunk_sync::Pose pose;
    ULONGLONG at;
};
struct Apply {
    const void* obj; // compared with bodies' back-pointers only
    trunk_sync::Pose pose;
};
bool g_sync = false;
const volatile uint8_t* g_is_host_flag = nullptr;
SRWLOCK g_sync_lock = SRWLOCK_INIT; // g_known, g_host_poses
Known g_known[kKnownMax];
int g_known_n = 0;
HostPose g_host_poses[kHostPosesMax];
int g_host_poses_n = 0;
SRWLOCK g_apply_lock = SRWLOCK_INIT;
std::vector<Apply> g_apply; // game lane -> physics thread
std::atomic<bool> g_apply_pending{false};
swml_handle g_sync_task = 0, g_sync_topic = 0;
ULONGLONG g_last_full = 0, g_sync_log = 0;
std::atomic<uint64_t> g_s_sent{0}, g_s_msgs{0}, g_s_peers{0}, g_s_recv{0}, g_s_bad{0}, g_s_queued{0}, g_s_moved{0},
    g_s_far{0}, g_s_unknown{0}, g_s_faults{0};
std::atomic<double> g_s_max_off{0};

bool is_host() { return dedicated_server() || (g_is_host_flag && *g_is_host_flag); }

// Fall detour: the newest record (trunk `id`) came from tree `index` of `group`.
void remember_trunk(uint8_t* m, const uint8_t* group, uint32_t index, uint32_t id)
{
    trunk_sync::Key key{};
    const uint8_t* rec = nullptr;
    __try {
        auto* data = *reinterpret_cast<uint8_t**>(m + g_count - 0x10);
        const uint32_t cap = *reinterpret_cast<uint32_t*>(m + g_count - 8);
        const uint32_t head = *reinterpret_cast<uint32_t*>(m + g_count - 4);
        const uint32_t count = *reinterpret_cast<uint32_t*>(m + g_count);
        if (!data || !cap || !count || count > cap) return;
        rec = ring_record(data, cap, head, count - 1);
        if (!rec || *reinterpret_cast<const uint32_t*>(rec + kRecId) != id) return;
        memcpy(key.group, group + kGroupKey, sizeof key.group);
        key.index = index;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_sync_lock);
    int at = -1;
    for (int i = 0; i < g_known_n; i++)
        if (g_known[i].rec == rec || g_known[i].key == key) at = i; // a record reused, or the tree felled again
    if (at < 0) {
        if (g_known_n == kKnownMax) { // full: the oldest goes (the ring holds 50)
            memmove(g_known, g_known + 1, sizeof(Known) * (kKnownMax - 1));
            g_known_n--;
        }
        at = g_known_n++;
    }
    g_known[at] = Known{rec, key, now, 0, 0, {}, {}, false, false};
    ReleaseSRWLockExclusive(&g_sync_lock);
}

// A ring record's trunk body and its pose; false if it isn't one (yet).
bool trunk_body(const uint8_t* rec, const uint8_t** obj_out, trunk_sync::Pose& pose, bool& rest)
{
    __try {
        const auto* obj = *reinterpret_cast<const uint8_t* const*>(rec + kRecObject);
        if (!obj) return false;
        const auto* body = *reinterpret_cast<const uint8_t* const*>(obj + kObjBody);
        if (!body || *reinterpret_cast<const uint8_t* const*>(body + kBodyUser) != obj ||
            *reinterpret_cast<const int*>(body + kBodyType) != kRigidBody)
            return false;
        double basis[12], v[3], w[3];
        memcpy(basis, body + kObjXform, sizeof basis);
        memcpy(pose.pos, body + kObjOrigin, sizeof pose.pos);
        memcpy(v, body + kBodyLinVel, sizeof v);
        memcpy(w, body + kBodyAngVel, sizeof w);
        trunk_sync::quat_from_basis(basis, pose.rot);
        rest = trunk_sync::at_rest(v, w);
        *obj_out = obj;
        return trunk_sync::plausible(pose);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_s_faults.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
}

// The ring's records now (game lane: the thread that changes the ring); false if unreadable.
bool ring_now(uint8_t* m, std::vector<const uint8_t*>& out)
{
    out.clear();
    __try {
        auto* data = *reinterpret_cast<uint8_t**>(m + g_count - 0x10);
        const uint32_t cap = *reinterpret_cast<uint32_t*>(m + g_count - 8);
        const uint32_t head = *reinterpret_cast<uint32_t*>(m + g_count - 4);
        const uint32_t count = *reinterpret_cast<uint32_t*>(m + g_count);
        if (!data || !cap || count > cap || count > 4 * kMaxFallen) return false;
        for (uint32_t i = 0; i < count; i++)
            if (const uint8_t* rec = ring_record(data, cap, head, i)) out.push_back(rec);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void send_trunks(const std::vector<trunk_sync::Entry>& batch)
{
    std::vector<swml_peer> peers;
    if (batch.empty() || swml2::peers(peers) != SWML_OK || peers.empty()) return;
    for (size_t at = 0; at < batch.size(); at += trunk_sync::kPerMessage) {
        uint8_t buf[trunk_sync::kMaxPayload];
        const size_t n = std::min(trunk_sync::kPerMessage, batch.size() - at);
        const size_t size = trunk_sync::pack(batch.data() + at, n, buf, sizeof buf);
        for (const swml_peer& peer : peers) {
            swml_handle op = 0;
            if (swml2::send(peer, kTrunkTopic, buf, uint32_t(size), op) == SWML_OK) g_s_msgs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g_s_sent.fetch_add(batch.size(), std::memory_order_relaxed);
    g_s_peers.store(peers.size(), std::memory_order_relaxed);
}

// Game lane, once a second (and right after a host pose arrives, on a client).
void trunk_sync_pass()
{
    uint8_t* m = g_manager.load(std::memory_order_acquire);
    std::vector<const uint8_t*> ring;
    if (!m || !ring_now(m, ring)) return;
    const ULONGLONG now = GetTickCount64();
    const bool host = is_host();
    const bool full = host && now - g_last_full >= kTrunkResendAllMs;
    if (full) g_last_full = now;
    std::vector<trunk_sync::Entry> batch;
    std::vector<Apply> apply;
    AcquireSRWLockExclusive(&g_sync_lock);
    int w = 0;
    for (int i = 0; i < g_known_n; i++) { // records that left the ring are forgotten
        bool in = false;
        for (const uint8_t* r : ring) in |= r == g_known[i].rec;
        if (in) g_known[w++] = g_known[i];
    }
    g_known_n = w;
    for (int i = 0; i < g_known_n; i++) {
        Known& k = g_known[i];
        const uint8_t* obj = nullptr;
        trunk_sync::Pose pose{};
        bool rest = false;
        if (!trunk_body(k.rec, &obj, pose, rest)) continue;
        if (!rest) {
            k.rest_since = 0;
            continue;
        }
        if (!k.rest_since) k.rest_since = now;
        if (host) {
            if (full || !k.has_sent || trunk_sync::differs(pose, k.sent, trunk_sync::kSendMoveM, trunk_sync::kSendTurn)) {
                batch.push_back(trunk_sync::Entry{k.key, pose});
                k.sent = pose, k.has_sent = true;
            }
            continue;
        }
        // client: the host's pose of this tree, if any
        const HostPose* hp = nullptr;
        for (int j = 0; j < g_host_poses_n; j++)
            if (g_host_poses[j].key == k.key && now - g_host_poses[j].at <= trunk_sync::kHostPoseMs) hp = &g_host_poses[j];
        if (!hp || now - k.rest_since < g_trunk_settle_ms || now - k.made < g_trunk_settle_ms) continue;
        if (!trunk_sync::differs(pose, hp->pose, trunk_sync::kApplyMoveM, trunk_sync::kApplyTurn)) continue;
        if (k.has_applied && !trunk_sync::differs(hp->pose, k.applied, 0.01, 0.01) && now - k.applied_at < kTrunkReapplyMs)
            continue; // just put there; give it time
        const double off = trunk_sync::distance(pose, hp->pose);
        if (off > trunk_sync::kSameTrunkM) {
            g_s_far.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        apply.push_back(Apply{obj, hp->pose});
        k.applied = hp->pose, k.applied_at = now, k.has_applied = true;
        if (off > g_s_max_off.load(std::memory_order_relaxed)) g_s_max_off.store(off, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_sync_lock);
    if (host) {
        send_trunks(batch);
    } else if (!apply.empty()) {
        AcquireSRWLockExclusive(&g_apply_lock);
        g_apply.insert(g_apply.end(), apply.begin(), apply.end());
        if (g_apply.size() > 256) g_apply.erase(g_apply.begin(), g_apply.end() - 256);
        g_apply_pending.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_apply_lock);
        g_s_queued.fetch_add(apply.size(), std::memory_order_relaxed);
    }
    if (now - g_sync_log >= 30000) {
        if (g_sync_log && (g_s_sent || g_s_recv || g_s_queued || g_s_bad || g_s_faults))
            swlog("trunk sync 30s: %s; %d trunks known; sent %llu poses in %llu messages to %llu peer(s); received %llu poses (%llu "
                  "unreadable messages); %llu client trunks put where the host's rest (%llu done on the physics thread, farthest "
                  "%.1f m), %llu left alone (another tree's: over %.0f m apart); %llu faults",
                  host ? "host" : "client", g_known_n, (unsigned long long)g_s_sent.exchange(0), (unsigned long long)g_s_msgs.exchange(0),
                  (unsigned long long)g_s_peers.load(), (unsigned long long)g_s_recv.exchange(0), (unsigned long long)g_s_bad.exchange(0),
                  (unsigned long long)g_s_queued.exchange(0), (unsigned long long)g_s_moved.exchange(0), g_s_max_off.exchange(0),
                  (unsigned long long)g_s_far.exchange(0), trunk_sync::kSameTrunkM, (unsigned long long)g_s_faults.exchange(0));
        g_sync_log = now;
    }
}

void on_trunk_task(const swml_event*, void*) { trunk_sync_pass(); }

// Game lane: the host's poses.
void on_trunks(const swml_event* event, void*)
{
    if (!event || event->data_size < sizeof(swml_peer) + sizeof(uint32_t) || is_host()) return;
    const auto* msg = static_cast<const swml_network_message*>(event->data);
    trunk_sync::Entry e[trunk_sync::kPerMessage];
    const size_t n = msg->data_size <= SWML_NET_MAX_PAYLOAD ? trunk_sync::unpack(msg->data, msg->data_size, e, trunk_sync::kPerMessage) : 0;
    if (!n) {
        g_s_bad.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_sync_lock);
    for (size_t i = 0; i < n; i++) {
        int at = -1;
        for (int j = 0; j < g_host_poses_n; j++)
            if (g_host_poses[j].key == e[i].key) at = j;
        if (at < 0) {
            if (g_host_poses_n == kHostPosesMax) { // the oldest heard goes
                int old = 0;
                for (int j = 1; j < g_host_poses_n; j++)
                    if (g_host_poses[j].at < g_host_poses[old].at) old = j;
                at = old;
            } else {
                at = g_host_poses_n++;
            }
        }
        g_host_poses[at] = HostPose{e[i].key, e[i].pose, now};
    }
    ReleaseSRWLockExclusive(&g_sync_lock);
    g_s_recv.fetch_add(n, std::memory_order_relaxed);
    trunk_sync_pass();
}

void __fastcall fall_detour(void* m, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7, void* a8)
{
    g_orig(m, a2, a3, a4, a5, a6, a7, a8);
    g_calls.fetch_add(1, std::memory_order_relaxed);
    g_manager.store(static_cast<uint8_t*>(m), std::memory_order_release);
    if (g_launch || (g_log_falls && g_integrate_orig)) // the cap, and the contact log (both run before integration)
        if (const void* obj = newest_trunk(static_cast<uint8_t*>(m), static_cast<uint32_t>(uintptr_t(a4))))
            track_fall(obj, static_cast<uint32_t>(uintptr_t(a4)), GetTickCount64());
    if (g_sync && a2)
        remember_trunk(static_cast<uint8_t*>(m), static_cast<const uint8_t*>(a2), static_cast<uint32_t>(uintptr_t(a3)),
                       static_cast<uint32_t>(uintptr_t(a4)));
    if (g_log_falls && a2) {
        char line[256];
        describe_fall(static_cast<uint8_t*>(m), static_cast<uint8_t*>(a2), static_cast<uint32_t>(uintptr_t(a3)),
                      static_cast<uint32_t>(uintptr_t(a4)), line, sizeof line);
        swlog("fallen trees: %s", line);
    }
    if (!g_fix_tags) return;
    if (const int n = fix(static_cast<uint8_t*>(m))) {
        const uint64_t total = g_fixed.fetch_add(uint64_t(n)) + uint64_t(n);
        if (g_logged.fetch_add(1) < 5)
            swlog("fallen trees: %d trunk(s) pointed at moved records again (%llu so far, %llu trees fallen)", n,
                  static_cast<unsigned long long>(total), static_cast<unsigned long long>(g_calls.load()));
    }
}

size_t ring_count_offset(const uint8_t* f, size_t n, bool* pointers)
{
    size_t disp = 0;
    bool stride = false, heap = false, lea_tag = false, store_tag = false;
    for (size_t i = 0; i + 6 <= n; i++) {
        const uint8_t op = f[i], modrm = f[i + 1];
        uint32_t d;
        memcpy(&d, f + i + 2, 4);
        if (op == 0x83 && (modrm & 0xF8) == 0xB8 && (modrm & 7) != 4 && i + 7 <= n && f[i + 6] == kMaxFallen) {
            if (d < 0x40 || d > 0x1000 || (disp && disp != d)) return 0;
            disp = d;
        }
        if (op == 0x69 && (modrm & 0xC0) == 0xC0 && d == kRecord) stride = true;
        if (op == 0xB9 && i + 5 <= n && memcmp(f + i + 1, "\xC8\0\0\0", 4) == 0) heap = true;
        if (op == 0x8D && (modrm & 0xC0) == 0x80 && (modrm & 7) != 4 && d == kRecTag) lea_tag = true;
        if (op == 0x89 && (modrm & 0xC0) == 0x80 && (modrm & 7) != 4 && d == kObjTag) store_tag = true;
    }
    if (stride == heap || !lea_tag || !store_tag) return 0;
    *pointers = heap;
    return disp;
}

// The dedicated server's own function: it reads 6 arguments, so the port data doesn't call it the client's (the ring
// sits 8 bytes lower there, read from its code like on the client).
uintptr_t server_fall()
{
    return game_live_server_native(0x6afb8253, 0x14046a0b0);
}

bool install()
{
    g_fix_tags = GetPrivateProfileIntW(L"fixes", L"fallen_trees", 1, settings_ini()) != 0;
    const bool spin = GetPrivateProfileIntW(L"fixes", L"fallen_tree_spin", 1, settings_ini()) != 0;
    g_log_falls = GetPrivateProfileIntW(L"fixes", L"fallen_tree_log", 0, settings_ini()) != 0;
    const bool launch = dedicated_server() && GetPrivateProfileIntW(L"fixes", L"fallen_tree_launch", 0, settings_ini()) != 0;
    const UINT launch_ms = GetPrivateProfileIntW(L"fixes", L"fallen_tree_launch_ms", 4000, settings_ini());
    g_launch_ms = launch_ms < 500 ? 500 : launch_ms > 30000 ? 30000 : launch_ms;
    // 0 (default): on a dedicated server, vehicles don't move fallen trunks, as on every vanilla client.
    const bool vehicle_filter =
        dedicated_server() && GetPrivateProfileIntW(L"fixes", L"fallen_tree_vehicles", 0, settings_ini()) == 0;
    const bool sync = GetPrivateProfileIntW(L"fixes", L"trunk_sync", 1, settings_ini()) != 0;
    if (!g_fix_tags && !spin && !g_log_falls && !launch && !vehicle_filter && !sync) {
        swlog("fallen trees: off in settings.ini");
        return true;
    }
    const bool server = dedicated_server();
    auto* f = reinterpret_cast<const uint8_t*>(server ? server_fall() : game_live(kTreeFall));
    if (!f) {
        if (server) game_code_missing("the tree manager's fall function (fallen trees)");
        return false;
    }
    auto function_start = [](const uint8_t* a, DWORD64* image) -> const RUNTIME_FUNCTION* {
        const RUNTIME_FUNCTION* r = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(a), image, nullptr);
        return r && *image + r->BeginAddress == reinterpret_cast<DWORD64>(a) && r->EndAddress > r->BeginAddress ? r : nullptr;
    };
    DWORD64 image = 0;
    bool moved_start = false;
    if (!server && !function_start(f, &image)) {
        static constexpr uint8_t kNullGroup[5] = {0x48, 0x85, 0xD2, 0x0F, 0x84};
        if (function_start(f - 9, &image) && !memcmp(f - 9, kNullGroup, sizeof kNullGroup)) f -= 9, moved_start = true;
    }
    // Scanned to the end of the function's unwind entry (the ring's reads are all in its first fragment).
    const RUNTIME_FUNCTION* rf = function_start(f, &image);
    size_t off = 0;
    bool pointers = false;
    if (rf) {
        __try {
            off = ring_count_offset(f, rf->EndAddress - rf->BeginAddress, &pointers);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            off = 0;
        }
    }
    if (!off) {
        game_code_missing("the fallen-tree ring in the tree manager's fall function (fallen trees)");
        return false;
    }
    g_count = off;
    g_pointer_ring = pointers;
    void* detour = reinterpret_cast<void*>(&fall_detour);
    if (server || moved_start ? !hook_address(reinterpret_cast<uintptr_t>(f), detour, reinterpret_cast<void**>(&g_orig))
                              : !hook_game(kTreeFall, detour, reinterpret_cast<void**>(&g_orig)))
        return false;
    if (g_fix_tags && g_pointer_ring) {
        g_fix_tags = false;
        swlog("fallen trees: the game keeps fallen-tree records in place itself since v1.15.28 (heap records); tag fix not needed");
    } else if (g_fix_tags) {
        swlog("fallen trees: trunks' contact tags follow their records when the ring moves (count at manager +0x%zx)",
              off);
    }
    // Spin answers: the event constructor has one caller (the host's request handler), 3 register arguments, and no
    // caller keeps a volatile register across it (check_hook_args / check_hook_preserved on client and server).
    if (spin) {
        if (hook_game(kSpinReply, reinterpret_cast<void*>(&spin_reply_detour), reinterpret_cast<void**>(&g_spin_orig)))
            swlog("fallen trees: the host answers trunk spin requests with the trunk's live angular velocity");
        else
            swlog("fallen trees: the trunk spin answer isn't hookable here; clients get the stock (zero) spin");
    }
    if (vehicle_filter) {
        g_bp_vtable = native_find_vtable("btDbvtBroadphase");
        g_cache_vtable = native_find_vtable("btHashedOverlappingPairCache");
        if (!g_bp_vtable || !g_cache_vtable) game_code_missing("the Bullet pair cache (fallen trees: vehicle filter)");
    }
    if (sync) {
        g_is_host_flag = server ? nullptr : game_ptr<const volatile uint8_t*>(kIsHost);
        if (!server && !g_is_host_flag) {
            swlog("fallen trees: trunk sync off (the host flag isn't known on this build)");
        } else if (!swml2::api() || swml2::on(kTrunkTopic, &on_trunks, nullptr, g_sync_topic) != SWML_OK ||
                   swml2::task(SWML_LANE_GAME, &on_trunk_task, nullptr, g_sync_task, 1000, 1000) != SWML_OK) {
            swml2::cancel(g_sync_topic);
            swlog("fallen trees: trunk sync off (the SDK's network or task service isn't available)");
        } else {
            g_sync = true;
            swlog("fallen trees: trunk sync on (the host sends where its fallen trunks rest; a client puts its own trunk of the same "
                  "tree there once both rest; needs Network Fixes on both PCs; \"trunk sync 30s\" lines)");
        }
    }
    const bool filter_ready = vehicle_filter && g_bp_vtable && g_cache_vtable;
    if (launch || filter_ready) {
        if (hook_bullet(kIntegrate, "btDiscreteDynamicsWorld", 35, reinterpret_cast<void*>(&integrate_launch_detour),
                        reinterpret_cast<void**>(&g_integrate_orig))) {
            g_launch = launch;
            g_vehicle_filter = filter_ready;
            if (launch)
                swlog("fallen trees: a fallen trunk's first %llu ms are capped at %.1f m/s across, %.1f m/s up, %.1f rad/s "
                      "(it falls where it stood, as on the clients)",
                      static_cast<unsigned long long>(g_launch_ms), kLaunchHorizontal, kLaunchUp, kLaunchSpin);
            if (filter_ready) swlog("fallen trees: vehicle filter ready (applied to the world's pair cache at its next step)");
        } else {
            swlog("fallen trees: integrateTransforms isn't hookable here; trunks aren't launch-limited and vehicles still move them");
        }
    }
    return true;
}

HookRegistrar reg{{"fallen trees", /*needs_known_build=*/true, &install}};

// Physics thread, before a step: the queued client trunks are put where the host's rest.
int apply_trunks(uint8_t* world, const std::vector<Apply>& todo)
{
    int moved = 0;
    __try {
        const int n = *reinterpret_cast<const int*>(world + 0x0c);
        auto* const* objs = *reinterpret_cast<uint8_t* const* const*>(world + 0x18);
        if (!objs || n <= 0 || n > 1000000) return 0;
        for (int i = 0; i < n; i++) {
            uint8_t* o = objs[i];
            if (!o) continue;
            const void* user = *reinterpret_cast<void* const*>(o + kBodyUser);
            const Apply* a = nullptr;
            for (const Apply& x : todo)
                if (x.obj == user) a = &x;
            if (!a || *reinterpret_cast<const int*>(o + kBodyType) != kRigidBody || (*reinterpret_cast<const int*>(o + kBodyFlags) & 3))
                continue;
            double basis[12];
            trunk_sync::basis_from_quat(a->pose.rot, basis);
            for (size_t at : {kObjXform, kObjInterpXform}) {
                memcpy(o + at, basis, sizeof basis);
                memcpy(o + at + 0x60, a->pose.pos, sizeof a->pose.pos);
            }
            double* v = reinterpret_cast<double*>(o + kBodyLinVel);
            double* w = reinterpret_cast<double*>(o + kBodyAngVel);
            for (int k = 0; k < 3; k++) v[k] = 0, w[k] = 0;
            int& act = *reinterpret_cast<int*>(o + kObjActivation);
            if (act == 2) act = 1; // asleep: awake for a step so its broadphase box follows, then it sleeps again
            moved++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_s_faults.fetch_add(1, std::memory_order_relaxed);
    }
    return moved;
}

} // namespace

void fallen_trunks_before_step(void* world)
{
    if (!g_apply_pending.load(std::memory_order_acquire) || !world) return;
    std::vector<Apply> todo;
    AcquireSRWLockExclusive(&g_apply_lock);
    todo.swap(g_apply);
    g_apply_pending.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_apply_lock);
    if (!todo.empty()) g_s_moved.fetch_add(uint64_t(apply_trunks(static_cast<uint8_t*>(world), todo)), std::memory_order_relaxed);
}
