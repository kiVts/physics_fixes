#pragma once

#include "breach_pairs_loop.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace breach_pairs {

struct Added {
    double point[3];
    float amount;
    uint32_t id;
};

class SelfCheck {
public:
    uint64_t pairs = 0, spills = 0, unlike = 0, refused = 0;
    explicit SelfCheck(uint64_t seed) : s_(seed * 0x9e3779b97f4a7c15ull | 1) {}

    // One body. added: what the game's pair loop hands to the pollution add meanwhile (its call has to end there and nowhere else).
    bool body(const K& k, uint32_t comps_off, PairLoop game, std::vector<Added>& added)
    {
        make();
        std::vector<Comp> theirs(comps_), ours(comps_);
        std::vector<uint8_t> body(comps_off + 0x40, 0);
        std::vector<Comp*> at(theirs.size());
        for (size_t i = 0; i < at.size(); i++) at[i] = &theirs[i];
        const Ring r{reinterpret_cast<uint8_t*>(at.data()), uint32_t(at.size()), 0, uint32_t(at.size())};
        std::memcpy(body.data() + comps_off, &r, 0x14);
        added.clear();
        std::vector<Added> want;
        for (size_t g = 0; g < groups_.size(); g++) {
            Group& o = groups_[g];
            uint8_t entries[kEntries][0x20] = {}, *ring[kEntries], group[0x40] = {};
            for (uint32_t i = 0; i < o.n; i++) {
                std::memcpy(entries[i] + 0x10, &o.blocks[i], 4), std::memcpy(entries[i] + 0x18, &o.comp[i], 4);
                ring[(i + 3) % kEntries] = entries[i];
            }
            const Ring e{reinterpret_cast<uint8_t*>(ring), kEntries, 3, o.n};
            std::memcpy(group, &e, 0x14);
            alignas(16) uint8_t tank[0x50] = {};
            std::memcpy(tank, &o.outside.t, sizeof(Tank));
            End end = o.outside.e;
            end.t = reinterpret_cast<Tank*>(tank);
            alignas(16) const double point[3] = {double(g), 1, 2};
            game(body.data(), group, &end, o.outside.y0, o.outside.y1, point, 7, uint32_t(g));
        }
        want.swap(added);
        for (size_t i = 0; i < at.size(); i++) at[i] = &ours[i];
        bool ok = work_.load(k, at.data(), uint32_t(at.size()));
        for (size_t g = 0; ok && g < groups_.size(); g++)
            ok = work_.group(uint32_t(g), groups_[g].comp, groups_[g].blocks, groups_[g].n, work_.outside(groups_[g].outside));
        if (!ok) return refused++, true; // the game's own loop would do these
        bool same;
        if (chance(3)) { // one group after the other
            std::vector<Spill> all;
            same = work_.work_in_order([](uint32_t, Outside&) { return true; }, [&](uint32_t g, uint32_t, float x) { all.push_back({0, g, x}); }) == groups_.size();
            work_.spills.swap(all);
        } else {
            work_.work();
            same = true;
        }
        work_.finish();
        pairs += work_.pairs(), spills += want.size();
        same = same && !std::memcmp(ours.data(), theirs.data(), ours.size() * sizeof(Comp)) && want.size() == work_.spills.size();
        for (size_t i = 0; same && i < want.size(); i++)
            same = want[i].id == work_.spills[i].group && !std::memcmp(&want[i].amount, &work_.spills[i].amount, 4);
        unlike += !same;
        return same;
    }

private:
    static constexpr uint32_t kEntries = 8;
    struct Group {
        uint32_t n, comp[kEntries], blocks[kEntries];
        Outside outside;
    };
    uint64_t s_;
    std::vector<Comp> comps_;
    std::vector<Group> groups_;
    Body work_;

