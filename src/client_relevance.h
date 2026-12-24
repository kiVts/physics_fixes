#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace client_relevance {

enum class Mode : int {
    off = 0,     // nothing (the code below never runs)
    observe = 1, // classify and measure, freeze nothing
    freeze = 2,  // freeze units with no reason to run
    ab = 3,      // freeze for ab_period ticks, observe for the next ab_period, by the host tick (a gain in one session)
};

enum Reason : uint32_t {
    kNear = 1u << 0,       // within far_m of this PC's character (back in at near_m)
    kNoPosition = 1u << 1, // no finite body position this tick
    kRadio = 1u << 2,      // has a radio (rx) component: radio values are computed here from this PC's own copies
    kArmed = 1u << 3,      // has a weapon and is within armed_m: its shots may be drawn from this PC's copy
    kWarmup = 1u << 4,     // seen for fewer than warmup_ticks (spawned or loaded: first ticks set components up)
    kSettling = 1u << 5,   // far for fewer than settle_ticks (just left the bubble, or crossing its edge)
    kLinked = 1u << 6,     // set per unit: another vehicle of its unit runs
};
constexpr int kReasonCount = 7;
inline const char* reason_name(int bit)
{
    static const char* const names[kReasonCount] = {"near", "no position", "radio", "armed", "warm-up", "settling", "linked"};
    return bit >= 0 && bit < kReasonCount ? names[bit] : "?";
}
// The first reason (lowest bit) of a set, for counting each vehicle once; -1 = none.
inline int first_reason(uint32_t r)
{
    for (int b = 0; b < kReasonCount; b++)
        if (r & (1u << b)) return b;
    return -1;
}

struct Options {
    double far_m = 1200.0, near_m = 1000.0, armed_m = 4000.0;
    bool keep_radio = true, keep_armed = true;
    uint64_t warmup_ticks = 120, settle_ticks = 300, ab_period = 1800;
    double hull_near_m = 150.0; // running vehicles beyond it: hull pass one tick in hull_every
    uint64_t hull_every = 1;    // 1 = every tick
    uint32_t level = 0;         // Network Fixes' adaptive step (logs only)
    bool solver_skip_copies = false; // islands of host-moved copies only: not solved (off unless the policy says so)
    uint64_t logic_every = 1;        // running vehicles beyond logic_near_m: logic one tick in logic_every
    double logic_near_m = 250.0;
    bool armed_by_class = false; // armed vehicles run within their guns' reach (Input::armed_reach), not all of armed_m
    bool class_probe = false;
};

// Valid settings: near inside far, both sane, armed reach not below far (a closer armed vehicle is near anyway).
inline bool options_valid(const Options& o)
{
    return std::isfinite(o.far_m) && std::isfinite(o.near_m) && std::isfinite(o.armed_m) && o.near_m >= 100.0 &&
           o.near_m < o.far_m && o.far_m <= 100000.0 && o.armed_m >= o.far_m && o.settle_ticks >= 1 && o.ab_period >= 60 &&
           std::isfinite(o.hull_near_m) && o.hull_near_m >= 50.0 && o.hull_every >= 1 && o.hull_every <= 8 &&
           o.logic_every >= 1 && o.logic_every <= 4 && std::isfinite(o.logic_near_m) && o.logic_near_m >= 100.0;
}

// Per vehicle (keyed by the game's vehicle id), kept across ticks.
struct State {
    bool is_far = false;
    uint64_t first_seen = 0; // relevance tick it was first seen (ticks start at 1)
    uint64_t far_since = 0;  // relevance tick it last became far (0 = not far)
    uint64_t seen = 0;       // last relevance tick it was seen
};

struct Input {
    double d2 = INFINITY; // squared distance of its nearest body to this PC's character
    bool positioned = false, radio = false, armed = false;
    double armed_reach = INFINITY; // with armed_by_class: its longest weapon's reach (weapon_reach), at most armed_m
};

enum WeaponType : int32_t { kEmpWarhead = 0, kWarhead = 1, kGun = 2, kBeltFeeder = 3, kBarrelExt = 4, kAmmo = 5, kRocketLauncher = 6, kMuzzleBrake = 7 };
inline double weapon_reach(int32_t type, int32_t cls, double armed_m)
{
    static const double kGunReach[7] = {1500.0, 2000.0, 2000.0, 2500.0, 3000.0, 4000.0, 4000.0};
    switch (type) {
    case kBeltFeeder:
    case kBarrelExt:
    case kAmmo:
    case kMuzzleBrake:
        return 0.0;
    case kGun:
        return cls >= 0 && cls < 7 ? std::min(kGunReach[cls], armed_m) : armed_m;
    default:
        return armed_m;
    }
}

