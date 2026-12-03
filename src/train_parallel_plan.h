#pragma once
// Train planner: plans splits from vehicle ids and links only (no game memory access in this file).
#include <algorithm>
#include <cstdint>
#include <vector>

namespace train_parallel {
using Id = uint32_t;
struct Edge { Id from, to; int kind; }; // to=0: unresolved; 0=connector, 1=dock, 2=rope
inline bool unique_nonzero(const std::vector<Id>& ids) {
    auto copy = ids;
    std::sort(copy.begin(), copy.end());
    return !copy.empty() && copy.front() != 0 && std::adjacent_find(copy.begin(), copy.end()) == copy.end();
}
struct Plan { const char* reason = "not planned"; std::vector<std::vector<Id>> chunks; };
inline Plan plan(const std::vector<Id>& group, const std::vector<Id>& expected,
                 const std::vector<Id>& cuts, const std::vector<Edge>& edges) {
    if (group != expected || !unique_nonzero(group) || group.size() < 2)
        return {"exact native vehicle order did not match", {}};
    if (!unique_nonzero(cuts) || cuts.size() >= group.size()) return {"invalid cuts", {}};
    auto index = [&](Id id) { return std::find(group.begin(),group.end(),id)-group.begin(); };
    // No external or unresolved links touching this group. Docks and ropes inside it are allowed: the caller keeps
    // their two vehicles in one chunk (train_shared_keys); a kind mismatch (-1) is refused.
    std::vector<std::vector<size_t>> adj(group.size());
    for (const auto& e : edges) {
        const auto a=index(e.from), b=index(e.to);
        const bool in_a = size_t(a)<group.size(), in_b = size_t(b)<group.size();
        if (!in_a && !in_b) continue;
        if (!in_a || !in_b || e.kind < 0 || e.kind > 2) return {"external or unresolved link", {}};
        adj[size_t(a)].push_back(size_t(b)); adj[size_t(b)].push_back(size_t(a));
    }
    std::vector<bool> seen(group.size(),false); std::vector<size_t> stack{0}; seen[0]=true;
    for (size_t i=0;i<stack.size();++i) for (auto b:adj[stack[i]]) if (!seen[b]) {seen[b]=true; stack.push_back(b);}
    if (stack.size()!=group.size()) return {"connector graph is not connected", {}};
    Plan p{"eligible for experiment only",{{}}};
    size_t next=0;
    for (auto id:group) {
        p.chunks.back().push_back(id);
        if (next<cuts.size() && id==cuts[next]) { ++next; p.chunks.emplace_back(); }
    }
    if (next!=cuts.size() || p.chunks.back().empty()) return {"cuts not in native order or cut after final vehicle", {}};
    return p;
}
} // namespace train_parallel
