// The parts of one big vehicle on one piece of ground, shared by the threads of the collision pass.
//
// The pass gives each pair of objects to one thread. A big vehicle on the ground is one pair with a thousand parts: it can take
// longer than all other pairs together do on twelve threads, and then the pass is as long as that one pair, however many threads
// there are. Its parts can't influence each other, though: for each part Bullet has an algorithm and a contact list of its own.
//
// Bullet walks the vehicle's part tree and calls one function for each part near the ground. That walk stays the game's. The
// parts it reaches are written down instead of run, the thread and those that have nothing left to do then run them with the
// game's own function, and the walk returns when all are done: whatever comes after it finds the same as before.
//
// What that function writes: the thread's stack, the part's own algorithm and contact list, and two pointers and a few numbers in
// the result object the caller hands it. Each thread gets its own copy of that object. A part that has no algorithm yet, or one of
// another kind than convex shape against mesh (parts made of other parts, modded shapes), runs at once on the thread that found
// it, as in the game: algorithms and contact lists are made in the game's order.
//
// Only with the code this was read in (mesh_parts_shapes.h, by its content), only for a compound against a triangle mesh in a
// parallel pass. For the first pairs and one in [parallel] parts_check after that, the parts are run again the game's way from the
// same start and every contact is compared; the game's result stays, and the first difference turns this off.
//
// [parallel] share_parts=1 (default), parts_check=64 (0: never).
#include "ab_turn.h"
#include "mesh_parts.h"
#include "mesh_parts_code.h"
#include "part_share.h"

#include "bullet_rtti.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

namespace {

// What the walk hands on for each part (btCompoundLeafCallback), as the part function reads it.
struct Callback {
    const uint8_t* vehicle; // btCollisionObjectWrapper: shape at +8
    const uint8_t* ground;
    void* dispatcher;
    const void* info;
    uint8_t* result;    // btManifoldResult
    uint8_t** algorithms; // by part number
    void* one_manifold; // for all parts together; null here
};
static_assert(sizeof(Callback) == 0x38);
constexpr size_t kWrapShape = 8, kResultSize = 0x38, kResultThreshold = 0x30;
// btConvexConcaveCollisionAlgorithm's contact list; btPersistentManifold: 4 points and their number
constexpr size_t kAlgorithmManifold = 0x98, kPoints = 0x10, kPointSize = 0x170, kPointsEnd = kPoints + 4 * kPointSize, kPointCount = 0x5e0;

using Walk_t = void(__fastcall*)(void* tree, const void* root, const double* box, void* stack, const Callback* cb);
using Part_t = void(__fastcall*)(const Callback* cb, void* shape, int index);
Walk_t g_walk = nullptr;
Part_t g_part = nullptr;
const uintptr_t* g_callback = nullptr; // Bullet's variable with a function to ask before each part
uintptr_t g_vt_compound = 0, g_vt_mesh = 0, g_vt_result = 0, g_vt_concave = 0;
std::atomic<bool> g_on{false};
AbTurn g_turn{"share_parts", 1}; // [parallel] share_parts (2: on and off in turns, for measuring)
int g_check_every = 64;
constexpr int kLeast = 24, kFirstChecks = 8; // parts worth sharing; pairs checked at the start

struct Part {
    void* shape;
    int index;
};
struct ResultCopy { // a copy of the caller's btManifoldResult
    alignas(16) uint8_t at[kResultSize + 8];
};
struct Shared { // what the threads that run a pair's parts need
    Callback cb;
    uint64_t mxcsr;
    ResultCopy result;
};
struct Runner {
    Callback cb;
    uint64_t before;
    ResultCopy result;
    explicit Runner(const Shared& s) : cb(s.cb), before(_mm_getcsr()), result(s.result)
    {
        cb.result = result.at;
        _mm_setcsr(static_cast<unsigned>(s.mxcsr)); // the owner's rounding: the same numbers on every thread
    }
    ~Runner() { _mm_setcsr(static_cast<unsigned>(before)); }
    Runner(const Runner&) = delete;
    void operator()(const Part& p) { g_part(&cb, p.shape, p.index); }
};
part_share::Board<Shared, Part, Runner> g_board;

void* g_dispatcher = nullptr; // of the pass that is running; written before its threads start
struct Mine {
    int slot = -1;           // in a parallel pass: this thread's place
    bool collecting = false; // the walk's parts are being written down
    bool busy = false;       // a pair of this thread is being shared (a compound inside a compound goes the game's way)
    std::vector<Part> parts;
    std::vector<uint32_t> seen; // by part number: the round it was written down in
    uint32_t round = 0;
    uint64_t others = 0;
    std::vector<uint8_t> kept;
};
thread_local Mine tl;
alignas(64) std::atomic<int> g_coming{0}; // walks that are writing parts down: a list may open any moment

std::atomic<uint64_t> g_pairs{0}, g_checked{0}, g_n_pairs{0}, g_n_parts{0}, g_cyc_all{0}, g_cyc_others{0};
std::atomic<uint64_t> g_last_log{0};

template <class T> T at(const void* p, size_t offset) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(p) + offset); }
uintptr_t vtable_of_shape(const uint8_t* wrap)
{
    const void* shape = wrap ? at<const void*>(wrap, kWrapShape) : nullptr;
    return shape ? at<uintptr_t>(shape, 0) : 0;
}

