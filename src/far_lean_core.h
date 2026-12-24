#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace far_lean {

struct Driver {
    uint16_t index;
    int8_t kind; // 0 bool, 1 number, 2 composite
    bool need = true;
};

// fed(index) -> the kind the host's value for that ring index has this tick, or -1 (no value)
template <class Fed>
bool drivers_fed(const std::vector<Driver>& drivers, Fed fed)
{
    for (const Driver& d : drivers)
        if (d.need && fed(d.index) != d.kind) return false;
    return true;
}

// The vehicle may go lean this tick: its only reason to run is that it is armed (relevance reasons == armed), the feed
// covers it this tick, and every weapon driver came from the host.
inline bool eligible(uint32_t reasons, uint32_t armed_reason, bool fed, bool drivers_ok)
{
    return reasons == armed_reason && fed && drivers_ok;
}

// A link group leans whole or not at all: a running vehicle of the group that isn't a candidate (near, radio-coupled, an
// unfed weapon driver) may read what the lean ones would stop (their connectors' channels, their electric network).
// cand / frozen / root per vehicle index (frozen: the lightweight client's value, 1 = stopped whole this tick, 2 = thinned
// but running; root: its group's root index, n or more = none); lean[v] = 1 where it may.
inline void group_filter(const std::vector<uint8_t>& cand, const std::vector<uint8_t>& frozen, const std::vector<int>& root,
                         std::vector<uint8_t>& bad, std::vector<uint8_t>& lean)
{
    const size_t n = cand.size();
    bad.assign(n, 0);
    lean.assign(n, 0);
    for (size_t v = 0; v < n; v++)
        if (!cand[v] && frozen[v] != 1 && size_t(root[v]) < n) bad[size_t(root[v])] = 1; // 1 = stopped whole
    for (size_t v = 0; v < n; v++)
        if (cand[v] && size_t(root[v]) < n && !bad[size_t(root[v])]) lean[v] = 1;
}

enum Keep : uint8_t { kSkip = 0, kTick = 1 };
inline Keep keep(bool weapon, bool electric, bool rocket, bool holds_body)
{
    return weapon || electric || rocket || holds_body ? kTick : kSkip;
}

} // namespace far_lean
