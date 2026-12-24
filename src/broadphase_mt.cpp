
#include "ab_turn.h"
#include "cpus.h"
#include "bullet_rtti.h"
#include "census_kinds.h"
#include "exact_tree.h"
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
#include <condition_variable>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr uintptr_t kUpdateAabbs = 0x1400da740, kSetAabb = 0x1400ccce0, kCollideTT = 0x1400ce8c0;
constexpr uintptr_t kAlignedAllocFn = 0x140cbf728, kAlignedFreeFn = 0x140cbf720; // variables
constexpr size_t kWorldBroadphase = 0x78, kWorldForceAll = 0x88;
constexpr size_t kBpSet0 = 0x08, kBpSet1 = 0x48, kBpPairCache = 0xa0, kBpPrediction = 0xa8, kBpNewPairs = 0xc0, kBpDeferred = 0xe5;
constexpr size_t kProxyLeaf = 0x60, kProxyStage = 0x78;
constexpr size_t kNodeData = 0x48, kNodeChild1 = 0x50;
constexpr int kStageFixed = 2;

using UpdateAabbs_t = void(__fastcall*)(void* world);
using SetAabb_t = void(__fastcall*)(void* bp, void* proxy, const double* aabb_min, const double* aabb_max, void* dispatcher);
using AddPair_t = void*(__fastcall*)(void* cache, void* a, void* b);

UpdateAabbs_t o_update_aabbs = nullptr;
SetAabb_t o_set_aabb = nullptr;

bool g_on = true, g_broken = false;
int g_verify_every = 64;
uint64_t g_verified = 0;
int g_threads = 1;
double g_prediction = -1;
double g_game_prediction = 0; // what the game had there
bool g_prediction_logged = false;

AbTurn g_exact_turn{"exact_pairs"}; // [broadphase] exact_order (2: on and off in turns, for measuring)
bool g_exact_ready = false;         // our setAabb does what the game's does
bool g_exact = false;               // this step
int g_exact_every = 0;              // exact_check
exact_tree::Moves g_moves;
void *g_alloc_var = nullptr, *g_free_var = nullptr; // Bullet's sAlignedAllocFunc / sAlignedFreeFunc
exact_tree::Alloc_t bullet_alloc() { return *static_cast<exact_tree::Alloc_t*>(g_alloc_var); }
exact_tree::Free_t bullet_free() { return *static_cast<exact_tree::Free_t*>(g_free_var); }

bool g_collecting = false;      // inside our updateAabbs on the physics thread
DWORD g_collecting_tid = 0;     // that thread: a setAabb from any other thread meanwhile isn't recorded (g_moved is
                                // the physics thread's alone)
std::vector<uint8_t*> g_moved;  // proxies whose search was deferred, in the game's order

// --- read-only collideTTpersistentStack ---------------------------------------------------------------------------
struct Node {
    double min[4], max[4];
    Node* parent;
    Node* c0; // childs[0] / data
    Node* c1; // childs[1]; 0 for a leaf
};
static_assert(offsetof(Node, c0) == kNodeData && offsetof(Node, c1) == kNodeChild1, "btDbvtNode layout");
inline bool internal(const Node* n) { return n->c1 != nullptr; }
inline bool intersect(const Node* a, const Node* b)
{
    return a->min[0] <= b->max[0] && b->min[0] <= a->max[0] && a->min[1] <= b->max[1] && b->min[1] <= a->max[1] &&
           a->min[2] <= b->max[2] && b->min[2] <= a->max[2];
}

using exact_tree::Found;

// Pushes found pairs to out, in the game's order.
void search(const Node* root, const Node* leaf, std::vector<std::pair<const Node*, const Node*>>& stack, std::vector<Found>& out)
{
    if (!root || !leaf) return;
    stack.clear();
    stack.push_back({root, leaf});
    while (!stack.empty()) {
        auto [a, b] = stack.back();
        stack.pop_back();
        if (a == b) {
            if (internal(a)) {
                stack.push_back({a->c0, a->c0});
                stack.push_back({a->c1, a->c1});
                stack.push_back({a->c0, a->c1});
            }
        } else if (intersect(a, b)) {
            if (internal(a)) {
                if (internal(b)) {
                    stack.push_back({a->c0, b->c0});
                    stack.push_back({a->c1, b->c0});
                    stack.push_back({a->c0, b->c1});
                    stack.push_back({a->c1, b->c1});
                } else {
                    stack.push_back({a->c0, b});
                    stack.push_back({a->c1, b});
                }
            } else if (internal(b)) {
                stack.push_back({a, b->c0});
                stack.push_back({a, b->c1});
            } else {
                out.push_back({a->c0, b->c0});
            }
        }
    }
}