// A vehicle's armed input this tick from what build_units found: any = it has a weapon part or a flare launcher,
// weapon = a weapon part; their longest reach (INFINITY = armed_m), with and without the flare launchers. Flare
// launchers count only while flares_arm: on a client the host launches every flare (launch_flare to each player), the
// launcher's own tick returns at the is-host check before its spawn ([client] flares_arm, HOST_FED_FAR_SIM step 1).
inline void armed_input(Input& in, bool any, double any_reach, bool weapon, double weapon_reach, bool flares_arm, bool by_class)
{
    const bool armed = flares_arm ? any : weapon;
    const double reach = flares_arm ? any_reach : weapon_reach;
    in.armed = by_class ? reach > 0 : armed;
    in.armed_reach = reach;
}

// One vehicle, one tick (tick >= 1, increasing). Updates s; returns why it runs (0 = it may freeze).
inline uint32_t vehicle_reasons(State& s, const Input& in, uint64_t tick, const Options& o)
{
    uint32_t r = 0;
    if (!s.first_seen) s.first_seen = tick;
    s.seen = tick;
    if (!in.positioned || !std::isfinite(in.d2)) {
        s.is_far = false;
        s.far_since = 0;
        r |= kNoPosition;
    } else {
        const bool was = s.is_far;
        s.is_far = in.d2 > o.far_m * o.far_m || (was && in.d2 > o.near_m * o.near_m);
        if (!s.is_far) {
            s.far_since = 0;
            r |= kNear;
        } else {
            if (!was) s.far_since = tick;
            if (tick - s.far_since < o.settle_ticks) r |= kSettling;
        }
        const double reach = o.armed_by_class ? std::min(in.armed_reach, o.armed_m) : o.armed_m;
        if (in.armed && o.keep_armed && reach > 0 && in.d2 <= reach * reach) r |= kArmed;
    }
    if (in.radio && o.keep_radio) r |= kRadio;
    if (tick - s.first_seen < o.warmup_ticks) r |= kWarmup;
    return r;
}

// Hull thinning: whether a running vehicle's water / air pass runs on host tick t. Every tick within hull_near_m (the
// pass also makes splashes and wakes, and water coming in) and when thinning is off; farther, one tick in hull_every,
// spread over vehicles by id. Its forces are ignored by the host-moved copy either way.
inline bool hull_runs(double d2, uint32_t id, uint64_t t, const Options& o)
{
    if (o.hull_every <= 1 || !std::isfinite(d2) || d2 <= o.hull_near_m * o.hull_near_m) return true;
    return (t + id) % o.hull_every == 0;
}

struct RadioEp {
    int group;      // link group of its vehicle (vehicles joined by connectors, docks, ropes)
    int32_t channel;
    uint32_t flags; // endpoint flags: 8 video, 0x10 composite / audio, 0x20 directional
    float range;    // base range (definition rx_range), m
    double pos[3];  // its vehicle's (or character's) position
    double rho;     // radio_rho(pos[1]), computed once per pass
};
inline double radio_rho(double h) { return std::pow(1.0 - std::min(h, 40000.0) * 2.2413793e-5, 5.36); }
inline double radio_altitude_bonus_rho(double rho_source, double rho_receiver)
{
    double a = 1.0 - (0.5 * rho_source + rho_receiver);
    a = a < 0 ? 0 : a > 1 ? 1 : a;
    return a * a * 128000.0;
}
inline double radio_altitude_bonus(double source_y, double receiver_y)
{
    return radio_altitude_bonus_rho(radio_rho(source_y), radio_rho(receiver_y));
}
inline bool radio_pair(const RadioEp& a, const RadioEp& b, double margin_m = 300.0)
{
    if (a.channel != b.channel) return false;
    if ((a.flags & 8) != (b.flags & 8) && (a.flags & 0x10) != (b.flags & 0x10)) return false;
    if ((a.flags | b.flags) & 0x20) return true; // directional: kilometres to thousands of kilometres
    const double bonus = std::max(radio_altitude_bonus_rho(a.rho, b.rho), radio_altitude_bonus_rho(b.rho, a.rho));
    const double reach = 2.0 * bonus + double(a.range) + double(b.range) + margin_m;
    double d2 = 0;
    for (int k = 0; k < 3; k++) d2 += (a.pos[k] - b.pos[k]) * (a.pos[k] - b.pos[k]);
    return d2 <= reach * reach;
}
// Marks every group that a running group's antenna couples to as running, until nothing changes (relays: a woken
// vehicle's other antennas count too). runs: per group. Returns the number of groups woken.
// Pairs only form within a channel, so the work is per channel (sorted), not over every pair of antennas.
inline int radio_couple(std::vector<RadioEp> eps, std::vector<uint8_t>& runs)
{
    std::sort(eps.begin(), eps.end(), [](const RadioEp& a, const RadioEp& b) { return a.channel < b.channel; });
    int woken = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t lo = 0; lo < eps.size();) {
            size_t hi = lo;
            while (hi < eps.size() && eps[hi].channel == eps[lo].channel) hi++;
            for (size_t i = lo; i < hi; i++) {
                if (runs[eps[i].group]) continue;
                for (size_t j = lo; j < hi; j++)
                    if (runs[eps[j].group] && radio_pair(eps[i], eps[j])) {
                        runs[eps[i].group] = 1;
                        woken++;
                        changed = true;
                        break;
                    }
            }
            lo = hi;
        }
    }
    return woken;
}

