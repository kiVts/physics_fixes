
#include "crew_pin_core.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <cstdio>
#include <string>
#include <vector>

using namespace crew_pin;

namespace {

constexpr uintptr_t kCharacterPose = 0x1404dbe00, kIsHost = 0x140ceb6ff;
constexpr size_t kOrigSlots = 0x4a8, kOrigBoneCount = 0xe80, kOrigAnimCount = 0xea0;
constexpr size_t kOrigCapsules[kCapsules] = {0x478, 0x480, 0x488};
constexpr size_t kWorldObjCount = 0x0c, kWorldObjData = 0x18, kWorldBroadphase = 0x78, kWorldDispatcher = 0x28;
constexpr size_t kBpPairCache = 0xa0;
constexpr uint8_t kRemovePairsCode[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8D, 0x1D};

int g_mode = 0;
uint64_t g_period_ms = 60000;
const volatile uint8_t* g_is_host = nullptr;
size_t g_slots_off = 0, g_bones_off = 0, g_anims_off = 0;
size_t g_cap_off[kCapsules] = {};
bool g_caps_on = false; // capsules too ([client] pin_crew_capsules, offsets known, seat_pin's joint layout known)
PoseFn g_pose_orig = nullptr;
bool g_pairs_broken = false;

struct Pin {
    State state = kFree;
    int n = 0;
    Saved boxes[kMaxHitboxes];
    int nc = 0;     // capsules held (pinned, or settling: simulating again with the filter still 0)
    int settle = 0;  // 0 pinned / none; else steps since they were woken
    int settled = 0; // steps in a row the first capsule has sat on its seat (crew_pin_core.h capsule_on_seat)
    Capsule caps[kCapsules];
    bool has[kCapsules] = {};
};
std::unordered_map<const uint8_t*, Pin> g_pins; // physics thread

// Published at each step (physics thread) for the update thread's pose and zone 0x12's ghosts (both outside the step):
// built into the buffer nobody reads, then switched.
std::vector<const void*> g_pub_chars[2], g_pub_ghosts[2], g_pub_place[2]; // place: capsules held (put on the seat)
std::atomic<int> g_pub{-1};

struct Counts {
    uint64_t pinned, restored, lost, gone_restored, gone_forgotten, faults;
    uint64_t caps_pinned, caps_woken, caps_restored, caps_lost, caps_no_joint;
};
Counts g_c{};
std::atomic<uint64_t> g_pose_skipped{0}, g_ghosts_skipped{0};
// update thread (pose detour): seat placements of held capsules
uint64_t g_placed = 0, g_place_failed = 0;
double g_place_sum_m = 0, g_place_max_m = 0;
uint64_t g_steps = 0, g_sum_crew = 0, g_sum_chars = 0, g_sum_boxes = 0, g_went = 0, g_woke = 0;
ULONGLONG g_last_log = 0;

bool phase_on()
{
    return g_mode == 1 || (g_mode == 2 && (GetTickCount64() / g_period_ms) % 2 == 0);
}

bool pair_cache(const uint8_t* world, PairCache& pc)
{
    __try {
        const uint8_t* bp = rd<const uint8_t*>(world, kWorldBroadphase);
        pc.cache = bp ? rd<void*>(bp, kBpPairCache) : nullptr;
        pc.dispatcher = rd<void*>(world, kWorldDispatcher);
        if (!pc.cache || !pc.dispatcher) return false;
        const uintptr_t fn = rd<const uintptr_t*>(pc.cache, 0)[3];
        if (!fn || memcmp(reinterpret_cast<const void*>(fn), kRemovePairsCode, sizeof kRemovePairsCode) != 0) return false;
        pc.remove = reinterpret_cast<RemovePairs>(fn);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const uint8_t* slot_scene(const uint8_t* ch, int slot) { return rd<const uint8_t*>(ch, g_slots_off + 8 * size_t(slot)); }

// Pins what isn't pinned yet among the character's hitboxes, keeps what still is, forgets what the game replaced.
bool refresh_safe(const uint8_t* ch, Pin& p, const PairCache* pc, Counts& c)
{
    __try {
        const int count = std::min<int>(int(rd<uint32_t>(ch, g_bones_off)), kMaxHitboxes);
        Saved kept[kMaxHitboxes];
        int n = 0;
        for (int i = 0; i < p.n; i++) {
            const Saved& s = p.boxes[i];
            if (s.slot < count && still_ours(s, slot_scene(ch, s.slot))) kept[n++] = s;
            else c.lost++;
        }
        for (int slot = 0; slot < count && pc; slot++) {
            bool have = false;
            for (int i = 0; i < n && !have; i++) have = kept[i].slot == slot;
            if (have) continue;
            const uint8_t* scene = slot_scene(ch, slot);
            uint8_t* bt = hitbox_bt(scene);
            if (bt && n < kMaxHitboxes && pin(slot, scene, bt, *pc, kept[n])) n++, c.pinned++;
        }
        memcpy(p.boxes, kept, sizeof(Saved) * size_t(n));
        p.n = n;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c.faults++;
        return false;
    }
}

void restore_all_safe(const uint8_t* ch, Pin& p, Counts& c)
{
    __try {
        for (int i = 0; i < p.n; i++) {
            const Saved& s = p.boxes[i];
            if (still_ours(s, slot_scene(ch, s.slot))) restore(s), c.restored++;
            else c.lost++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c.faults++;
    }
    p.n = 0;
}

// A character no longer in lod's scan: its ghosts are written back only if they're still in the collision world as the
// same hitbox, still pinned.
void restore_gone_safe(Pin& p, const std::unordered_set<const void*>& in_world, Counts& c)
{
    for (int i = 0; i < p.n; i++) {
        const Saved& s = p.boxes[i];
        bool done = false;
        if (in_world.count(s.bt)) {
            __try {
                const uint8_t* proxy = rd<const uint8_t*>(s.bt, kObjProxy);
                if (rd<const uint8_t*>(s.bt, kObjUser) == s.scene && rd<int>(s.bt, kObjType) == kGhostType && proxy &&
                    rd<int>(proxy, kProxyGroup) == 0 && rd<int>(proxy, kProxyMask) == 0) {
                    restore(s);
                    done = true;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                c.faults++;
            }
        }
        done ? c.gone_restored++ : c.gone_forgotten++;
    }
    p.n = 0;
    for (int k = 0; k < kCapsules; k++) {
        if (!p.has[k]) continue;
        const Capsule& s = p.caps[k];
        bool done = false;
        if (in_world.count(s.bt)) {
            __try {
                const uint8_t* proxy = rd<const uint8_t*>(s.bt, kObjProxy);
                if (rd<const uint8_t*>(s.bt, kObjUser) == s.scene && rd<int>(s.bt, kObjType) == kRigidType && proxy &&
                    rd<int>(proxy, kProxyGroup) == 0 && rd<int>(proxy, kProxyMask) == 0) {
                    restore_capsule(s);
                    done = true;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                c.faults++;
            }
        }
        done ? c.gone_restored++ : c.gone_forgotten++;
        p.has[k] = false;
    }
    p.nc = 0, p.settle = 0;
}

bool world_objects_safe(const uint8_t* world, std::vector<const void*>& out)
{
    __try {
        const int n = rd<int>(world, kWorldObjCount);
        const void* const* objs = rd<const void* const*>(world, kWorldObjData);
        if (n < 0 || n > 1000000 || !objs) return false;
        out.assign(objs, objs + n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const uint8_t* capsule_scene(const uint8_t* ch, int k) { return rd<const uint8_t*>(ch, g_cap_off[k]); }

// Capsules, once per step for a character with a Pin. Pinned: pin what isn't (only with the seat joint seat_pin knows),
// keep what still is ours (DISABLE_SIMULATION again if it was settling), forget what changed. Not pinned: wake them
// (simulating, filter still 0), then kCapsuleSettle steps later the filter back.
void capsules_step(const uint8_t* ch, Pin& p, bool pinned_now, const PairCache* pc, Counts& c)
{
    if (!g_caps_on && !p.nc) return;
    __try {
        if (pinned_now && g_caps_on) {
            const bool joint = seat_pin_joint_ok(ch);
            for (int k = 0; k < kCapsules; k++) {
                const uint8_t* scene = capsule_scene(ch, k);
                if (p.has[k]) {
                    if (capsule_ours(p.caps[k], scene)) {
                        if (p.settle) repin_capsule(p.caps[k]);
                    } else {
                        p.has[k] = false, p.nc--, c.caps_lost++;
                    }
                    continue;
                }
                if (!pc) continue;
                if (!joint) {
                    c.caps_no_joint++;
                    continue;
                }
                uint8_t* bt = capsule_bt(scene);
                if (bt && pin_capsule(scene, bt, *pc, p.caps[k])) p.has[k] = true, p.nc++, c.caps_pinned++;
            }
            p.settle = 0, p.settled = 0;
            return;
        }
        if (!p.nc) return;
        if (p.settle == 0) {
            for (int k = 0; k < kCapsules; k++)
                if (p.has[k]) {
                    if (capsule_ours(p.caps[k], capsule_scene(ch, k))) wake_capsule(p.caps[k]), c.caps_woken++;
                    else p.has[k] = false, p.nc--, c.caps_lost++;
                }
            p.settle = 1, p.settled = 0;
        } else if ((++p.settle > kCapsuleSettle && (p.settled = !p.has[0] || capsule_on_seat(p.caps[0].scene, p.caps[0].bt) ? p.settled + 1 : 0) >= kSettledSteps) ||
                   !seat_pin_joint_ok(ch)) {
            // settled on its seat, or no seat joint to pull it home any more (stood up, seat or vehicle gone): with the
            // filter still 0 it would fall through the ground, so the filter comes back at once
            for (int k = 0; k < kCapsules; k++)
                if (p.has[k]) {
                    if (capsule_ours(p.caps[k], capsule_scene(ch, k))) restore_capsule(p.caps[k]), c.caps_restored++;
                    else c.caps_lost++;
                    p.has[k] = false;
                }
            p.nc = 0, p.settle = 0, p.settled = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c.faults++;
        for (int k = 0; k < kCapsules; k++) p.has[k] = false;
        p.nc = 0, p.settle = 0;
    }
}

void apply(const uint8_t* ch, Pin& p, State next, const PairCache* pc)
{
    if (next == kPinned) {
        if (p.state == kFree) g_went++;
        refresh_safe(ch, p, pc, g_c);
    } else if (next == kWaking) {
        if (p.state == kPinned) g_woke++;
    } else if (p.state != kFree) {
        restore_all_safe(ch, p, g_c);
    }
    capsules_step(ch, p, next == kPinned, pc, g_c);
    p.state = next;
}

void maybe_log()
{
    const ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    if (g_last_log && g_steps) {
        const double s = double(g_steps);
        swlog("crew pin 5s: %s phase %s, %.0f hitboxes pinned now; %llu pinned, %llu restored; %.1f crew pinned of %.1f characters; "
              "%llu went, %llu woke; pose skipped %llu, ghost contacts skipped %llu; self-check: %llu hitboxes the game replaced "
              "while pinned (forgotten), %llu restored and %llu forgotten after their character left, %llu faults%s",
              g_mode == 2 ? "A/B," : "on,", phase_on() ? "ON" : "off", g_sum_boxes / s,
              static_cast<unsigned long long>(g_c.pinned), static_cast<unsigned long long>(g_c.restored), g_sum_crew / s,
              g_sum_chars / s, static_cast<unsigned long long>(g_went), static_cast<unsigned long long>(g_woke),
              static_cast<unsigned long long>(g_pose_skipped.exchange(0)),
              static_cast<unsigned long long>(g_ghosts_skipped.exchange(0)), static_cast<unsigned long long>(g_c.lost),
              static_cast<unsigned long long>(g_c.gone_restored), static_cast<unsigned long long>(g_c.gone_forgotten),
              static_cast<unsigned long long>(g_c.faults), g_pairs_broken ? " [pair cache not the expected code: nothing pinned]" : "");
        if (g_caps_on || g_c.caps_restored || g_c.caps_lost)
            swlog("  crew pin capsules 5s: %llu pinned, %llu woken, %llu restored, %llu changed by the game while held (forgotten), %llu"
                  " not pinned (seat joint not the known one); placed on the seat %llu times (moved avg %.2f m, max %.1f m), %llu"
                  " placements failed",
                  static_cast<unsigned long long>(g_c.caps_pinned), static_cast<unsigned long long>(g_c.caps_woken),
                  static_cast<unsigned long long>(g_c.caps_restored), static_cast<unsigned long long>(g_c.caps_lost),
                  static_cast<unsigned long long>(g_c.caps_no_joint), static_cast<unsigned long long>(g_placed),
                  g_placed ? g_place_sum_m / double(g_placed) : 0.0, g_place_max_m, static_cast<unsigned long long>(g_place_failed));
    }
    g_placed = g_place_failed = 0;
    g_place_sum_m = g_place_max_m = 0;
    g_last_log = now;
    g_c = {};
    g_steps = g_sum_crew = g_sum_chars = g_sum_boxes = g_went = g_woke = 0;
}

void __fastcall pose_detour(uint8_t* ch, void* scene)
{
    const int cur = g_pub.load(std::memory_order_acquire);
    if (cur >= 0) {
        // held capsules: the first one's scene copy on the seat before the pose reads it (the game calls this for a
        // live character, after zone 0x12 copied Bullet's frozen transform there)
        const std::vector<const void*>& pl = g_pub_place[cur];
        if (!pl.empty() && std::binary_search(pl.begin(), pl.end(), static_cast<const void*>(ch))) {
            double moved = 0;
            if (seat_pin_place_any(ch, moved)) {
                g_placed++;
                g_place_sum_m += moved;
                g_place_max_m = std::max(g_place_max_m, moved);
            } else {
                g_place_failed++;
            }
        }
        const std::vector<const void*>& v = g_pub_chars[cur];
        if (!v.empty() && std::binary_search(v.begin(), v.end(), static_cast<const void*>(ch))) {
            g_pose_skipped.fetch_add(1, std::memory_order_relaxed);
            pose_without_skeleton(g_pose_orig, ch, scene, g_bones_off, g_anims_off);
            return;
        }
    }
    g_pose_orig(ch, scene);
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_mode = int(GetPrivateProfileIntW(L"client", L"pin_crew", 0, ini));
    g_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"client", L"pin_crew_period_s", 60, ini));
    if (g_mode != 1 && g_mode != 2) {
        g_mode = 0;
        swlog("crew pin: off in settings");
        return true;
    }
    if (GetPrivateProfileIntW(L"lab", L"census", 0, ini) && GetPrivateProfileIntW(L"lab", L"pin_hitboxes", 0, ini)) {
        g_mode = 0;
        swlog("crew pin: off ([lab] pin_hitboxes runs its own test)");
        return true;
    }
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    g_slots_off = game_field("character", kOrigSlots);
    g_bones_off = game_field("character", kOrigBoneCount);
    g_anims_off = game_field("character", kOrigAnimCount);
    for (int k = 0; k < kCapsules; k++) g_cap_off[k] = game_field("character", kOrigCapsules[k]);
    g_caps_on = GetPrivateProfileIntW(L"client", L"pin_crew_capsules", 1, ini) != 0 && g_cap_off[0] && g_cap_off[1] && g_cap_off[2];
    if (!g_is_host || !g_slots_off || !g_bones_off || !g_anims_off) {
        g_mode = 0;
        swlog("crew pin: game data not found on this build; off");
        return true;
    }
    if (!hook_game(kCharacterPose, reinterpret_cast<void*>(&pose_detour), reinterpret_cast<void**>(&g_pose_orig))) {
        g_mode = 0;
        return false;
    }
    swlog("crew pin: %s (far seated crew's hitboxes%s out of the collision work and their logic pose skipped beyond %.0f m from "
          "your character, back within %.0f m; \"crew pin 5s\" lines)",
          g_mode == 2 ? "A/B" : "on", g_caps_on ? " and capsules" : "", kPinM, kWakeM);
    return true;
}

HookRegistrar reg{{"crew pin", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

bool crew_pin_enabled() { return g_mode != 0; }

void crew_pin_step_begin(const void* world_ptr)
{
    if (!g_mode || !world_ptr) return;
    const uint8_t* world = static_cast<const uint8_t*>(world_ptr);
    std::vector<LodCharacter> chars;
    lod_characters(chars);
    if (chars.empty() && !g_pins.empty()) {
        maybe_log(); // lod saw nothing this step (scan failed, or a world change): keep every state for now
        return;
    }
    double me[3];
    bool have_me = false;
    for (const LodCharacter& c : chars)
        if (c.role == 0) memcpy(me, c.pos, sizeof me), have_me = true;
    if (!have_me) have_me = local_player_pos(me);
    PairCache pc{};
    const bool pairs = !g_pairs_broken && pair_cache(world, pc);
    if (!pairs && !g_pairs_broken) {
        g_pairs_broken = true;
        swlog("crew pin: the pair cache's removeOverlappingPairsContainingProxy isn't the expected code; nothing is pinned");
    }
    const bool global = have_me && phase_on() && pairs && g_is_host && !*g_is_host;

    std::unordered_set<const uint8_t*> seen;
    int crew = 0;
    for (const LodCharacter& c : chars) {
        const uint8_t* ch = static_cast<const uint8_t*>(c.ch);
        seen.insert(ch);
        auto it = g_pins.find(ch);
        if (c.role != 2) {
            if (it != g_pins.end()) apply(ch, it->second, next_state(it->second.state, false, -1), nullptr);
            continue;
        }
        crew++;
        double d2 = 0;
        for (int k = 0; k < 3; k++) d2 += (c.pos[k] - me[k]) * (c.pos[k] - me[k]);
        const double dist = have_me ? std::sqrt(d2) : -1.0;
        const State cur = it != g_pins.end() ? it->second.state : kFree;
        const State next = next_state(cur, global, dist);
        if (next == kFree && cur == kFree && (it == g_pins.end() || !it->second.nc)) continue;
        Pin& p = it != g_pins.end() ? it->second : g_pins[ch];
        apply(ch, p, next, pairs ? &pc : nullptr);
    }
    static ULONGLONG listed = 0;
    if (have_me && GetTickCount64() - listed > 60000) {
        listed = GetTickCount64();
        std::vector<std::pair<double, const LodCharacter*>> beyond;
        for (const LodCharacter& c : chars) {
            if (c.role != 2) continue;
            double d2 = 0;
            for (int k = 0; k < 3; k++) d2 += (c.pos[k] - me[k]) * (c.pos[k] - me[k]);
            if (d2 > kPinM * kPinM) beyond.emplace_back(std::sqrt(d2), &c);
        }
        std::sort(beyond.begin(), beyond.end());
        std::string line;
        for (size_t i = 0; i < beyond.size() && i < 6; i++) {
            char buf[96];
            snprintf(buf, sizeof buf, "%s(%.0f %.0f %.0f) %.0f m", line.empty() ? "" : ", ", beyond[i].second->pos[0], beyond[i].second->pos[1],
                     beyond[i].second->pos[2], beyond[i].first);
            line += buf;
        }
        if (!line.empty()) swlog("crew pin: nearest seated crew beyond %.0f m: %s", kPinM, line.c_str());
    }
    // characters gone from the scan
    std::unordered_set<const void*> in_world;
    bool world_read = false;
    for (auto it = g_pins.begin(); it != g_pins.end();) {
        if (seen.count(it->first)) {
            ++it;
            continue;
        }
        if ((it->second.n || it->second.nc) && !world_read) {
            std::vector<const void*> objs;
            if (world_objects_safe(world, objs)) in_world.insert(objs.begin(), objs.end());
            world_read = true;
        }
        restore_gone_safe(it->second, in_world, g_c);
        it->second.state = kFree;
        ++it;
    }
    // drop the free ones, publish the rest
    const int cur = g_pub.load(std::memory_order_relaxed);
    const int nxt = cur == 0 ? 1 : 0;
    std::vector<const void*>& pchars = g_pub_chars[nxt];
    std::vector<const void*>& pghosts = g_pub_ghosts[nxt];
    std::vector<const void*>& pplace = g_pub_place[nxt];
    pchars.clear();
    pghosts.clear();
    pplace.clear();
    for (auto it = g_pins.begin(); it != g_pins.end();) {
        Pin& p = it->second;
        if (p.state == kFree && !p.nc) {
            it = g_pins.erase(it);
            continue;
        }
        if (p.nc) pplace.push_back(it->first);
        if (p.state == kPinned) pchars.push_back(it->first);
        for (int i = 0; i < p.n; i++) pghosts.push_back(p.boxes[i].bt);
        ++it;
    }
    std::sort(pchars.begin(), pchars.end());
    std::sort(pghosts.begin(), pghosts.end());
    std::sort(pplace.begin(), pplace.end());
    g_pub.store(nxt, std::memory_order_release);
    g_steps++;
    g_sum_crew += pchars.size();
    g_sum_chars += chars.size();
    g_sum_boxes += pghosts.size();
    (void)crew;
    maybe_log();
}

bool crew_pin_skip_ghost(const void* bullet_ghost)
{
    const int cur = g_pub.load(std::memory_order_acquire);
    if (cur < 0) return false;
    const std::vector<const void*>& v = g_pub_ghosts[cur];
    if (v.empty() || !std::binary_search(v.begin(), v.end(), bullet_ghost)) return false;
    g_ghosts_skipped.fetch_add(1, std::memory_order_relaxed);
    return true;
}