// This pair is of the kind described above.
bool can_share(const Callback* cb)
{
    return cb && tl.slot >= 0 && !tl.busy && cb->dispatcher == g_dispatcher && !cb->one_manifold && cb->algorithms && cb->result &&
           vtable_of_shape(cb->vehicle) == g_vt_compound && vtable_of_shape(cb->ground) == g_vt_mesh && at<uintptr_t>(cb->result, 0) == g_vt_result &&
           at<double>(cb->result, kResultThreshold) <= 0.0 && *g_callback == 0;
}

void __fastcall part_detour(const Callback* cb, void* shape, int index)
{
    Mine& m = tl;
    if (!m.collecting) return g_part(cb, shape, index);
    const uint8_t* algorithm = index >= 0 ? cb->algorithms[index] : nullptr;
    if (algorithm && at<uintptr_t>(algorithm, 0) == g_vt_concave) {
        if (m.seen.size() <= size_t(index)) m.seen.resize(size_t(index) + 256);
        if (m.seen[size_t(index)] != m.round) { // each part once: two threads must never have the same one
            m.seen[size_t(index)] = m.round;
            m.parts.push_back({shape, index});
            return;
        }
    }
    m.collecting = false;
    g_part(cb, shape, index);
    m.collecting = true;
}

// --- the check: the same parts again, the game's way ------------------------------------------------------------------
uint8_t* manifold_of(const Callback* cb, const Part& p) { return at<uint8_t*>(cb->algorithms[p.index], kAlgorithmManifold); }
constexpr size_t kKeepSize = kPointsEnd - kPoints + 8; // the points and how many of them count
void keep(uint8_t* to, const uint8_t* manifold)
{
    std::memcpy(to, manifold + kPoints, kPointsEnd - kPoints);
    std::memcpy(to + kPointsEnd - kPoints, manifold + kPointCount, 4);
}
void put_back(uint8_t* manifold, const uint8_t* from)
{
    std::memcpy(manifold + kPoints, from, kPointsEnd - kPoints);
    std::memcpy(manifold + kPointCount, from + kPointsEnd - kPoints, 4);
}
// Equal in everything the solver and the game read. The vectors' fourth numbers and the padding are never set.
bool equal(const uint8_t* a, const uint8_t* b)
{
    const int n = at<int>(a, kPointsEnd - kPoints);
    if (n != at<int>(b, kPointsEnd - kPoints)) return false;
    for (int i = 0; i < n && i < 4; ++i) {
        const uint8_t *p = a + size_t(i) * kPointSize, *q = b + size_t(i) * kPointSize;
        for (size_t v = 0; v < 0xa0; v += 0x20) // both places in the bodies, both in the world, the normal
            if (std::memcmp(p + v, q + v, 0x18)) return false;
        if (std::memcmp(p + 0xa0, q + 0xa0, 0x38)) return false; // distance, frictions, restitution, part and triangle numbers
    }
    return true;
}

