#pragma once

#include <emmintrin.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace breach_pairs {

struct Tank { // the game's fluid volume: 13 amounts, their total and two blended values
    float a, b, vol;
    float f[13];
    float total, t44, t48;
};
static_assert(sizeof(Tank) == 0x4c && offsetof(Tank, f) == 0xc && offsetof(Tank, total) == 0x40);
struct Comp { // a compartment
    uint8_t head[0x24];
    float low, high, x2c, full_p, base_p;
    float net, speed, dp; // what flowed in this tick, its speed, the largest pressure difference (added up by the flow)
    Tank tank;
};
static_assert(offsetof(Comp, low) == 0x24 && offsetof(Comp, full_p) == 0x30 && offsetof(Comp, net) == 0x38 && offsetof(Comp, tank) == 0x44);
struct End { // one end of a pair as the game keeps it; the outside's comes from its outside query (c = null)
    Comp* c;
    Tank* t;
    float p, gas_p, level, room, k_gas, k_liq;
    uint8_t full, pad[7];
};
static_assert(sizeof(End) == 0x30 && offsetof(End, t) == 8 && offsetof(End, p) == 0x10 && offsetof(End, full) == 0x28);
struct Ring {
    uint8_t* data;
    uint32_t cap, first, count;
};

// The constants in the game's code (breach_pairs_code.h names where each one is read).
struct K {
    float rate;    // hole size per block (it changed in 1.15.29)
    float mix;     // share mixed per tick
    float min_vol, free_min, free_share, half, min_height, sixty, head, one;
    float quarter, min_dp, minus_one;
    float liq_a, orifice, gas_a;
    float smooth;  // the square root is straight below it
    float mix_min; // less than this isn't mixed
};

constexpr int kFluids = 13;
constexpr uint32_t kLiquid = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6 | 1u << 8 | 1u << 9; // the others are gases
constexpr uint32_t kSpill = 1u << 1 | 1u << 2 | 1u << 5;                                          // counted as pollution
constexpr uint32_t kMaxEntries = 64;

// Four lanes: the first ends (a) of two pairs, then their second ends (b): a0 a1 b0 b1.
using f4 = __m128;
inline f4 all(float x) { return _mm_set1_ps(x); }
inline f4 zero4() { return _mm_setzero_ps(); }
inline f4 sign_bit() { return _mm_castsi128_ps(_mm_set1_epi32(int(0x80000000))); }
inline f4 add(f4 a, f4 b) { return _mm_add_ps(a, b); }
inline f4 sub(f4 a, f4 b) { return _mm_sub_ps(a, b); }
inline f4 mul(f4 a, f4 b) { return _mm_mul_ps(a, b); }
inline f4 div(f4 a, f4 b) { return _mm_div_ps(a, b); }
inline f4 least(f4 a, f4 b) { return _mm_min_ps(a, b); } // the second operand when equal or not ordered, as minss
inline f4 most(f4 a, f4 b) { return _mm_max_ps(a, b); }
inline f4 both(f4 a, f4 b) { return _mm_and_ps(a, b); }
inline f4 flip(f4 a, f4 b) { return _mm_xor_ps(a, b); }
inline f4 without(f4 m, f4 a) { return _mm_andnot_ps(m, a); } // a where m isn't set
inline f4 pick(f4 m, f4 yes, f4 no) { return _mm_or_ps(_mm_and_ps(m, yes), _mm_andnot_ps(m, no)); }
inline f4 mag(f4 x) { return _mm_andnot_ps(sign_bit(), x); }
inline f4 swap(f4 x) { return _mm_shuffle_ps(x, x, _MM_SHUFFLE(1, 0, 3, 2)); } // the other end of the same pair
inline f4 firsts(f4 x) { return _mm_movelh_ps(x, x); }                       // x0 x1 x0 x1
inline f4 seconds(f4 x) { return _mm_movehl_ps(x, x); }                      // x2 x3 x2 x3

// One tank taken on: the blocks of four are what a lane is loaded from.
struct alignas(16) Node {
    float vol_min, least, height, low; // constant: the volume (at least min_vol), the room that counts as full, ...
    float full_p, base_p, liq_k, cap;  // constant; cap: what fits in (the outside: no end)
    float total, t44, t48, vol;
    float net, speed, dp, pad;
    float f[16]; // the amounts of the fluids taken on, in the fluids' order
};
static_assert(sizeof(Node) == 0x80);

struct PairRef {
    uint32_t a, b;  // nodes
    float size;     // of the hole
    uint32_t group; // the group's place
};
struct Batch {
    uint32_t pair[2];
    uint32_t n;
};
struct Spill {
    uint32_t pair, group;
    float amount;
};

