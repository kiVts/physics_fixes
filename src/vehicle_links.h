// Grouping vehicles whose linked parts write into each other, so they tick on one thread.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace vehicle_links {

struct Link {
    uintptr_t comp, partner;
    int vehicle;
    int kind; // 0 connector, 1 door dock, 2 rope hook
};

struct BodyOwner {
    uintptr_t body;
    int vehicle;
};

struct Counts {
    uint64_t unions[3] = {};      // links that joined two groups, by kind
    uint64_t rope_unresolved = 0; // rope hooks whose partner isn't a rope hook of a ticking vehicle
    uint64_t by_body = 0;         // connectors united through the body their partner sits in
};

// The vehicle owning `body` (bodies sorted by body), or -1.
inline int owner_of(const std::vector<BodyOwner>& bodies, uintptr_t body)
{
    if (!body) return -1;
    auto it = std::lower_bound(bodies.begin(), bodies.end(), body, [](const BodyOwner& b, uintptr_t x) { return b.body < x; });
    return it != bodies.end() && it->body == body ? it->vehicle : -1;
}

// links sorted by comp, bodies sorted by body. part_body(p) returns the body a part sits in (0 if unknown); find / unite
// are the caller's union-find. A connector need not point at another connector-class link: one kind only points at a
// part of the other vehicle (no back pointer) and writes into it every tick, so a partner that isn't itself a link is
// looked up by its body.
template <class PartBody, class Find, class Unite>
void unite_links(const std::vector<Link>& links, const std::vector<BodyOwner>& bodies, PartBody part_body, Find find,
                 Unite unite, Counts& c)
{
    c = Counts{};
    int rope_first = -1;
    for (const Link& l : links) {
        if (!l.partner) continue;
        auto it = std::lower_bound(links.begin(), links.end(), l.partner, [](const Link& a, uintptr_t x) { return a.comp < x; });
        if (it != links.end() && it->comp == l.partner) {
            if (find(l.vehicle) != find(it->vehicle)) c.unions[l.kind]++;
            unite(l.vehicle, it->vehicle);
        } else if (l.kind == 0) {
            // partner not a link of a ticking vehicle: unite with the vehicle holding the body it sits in, if any
            const int owner = owner_of(bodies, part_body(l.partner));
            if (owner >= 0 && find(l.vehicle) != find(owner)) {
                c.unions[0]++;
                c.by_body++;
            }
            if (owner >= 0) unite(l.vehicle, owner);
        } else if (l.kind == 2) {
            // a rope hook attached to something that isn't a rope hook of a ticking vehicle: keep all of those
            // together, since the partner's owner isn't known
            c.rope_unresolved++;
            if (rope_first < 0) rope_first = l.vehicle;
            else unite(rope_first, l.vehicle);
        }
        // a dock whose partner isn't on a ticking vehicle: nothing else runs that partner's logic
    }
}

} // namespace vehicle_links