uint64_t share(const Callback* cb)
{
    Mine& m = tl;
    const int n = static_cast<int>(m.parts.size());
    Shared s{*cb, _mm_getcsr(), {}};
    std::memcpy(s.result.at, cb->result, kResultSize);
    // The last part runs on the caller's own result object, which is then left as the game leaves it.
    const uint64_t others = g_board.share(m.slot, s, m.parts.data(), n - 1);
    g_part(cb, m.parts[size_t(n) - 1].shape, m.parts[size_t(n) - 1].index);
    return others;
}

uint64_t share_checked(const Callback* cb)
{
    Mine& m = tl;
    const size_t n = m.parts.size();
    m.kept.resize(2 * n * kKeepSize);
    uint8_t *before = m.kept.data(), *after = before + n * kKeepSize;
    for (size_t i = 0; i < n; ++i) keep(before + i * kKeepSize, manifold_of(cb, m.parts[i]));
    const uint64_t others = share(cb);
    for (size_t i = 0; i < n; ++i) {
        uint8_t* manifold = manifold_of(cb, m.parts[i]);
        keep(after + i * kKeepSize, manifold);
        put_back(manifold, before + i * kKeepSize);
    }
    for (const Part& p : m.parts) g_part(cb, p.shape, p.index);
    size_t different = 0;
    for (size_t i = 0; i < n; ++i) {
        keep(before + i * kKeepSize, manifold_of(cb, m.parts[i]));
        different += !equal(before + i * kKeepSize, after + i * kKeepSize);
    }
    if (different && g_on.exchange(false)) {
        swlog("mesh parts: %zu of %zu parts of a vehicle got other contacts on several threads than on one; off, the game's contacts are used",
              different, n);
        swml_report_fault(swml(), swml_self());
    }
    g_checked.fetch_add(1, std::memory_order_relaxed);
    return others;
}

void __fastcall walk_detour(void* tree, const void* root, const double* box, void* stack, const Callback* cb)
{
    if (!g_on.load(std::memory_order_relaxed) || !can_share(cb) || !g_turn.on()) return g_walk(tree, root, box, stack, cb);
    Mine& m = tl;
    const uint64_t t = __rdtsc();
    m.busy = true;
    m.parts.clear();
    if (++m.round == 0) {
        std::fill(m.seen.begin(), m.seen.end(), 0u);
        m.round = 1;
    }
    m.collecting = true;
    g_coming.fetch_add(1, std::memory_order_relaxed);
    g_walk(tree, root, box, stack, cb);
    g_coming.fetch_sub(1, std::memory_order_relaxed);
    m.collecting = false;
    if (static_cast<int>(m.parts.size()) < kLeast) {
        for (const Part& p : m.parts) g_part(cb, p.shape, p.index);
    } else {
        const uint64_t k = g_pairs.fetch_add(1, std::memory_order_relaxed);
        const bool check = g_check_every > 0 && (k < kFirstChecks || k % uint64_t(g_check_every) == 0);
        const uint64_t others = check ? share_checked(cb) : share(cb);
        m.others += others;
        g_n_pairs.fetch_add(1, std::memory_order_relaxed);
        g_n_parts.fetch_add(m.parts.size(), std::memory_order_relaxed);
        g_cyc_others.fetch_add(others, std::memory_order_relaxed);
        g_cyc_all.fetch_add(others + __rdtsc() - t, std::memory_order_relaxed);
    }
    m.busy = false;
}