// --- workers ----------------------------------------------------------------------------------------------------------
struct Slot { // one per thread
    std::vector<Found> found;
    std::vector<std::pair<const Node*, const Node*>> stack;
    std::vector<const exact_tree::Node*> exact_stack;
};
struct Result { // one per moved proxy
    uint32_t slot, begin, count;
    uint64_t cyc;
};

Slot g_slots[16];
std::vector<Result> g_results;
bool g_census = false;
const Node *g_root0 = nullptr, *g_root1 = nullptr;
std::atomic<int> g_next{0};
constexpr int kChunk = 32;

void run_searches(int slot)
{
    Slot& s = g_slots[slot];
    int n = static_cast<int>(g_results.size());
    for (;;) {
        int start = g_next.fetch_add(kChunk, std::memory_order_relaxed);
        if (start >= n) return;
        int end = std::min(start + kChunk, n);
        for (int i = start; i < end; i++) {
            uint32_t begin = static_cast<uint32_t>(s.found.size());
            if (g_exact) {
                g_moves.search(size_t(i), s.exact_stack, s.found);
                g_results[i] = {static_cast<uint32_t>(slot), begin, static_cast<uint32_t>(s.found.size()) - begin, 0};
                continue;
            }
            auto leaf = *reinterpret_cast<const Node* const*>(g_moved[i] + kProxyLeaf);
            uint64_t t0 = g_census ? __rdtsc() : 0;
            search(g_root1, leaf, s.stack, s.found);
            search(g_root0, leaf, s.stack, s.found);
            g_results[i] = {static_cast<uint32_t>(slot), begin, static_cast<uint32_t>(s.found.size()) - begin,
                            g_census ? __rdtsc() - t0 : 0};
        }
    }
}

void run_searches_job(int slot, void*) { run_searches(slot); }

using CollideTT_t = void(__fastcall*)(void* tree, const void* root, const void* leaf, void** collider);
// The functions found on a dedicated server (bullet_rtti.h); a game client uses the port data, as before.
bool g_server = false;
CollideTT_t g_srv_collide = nullptr;
uintptr_t g_srv_set_aabb = 0, g_srv_single = 0;
BulletProfileScope g_srv_scope{};
CollideTT_t collide_tt()
{
    static const CollideTT_t client = g_server ? nullptr : game_ptr<CollideTT_t>(kCollideTT); // looked up once (3 us)
    return g_server ? g_srv_collide : client;
}
std::vector<Found> g_check;
void* __fastcall record_pair(void*, void* a, void* b)
{
    g_check.push_back({a, b});
    return nullptr;
}
void* g_fake_vtable[4] = {nullptr, reinterpret_cast<void*>(&record_pair), nullptr, nullptr};
struct FakeCache {
    void** vtable = g_fake_vtable;
} g_fake_cache;
alignas(16) uint8_t g_fake_bp[0x100];

bool verify(uint8_t* bp)
{
    auto collide = collide_tt();
    *reinterpret_cast<void**>(g_fake_bp + kBpPairCache) = &g_fake_cache;
    void* collider = g_fake_bp;
    size_t n = std::min<size_t>(g_moved.size(), 16);
    for (size_t i = 0; i < n; i++) {
        auto leaf = *reinterpret_cast<const void* const*>(g_moved[i] + kProxyLeaf);
        g_check.clear();
        collide(bp + kBpSet1, *reinterpret_cast<void* const*>(bp + kBpSet1), leaf, &collider);
        collide(bp + kBpSet0, *reinterpret_cast<void* const*>(bp + kBpSet0), leaf, &collider);
        const Result& r = g_results[i];
        const Found* f = g_slots[r.slot].found.data() + r.begin;
        bool same = g_check.size() == r.count;
        for (uint32_t k = 0; same && k < r.count; k++) same = g_check[k].a == f[k].a && g_check[k].b == f[k].b;
        if (!same) {
            swlog("broadphase mt: search of moved object %zu differs from the game's (%zu vs %u pairs); off", i, g_check.size(), r.count);
            return false;
        }
    }
    g_verified++;
    return true;
}

// --- exact_check: the game's setAabb on a copy of the whole broadphase ------------------------------------------------------------------
struct Twin {
    alignas(16) uint8_t bp[0x110];
    std::vector<exact_tree::Proxy> proxies;
    std::vector<const uint8_t*> real; // whose copy each is
    std::unordered_map<const void*, size_t> number;
    exact_tree::Recorder recorder;
    std::string wrong;
    bool made = false;

