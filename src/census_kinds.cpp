
#include "census_kinds.h"
#include "log.h"
#include "world.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

using namespace census_kinds;

namespace {

constexpr size_t kWorldObjCount = 0x0c, kWorldObjData = 0x18;
constexpr size_t kObjOrigin = 0x70, kObjProxy = 0x180, kObjFlags = 0x1a0, kObjType = 0x1f0, kObjUser = 0x1f8;
constexpr size_t kProxyGroup = 0x08, kProxyMask = 0x0c, kProxyMin = 0x20, kProxyMax = 0x40;
constexpr size_t kSceneOwner = 0xc0, kCharOwnerOffset = 0x5b0; // scene object -> character + 0x5b0 (lod.cpp, hitbox_pairs.h)
constexpr size_t kSceneRigid = 0xb8, kSceneGhost = 0x148;
constexpr size_t kBodySlots[] = {0x478, 0x480, 0x488}, kGhostSlots[] = {0x490, 0x498, 0x4a0};

template <typename T> T rd(const void* p, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(p) + off); }

struct Slot {
    const void* key;
    Kind kind;
};
struct Table {
    std::vector<Slot> slots;
    void reset(size_t n)
    {
        size_t cap = 1024;
        while (cap < n * 2) cap *= 2;
        if (slots.size() != cap) slots.assign(cap, Slot{nullptr, kUnknown});
        else memset(slots.data(), 0, slots.size() * sizeof(Slot));
    }
    static size_t hash(const void* p) { return size_t((reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B97F4A7C15ull >> 24); }
    void put(const void* key, Kind k)
    {
        size_t mask = slots.size() - 1;
        for (size_t i = hash(key);; i++) {
            Slot& s = slots[i & mask];
            if (!s.key || s.key == key) {
                s = {key, k};
                return;
            }
        }
    }
    Kind get(const void* key) const
    {
        if (slots.empty() || !key) return kUnknown;
        size_t mask = slots.size() - 1;
        for (size_t i = hash(key);; i++) {
            const Slot& s = slots[i & mask];
            if (!s.key) return kUnknown;
            if (s.key == key) return s.kind;
        }
    }
};
Table g_tab[2];
std::atomic<int> g_cur{-1};

// physics thread
struct CharPart {
    const void* bt;
    const void* ch;
    int role;
    const void* body0; // the character's first body (its group decides a crew member's tier)
    double pos[3];
};
std::vector<LodCharacter> g_chars;
std::vector<CharPart> g_parts;
struct Obj {
    const uint8_t* o;
    int type, flags, mask, group, pgroup; // group: body group (world.cpp); pgroup: broadphase filter group
};

// The character a hitbox ghost belongs to (its scene object's back pointer), or null. Guarded: any ghost's user pointer.
const void* hitbox_owner(const uint8_t* ghost)
{
    __try {
        const uint8_t* scene = *reinterpret_cast<const uint8_t* const*>(ghost + kObjUser);
        const uint8_t* back = scene ? *reinterpret_cast<const uint8_t* const*>(scene + kSceneOwner) : nullptr;
        return back ? back - kCharOwnerOffset : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
std::vector<Obj> g_objs;
struct Group {
    Box box = empty_box();
    bool tier_i = true;
};
std::unordered_map<int, Group> g_groups;

constexpr uint64_t kRescan = 4;
uint64_t g_step_no = 0;

struct PinSave {
    int group, mask, activation;
};
std::unordered_map<const uint8_t*, PinSave> g_pinned; // physics thread (scan steps only)
std::atomic<bool> g_pin_active{false};                 // pinned hitboxes exist and the phase is on (any thread)
bool g_pin_broken = false;
uint64_t g_pin_pins = 0, g_pin_restores = 0, g_pin_gone = 0;
constexpr size_t kWorldBroadphase = 0x78, kWorldDispatcher = 0x28, kBpPairCache = 0xa0, kObjActivation = 0x1b0;
constexpr int kDisableSimulation = 5;
constexpr uint8_t kRemovePairsCode[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8D, 0x1D};
using RemovePairs_t = void(__fastcall*)(void* cache, void* proxy, void* dispatcher);

int pin_mode()
{
    static const int m = lab_census() ? int(GetPrivateProfileIntW(L"lab", L"pin_hitboxes", 0, settings_ini())) : 0;
    return m;
}

uint64_t pin_period_ms()
{
    static const uint64_t p = 1000ull * std::max(10u, GetPrivateProfileIntW(L"lab", L"pin_period_s", 60, settings_ini()));
    return p;
}

bool pin_phase_on()
{
    const int m = pin_mode();
    return m == 1 || (m == 2 && (GetTickCount64() / pin_period_ms()) % 2 == 0);
}

RemovePairs_t remove_pairs_fn(const uint8_t* world, void** cache, void** dispatcher)
{
    const uint8_t* bp = rd<const uint8_t*>(world, kWorldBroadphase);
    *cache = bp ? rd<void*>(bp, kBpPairCache) : nullptr;
    *dispatcher = rd<void*>(world, kWorldDispatcher);
    if (!*cache || !*dispatcher) return nullptr;
    const uintptr_t fn = rd<const uintptr_t*>(*cache, 0)[3];
    if (!fn || memcmp(reinterpret_cast<const void*>(fn), kRemovePairsCode, sizeof kRemovePairsCode) != 0) return nullptr;
    return reinterpret_cast<RemovePairs_t>(fn);
}

void pin_one(const uint8_t* world, const uint8_t* o, bool want)
{
    auto it = g_pinned.find(o);
    uint8_t* proxy = rd<uint8_t*>(o, kObjProxy);
    if (want && it == g_pinned.end()) {
        if (!proxy) return;
        void *cache = nullptr, *dispatcher = nullptr;
        RemovePairs_t remove = remove_pairs_fn(world, &cache, &dispatcher);
        if (!remove) {
            g_pin_broken = true;
            swlog("pin test: the pair cache's removeOverlappingPairsContainingProxy isn't the expected code; test off");
            return;
        }
        PinSave sv{rd<int>(proxy, kProxyGroup), rd<int>(proxy, kProxyMask), rd<int>(o, kObjActivation)};
        *reinterpret_cast<int*>(proxy + kProxyGroup) = 0;
        *reinterpret_cast<int*>(proxy + kProxyMask) = 0;
        *reinterpret_cast<int*>(const_cast<uint8_t*>(o) + kObjActivation) = kDisableSimulation;
        remove(cache, proxy, dispatcher);
        g_pinned[o] = sv;
        g_pin_pins++;
    } else if (!want && it != g_pinned.end()) {
        if (proxy) {
            *reinterpret_cast<int*>(proxy + kProxyGroup) = it->second.group;
            *reinterpret_cast<int*>(proxy + kProxyMask) = it->second.mask;
        }
        *reinterpret_cast<int*>(const_cast<uint8_t*>(o) + kObjActivation) = it->second.activation;
        g_pinned.erase(it);
        g_pin_restores++;
    }
}

// 5 s stats (scans)
uint64_t g_all_steps = 0;
uint64_t g_steps = 0, g_sum_kind[kKindN] = {}, g_sum_vi = 0, g_sum_vp = 0, g_cyc = 0, g_failed = 0;
ULONGLONG g_window = 0;
uint64_t g_window_tsc = 0;

void add_char_parts(const LodCharacter& c)
{
    const uint8_t* ch = static_cast<const uint8_t*>(c.ch);
    const void* body0 = nullptr;
    const size_t first = g_parts.size();
    for (size_t slot : kBodySlots) {
        const uint8_t* scene = rd<const uint8_t*>(ch, slot);
        const uint8_t* bt = scene ? rd<const uint8_t*>(scene, kSceneRigid) : nullptr;
        if (!bt || rd<const uint8_t*>(bt, kObjUser) != scene) continue;
        if (!body0) body0 = bt;
        g_parts.push_back({bt, c.ch, c.role, nullptr, {c.pos[0], c.pos[1], c.pos[2]}});
    }
    for (size_t slot : kGhostSlots) {
        const uint8_t* scene = rd<const uint8_t*>(ch, slot);
        const uint8_t* bt = scene ? rd<const uint8_t*>(scene, kSceneGhost) : nullptr;
        if (bt) g_parts.push_back({bt, c.ch, c.role, nullptr, {c.pos[0], c.pos[1], c.pos[2]}});
    }
    for (size_t i = first; i < g_parts.size(); i++) g_parts[i].body0 = body0;
}

bool scan(const uint8_t* world, Table& out, uint64_t kind_counts[kKindN], int& vi, int& vp)
{
    g_parts.clear();
    lod_characters(g_chars);
    const double* own = nullptr;
    double own_pos[3];
    double others[kMaxPlayers][3];
    int nothers = 0;
    for (const LodCharacter& c : g_chars) {
        add_char_parts(c);
        if (c.role == 0) {
            memcpy(own_pos, c.pos, sizeof own_pos);
            own = own_pos;
        } else if (c.role == 1 && nothers < kMaxPlayers) {
            memcpy(others[nothers++], c.pos, sizeof c.pos);
        }
    }
    std::unordered_map<const void*, size_t> part_of;
    part_of.reserve(g_parts.size() * 2);
    for (size_t i = 0; i < g_parts.size(); i++) part_of.emplace(g_parts[i].bt, i);

    int n = rd<int>(world, kWorldObjCount);
    const uint8_t* const* objs = rd<const uint8_t* const*>(world, kWorldObjData);
    if (n < 0 || n > 1000000 || (n && !objs)) return false;
    g_objs.clear();
    g_groups.clear();
    int solo = -2; // ungrouped host-moved bodies: a group of their own
    for (int i = 0; i < n; i++) {
        const uint8_t* o = objs[i];
        if (!o) continue;
        Obj x{o, rd<int>(o, kObjType), rd<int>(o, kObjFlags), -1, -1, -1};
        const uint8_t* proxy = rd<const uint8_t*>(o, kObjProxy);
        x.mask = proxy ? rd<int>(proxy, kProxyMask) : -1;
        x.pgroup = proxy ? rd<int>(proxy, kProxyGroup) : -1;
        if (!g_pinned.empty()) {
            auto pit = g_pinned.find(o);
            if (pit != g_pinned.end()) x.pgroup = pit->second.group, x.mask = pit->second.mask; // as before pinning
        }
        if (x.type == kTypeRigid && (x.flags & (kCfStatic | kCfKinematic)) == 0) {
            x.group = body_group(o);
            if ((x.flags & kCfDriven) && !part_of.count(o)) {
                if (x.group < 0) x.group = solo--;
                if (proxy) {
                    Box b;
                    memcpy(b.mn, proxy + kProxyMin, sizeof b.mn);
                    memcpy(b.mx, proxy + kProxyMax, sizeof b.mx);
                    grow(g_groups[x.group].box, b);
                } else {
                    g_groups[x.group];
                }
            }
        }
        g_objs.push_back(x);
    }
    vi = vp = 0;
    for (auto& [g, v] : g_groups) {
        v.tier_i = tier_i(v.box, own, others, nothers);
        (v.tier_i ? vi : vp)++;
    }
    // each character's role and (crew) tier, for its parts and its hitboxes
    struct CharInfo {
        int role;
        bool crew_i;
    };
    std::unordered_map<const void*, CharInfo> chars;
    for (const CharPart& cp : g_parts) {
        if (chars.count(cp.ch)) continue;
        bool crew_i = true;
        if (cp.role == 2) {
            int g = cp.body0 ? body_group(cp.body0) : -1;
            auto git = g >= 0 ? g_groups.find(g) : g_groups.end();
            crew_i = git != g_groups.end() ? git->second.tier_i : !own || distance(own, cp.pos) <= kReachM;
        }
        chars[cp.ch] = {cp.role, crew_i};
    }
    out.reset(g_objs.size());
    const bool pin_on = pin_mode() && !g_pin_broken && pin_phase_on();
    for (const Obj& x : g_objs) {
        Kind k = kOther;
        auto pit = part_of.find(x.o);
        if (pit != part_of.end()) {
            const CharInfo& ci = chars[g_parts[pit->second].ch];
            k = character_kind(ci.role, ci.crew_i);
        } else if (x.type == kTypeRigid) {
            bool vehicle_i = true;
            if (x.flags & kCfDriven) {
                auto git = g_groups.find(x.group);
                vehicle_i = git == g_groups.end() || git->second.tier_i;
            }
            k = rigid_kind(x.flags, x.mask, vehicle_i);
        } else if (x.type == kTypeGhost) {
            const double* p = reinterpret_cast<const double*>(x.o + kObjOrigin);
            int role = -1;
            bool crew_i = true;
            if (x.pgroup == kHitboxGroup) {
                auto cit = chars.find(hitbox_owner(x.o));
                if (cit != chars.end()) role = cit->second.role, crew_i = cit->second.crew_i;
            }
            k = ghost_kind(x.pgroup, x.mask, role, crew_i, !own || distance(own, p) <= kReachM);
        }
        out.put(x.o, k);
        kind_counts[k]++;
        if (pin_mode() && !g_pin_broken && x.type == kTypeGhost) pin_one(world, x.o, pin_on && k == kHitboxCrewP);
    }
    if (pin_mode()) {
        // forget pinned objects no longer in the world (never written again)
        std::unordered_map<const uint8_t*, bool> here;
        if (!g_pinned.empty())
            for (const Obj& x : g_objs) here.emplace(x.o, true);
        for (auto it = g_pinned.begin(); it != g_pinned.end();)
            if (!here.count(it->first)) it = g_pinned.erase(it), g_pin_gone++;
            else ++it;
        g_pin_active.store(pin_on && !g_pinned.empty(), std::memory_order_release);
    }
    return true;
}

bool scan_safe(const uint8_t* world, Table& out, uint64_t kind_counts[kKindN], int& vi, int& vp)
{
    __try {
        return scan(world, out, kind_counts, vi, vp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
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
    double s = g_steps ? double(g_steps) : 1.0;
    const double per_step = g_all_steps ? double(g_all_steps) : 1.0;
    char buf[1024];
    int len = 0;
    for (int k = 1; k < kKindN; k++)
        if (g_sum_kind[k]) len += snprintf(buf + len, sizeof buf - len, "%s%s %.0f", len ? ", " : "", kind_name(k), g_sum_kind[k] / s);
    swlog("census kinds 5s: %llu scans, vehicles (body groups of host-moved bodies) %.1f Tier I / %.1f Tier P; objects per scan: %s;"
          " scans %.3f ms per step on average%s",
          static_cast<unsigned long long>(g_steps), g_sum_vi / s, g_sum_vp / s, len ? buf : "none", g_cyc / cpm / per_step,
          g_failed ? " [scan failed in some steps]" : "");
    if (pin_mode())
        swlog("pin test 5s: %s, phase %s, %zu hitboxes pinned now; %llu pinned, %llu restored, %llu vanished in 5 s%s",
              pin_mode() == 2 ? "A/B" : "on", pin_phase_on() ? "ON" : "off", g_pinned.size(),
              static_cast<unsigned long long>(g_pin_pins), static_cast<unsigned long long>(g_pin_restores),
              static_cast<unsigned long long>(g_pin_gone), g_pin_broken ? " [broken: off]" : "");
    g_pin_pins = g_pin_restores = g_pin_gone = 0;
    g_steps = g_sum_vi = g_sum_vp = g_cyc = g_failed = g_all_steps = 0;
    memset(g_sum_kind, 0, sizeof g_sum_kind);
    g_window = now;
    g_window_tsc = __rdtsc();
}

} // namespace

bool lab_census()
{
    static const bool on = [] {
        const wchar_t* ini = settings_ini();
        const bool v = GetPrivateProfileIntW(L"lab", L"census", 0, ini) != 0;
        swlog("census: [lab] census=%d (%ls)", v ? 1 : 0, ini ? ini : L"?");
        return v;
    }();
    return on;
}

void census_kinds_step_begin(const void* world)
{
    if (!lab_census() || !world) return;
    g_all_steps++;
    if (g_step_no++ % kRescan) {
        maybe_log();
        return;
    }
    uint64_t t0 = __rdtsc();
    int cur = g_cur.load(std::memory_order_relaxed);
    Table& out = g_tab[cur == 0 ? 1 : 0];
    uint64_t counts[kKindN] = {};
    int vi = 0, vp = 0;
    if (scan_safe(static_cast<const uint8_t*>(world), out, counts, vi, vp)) {
        g_cur.store(cur == 0 ? 1 : 0, std::memory_order_release);
        for (int k = 0; k < kKindN; k++) g_sum_kind[k] += counts[k];
        g_sum_vi += vi, g_sum_vp += vp;
    } else {
        g_failed++;
    }
    g_steps++;
    g_cyc += __rdtsc() - t0;
    maybe_log();
}

bool census_pin_skip(const void* bullet_ghost)
{
    return g_pin_active.load(std::memory_order_acquire) && census_kind_of(bullet_ghost) == kHitboxCrewP;
}

Kind census_kind_of(const void* obj)
{
    int cur = g_cur.load(std::memory_order_acquire);
    return cur < 0 ? kUnknown : g_tab[cur].get(obj);
}