void log_now()
{
    const uint64_t now = GetTickCount64(), last = g_last_log.load(std::memory_order_relaxed);
    if (now - last < 5000) return;
    g_last_log.store(now, std::memory_order_relaxed);
    const uint64_t pairs = g_n_pairs.exchange(0), parts = g_n_parts.exchange(0), others = g_cyc_others.exchange(0), all = g_cyc_all.exchange(0);
    if (!last || !pairs) return;
    swlog("mesh parts 5s: %.0f vehicles on the ground per second had their parts shared, %.0f parts each, %.0f%% of the work by other threads;"
          " %llu checked against the game's way, %s",
          double(pairs) * 1000.0 / double(now - last), double(parts) / double(pairs), all ? 100.0 * double(others) / double(all) : 0.0,
          static_cast<unsigned long long>(g_checked.load()), g_on.load() ? "all equal" : "off");
}

struct Running { // the game's own code
    bool code(uintptr_t a, size_t n) const { return bullet_rtti::in_text(a) && bullet_rtti::in_text(a + n - 1); }
};

bool install()
{
    const std::wstring ini = settings_ini();
    g_turn.read(L"parallel", L"share_parts", L"share_parts_period_s", 1);
    if (!g_turn.mode) {
        swlog("mesh parts: off in settings.ini");
        return true;
    }
    g_check_every = static_cast<int>(GetPrivateProfileIntW(L"parallel", L"parts_check", 64, ini.c_str()));
    g_vt_compound = native_find_vtable("btCompoundShape");
    g_vt_mesh = native_find_vtable("btBvhTriangleMeshShape");
    g_vt_result = native_find_vtable("btManifoldResult");
    g_vt_concave = native_find_vtable("btConvexConcaveCollisionAlgorithm");
    mesh_parts::Found found;
    const char* missing = "Bullet's classes";
    if (g_vt_compound && g_vt_mesh && g_vt_result && g_vt_concave)
        missing = mesh_parts::find(Running{}, bullet_rtti::slot_of("btCompoundCollisionAlgorithm", 1), bullet_rtti::slot_of("btConvexConcaveCollisionAlgorithm", 1),
                                   bullet_rtti::slot_of("btConvexTriangleCallback", 1), found);
    if (missing) {
        swlog("mesh parts: %s: not the code this was made for; a big vehicle's parts stay with one thread", missing);
        game_code_missing("a vehicle's parts on the ground (mesh parts)");
        return true;
    }
    g_callback = reinterpret_cast<const uintptr_t*>(found.callback);
    if (!hook_address(found.part, reinterpret_cast<void*>(&part_detour), reinterpret_cast<void**>(&g_part)) ||
        !hook_address(found.walk, reinterpret_cast<void*>(&walk_detour), reinterpret_cast<void**>(&g_walk)))
        return false; // without both nothing is ever collected
    g_on = true;
    swlog("mesh parts: a vehicle's parts on one piece of ground are shared by the collision threads, from %d parts; one pair in %d is checked "
          "against the game's way (\"mesh parts 5s\" lines)", kLeast, g_check_every);
    return true;
}

HookRegistrar reg{{"mesh parts", /*needs_known_build=*/false, &install}};

} // namespace

void mesh_parts_begin(void* dispatcher, int threads) { g_dispatcher = threads > 1 ? dispatcher : nullptr; }
void mesh_parts_thread(int slot) { tl.slot = slot >= 0 && slot < part_share::kSlots ? slot : -1; }
uint64_t mesh_parts_others()
{
    const uint64_t c = tl.others;
    tl.others = 0;
    return c;
}
uint64_t mesh_parts_help() { return g_on.load(std::memory_order_relaxed) ? g_board.help() : 0; }
bool mesh_parts_coming() { return g_coming.load(std::memory_order_relaxed) > 0; }
void mesh_parts_thread_end() { tl.slot = -1; }
void mesh_parts_end()
{
    g_dispatcher = nullptr;
    if (g_on.load(std::memory_order_relaxed)) log_now();
}