    exact_tree::Proxy* of(const void* proxy)
    {
        auto [it, fresh] = number.emplace(proxy, proxies.size());
        if (fresh) {
            if (proxies.size() == proxies.capacity()) return nullptr; // pointers into it must stay
            proxies.push_back(*static_cast<const exact_tree::Proxy*>(proxy));
            real.push_back(static_cast<const uint8_t*>(proxy));
        }
        return &proxies[it->second];
    }
    exact_tree::Node* copy(const exact_tree::Node* n, exact_tree::Node* up)
    {
        if (!n) return nullptr;
        struct Todo { const exact_tree::Node* from; exact_tree::Node* up; exact_tree::Node** to; };
        exact_tree::Node* root = nullptr;
        std::vector<Todo> todo{{n, up, &root}};
        while (!todo.empty()) {
            const Todo t = todo.back();
            todo.pop_back();
            auto* c = static_cast<exact_tree::Node*>(bullet_alloc()(sizeof(exact_tree::Node), 16));
            *c = *t.from, c->parent = t.up, c->step = c->note = 0;
            *t.to = c;
            if (c->c1) {
                todo.push_back({t.from->c0, c, &c->c0}), todo.push_back({t.from->c1, c, &c->c1});
            } else if (exact_tree::Proxy* p = of(t.from->c0)) {
                p->leaf = c, c->c0 = reinterpret_cast<exact_tree::Node*>(p);
            }
        }
        return root;
    }
    void make(const uint8_t* from)
    {
        using namespace exact_tree;
        memcpy(bp, from, 0x108);
        proxies.clear(), real.clear(), number.clear(), recorder.found.clear(), wrong.clear();
        const auto leaves = [&](size_t t) { return size_t(std::max(reinterpret_cast<const Tree*>(from + t)->leaves, 0)); };
        proxies.reserve(leaves(kMoving) + leaves(kResting) + 16);
        for (size_t t : {kMoving, kResting}) {
            auto& tree = *reinterpret_cast<Tree*>(bp + t);
            tree.root = copy(tree.root, nullptr), tree.spare = nullptr;
            memset(bp + t + 0x20, 0, 0x20), bp[t + 0x38] = 1; // the array it searches with
        }
        for (Proxy& p : proxies)
            for (Proxy*& l : p.links) l = l ? of(l) : nullptr;
        for (int i = 0; i < 3; ++i) {
            auto*& head = reinterpret_cast<Proxy**>(bp + kStages)[i];
            head = head ? of(head) : nullptr;
        }
        *reinterpret_cast<void**>(bp + kPairCache) = &recorder;
        bp[kDeferred] = 0;
        made = true;
    }
    void set(const void* proxy, const double* mn, const double* mx)
    {
        if (exact_tree::Proxy* p = of(proxy)) o_set_aabb(bp, p, mn, mx, nullptr);
        else wrong = "an object that is in no tree";
    }
    void compare(const uint8_t* ours, const std::vector<Result>& results)
    {
        using namespace exact_tree;
        const auto real_of = [&](const void* p) { return static_cast<const void*>(real[size_t(static_cast<const Proxy*>(p) - proxies.data())]); };
        size_t k = 0;
        for (const Result& r : results)
            for (uint32_t i = 0; i < r.count && wrong.empty(); ++i, ++k) {
                const Found& f = g_slots[r.slot].found[size_t(r.begin) + i];
                if (k >= recorder.found.size() || real_of(recorder.found[k].a) != f.a || real_of(recorder.found[k].b) != f.b) wrong = "another pair";
            }
        if (wrong.empty() && k != recorder.found.size()) wrong = "another number of pairs";
        for (size_t t : {kMoving, kResting}) {
            const Tree &a = *reinterpret_cast<const Tree*>(bp + t), &b = *reinterpret_cast<const Tree*>(ours + t);
            if (wrong.empty() && (a.leaves != b.leaves || !same_tree(a.root, b.root, nullptr, nullptr, [&](const exact_tree::Node* x, const exact_tree::Node* y) { return real_of(x->c0) == y->c0; })))
                wrong = "another tree";
        }
    }
    void drop()
    {
        using namespace exact_tree;
        made = false;
        for (size_t t : {kMoving, kResting}) {
            auto& tree = *reinterpret_cast<Tree*>(bp + t);
            std::vector<exact_tree::Node*> all;
            if (tree.root) all.push_back(tree.root);
            while (!all.empty()) {
                auto* n = all.back();
                all.pop_back();
                if (n->c1) all.push_back(n->c0), all.push_back(n->c1);
                bullet_free()(n);
            }
            if (tree.spare) bullet_free()(tree.spare);
            if (void* mem = *reinterpret_cast<void**>(bp + t + 0x30)) bullet_free()(mem);
        }
    }
};
Twin g_twin;
uint64_t g_steps_all = 0; // sub-steps in the game's order, for exact_check
uint64_t g_exact_steps = 0, g_exact_checked = 0, g_exact_notes = 0;