inline void turn(f4 r0, f4 r1, f4 r2, f4 r3, f4& w, f4& x, f4& y, f4& z)
{
    const f4 t0 = _mm_unpacklo_ps(r0, r1), t1 = _mm_unpacklo_ps(r2, r3), t2 = _mm_unpackhi_ps(r0, r1), t3 = _mm_unpackhi_ps(r2, r3);
    w = _mm_movelh_ps(t0, t1), x = _mm_movehl_ps(t1, t0), y = _mm_movelh_ps(t2, t3), z = _mm_movehl_ps(t3, t2);
}

// What the game's query found outside of a group's box, and the hole's lower and upper end.
struct Outside {
    End e; // e.t isn't used: every group gets a tank of its own
    Tank t;
    float y0, y1;
    bool wet; // under water: the oil in its tank comes from the pollution grid, which a spill changes
};

class Body {
public:
    const char* why = ""; // why a body isn't for this: the last reason
    std::vector<Spill> spills; // after work(): the pollution adds in the game's order

    // Takes the body's compartments. false: something this isn't made for.
    bool load(const K& k, Comp* const* comps, uint32_t count)
    {
        k_ = &k;
        nodes_.resize(count);
        comps_.assign(comps, comps + count);
        pairs_.clear(), groups_.clear(), outs_.clear(), spills.clear();
        seen_ = 0, planned_ = 0;
        wet_ = false;
        ok_ = count > 0;
        why = "no compartments";
        for (uint32_t i = 0; i < count; i++) see(comps[i]->tank);
        return ok_;
    }
    // One outside (several groups can share it); returns its number for group().
    uint32_t outside(const Outside& o)
    {
        if (!plain(o)) refuse("the outside's record");
        see(o.t);
        wet_ |= o.wet;
        outs_.push_back(o);
        return uint32_t(outs_.size() - 1);
    }
    // The next group: its entries' compartments (an index past the body's compartments is the outside) and block counts.
    bool group(uint32_t id, const uint32_t* comp, const uint32_t* blocks, uint32_t n, uint32_t outside)
    {
        if (n > kMaxEntries || n < 1) return refuse("a group's number of entries");
        uint32_t node[kMaxEntries];
        bool out = false;
        for (uint32_t i = 0; i < n; i++) {
            const bool in = comp[i] < comps_.size();
            if (!in && out) return refuse("the outside twice in a group"); // one tank at both ends
            out |= !in;
            node[i] = in ? comp[i] : uint32_t(comps_.size() + groups_.size());
            for (uint32_t j = 0; in && j < i; j++)
                if (node[j] == node[i]) return refuse("a compartment twice in a group");
        }
        const Outside& o = outs_[outside];
        const uint32_t place = uint32_t(groups_.size());
        groups_.push_back({o.y0, o.y1, 0.0f, 0.0f, uint32_t(pairs_.size()), id, outside, out});
        size_t at = pairs_.size();
        pairs_.resize(at + size_t(n) * (n - 1) / 2);
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t j = i + 1; j < n; j++) pairs_[at++] = {node[i], node[j], float(std::min(blocks[i], blocks[j])) * k_->rate, place};
        return ok_;
    }
    size_t pairs() const { return pairs_.size(); }
    size_t batches() const { return planned_; } // since load()
    // A spill can change what a later group finds outside: work_in_order() then, not work().
    bool needs_order() const { return wet_ && (seen_ & kSpill); }

    // Works out every pair; the compartments aren't written before finish().
    void work()
    {
        spills.clear();
        pack();
        plan(0, uint32_t(pairs_.size()));
        dispatch();
        std::sort(spills.begin(), spills.end(), [](const Spill& a, const Spill& b) { return a.pair < b.pair; });
    }
    // The same one group after the other: spill_to(group id, outside's number, amount) at once, and before the first group after a
    // spill that uses it refresh(number, the outside) for one under water; false from it: stops. Returns the groups done.
    template <class Refresh, class SpillTo> size_t work_in_order(const Refresh& refresh, const SpillTo& spill_to)
    {
        seen_ |= kSpill;
        pack();
        size_t spilt = 0;
        fresh_.assign(outs_.size(), 0);
        for (size_t g = 0; g < groups_.size(); g++) {
            const Group& o = groups_[g];
            if (o.outside && outs_[o.record].wet && fresh_[o.record] != spilt) {
                const uint32_t seen = seen_;
                if (!refresh(o.record, outs_[o.record]) || !plain(outs_[o.record])) return g;
                see(outs_[o.record].t);
                if (!ok_ || seen_ != seen) return g;
                fresh_[o.record] = spilt;
            }
            if (o.outside && spilt) pack_outside(nodes_[comps_.size() + g], outs_[o.record]);
            plan(o.first, g + 1 < groups_.size() ? groups_[g + 1].first : uint32_t(pairs_.size()));
            dispatch();
            for (const Spill& s : spills) spill_to(s.group, o.record, s.amount), spilt++; // a group has one outside: they come in order
            spills.clear();
        }
        return groups_.size();
    }
    // The results into the game's compartments (or into others laid out like them: a check).
    void finish(Comp* const* to) const
    {
        for (size_t c = 0; c < comps_.size(); c++) {
            const Node& n = nodes_[c];
            Comp& o = *to[c];
            for (int i = 0; i < fluids_; i++) o.tank.f[fluid_[i]] = n.f[i];
            o.tank.total = n.total, o.tank.t44 = n.t44, o.tank.t48 = n.t48;
            o.net = n.net, o.speed = n.speed, o.dp = n.dp;
        }
    }
    void finish() const { finish(comps_.data()); }
    // Did the compartments stay as they were read? A door's flow comes from the hull tasks, on another thread; the game waits for them
    // only after the breach flow. Then the pairs have to be worked out again from what is there now.
    bool unchanged() const
    {
        for (size_t c = 0; c < comps_.size(); c++)
            if (std::memcmp(&was_[c], comps_[c], sizeof(Comp))) return false;
        return true;
    }
    // Are all results numbers? (What the game does with others isn't followed here in every detail.)
    bool sane() const
    {
        const __m128i top = _mm_set1_epi32(0x7f800000);
        __m128i bad = _mm_setzero_si128();
        for (size_t c = 0; c < comps_.size(); c++)
            for (const float* p = &nodes_[c].total; p < nodes_[c].f + 16; p += 4)
                bad = _mm_or_si128(bad, _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(_mm_load_ps(p)), top), top));
        return !_mm_movemask_epi8(bad);
    }