    uint64_t next()
    {
        s_ ^= s_ << 13, s_ ^= s_ >> 7, s_ ^= s_ << 17;
        return s_ * 0x2545f4914f6cdd1dull;
    }
    uint32_t any(uint32_t n) { return uint32_t(next() >> 33) % n; }
    bool chance(uint32_t n) { return any(n) == 0; }
    float real(float a, float b) { return a + (b - a) * (float(next() >> 40) * (1.0f / 16777216.0f)); }
    float wide(float a, int doublings) // from a up, each doubling as likely
    {
        for (int i = int(any(uint32_t(doublings))); i > 0; i--) a *= 2.0f;
        return a * real(1, 2);
    }
    // Air and what may be in it, some water, some fuel; now and then next to nothing, nothing at all or a wrong total.
    void fill(Tank& t, float room, uint32_t liquids)
    {
        std::memset(&t, 0, sizeof t);
        t.vol = !chance(20) ? room : chance(2) ? 0.0f : real(0, 0.003f); // smaller than what is in it, at times
        const float size = t.vol < 0.003f && chance(2) ? room : t.vol, air = size / 60.0f * real(0.3f, 1.7f) * float(!chance(12));
        t.f[4] = 0.0004f * air, t.f[10] = 0.21f * air, t.f[11] = 0.7896f * air;
        if (chance(3)) t.f[3 + 4 * any(2)] = air * real(0, 1);
        const float level = chance(3) ? 0.0f : chance(3) ? real(0.9f, 1.1f) : real(0, 1);
        for (int i : {0, 1, 2, 5, 6, 8, 9})
            if (liquids >> i & 1 && !chance(3)) t.f[i] = size * level * real(0, 0.6f);
        if (chance(4))
            for (int i : {1, 6})
                if (t.f[i] > 0) t.f[i] = 1e-22f * real(0, 9);
        t.total = 0;
        for (float x : t.f) t.total += x;
        if (chance(10)) t.total = chance(2) ? 0.0f : t.total * real(0.5f, 1.5f);
        t.t44 = real(-20, 90), t.t48 = chance(2) ? 0.0f : real(0, 50);
    }
    void make()
    {
        static constexpr uint32_t kinds[] = {1u << 1, 1u << 1 | 1u << 6, 1u << 5 | 1u << 6, 1u << 1 | 1u << 5 | 1u << 6, kLiquid, 0};
        const uint32_t liquids = kinds[any(6)], count = 1 + any(7);
        comps_.resize(count);
        for (Comp& c : comps_) {
            std::memset(&c, 0, sizeof c);
            c.low = real(-3, 3), c.high = c.low + (chance(8) ? 0.0f : real(0, 4));
            c.full_p = real(0, 3), c.base_p = chance(3) ? real(0, 1) : 0.0f;
            if (chance(3)) c.net = real(-1, 1), c.speed = real(0, 3), c.dp = real(0, 1);
            fill(c.tank, wide(0.1f, 14), liquids);
        }
        if (count > 1 && chance(4)) comps_[1] = comps_[0]; // nothing should flow
        groups_.resize(1 + any(24));
        for (Group& g : groups_) {
            uint32_t deck[8];
            for (uint32_t i = 0; i < 8; i++) deck[i] = i;
            for (uint32_t i = count; i > 0; i--) std::swap(deck[i], deck[any(i + 1)]);
            g.n = std::min(count + 1, 2 + any(chance(2) ? 7 : 2));
            const uint32_t outside = chance(2) ? 0xffffffffu : count;
            for (uint32_t i = 0; i < g.n; i++) g.comp[i] = deck[i] == count ? outside : deck[i], g.blocks[i] = chance(20) ? 0 : 1 + any(60);
            Outside& o = g.outside;
            std::memset(&o, 0, sizeof o);
            const float air = real(0.3f, 1.2f);
            o.t.vol = 120000.0f * air;
            o.t.f[4] = 0.8f * air, o.t.f[10] = 420.0f * air, o.t.f[11] = 1579.2f * air;
            o.wet = liquids >> 6 & 1 && chance(2);
            if (o.wet) o.t.f[6] = 2000.0f, o.t.f[5] = liquids >> 5 & 1 && chance(2) ? real(0, 90) : 0.0f, o.t.f[10] = o.t.f[11] = o.t.f[4] = 0;
            for (float x : o.t.f) o.t.total += x;
            o.t.t44 = real(-20, 30), o.t.t48 = real(0, 1);
            o.e.p = chance(6) ? real(-4, 0) : air + (o.wet ? real(0, 2) : 0.0f), // (below 0: far down)
            o.e.gas_p = air, o.e.level = real(-5, 5);
            o.y0 = real(-3, 3), o.y1 = o.y0 + (chance(12) ? 0.0f : chance(2) ? 0.25f : real(0.1f, 5));
        }
    }
};

} // namespace breach_pairs