// --- stats --------------------------------------------------------------------------------------------------------------
bool g_aabbs_on = true, g_aabbs_broken = false;
uint64_t g_aabb_steps = 0, g_aabb_objs = 0, g_aabb_checked = 0, g_cyc_boxes = 0, g_cyc_apply = 0;
uint64_t g_steps = 0, g_moved_total = 0, g_pairs_total = 0, g_cyc_update = 0, g_cyc_search = 0, g_cyc_add = 0;
ULONGLONG g_window = 0;
uint64_t g_window_tsc = 0;

struct KindStats {
    uint64_t boxes = 0, set_cyc = 0, moved = 0, search_cyc = 0, pairs = 0;
};
KindStats g_kind[census_kinds::kKindN];
uint64_t g_census_steps = 0;

void census_log(double cpm)
{
    if (!g_census_steps) return;
    double ss = double(g_census_steps);
    KindStats t;
    for (const KindStats& k : g_kind)
        t.boxes += k.boxes, t.set_cyc += k.set_cyc, t.moved += k.moved, t.search_cyc += k.search_cyc, t.pairs += k.pairs;
    uint64_t total = t.set_cyc + t.search_cyc;
    const KindStats& ci = g_kind[census_kinds::kCopyI];
    const KindStats& cp = g_kind[census_kinds::kCopyP];
    uint64_t copies = ci.set_cyc + ci.search_cyc + cp.set_cyc + cp.search_cyc;
    swlog("broadphase census 5s: %llu sub-steps; per sub-step %.0f boxes set (%.3f ms in setAabb), %.0f leaves moved and searched "
          "(%.3f thread-ms), %.0f pairs found; G-C3: host-moved copies %.0f%% of setAabb + search time (Tier P %.0f%%)",
          static_cast<unsigned long long>(g_census_steps), t.boxes / ss, t.set_cyc / cpm / ss, t.moved / ss, t.search_cyc / cpm / ss,
          t.pairs / ss, total ? 100.0 * copies / total : 0.0, total ? 100.0 * (cp.set_cyc + cp.search_cyc) / total : 0.0);
    for (int k = 0; k < census_kinds::kKindN; k++) {
        const KindStats& x = g_kind[k];
        if (!x.boxes && !x.moved) continue;
        swlog("  census boxes %-9s %7.1f set %.3f ms, %6.1f moved, search %.3f thread-ms, %7.1f pairs", census_kinds::kind_name(k),
              x.boxes / ss, x.set_cyc / cpm / ss, x.moved / ss, x.search_cyc / cpm / ss, x.pairs / ss);
    }
    for (KindStats& k : g_kind) k = KindStats{};
    g_census_steps = 0;
}

void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (!g_window) {
        g_window = now;
        g_window_tsc = __rdtsc();
        return;
    }
    if (now - g_window < 5000) return;
    double secs = (now - g_window) / 1000.0;
    double cpm = double(__rdtsc() - g_window_tsc) / (secs * 1000.0);
    double ss = g_steps ? double(g_steps) : 1.0;
    swlog("broadphase mt 5s: %.0f sub-steps/s, %llu verified, %.0f moved proxies and %.0f pairs reported per sub-step; per sub-step:"
          " leaf updates %.3f ms, searches %.3f ms (%d threads), adding pairs %.3f ms",
          g_steps / secs, static_cast<unsigned long long>(g_verified), g_moved_total / ss, g_pairs_total / ss, g_cyc_update / cpm / ss, g_cyc_search / cpm / ss, g_threads,
          g_cyc_add / cpm / ss);
    if (g_exact_steps)
        swlog("broadphase mt 5s: %llu sub-steps in the game's order: %.0f notes of what the trees looked like each; %llu compared with the game's setAabb, all alike",
              static_cast<unsigned long long>(g_exact_steps), double(g_exact_notes) / double(g_exact_steps), static_cast<unsigned long long>(g_exact_checked));
    g_exact_steps = g_exact_notes = 0;
    if (g_aabb_steps)
        swlog("broadphase mt 5s: AABBs %s: %.0f objects per sub-step, boxes %.3f ms (pool) + setAabb in order %.3f ms per sub-step, "
              "%llu self-checks ok",
              g_aabbs_broken ? "OFF after a self-check" : "on the pool", double(g_aabb_objs) / g_aabb_steps, g_cyc_boxes / cpm / g_aabb_steps,
              g_cyc_apply / cpm / g_aabb_steps, static_cast<unsigned long long>(g_aabb_checked));
    census_log(cpm);
    g_aabb_steps = g_aabb_objs = g_aabb_checked = g_cyc_boxes = g_cyc_apply = 0;
    g_steps = g_moved_total = g_pairs_total = g_cyc_update = g_cyc_search = g_cyc_add = 0;
    g_window = now;
    g_window_tsc = __rdtsc();
}

