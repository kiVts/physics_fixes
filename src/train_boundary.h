#pragma once
// Cross-chunk connectors of a split train. No game memory access in this file.
//
// A connector's tick writes into its partner connector and moves fluid between its own and its partner's network, so
// two connected vehicles must never tick at the same time. When the scheduler splits a train into chunks that run on
// different threads, every connector whose partner sits in another chunk is left out of the parallel phase: its tick
// is recorded and run afterwards on one thread, in vehicle order, once every worker has finished. Connectors whose
// partner is in the same chunk tick in place, as in the game's own loop.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace train_boundary {

struct Link {
    uintptr_t comp, partner;
    int vehicle; // index into the batch's vehicle list
    int kind;    // 0 connector, 1 door dock, 2 rope hook
};

enum class Result { ok, unresolved_partner, not_reciprocal, other_link_across };

// links: sorted by comp. owner[v]: the unit (chunk) vehicle v runs in. Fills out (sorted, unique) with every connector
// whose partner is in another unit. Fails closed: a connector or other link crossing units whose partner isn't a
// ticking connector pointing straight back is refused, and nothing may be split then.
inline Result compute(const std::vector<Link>& links, const std::vector<int>& owner, std::vector<uintptr_t>& out)
{
    out.clear();
    auto unit = [&](int v) { return v >= 0 && size_t(v) < owner.size() ? owner[size_t(v)] : -1; };
    for (const Link& l : links) {
        if (!l.partner) continue;
        auto it = std::lower_bound(links.begin(), links.end(), l.partner, [](const Link& a, uintptr_t c) { return a.comp < c; });
        const bool found = it != links.end() && it->comp == l.partner;
        if (!found) {
            // a partner that isn't on a ticking vehicle: nothing else runs it in this batch (as in the native grouping)
            continue;
        }
        const int a = unit(l.vehicle), b = unit(it->vehicle);
        if (a < 0 || b < 0) return Result::unresolved_partner;
        if (a == b) continue;
        if (l.kind != 0 || it->kind != 0) return Result::other_link_across;
        if (it->partner != l.comp) return Result::not_reciprocal;
        out.push_back(l.comp);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return Result::ok;
}

inline bool deferred(const std::vector<uintptr_t>& boundary, uintptr_t comp)
{
    return std::binary_search(boundary.begin(), boundary.end(), comp);
}

inline const char* name(Result r)
{
    switch (r) {
    case Result::ok: return "ok";
    case Result::unresolved_partner: return "a linked vehicle has no unit";
    case Result::not_reciprocal: return "a connector across chunks whose partner doesn't point back";
    case Result::other_link_across: return "a dock or rope link across chunks";
    }
    return "?";
}

// Shared state that deferring connectors does not cover: before the vehicle loop the game merges the electric networks of
// vehicles joined by electric connectors into one pool that both vehicles' components then draw from and add to while the
// loop runs; fluid and torque network objects are owned by one vehicle each, but nothing proves they can't be shared.
// keys[j] lists the objects vehicle j (in the group's native order) reaches that way: pools, network objects, and a
// token per connector pair whose electric or torque slots are peered. cut_ok[j] is true when the group may be cut after
// vehicle j: no key is used both at or before j and after j.
inline std::vector<bool> allowed_cuts(const std::vector<std::vector<uintptr_t>>& keys)
{
    const size_t n = keys.size();
    std::vector<bool> ok(n ? n - 1 : 0, true);
    if (n < 2) return ok;
    std::vector<std::pair<uintptr_t, size_t>> all;
    for (size_t j = 0; j < n; ++j) for (uintptr_t k : keys[j]) if (k) all.push_back({k, j});
    std::sort(all.begin(), all.end());
    std::vector<int> open(n + 1, 0);
    for (size_t i = 0; i < all.size();) {
        size_t e = i;
        while (e < all.size() && all[e].first == all[i].first) ++e;
        const size_t first = all[i].second, last = all[e - 1].second; // sorted by key, then position
        if (last > first) ++open[first], --open[last];
        i = e;
    }
    int depth = 0;
    for (size_t j = 0; j + 1 < n; ++j) {
        depth += open[j];
        ok[j] = depth == 0;
    }
    return ok;
}

// Runs of vehicles that may not be cut apart: exclusive end of each run, the last one is n.
inline std::vector<size_t> blocks(const std::vector<bool>& cut_ok, size_t n)
{
    std::vector<size_t> ends;
    for (size_t j = 0; j + 1 < n && j < cut_ok.size(); ++j) if (cut_ok[j]) ends.push_back(j + 1);
    if (n) ends.push_back(n);
    return ends;
}

// The same rule on a finished split: chunk[j] is the chunk of vehicle j. False when a key is used in two chunks.
inline bool keys_within_chunks(const std::vector<std::vector<uintptr_t>>& keys, const std::vector<int>& chunk)
{
    if (keys.size() != chunk.size()) return false;
    std::vector<std::pair<uintptr_t, int>> all;
    for (size_t j = 0; j < keys.size(); ++j) for (uintptr_t k : keys[j]) if (k) all.push_back({k, chunk[j]});
    std::sort(all.begin(), all.end());
    for (size_t i = 1; i < all.size(); ++i)
        if (all[i].first == all[i - 1].first && all[i].second != all[i - 1].second) return false;
    return true;
}

// Electric pools shared by several chunks. The game keeps one pool {float +0, float +4 energy} for all electric networks
// joined through electric connectors (vehicle loop: draws take min(request, energy) from +4 in loop order, generation
// adds to it). For the parallel phase each chunk gets its own copy holding a share of the energy; afterwards the real
// pool's energy is the sum of what is left in the copies, so nothing is created or lost.
//
// Shares: last batch's net use of each chunk (use[k] >= 0) plus an even part of the rest when there is enough for all of
// it; when there isn't, by use plus a floor of a quarter of the average use (so a chunk that used nothing last time
// isn't left at zero while power is short). No use known (first batch of a plan): even shares. The shares add up to
// energy (the last one takes the rounding rest). A use that isn't a finite positive number counts as 0; energy that
// isn't positive (0, negative, NaN: callers refuse NaN / infinity before) goes whole into the last copy, NaN as 0.
inline std::vector<float> pool_shares(float energy, const std::vector<float>& use)
{
    const size_t n = use.size();
    std::vector<float> out(n, 0.0f);
    if (!n) return out;
    if (!(energy > 0.0f) || !std::isfinite(energy)) {
        if (energy == energy && std::isfinite(energy)) out[n - 1] = energy; // 0 or negative: one copy, total unchanged
        return out;
    }
    auto ok = [](float u) { return std::isfinite(u) && u > 0.0f ? double(u) : 0.0; };
    double total = 0.0;
    for (float u : use) total += ok(u);
    const double floor = total / (4.0 * double(n));
    double assigned = 0.0;
    for (size_t k = 0; k + 1 < n; ++k) {
        const double u = ok(use[k]);
        double s;
        if (total <= 0.0) s = double(energy) / double(n);
        else if (double(energy) >= total) s = u + (double(energy) - total) / double(n);
        else s = double(energy) * (u + floor) / (total + floor * double(n));
        out[k] = float(s);
        assigned += double(out[k]);
    }
    out[n - 1] = float(double(energy) - assigned);
    if (out[n - 1] < 0.0f) out[n - 1] = 0.0f; // rounding only
    return out;
}

// Net use of one copy over a batch (what the chunk drew minus what it added), for the next batch's shares.
inline float pool_use(float share, float left)
{
    const float u = share - left;
    return std::isfinite(u) && u > 0.0f ? u : 0.0f;
}

// The real pool's energy after the batch: the copies' remainders added in chunk order (a fixed order: the same result
// every run).
inline float pool_merge(const std::vector<float>& left)
{
    float sum = 0.0f;
    for (float l : left) sum += l;
    return sum;
}

// A chunk's demand estimate for its next share, from this batch: a copy that ran dry wanted more than it had (1.5x what
// it had, or its estimate if higher: it doesn't compound while the pool stays short); one that didn't keeps most of its
// estimate (5% less a batch) or its net use if that is higher. Net use alone collapses for a chunk whose generation
// comes late in the tick (its motors drew early). Worked out in double and clamped, so it can't overflow to 0.
inline float pool_demand(float prev, float share, float left)
{
    const double p = std::isfinite(prev) && prev > 0.0f ? double(prev) : 0.0;
    const double s = std::isfinite(share) && share > 0.0f ? double(share) : 0.0;
    double d;
    if (!(left > 0.0f)) d = std::max(p, 1.5 * s);
    else d = std::max(double(pool_use(share, left)), 0.95 * p);
    if (!(d > 0.0)) return 0.0f;
    return float(std::min(d, 3.0e38));
}

// After a batch: did a copy run dry (a draw there was cut short)? `rebalance` when the other copies still had at least
// `spare` of the pool's energy between them (the shares were off, not the pool: the normal game would have fed that
// draw), `scarce` when they hadn't (the pool itself ran short: the game's own order decides who gets power then).
enum class PoolOutcome { ok, rebalance, scarce };
inline PoolOutcome pool_outcome(const std::vector<float>& shares, const std::vector<float>& left, float spare = 0.05f)
{
    if (shares.size() != left.size()) return PoolOutcome::scarce;
    double start = 0.0, rest = 0.0;
    bool dry = false;
    for (size_t k = 0; k < left.size(); ++k) {
        const double share = std::isfinite(shares[k]) && shares[k] > 0.0f ? double(shares[k]) : 0.0;
        start += share;
        if (!(left[k] > 0.0f)) dry = true;
        // spare = share a copy left unused; what it generated itself on top of its share doesn't count (it couldn't
        // have reached another chunk in that batch)
        else if (std::isfinite(left[k])) rest += std::min(double(left[k]), share);
    }
    if (!dry) return PoolOutcome::ok;
    return start > 0.0 && rest >= double(spare) * start ? PoolOutcome::rebalance : PoolOutcome::scarce;
}

// One tick left out of the parallel phase: the component and the arguments its body would have passed.
struct Deferred {
    uintptr_t comp, tick;
    int vehicle;  // vehicle index (native loop order)
    uint32_t seq; // order within the vehicle's component ticks
    uint32_t trace_unit, trace_order;
    uintptr_t s20, s28, s48, s58;
    float s30;
    uint32_t s60, s68;
    uint8_t sa0, sa8;
};

// Native order: by vehicle, then by the tick's place within that vehicle.
inline void order(std::vector<Deferred>& all)
{
    std::stable_sort(all.begin(), all.end(), [](const Deferred& a, const Deferred& b) {
        return a.vehicle != b.vehicle ? a.vehicle < b.vehicle : a.seq < b.seq;
    });
}

} // namespace train_boundary