private:
    struct alignas(16) Group {
        float y0, y1, pad0, pad1;   // the hole
        uint32_t first, id, record; // its first pair; its outside's number
        bool outside;               // it has an entry for it
    };
    const K* k_ = nullptr;
    std::vector<Comp*> comps_;
    std::vector<Comp> was_;   // as read by pack()
    std::vector<Node> nodes_; // the compartments, then the groups' outsides
    std::vector<Outside> outs_;
    std::vector<Group> groups_;
    std::vector<size_t> fresh_;
    std::vector<PairRef> pairs_;
    std::vector<Batch> batches_;
    std::vector<uint32_t> ready_;
    size_t planned_ = 0;
    uint32_t seen_ = 0; // fluids that aren't +0 everywhere
    bool ok_ = false, wet_ = false;
    int fluids_ = 0;
    int fluid_[kFluids] = {};
    int liquids_ = 0;                 // of fluid_: the liquids come first, then the gases, each in the fluids' order
    uint32_t spill_ = 0;              // the places in Node::f that count as pollution
    int order_[kFluids + 3] = {};     // the places in the fluids' order: what a total is added up in

    bool refuse(const char* reason)
    {
        why = reason;
        return ok_ = false;
    }
    void see(const Tank& t)
    {
        uint32_t bits[kFluids];
        std::memcpy(bits, t.f, sizeof bits);
        for (int i = 0; i < kFluids; i++) {
            if (bits[i] >= 0x7f800000u) refuse(bits[i] == 0x80000000u ? "an amount of -0" : bits[i] > 0x80000000u && bits[i] < 0xff800000u ? "an amount below 0" : "an amount that is no number");
            seen_ |= uint32_t(bits[i] != 0) << i;
        }
    }
    // The outside's record has no compartment to work its level and pressure out from: its node's constants give what the
    // query gave, whatever its tank holds: a volume without end, so nothing in it presses (0 + its pressure, which is below 0 deep
    // under water), and a height of 0.
    static bool plain(const Outside& o)
    {
        const End& e = o.e;
        uint32_t gas, liq;
        std::memcpy(&gas, &e.k_gas, 4), std::memcpy(&liq, &e.k_liq, 4);
        return !e.c && !gas && !liq && e.p > -1e30f && e.p < 1e30f && e.level > -1e30f && e.level < 1e30f;
    }
    void pack()
    {
        fluids_ = liquids_ = 0, spill_ = 0;
        for (uint32_t kind : {kLiquid, ~kLiquid}) {
            for (int i = 0; i < kFluids; i++)
                if (seen_ & kind & 1u << i) spill_ |= (kSpill >> i & 1) << fluids_, fluid_[fluids_++] = i;
            if (kind == kLiquid) liquids_ = fluids_;
        }
        for (int i = 0; i < fluids_; i++) order_[i] = i;
        std::sort(order_, order_ + fluids_, [&](int a, int b) { return fluid_[a] < fluid_[b]; });
        const K& k = *k_;
        auto one = [](float x) { return _mm_set_ss(x); };
        nodes_.resize(comps_.size() + groups_.size());
        was_.resize(comps_.size());
        for (size_t c = 0; c < comps_.size(); c++) {
            was_[c] = *comps_[c];
            const Comp& o = was_[c];
            Node& n = nodes_[c];
            contents(n, o.tank);
            const float v = _mm_cvtss_f32(_mm_max_ss(one(o.tank.vol), one(k.min_vol)));
            n.vol_min = v;
            n.least = _mm_cvtss_f32(_mm_min_ss(_mm_max_ss(one(k.free_min), one(v * k.free_share)), one(v * k.half)));
            n.height = _mm_cvtss_f32(_mm_max_ss(one(k.min_height), one(o.high - o.low)));
            n.low = o.low, n.full_p = o.full_p, n.base_p = o.base_p;
            n.liq_k = n.height * k.head / v, n.cap = o.tank.vol;
            n.net = o.net, n.speed = o.speed, n.dp = o.dp;
        }
        for (size_t g = 0; g < groups_.size(); g++)
            if (groups_[g].outside) pack_outside(nodes_[comps_.size() + g], outs_[groups_[g].record]);
        ready_.assign(nodes_.size(), 0);
    }
    void contents(Node& n, const Tank& t) const
    {
        n.vol = t.vol, n.total = t.total, n.t44 = t.t44, n.t48 = t.t48;
        for (int i = 0; i < 16; i++) n.f[i] = i < fluids_ ? t.f[fluid_[i]] : 0.0f;
    }
    void pack_outside(Node& n, const Outside& o) const
    {
        constexpr float no_end = std::numeric_limits<float>::infinity();
        contents(n, o.t);
        n.vol_min = no_end, n.least = 0.0f, n.height = 0.0f, n.low = o.e.level;
        n.full_p = 0.0f, n.base_p = o.e.p, n.liq_k = 0.0f, n.cap = no_end;
        n.net = n.speed = n.dp = 0.0f;
    }
    // Every pair into the first batch with room after the last ones that used either of its ends.
    void plan(uint32_t from, uint32_t to)
    {
        batches_.clear();
        if (from) for (uint32_t i = from; i < to; i++) ready_[pairs_[i].a] = ready_[pairs_[i].b] = 0; // batches start anew
        for (uint32_t i = from; i < to; i++) {
            const PairRef& p = pairs_[i];
            uint32_t at = std::max(ready_[p.a], ready_[p.b]);
            while (at < batches_.size() && batches_[at].n == 2) at++;
            if (at == batches_.size()) batches_.push_back({{i, i}, 0});
            Batch& b = batches_[at];
            b.pair[b.n++] = i;
            ready_[p.a] = ready_[p.b] = at + 1;
        }
        planned_ += batches_.size();
    }

    struct Ends { // both ends of two pairs
        Node* n[4];
        f4 vol_min, least, height, low, full_p, base_p, liq_k, cap, total, t44, t48, vol, net, speed, dp, pad;
        f4 f[kFluids + 3];
        // worked out from the above
        f4 liquid, gas, any; // the sums, and whether the total is above 0 (else the ends count them as 0)
        f4 p, level, k_gas, k_liq, room;
    };
    __forceinline void load(Ends& e) const
    {
        auto block = [&](size_t at, f4& w, f4& x, f4& y, f4& z) {
            auto from = [&](int l) { return _mm_load_ps(reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(e.n[l]) + at)); };
            turn(from(0), from(1), from(2), from(3), w, x, y, z);
        };
        block(0, e.vol_min, e.least, e.height, e.low);
        block(offsetof(Node, full_p), e.full_p, e.base_p, e.liq_k, e.cap);
        block(offsetof(Node, total), e.total, e.t44, e.t48, e.vol);
        block(offsetof(Node, net), e.net, e.speed, e.dp, e.pad);
        for (int i = 0; i < fluids_; i += 4) block(offsetof(Node, f) + 4 * size_t(i), e.f[i], e.f[i + 1], e.f[i + 2], e.f[i + 3]);
    }
    __forceinline void store(const Ends& e, bool two) const
    {
        auto block = [&](size_t at, f4 w, f4 x, f4 y, f4 z) {
            f4 r0, r1, r2, r3;
            turn(w, x, y, z, r0, r1, r2, r3);
            auto to = [&](int l) { return reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(e.n[l]) + at); };
            _mm_store_ps(to(0), r0), _mm_store_ps(to(2), r2);
            if (two) _mm_store_ps(to(1), r1), _mm_store_ps(to(3), r3);
        };
        block(offsetof(Node, total), e.total, e.t44, e.t48, e.vol);
        block(offsetof(Node, net), e.net, e.speed, e.dp, e.pad);
        for (int i = 0; i < fluids_; i += 4) block(offsetof(Node, f) + 4 * size_t(i), e.f[i], e.f[i + 1], e.f[i + 2], e.f[i + 3]);
    }

    // How many liquids and gases: known to the compiler, or 0, 0 for any.
    template <int L, int G> __forceinline int count_l() const { return L + G ? L : liquids_; }
    template <int L, int G> __forceinline int count_all() const { return L + G ? L + G : fluids_; }
    // Adds up the liquids and the gases, each in the fluids' order.
    template <int L, int G> __forceinline void sum_gases(Ends& e) const
    {
        const int l = count_l<L, G>(), n = count_all<L, G>();
        e.gas = l < n ? e.f[l] : zero4();
        for (int i = l + 1; i < n; i++) e.gas = add(e.gas, e.f[i]);
    }
    template <int L, int G> __forceinline void sum_liquids(Ends& e) const
    {
        const int l = count_l<L, G>();
        e.liquid = l ? e.f[0] : zero4();
        for (int i = 1; i < l; i++) e.liquid = add(e.liquid, e.f[i]);
    }
    // Level and pressure of the ends from their contents.
    template <int L, int G> __forceinline void ends(Ends& e) const
    {
        const K& k = *k_;
        sum_liquids<L, G>(e), sum_gases<L, G>(e);
        e.any = _mm_cmpgt_ps(e.total, zero4());
        const f4 liq = both(e.any, e.liquid), room = sub(e.vol_min, liq);
        const f4 full = _mm_cmpge_ps(e.least, room), space = most(room, e.least);
        const f4 gp = div(mul(both(e.any, e.gas), all(k.sixty)), space);
        e.p = pick(full, most(gp, e.full_p), add(gp, e.base_p));
        e.k_gas = div(all(k.sixty), space);
        e.k_liq = add(without(full, div(gp, space)), e.liq_k);
        e.room = pick(full, all(std::numeric_limits<float>::infinity()), mul(most(zero4(), room), all(k.quarter)));
        levels(e, liq);
    }
    __forceinline void levels(Ends& e, f4 liq) const
    {
        e.level = add(mul(least(all(k_->one), div(liq, e.vol_min)), e.height), e.low);
    }

    void dispatch()
    {
        const int gases = fluids_ - liquids_;
        if (liquids_ == 1 && gases == 3) run<1, 3>(); // the air's gases and fuel
        else if (liquids_ == 2 && gases == 3) run<2, 3>();
        else if (liquids_ == 3 && gases == 3) run<3, 3>();
        else if (liquids_ == 1 && gases == 4) run<1, 4>();
        else if (liquids_ == 2 && gases == 4) run<2, 4>();
        else run<0, 0>(); // any number of them
    }

    struct Hole { // y0, y1: of the two pairs, twice
        f4 y0, y1, rate, act;
    };
    struct Flow { // each for the two pairs, twice
        f4 volume, amount, dp;
    };
    // The pressure at a height of each pair's a and b.
    struct Side {
        f4 la, lb, pa, pb, head;
        __forceinline f4 a(f4 y) const { return add(mul(most(zero4(), sub(la, y)), head), pa); }
        __forceinline f4 b(f4 y) const { return add(mul(most(zero4(), sub(lb, y)), head), pb); }
        __forceinline f4 diff(f4 y) const { return sub(a(y), b(y)); }
    };
    // What flows through the holes. The two levels cut a hole into three stretches. Below both levels and above both the
    // pressure difference is the same all along; between them it may change its sign, and that stretch is cut again where it is
    // 0. Along each piece the flow is liquid when the end it comes from stands higher than the piece's middle, else gas.
    // (Rounding can change the sign of a difference of almost 0 in the other two stretches as well: flows_slow().)
    __forceinline void flows(const Ends& e, const Hole& h, Flow& liq, Flow& gas) const
    {
        const f4 other = swap(e.level);
        const f4 l0 = least(most(least(e.level, other), h.y0), h.y1), l1 = least(most(most(e.level, other), h.y0), h.y1);
        const Side s{firsts(e.level), seconds(e.level), firsts(e.p), seconds(e.p), all(k_->head)};
        const f4 y_a = _mm_movelh_ps(h.y0, l1), y_b = _mm_movelh_ps(l0, h.y1); // where the outer two stretches begin and end
        const f4 d_a = s.diff(y_a), d_b = s.diff(y_b);
        const f4 cuts = both(h.act, _mm_cmpgt_ps(zero4(), mul(d_b, d_a)));
        if (_mm_movemask_ps(cuts)) return flows_slow(e, h, liq, gas);
        const f4 lo = firsts(y_b), hi = seconds(y_a), d0 = firsts(d_b), d1 = seconds(d_a);
        const f4 at = pick(_mm_cmpgt_ps(zero4(), mul(d1, d0)), add(div(mul(sub(hi, lo), d0), sub(d0, d1)), lo), lo), dz = s.diff(at);
        const Pieces outer = pieces(s, h, y_a, y_b, d_a, d_b);
        const Pieces inner = pieces(s, h, _mm_movelh_ps(lo, at), _mm_movelh_ps(at, hi), _mm_movelh_ps(d0, dz), _mm_movelh_ps(dz, d1));
        // in the game's order: the lowest stretch, the two pieces of the middle one, the highest
        const f4 l = add(_mm_movehl_ps(outer.l, outer.l), add(_mm_movehl_ps(inner.l, inner.l), add(inner.l, add(outer.l, zero4()))));
        const f4 g0 = _mm_movelh_ps(outer.v, outer.g), g1 = _mm_movelh_ps(inner.v, inner.g);
        const f4 g2 = _mm_movehl_ps(inner.g, inner.v), g3 = _mm_movehl_ps(outer.g, outer.v);
        const f4 g = add(g3, add(g2, add(g1, add(g0, zero4()))));
        liq.volume = liq.amount = firsts(l); // the same operations on the same numbers
        gas.volume = firsts(g), gas.amount = seconds(g);
        const f4 dl = most(outer.dl, inner.dl), dg = most(outer.dg, inner.dg);
        liq.dp = most(firsts(dl), seconds(dl)), gas.dp = most(firsts(dg), seconds(dg));
    }
    struct Pieces { // of the two pairs' holes, two each: the liquid, the gas (volume and amount), the largest differences
        f4 l, v, g, dl, dg;
    };
    __forceinline Pieces pieces(const Side& s, const Hole& h, f4 from, f4 to, f4 d_from, f4 d_to) const
    {
        const K& k = *k_;
        const f4 z = zero4(), smooth = all(k.smooth);
        const f4 mid = mul(add(from, to), all(k.half)), pa = s.a(mid), pb = s.b(mid), d = sub(pa, pb);
        const f4 act = both(without(_mm_cmpge_ps(from, to), h.act), _mm_cmpneq_ps(d, z));
        const f4 forth = _mm_cmpgt_ps(d, z), wet = _mm_cmpgt_ps(pick(forth, s.la, s.lb), mid);
        const f4 p = pick(forth, pa, pb);
        const f4 x = div(mag(d), pick(wet, all(1.0f), p));
        const f4 speed = pick(_mm_cmpnge_ps(x, smooth), div(x, _mm_sqrt_ps(smooth)), _mm_sqrt_ps(x));
        const f4 amount = mul(mul(mul(mul(sub(to, from), h.rate), pick(wet, all(k.liq_a), all(k.gas_a))), all(k.orifice)), speed);
        const f4 back = without(forth, sign_bit()); // * 1 or * -1
        const f4 is_l = both(act, wet), is_g = without(wet, act), top = most(mag(d_from), mag(d_to));
        return {both(is_l, flip(amount, back)), both(is_g, flip(div(mul(p, amount), all(k.sixty)), back)), both(is_g, flip(amount, back)),
                both(is_l, top), both(is_g, top)};
    }
    __declspec(noinline) void flows_slow(const Ends& e, const Hole& h, Flow& liq, Flow& gas) const
    {
        const f4 other = swap(e.level);
        const f4 l0 = least(most(least(e.level, other), h.y0), h.y1), l1 = least(most(most(e.level, other), h.y0), h.y1);
        const Side s{firsts(e.level), seconds(e.level), firsts(e.p), seconds(e.p), all(k_->head)};
        const f4 y[4] = {h.y0, l0, l1, h.y1};
        f4 l = zero4(), g = zero4(), dl = zero4(), dg = zero4();
        for (int i = 0; i < 3; i++) {
            const f4 lo = y[i], hi = y[i + 1], d0 = s.diff(lo), d1 = s.diff(hi);
            const f4 at = pick(_mm_cmpgt_ps(zero4(), mul(d1, d0)), add(div(mul(sub(hi, lo), d0), sub(d0, d1)), lo), lo), dz = s.diff(at);
            const Pieces p = pieces(s, h, _mm_movelh_ps(lo, at), _mm_movelh_ps(at, hi), _mm_movelh_ps(d0, dz), _mm_movelh_ps(dz, d1));
            l = add(_mm_movehl_ps(p.l, p.l), add(p.l, l));
            g = add(_mm_movehl_ps(p.g, p.v), add(_mm_movelh_ps(p.v, p.g), g));
            dl = most(dl, p.dl), dg = most(dg, p.dg);
        }
        liq.volume = liq.amount = firsts(l);
        gas.volume = firsts(g), gas.amount = seconds(g);
        liq.dp = most(firsts(dl), seconds(dl)), gas.dp = most(firsts(dg), seconds(dg));
    }
    // Moves the liquids (or the gases) of the two pairs: returns where something moved; spilt: the oil and fuel among it, from
    // a to b (in the first two lanes).
    template <int L, int G> __forceinline f4 move(Ends& e, const Flow& w, const Hole& h, bool liquid, f4* spilt) const
    {
        const K& k = *k_;
        const f4 z = zero4(), first = _mm_castsi128_ps(_mm_set_epi32(0, 0, -1, -1));
        const f4 some = both(h.act, _mm_cmpneq_ps(w.volume, z));
        e.net = pick(some, add(flip(w.amount, both(first, sign_bit())), e.net), e.net); // out of a, into b
        e.speed = pick(some, add(div(mag(w.amount), most(w.dp, all(k.min_dp))), e.speed), e.speed);
        e.dp = pick(some, most(e.dp, w.dp), e.dp);
        const f4 source = flip(_mm_cmpgt_ps(w.volume, z), without(first, _mm_castsi128_ps(_mm_set1_epi32(-1)))); // the lanes it comes from
        const f4 want = mag(w.volume), mine = liquid ? e.k_liq : e.k_gas, give = add(mine, swap(mine));
        f4 x = pick(_mm_cmpgt_ps(give, z), least(want, div(mul(w.dp, all(k.half)), give)), want);
        const f4 fits = most(z, sub(e.cap, e.total));
        x = least(x, pick(source, swap(fits), fits));
        if (liquid) x = least(x, pick(source, swap(e.room), e.room));
        const f4 sum = both(e.any, liquid ? e.liquid : e.gas), has = pick(source, sum, swap(sum));
        x = least(x, has);
        const f4 moved = without(_mm_cmpge_ps(z, x), some), out = both(source, sign_bit());
        f4 oil = z;
        const int l = count_l<L, G>(), n = count_all<L, G>();
        for (int i = liquid ? 0 : l; i < (liquid ? l : n); i++) {
            const f4 s = pick(source, e.f[i], swap(e.f[i]));
            const f4 m = both(moved, least(most(div(mul(s, x), has), z), s));
            e.f[i] = add(e.f[i], flip(m, out)); // x - m is x + -m; + 0 and + -0 leave an amount as it is
            if (liquid && spill_ >> i & 1) oil = add(oil, m);
        }
        f4 total = e.f[order_[0]];
        for (int i = 1; i < n; i++) total = add(total, e.f[order_[i]]);
        if (spilt) *spilt = flip(oil, without(source, sign_bit()));
        e.total = pick(moved, total, e.total);
        const f4 share = least(all(k.one), div(x, e.vol)), into = without(source, moved);
        e.t44 = pick(into, add(mul(sub(swap(e.t44), e.t44), share), e.t44), e.t44);
        e.t48 = pick(into, add(mul(sub(swap(e.t48), e.t48), share), e.t48), e.t48);
        return moved;
    }
    // Both ends mix a little: the gases above the water, the liquids below it.
    template <int L, int G> __forceinline void mix(Ends& e, const Hole& h) const
    {
        const K& k = *k_;
        const f4 z = zero4(), one = all(k.one), enough = all(k.mix_min), half = all(k.half);
        const f4 part = div(sub(e.level, h.y0), sub(h.y1, h.y0));
        const f4 wet = both(_mm_cmpgt_ps(part, z), pick(_mm_cmpgt_ps(one, part), part, one)), dry = sub(one, wet);
        auto two = [](f4 m) { return both(m, swap(m)); };
        const f4 use_g = two(_mm_cmpgt_ps(e.gas, enough)), use_l = two(_mm_cmpgt_ps(e.liquid, enough));
        const f4 xg = least(mul(least(dry, swap(dry)), all(k.mix)), least(e.gas, swap(e.gas)));
        const f4 xl = least(mul(least(wet, swap(wet)), all(k.mix)), least(e.liquid, swap(e.liquid)));
        const int l = count_l<L, G>(), n = count_all<L, G>();
        auto mixed = [&](f4 v, f4 x, f4 all_of, f4 use) {
            const f4 m = div(mul(v, x), all_of), each = mul(add(m, swap(m)), half);
            return pick(use, add(each, sub(v, m)), v);
        };
        for (int i = l; i < n; i++) e.f[i] = mixed(e.f[i], xg, e.gas, use_g);
        const bool wets = _mm_movemask_ps(use_l) != 0;
        for (int i = 0; wets && i < l; i++) e.f[i] = mixed(e.f[i], xl, e.liquid, use_l);
        const f4 ta = _mm_movelh_ps(e.t44, e.t48), tb = _mm_movehl_ps(e.t48, e.t44);
        auto blend = [&](f4 x, f4 use, f4& a, f4& b) {
            const f4 r = div(x, e.vol);
            a = pick(firsts(use), add(mul(sub(b, a), firsts(r)), a), a);
            b = pick(firsts(use), add(mul(sub(a, b), seconds(r)), b), b);
        };
        f4 a = ta, b = tb;
        blend(xg, use_g, a, b);
        if (wets) blend(xl, use_l, a, b);
        e.t44 = _mm_movelh_ps(a, b), e.t48 = _mm_movehl_ps(b, a);
    }

    template <int L, int G> void run()
    {
        const f4 z = zero4();
        for (const Batch& batch : batches_) {
            const PairRef &p = pairs_[batch.pair[0]], &q = pairs_[batch.pair[1]]; // one alone is there twice and stored once
            Ends e;
            e.n[0] = &nodes_[p.a], e.n[1] = &nodes_[q.a], e.n[2] = &nodes_[p.b], e.n[3] = &nodes_[q.b];
            load(e);
            const f4 ends_of_holes = _mm_unpacklo_ps(_mm_load_ps(&groups_[p.group].y0), _mm_load_ps(&groups_[q.group].y0));
            const f4 size = firsts(_mm_unpacklo_ps(_mm_load_ss(&p.size), _mm_load_ss(&q.size)));
            Hole h{firsts(ends_of_holes), seconds(ends_of_holes), z, z};
            h.rate = div(size, sub(h.y1, h.y0));
            h.act = without(_mm_or_ps(_mm_cmpge_ps(z, size), _mm_cmpge_ps(h.y0, h.y1)), _mm_castsi128_ps(_mm_set1_epi32(-1)));
            ends<L, G>(e);
            Flow liq, gas;
            flows(e, h, liq, gas);
            f4 spilt;
            if (_mm_movemask_ps(move<L, G>(e, liq, h, true, &spilt))) {
                // What is left of a film of oil often is too little to change a level or a pressure: then the gas flows as
                // worked out already.
                const f4 p0 = e.p, l0 = e.level;
                ends<L, G>(e); // the same again where nothing moved
                const __m128i same = _mm_and_si128(_mm_cmpeq_epi32(_mm_castps_si128(p0), _mm_castps_si128(e.p)),
                                                   _mm_cmpeq_epi32(_mm_castps_si128(l0), _mm_castps_si128(e.level)));
                if (_mm_movemask_epi8(same) != 0xffff) {
                    Flow unused;
                    flows(e, h, unused, gas);
                }
                if (spill_) spill(batch, spilt);
            }
            move<L, G>(e, gas, h, false, nullptr);
            // The levels only follow the liquids: they stay, but where a total of 0 hid those.
            const f4 any = _mm_cmpgt_ps(e.total, z);
            if (_mm_movemask_ps(flip(any, e.any))) levels(e, both(any, e.liquid));
            sum_gases<L, G>(e);
            mix<L, G>(e, h);
            store(e, batch.n > 1);
        }
    }
    void spill(const Batch& batch, f4 spilt)
    {
        alignas(16) float s[4];
        _mm_store_ps(s, spilt);
        for (uint32_t l = 0; l < batch.n; l++) {
            const PairRef& p = pairs_[batch.pair[l]];
            const bool from_inside = p.a < comps_.size(), into_inside = p.b < comps_.size();
            if (s[l] != 0.0f && from_inside != into_inside) spills.push_back({batch.pair[l], groups_[p.group].id, from_inside ? s[l] : -s[l]});
        }
    }
};

} // namespace breach_pairs