constexpr uintptr_t kSingleAabb = 0x1400da450, kProfStart = 0x140163440, kProfStop = 0x140163360, kUpdateAabbsName = 0x140ae0c08;
constexpr size_t kWorldObjCount = 0xc, kWorldObjs = 0x18, kWorldDispatcher = 0x28, kWorldInterp = 0x48;
constexpr size_t kObjXform = 0x10, kObjInterpXform = 0x90, kObjProxy = 0x180, kObjShape = 0x188, kObjFlags = 0x1a0,
                 kObjActivation = 0x1b0, kObjType = 0x1f0;
using GetAabb_t = void(__fastcall*)(const void* shape, const void* xform, double* mn, double* mx);
using SingleAabb_t = void(__fastcall*)(void* world, void* obj);
using ProfStart_t = void(__fastcall*)(const char*);
using ProfStop_t = void(__fastcall*)();

struct ObjBox {
    alignas(16) double mn[4];
    alignas(16) double mx[4];
    uint8_t* obj;
};
std::vector<ObjBox> g_boxes;
uint8_t* g_box_world = nullptr;
std::atomic<int> g_box_next{0};

void box_of(const uint8_t* world, ObjBox& b)
{
    const uint8_t* obj = b.obj;
    const void* shape = *reinterpret_cast<void* const*>(obj + kObjShape);
    auto get = (*reinterpret_cast<GetAabb_t* const*>(shape))[1];
    get(shape, obj + kObjXform, b.mn, b.mx);
    b.mx[0] = b.mx[0] + 0.02, b.mx[1] = b.mx[1] + 0.02, b.mx[2] = b.mx[2] + 0.02;
    b.mn[1] = b.mn[1] + -0.02, b.mn[2] = b.mn[2] + -0.02, b.mn[0] = b.mn[0] + -0.02;
    if (world[kWorldInterp] != 0 && *reinterpret_cast<const int*>(obj + kObjType) == 2 && (obj[kObjFlags] & 3) == 0) {
        alignas(16) double m2[4], x2[4];
        get(shape, obj + kObjInterpXform, m2, x2);
        if (m2[0] - 0.02 < b.mn[0]) b.mn[0] = m2[0] - 0.02;
        if (m2[1] - 0.02 < b.mn[1]) b.mn[1] = m2[1] - 0.02;
        if (m2[2] - 0.02 < b.mn[2]) b.mn[2] = m2[2] - 0.02;
        if (m2[3] < b.mn[3]) b.mn[3] = m2[3];
        if (b.mx[0] < x2[0] + 0.02) b.mx[0] = x2[0] + 0.02;
        if (b.mx[1] < x2[1] + 0.02) b.mx[1] = x2[1] + 0.02;
        if (b.mx[2] < x2[2] + 0.02) b.mx[2] = x2[2] + 0.02;
        if (b.mx[3] < x2[3]) b.mx[3] = x2[3];
    }
}

void boxes_job(int, void*)
{
    int n = static_cast<int>(g_boxes.size());
    for (;;) {
        int start = g_box_next.fetch_add(64, std::memory_order_relaxed);
        if (start >= n) return;
        int end = std::min(start + 64, n);
        for (int i = start; i < end; i++) box_of(g_box_world, g_boxes[i]);
    }
}