// Logic thinning: whether a thinned link group (key: its smallest vehicle id, so linked vehicles share the phase) runs
// its logic on host tick t.
inline bool logic_runs(uint32_t key, uint64_t t, uint64_t every) { return every <= 1 || (t + key) % every == 0; }

inline bool ab_freezes(uint32_t host_tick, uint64_t period) { return period && (host_tick / period) % 2 == 0; }

namespace wire {
constexpr uint32_t kContractVersion = 1;
struct Policy {
    uint32_t size = sizeof(Policy);
    uint32_t version = kContractVersion;
    int32_t mode = 1;
    int32_t keep_radio = 1, keep_armed = 1;
    uint32_t warmup_ticks = 120, settle_ticks = 300, ab_period_ticks = 1800;
    double far_m = 1200.0, near_m = 1000.0, armed_m = 4000.0;
    double hull_near_m = 150.0;
    uint32_t hull_every = 1, level = 0;
    uint32_t solver_skip_copies = 1;
    uint32_t logic_every = 1;
    double logic_near_m = 250.0;
    uint32_t armed_by_class = 1;
    uint32_t class_probe = 1;
};
static_assert(sizeof(Policy) == 96, "lightweight client policy layout");
constexpr uint32_t kPolicyHullSize = 72;   // the second version's size: hull thinning, no solver field
constexpr uint32_t kPolicySolverSize = 80; // the third: solver field, no logic thinning
constexpr uint32_t kPolicyLogicSize = 88;  // the fourth: logic thinning, no armed-by-class or class probe fields
constexpr uint32_t kPolicyV1Size = 56;
struct Report {
    uint32_t size = sizeof(Report);
    uint32_t version = kContractVersion;
    uint32_t active_ticks = 0, freezing_ticks = 0;
    double vehicles = 0, frozen = 0, idle_running = 0;
    double idle_ms = 0, kept_ms = 0, hull_idle_ms = 0, hull_kept_ms = 0;
    uint64_t froze = 0, woke = 0;
    double seconds = 0;
    double hull_thinned = 0, hull_mid_ms = 0;
};
static_assert(sizeof(Report) == 112, "lightweight client report layout");
constexpr uint32_t kReportV1Size = 96;
using Fn = int(__cdecl*)(Policy* out, uint32_t out_size, const Report* report, uint32_t report_size);
} // namespace wire

inline bool from_wire(const wire::Policy& p, Mode& mode, Options& o)
{
    if (p.size < wire::kPolicyV1Size || p.version != wire::kContractVersion || p.mode < 1 || p.mode > 3) return false;
    Options n;
    n.far_m = p.far_m;
    n.near_m = p.near_m;
    n.armed_m = p.armed_m;
    n.keep_radio = p.keep_radio != 0;
    n.keep_armed = p.keep_armed != 0;
    n.warmup_ticks = p.warmup_ticks;
    n.settle_ticks = p.settle_ticks;
    n.ab_period = p.ab_period_ticks;
    if (p.size >= wire::kPolicyHullSize) { // hull thinning and the adaptive level (a first-version policy has neither)
        n.hull_near_m = p.hull_near_m;
        n.hull_every = p.hull_every;
        n.level = p.level;
    }
    if (p.size >= wire::kPolicySolverSize) n.solver_skip_copies = p.solver_skip_copies != 0;
    if (p.size >= wire::kPolicyLogicSize) {
        n.logic_every = p.logic_every;
        n.logic_near_m = p.logic_near_m;
    }
    if (p.size >= sizeof(wire::Policy)) {
        n.armed_by_class = p.armed_by_class != 0;
        n.class_probe = p.class_probe != 0;
    }
    if (!options_valid(n)) return false;
    mode = static_cast<Mode>(p.mode);
    o = n;
    return true;
}

} // namespace client_relevance