void update_aabbs_parallel(uint8_t* world)
{
    if (g_server) reinterpret_cast<ProfStart_t>(*g_srv_scope.enter)(g_srv_scope.name);
    else game_ptr<ProfStart_t>(kProfStart)(reinterpret_cast<const char*>(game_ptr(kUpdateAabbsName)));
    uint64_t t0 = __rdtsc();
    int count = *reinterpret_cast<const int*>(world + kWorldObjCount);
    auto objs = *reinterpret_cast<uint8_t* const* const*>(world + kWorldObjs);
    bool force = world[kWorldForceAll] != 0;
    g_boxes.clear();
    for (int i = 0; i < count; i++) {
        uint8_t* obj = objs[i];
        int act = *reinterpret_cast<const int*>(obj + kObjActivation);
        if (!force && (act == 2 || act == 5)) continue;
        g_boxes.push_back(ObjBox{{}, {}, obj});
    }
    g_box_world = world;
    g_box_next.store(0, std::memory_order_relaxed);
    phys_pool_run(g_boxes.size() >= 256 ? g_threads - 1 : 0, &boxes_job, nullptr);
    uint64_t t1 = __rdtsc();
    bool check = g_verify_every > 0 && (g_aabb_steps % g_verify_every) == 0;
    if (check) {
        for (ObjBox& b : g_boxes) {
            ObjBox again{{}, {}, b.obj};
            box_of(world, again);
            if (memcmp(again.mn, b.mn, sizeof b.mn) != 0 || memcmp(again.mx, b.mx, sizeof b.mx) != 0) {
                swlog("broadphase mt: box of object %p computed on the pool differs from the one computed on the physics thread "
                      "(%.6f %.6f %.6f .. %.6f %.6f %.6f vs %.6f %.6f %.6f .. %.6f %.6f %.6f); parallel AABBs off",
                      b.obj, b.mn[0], b.mn[1], b.mn[2], b.mx[0], b.mx[1], b.mx[2], again.mn[0], again.mn[1], again.mn[2], again.mx[0],
                      again.mx[1], again.mx[2]);
                g_aabbs_broken = true;
                b = again; // the physics thread's own box for the rest of this step
            }
        }
        g_aabb_checked++;
    }
    auto bp = *reinterpret_cast<uint8_t**>(world + kWorldBroadphase);
    auto set = reinterpret_cast<SetAabb_t>((*reinterpret_cast<void* const* const*>(bp))[3]);
    void* dispatcher = *reinterpret_cast<void**>(world + kWorldDispatcher);
    auto single = g_server ? reinterpret_cast<SingleAabb_t>(g_srv_single) : game_ptr<SingleAabb_t>(kSingleAabb);
    if (g_twin.made)
        for (const ObjBox& b : g_boxes) g_twin.set(*reinterpret_cast<void**>(b.obj + kObjProxy), b.mn, b.mx);
    constexpr size_t kAhead = 8;
    size_t nb = g_boxes.size();
    for (size_t k = 0; k < nb && k < kAhead; k++) {
        auto p = *reinterpret_cast<const char* const*>(g_boxes[k].obj + kObjProxy);
        _mm_prefetch(p, _MM_HINT_T0), _mm_prefetch(p + 64, _MM_HINT_T0);
    }
    for (size_t k = 0; k < nb; k++) {
        ObjBox& b = g_boxes[k];
        if (k + kAhead < nb) {
            auto p = *reinterpret_cast<const char* const*>(g_boxes[k + kAhead].obj + kObjProxy);
            _mm_prefetch(p, _MM_HINT_T0), _mm_prefetch(p + 64, _MM_HINT_T0);
        }
        double dx = b.mx[0] - b.mn[0], dy = b.mx[1] - b.mn[1], dz = b.mx[2] - b.mn[2];
        if ((b.obj[kObjFlags] & 1) == 0 && 1000000000000.0 <= dy * dy + dx * dx + dz * dz) {
            single(world, b.obj); // the game's overflow handling (it computes the same box again)
            continue;
        }
        if (g_census) {
            uint64_t ts = __rdtsc();
            set(bp, *reinterpret_cast<void**>(b.obj + kObjProxy), b.mn, b.mx, dispatcher);
            KindStats& ks = g_kind[census_kind_of(b.obj)];
            ks.boxes++;
            ks.set_cyc += __rdtsc() - ts;
            continue;
        }
        set(bp, *reinterpret_cast<void**>(b.obj + kObjProxy), b.mn, b.mx, dispatcher);
    }
    uint64_t t2 = __rdtsc();
    if (g_server) reinterpret_cast<ProfStop_t>(*g_srv_scope.leave)();
    else game_ptr<ProfStop_t>(kProfStop)();
    g_aabb_steps++;
    g_aabb_objs += g_boxes.size();
    g_cyc_boxes += t1 - t0, g_cyc_apply += t2 - t1;
}

// --- detours ---------------------------------------------------------------------------------------------------------------
void __fastcall set_aabb_detour(void* bp, void* proxy_v, const double* mn, const double* mx, void* dispatcher)
{
    if (!g_collecting || GetCurrentThreadId() != g_collecting_tid) return o_set_aabb(bp, proxy_v, mn, mx, dispatcher);
    if (g_exact) {
        g_moves.set_box(static_cast<exact_tree::Proxy*>(proxy_v), mn, mx);
        return;
    }
    auto proxy = static_cast<uint8_t*>(proxy_v);
    auto leaf = *reinterpret_cast<uint8_t**>(proxy + kProxyLeaf);
    int stage = *reinterpret_cast<int*>(proxy + kProxyStage);
    double before[8];
    if (leaf) memcpy(before, leaf, sizeof before);
    o_set_aabb(bp, proxy_v, mn, mx, dispatcher);
    auto leaf_after = *reinterpret_cast<uint8_t**>(proxy + kProxyLeaf);
    if (stage == kStageFixed || leaf_after != leaf || !leaf || memcmp(before, leaf_after, sizeof before) != 0) g_moved.push_back(proxy);
}

bool is_dbvt(uint8_t* bp)
{
    __try {
        auto vtable = *reinterpret_cast<uintptr_t* const*>(bp);
        return vtable && vtable[3] == (g_server ? g_srv_set_aabb : reinterpret_cast<uintptr_t>(game_ptr(kSetAabb)));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall update_aabbs_detour(void* world_v)
{
    auto world = static_cast<uint8_t*>(world_v);
    auto bp = *reinterpret_cast<uint8_t**>(world + kWorldBroadphase);
    if (!g_on || g_broken || GetCurrentThreadId() != world_physics_thread() || !bp || bp[kBpDeferred] || !is_dbvt(bp))
        return o_update_aabbs(world_v);

    double& pred = *reinterpret_cast<double*>(bp + kBpPrediction);
    if (!g_prediction_logged) {
        g_prediction_logged = true;
        swlog("broadphase mt: game's leaf prediction %.3f%s", pred, g_prediction >= 0 ? "" : " (kept)");
        if (g_prediction >= 0) swlog("broadphase mt: leaf prediction set to %.3f where the game's order isn't kept", g_prediction);
    }
    if (pred != g_prediction) g_game_prediction = pred;
    g_exact = g_exact_turn.on();
    if (g_exact && !g_exact_ready) { // the game's order, but not with our setAabb
        g_exact = false;
        pred = g_game_prediction;
        return o_update_aabbs(world_v);
    }
    if (g_exact) pred = g_game_prediction;
    else if (g_prediction >= 0) pred = g_prediction;

    g_census = lab_census() && g_aabbs_on && !g_aabbs_broken;
    uint64_t t0 = __rdtsc();
    g_moved.clear();
    g_collecting_tid = GetCurrentThreadId();
    if (g_exact) {
        g_moves.begin(bp, bullet_alloc(), bullet_free());
        if (g_exact_every > 0 && g_aabbs_on && !g_aabbs_broken && g_steps_all++ % uint64_t(g_exact_every) == 0) g_twin.make(bp);
    }
    g_collecting = true;
    bp[kBpDeferred] = g_exact ? 0 : 1;
    if (g_aabbs_on && !g_aabbs_broken) update_aabbs_parallel(world);
    else o_update_aabbs(world_v);
    bp[kBpDeferred] = 0;
    g_collecting = false;
    uint64_t t1 = __rdtsc();

    g_root0 = *reinterpret_cast<const Node* const*>(bp + kBpSet0);
    g_root1 = *reinterpret_cast<const Node* const*>(bp + kBpSet1);
    const size_t moved = g_exact ? g_moves.moved() : g_moved.size();
    g_results.assign(moved, Result{});
    for (int s = 0; s < g_threads; s++) g_slots[s].found.clear();
    g_next.store(0, std::memory_order_relaxed);
    phys_pool_run(moved >= 64 ? g_threads - 1 : 0, &run_searches_job, nullptr);
    uint64_t t2 = __rdtsc();
    if (g_exact) {
        if (g_twin.made) {
            g_twin.compare(bp, g_results);
            ++g_exact_checked;
            if (!g_twin.wrong.empty()) {
                swlog("broadphase mt: %s than the game's setAabb gives (%zu objects moved, %zu pairs there): the game's own updateAabbs from now on", g_twin.wrong.c_str(), moved,
                      g_twin.recorder.found.size());
                g_exact_ready = false;
            }
            g_twin.drop();
        }
        ++g_exact_steps, g_exact_notes += g_moves.notes();
        g_moves.end();
    }
    if (!g_exact && g_verify_every > 0 && (g_steps % g_verify_every) == 0 && !g_moved.empty() && !verify(bp)) {
        g_broken = true; // ours can't be trusted: add this step's pairs with the game's own search, then stay off
        for (uint8_t* proxy : g_moved) {
            auto leaf = *reinterpret_cast<const void* const*>(proxy + kProxyLeaf);
            void* real = bp;
            auto collide = collide_tt();
            collide(bp + kBpSet1, *reinterpret_cast<void* const*>(bp + kBpSet1), leaf, &real);
            collide(bp + kBpSet0, *reinterpret_cast<void* const*>(bp + kBpSet0), leaf, &real);
        }
        return;
    }

    auto cache = *reinterpret_cast<void**>(bp + kBpPairCache);
    auto add = reinterpret_cast<AddPair_t>((*reinterpret_cast<void***>(cache))[1]);
    int& newpairs = *reinterpret_cast<int*>(bp + kBpNewPairs);
    uint64_t pairs = 0;
    for (const Result& r : g_results) {
        const Found* f = g_slots[r.slot].found.data() + r.begin;
        for (uint32_t k = 0; k < r.count; k++) add(cache, f[k].a, f[k].b);
        newpairs += static_cast<int>(r.count);
        pairs += r.count;
    }
    uint64_t t3 = __rdtsc();
    if (g_census && !g_exact) {
        for (size_t i = 0; i < g_moved.size(); i++) {
            KindStats& ks = g_kind[census_kind_of(*reinterpret_cast<void* const*>(g_moved[i]))]; // proxy +0: its object
            ks.moved++;
            ks.search_cyc += g_results[i].cyc;
            ks.pairs += g_results[i].count;
        }
        g_census_steps++;
    }
    g_steps++;
    g_moved_total += moved;
    g_pairs_total += pairs;
    g_cyc_update += t1 - t0;
    g_cyc_search += t2 - t1;
    g_cyc_add += t3 - t2;
    maybe_log();
}

bool install()
{
    const wchar_t* ini = settings_ini();
    const bool physics_mt = mt_area(L"physics"); // [multithreading] physics=0: both off
    g_on = physics_mt && GetPrivateProfileIntW(L"broadphase", L"parallel_pairs", 1, ini) != 0;
    g_verify_every = static_cast<int>(GetPrivateProfileIntW(L"broadphase", L"verify_every", 64, ini));
    g_aabbs_on = physics_mt && GetPrivateProfileIntW(L"broadphase", L"parallel_aabbs", 1, ini) != 0;
    {
        wchar_t buf[32];
        GetPrivateProfileStringW(L"broadphase", L"prediction", L"0.25", buf, 32, ini);
        g_prediction = _wtof(buf);
    }
    int threads = static_cast<int>(GetPrivateProfileIntW(L"broadphase", L"threads", 0, ini));
    if (threads <= 0) threads = auto_threads(6);
    g_threads = std::max(1, std::min(threads, phys_pool_threads()));
    if (!g_on) {
        swlog("broadphase mt: off in settings.ini");
        return true;
    }
    g_server = dedicated_server();
    if (g_server) { // everything found before the first hook
        if (!bullet_all_found({{kSetAabb, "btDbvtBroadphase", 3}, {kUpdateAabbs, "btCollisionWorld", 1}})) return false;
        g_srv_set_aabb = bullet_rtti::slot_of("btDbvtBroadphase", 3);
        g_srv_collide = reinterpret_cast<CollideTT_t>(bullet_collide_tt());
        g_srv_single = bullet_update_single_aabb();
        if (!g_srv_collide || !g_srv_single || !bullet_profile_scope_of(bullet_rtti::slot_of("btCollisionWorld", 1), &g_srv_scope)) {
            game_code_missing("the broadphase's collideTTpersistentStack / updateSingleAabb / updateAabbs profile scope (bullet_rtti.h)");
            return false;
        }
    }
    g_exact_turn.read(L"broadphase", L"exact_order", L"exact_order_period_s", mt_area(L"exact_order"));
    g_exact_every = static_cast<int>(GetPrivateProfileIntW(L"broadphase", L"exact_check", 0, ini));
    if (g_exact_turn.mode) {
        g_alloc_var = g_server ? bullet_aligned_alloc_var() : game_ptr<void*>(kAlignedAllocFn);
        g_free_var = g_server ? bullet_aligned_free_var() : game_ptr<void*>(kAlignedFreeFn);
        const auto game = reinterpret_cast<exact_tree::SetAabb_t>(g_server ? g_srv_set_aabb : reinterpret_cast<uintptr_t>(game_ptr(kSetAabb)));
        const char* wrong = "Bullet's heap functions weren't found";
        if (g_alloc_var && g_free_var && game) wrong = exact_tree::self_test(game, bullet_alloc(), bullet_free(), 0.0, 120, 10, 1);
        if (!wrong) wrong = exact_tree::self_test(game, bullet_alloc(), bullet_free(), 0.25, 120, 10, 2);
        g_exact_ready = !wrong;
        if (wrong) swlog("broadphase mt: our setAabb isn't this game's (%s): its own updateAabbs runs, on one thread", wrong);
    }
    if (!hook_bullet(kSetAabb, "btDbvtBroadphase", 3, reinterpret_cast<void*>(&set_aabb_detour), reinterpret_cast<void**>(&o_set_aabb)) ||
        !hook_bullet(kUpdateAabbs, "btCollisionWorld", 1, reinterpret_cast<void*>(&update_aabbs_detour), reinterpret_cast<void**>(&o_update_aabbs)))
        return false;
    swlog("broadphase mt: pair searches of moved objects on %d threads, the game's order %s (\"broadphase mt 5s\" lines)", g_threads, g_exact_turn.state());
    return true;
}

HookRegistrar reg{{"broadphase_mt", /*needs_known_build=*/true, &install}};

} // namespace
