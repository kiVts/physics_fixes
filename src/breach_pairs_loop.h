#pragma once
// The breach flow's loop over a body's groups with breach_pairs.h in place of the game's pair loop (breach_flow.cpp).
//
// The game's loop asks for each group what is outside of its box and hands both to the pair loop. Here that call only notes the
// group (Loop::pair); when the flow has returned, all of them are worked out at once (Loop::end). Until then nothing the noted
// groups would have changed is read by anybody: the flow itself reads the compartments only in the pair loop, and the outside
// only depends on them through the pollution grid, under water: there the groups are worked out one after the other, and a group's
// outside is asked again once oil has been spilt before it.
//
// Groups with the same box get the same outside (the body stands still meanwhile), so only the first of them has to go through
// the game's loop: the ones after it are noted at once and the ring's first index and count moved past them (the loop reads both
// anew for every group), put back at the end.
//
// check(): the game's pair loop runs as ever, the same groups are worked out from a copy of the compartments as they were, and
// every byte is compared. What breach_pairs.h isn't made for is worked out by the game's own pair loop, group by group, in the
// same place; should the flow's loop ever do something unexpected, it does the noted groups at once and the rest as they come.

#include "breach_pairs.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace breach_pairs {

using PairLoop = void(__fastcall*)(uint8_t* body, uint8_t* group, End* outside, float y0, float y1, const double* point, uint64_t grid, uint32_t id);
using PollutionAdd = void(__fastcall*)(uint64_t grid, const double* point, float amount, uint32_t id);
struct Asked;
using Ask = void (*)(void* with, const Asked&, uint8_t* out, uint8_t* tank); // the outside query (or what remembers its answers)

constexpr size_t kGroupBoxAt = 0x24, kBoxBytes = 0x18;
constexpr size_t kTankAsked = 0x50;             // what the outside query fills
constexpr uint32_t kUnderWater = 0x44fa0000u;   // 2000.0f of sea water: the query's answer under water

struct Asked { // the outside query's arguments
    double point[3];
    float height, y, top, value;
    uint64_t weather, grid;
    uint8_t tank[kTankAsked]; // as it was before the query
};

struct Counts {
    uint64_t calls = 0, groups = 0, pairs = 0, batches = 0, boxes = 0, ordered = 0, spills = 0, refreshed = 0;
    uint64_t again = 0;   // worked out again: a compartment changed meanwhile
    uint64_t by_game = 0; // bodies the game's pair loop had to do
    const char* why = ""; // the last one's reason
    uint64_t checked = 0, checked_pairs = 0, different = 0;
    int64_t ticks = 0;
    void add(const Counts& o)
    {
        calls += o.calls, groups += o.groups, pairs += o.pairs, batches += o.batches, boxes += o.boxes, ordered += o.ordered, spills += o.spills;
        refreshed += o.refreshed, again += o.again, by_game += o.by_game, checked += o.checked, checked_pairs += o.checked_pairs, different += o.different, ticks += o.ticks;
        if (o.by_game) why = o.why;
    }
};

class Loop {
public:
    struct Game {
        PairLoop pair = nullptr;
        PollutionAdd add = nullptr;
        uint32_t groups = 0, comps = 0; // the body's rings
        K k{};
    };
    Counts c;

    // The flow begins on this body; check: compare this call with the game's own.
    void begin(const Game& game, uint8_t* body, bool check, Ask ask, void* with)
    {
        game_ = &game, body_ = body, check_ = check, ask_ = ask, with_ = with;
        state_ = State::first;
        have_asked_ = false;
    }
    bool on() const { return state_ != State::off; }

    // The outside query is about to be asked by the flow's loop.
    void asked(const uint8_t* tank, const double* point, float height, float y, float top, float value, uint64_t weather, uint64_t grid)
    {
        std::memcpy(asked_.point, point, sizeof asked_.point);
        asked_.height = height, asked_.y = y, asked_.top = top, asked_.value = value, asked_.weather = weather, asked_.grid = grid;
        std::memcpy(asked_.tank, tank, kTankAsked);
        have_asked_ = true;
    }

    // The flow's call to the pair loop.
    void pair(uint8_t* body, uint8_t* group, End* outside, float y0, float y1, const double* point, uint64_t grid, uint32_t id)
    {
        if (state_ == State::first) start(body);
        if (state_ == State::noting) {
            const bool noted = body == body_ && have_asked_ && next_ < ring_.count && group == group_at(next_) &&
                               note(group, outside, y0, y1, point, grid, id);
            have_asked_ = false;
            if (noted && !check_) return;
            if (!noted) {
                state_ = State::game;
                c.by_game++, c.why = "the flow's loop went another way";
                if (!check_) run_game(0);
            }
        }
        game_->pair(body, group, outside, y0, y1, point, grid, id);
    }
    // The game's pair loop adds to the pollution grid (its call comes here).
    void spilt(const double* point, float amount, uint32_t id)
    {
        if (state_ == State::noting && check_) game_spills_.push_back({{point[0], point[1], point[2]}, amount, id});
    }

    // The flow has returned. false: a check found a difference (the game's results are in place).
    bool end()
    {
        const State was = state_;
        state_ = State::off;
        if (was == State::off || was == State::first) return true;
        put_back();
        if (was != State::noting) return true;
        c.calls++, c.groups += notes_.size(), c.boxes += records_.size(), c.pairs += work_.pairs();
        size_t done = 0;
        if (!able_) c.why = work_.why;
        if (check_) return able_ ? compare() : (c.by_game++, true);
        if (able_ && work_.needs_order()) {
            c.ordered++;
            c.why = "a spill changed the outside's record";
            done = work_.work_in_order([this](uint32_t r, Outside& o) { return again(r, o); }, [this](uint32_t, uint32_t r, float amount) { add(records_[r], amount); });
            work_.finish();
        } else if (able_) {
            work_.work();
            for (int i = 0; i < 3 && !work_.unchanged(); i++) work_.work(), c.again++;
            if (!work_.sane()) {
                c.why = "a result that is no number";
            } else {
                work_.finish();
                for (const Spill& s : work_.spills) add(records_[notes_[s.group].record], s.amount);
                done = notes_.size();
            }
        }
        c.batches += work_.batches();
        if (done < notes_.size()) c.by_game++, run_game(done);
        return true;
    }

private:
    enum class State { off, first, noting, game };
    struct Note {
        uint8_t* group;
        uint32_t record;
    };
    struct Record { // one box
        Asked asked;
        double point[3];
        uint64_t grid;
        uint32_t id;
        End e;
        uint8_t tank[kTankAsked];
        float y0, y1;
        bool wet;
    };
    struct GameSpill {
        double point[3];
        float amount;
        uint32_t id;
    };

    const Game* game_ = nullptr;
    uint8_t* body_ = nullptr;
    Ask ask_ = nullptr;
    void* with_ = nullptr;
    bool check_ = false, have_asked_ = false, moved_ = false;
    bool able_ = false; // breach_pairs.h can do all of the noted groups
    bool same_box_differs_ = false;
    State state_ = State::off;
    Ring ring_{};         // the groups as the flow found them after its cleanup
    uint32_t next_ = 0;   // the group the flow's loop comes to next
    Asked asked_{};
    Body work_;
    std::vector<uint8_t*> groups_; // the ring's, in order
    std::vector<Note> notes_;
    std::vector<Record> records_;
    std::vector<uint32_t> table_;    // record + 1 by box, 0 free
    std::vector<uint32_t> first_of_; // the first note with a record
    std::vector<Comp*> comps_;
    std::vector<Comp> copy_; // check: the compartments as they were
    std::vector<Comp*> copies_;
    std::vector<GameSpill> game_spills_;

    uint8_t* group_at(uint32_t i) const { return groups_[i]; }
    void write(uint32_t at, uint32_t v) { std::memcpy(body_ + game_->groups + at, &v, 4); }
    void put_back()
    {
        if (moved_) write(offsetof(Ring, first), ring_.first), write(offsetof(Ring, count), ring_.count);
        moved_ = false;
    }

    void start(uint8_t* body)
    {
        state_ = State::game;
        next_ = 0, moved_ = false;
        notes_.clear(), records_.clear(), game_spills_.clear();
        if (body != body_) return;
        Ring comps;
        std::memcpy(&ring_, body + game_->groups, 0x14);
        std::memcpy(&comps, body + game_->comps, 0x14);
        if (!ring_.data || !ring_.count || ring_.count > ring_.cap || ring_.first >= ring_.cap || ring_.cap > 1u << 26) return;
        if (!comps.data || !comps.count || comps.count > comps.cap || comps.first >= comps.cap || comps.count > 1u << 16) return;
        groups_.resize(ring_.count);
        const uint32_t whole = ring_.count < ring_.cap - ring_.first ? ring_.count : ring_.cap - ring_.first; // up to the array's end
        std::memcpy(groups_.data(), ring_.data + size_t(ring_.first) * 8, size_t(whole) * 8);
        std::memcpy(groups_.data() + whole, ring_.data, size_t(ring_.count - whole) * 8);
        for (uint8_t* g : groups_)
            if (!g) return;
        comps_.resize(comps.count);
        for (uint32_t i = 0; i < comps.count; i++)
            if (!(comps_[i] = *reinterpret_cast<Comp**>(comps.data + size_t((comps.first + i) % comps.cap) * 8))) return;
        if (check_) {
            copy_.resize(comps.count);
            for (uint32_t i = 0; i < comps.count; i++) std::memcpy(&copy_[i], comps_[i], sizeof(Comp));
            copies_.resize(comps.count);
            for (uint32_t i = 0; i < comps.count; i++) copies_[i] = &copy_[i];
        }
        able_ = work_.load(game_->k, check_ ? copies_.data() : comps_.data(), comps.count);
        same_box_differs_ = false;
        table_.assign(256, 0);
        state_ = State::noting;
    }

    static size_t hash(const uint8_t* box)
    {
        uint64_t k[3];
        std::memcpy(k, box, sizeof k);
        uint64_t h = k[0] * 0x9e3779b97f4a7c15ull;
        h = (h ^ (h >> 29) ^ k[1]) * 0xc2b2ae3d27d4eb4full;
        h = (h ^ (h >> 31) ^ k[2]) * 0x165667b19e3779f9ull;
        return size_t(h ^ (h >> 32));
    }
    // The table's place for a box: a record's number + 1, or 0.
    uint32_t& place(const uint8_t* box)
    {
        const size_t mask = table_.size() - 1;
        size_t j = hash(box) & mask;
        while (table_[j] && std::memcmp(notes_[first_of_[table_[j] - 1]].group + kGroupBoxAt, box, kBoxBytes)) j = (j + 1) & mask;
        return table_[j];
    }

    // Notes a group; false: it isn't one.
    bool put(uint8_t* group, uint32_t record)
    {
        Ring e;
        std::memcpy(&e, group, 0x14);
        if (!e.data || e.first >= e.cap || e.count > e.cap || e.count > kMaxEntries) return false;
        uint32_t comp[kMaxEntries], blocks[kMaxEntries];
        for (uint32_t i = 0, at = e.first; i < e.count; i++, at = at + 1 == e.cap ? 0 : at + 1) {
            const uint8_t* entry = reinterpret_cast<uint8_t**>(e.data)[at];
            std::memcpy(&blocks[i], entry + 0x10, 4);
            std::memcpy(&comp[i], entry + 0x18, 4);
        }
        notes_.push_back({group, record});
        able_ = able_ && work_.group(uint32_t(notes_.size() - 1), comp, blocks, e.count, record);
        return true;
    }
    bool note(uint8_t* group, const End* outside, float y0, float y1, const double* point, uint64_t grid, uint32_t id)
    {
        if (!outside->t) return false;
        const uint8_t* box = group + kGroupBoxAt;
        if (records_.empty()) first_of_.clear();
        uint32_t known = place(box);
        if (known && check_) same_box_differs_ |= !as_before(records_[known - 1], *outside, y0, y1, point);
        if (!known || check_) { // a check takes every group's outside as the game had it
            Record& r = records_.emplace_back();
            r.asked = asked_, r.e = *outside, r.y0 = y0, r.y1 = y1, r.grid = grid, r.id = id;
            std::memcpy(r.point, point, sizeof r.point);
            std::memcpy(r.tank, outside->t, kTankAsked);
            Outside o{*outside, {}, y0, y1, false};
            std::memcpy(&o.t, r.tank, sizeof o.t);
            uint32_t sea;
            std::memcpy(&sea, &o.t.f[6], 4);
            o.wet = r.wet = sea == kUnderWater;
            work_.outside(o);
            first_of_.push_back(uint32_t(notes_.size()));
            const uint32_t number = uint32_t(records_.size());
            if (!put(group, number - 1)) return false;
            if (!known) place(box) = number;
            if (records_.size() * 2 > table_.size()) grow();
        } else if (!put(group, known - 1)) {
            return false;
        }
        next_++;
        if (check_) return true;
        const uint32_t from = next_; // the groups after it whose box is known
        for (; next_ < ring_.count; next_++) {
            ahead(next_);
            uint8_t* g = group_at(next_);
            known = place(g + kGroupBoxAt);
            if (!known || !put(g, known - 1)) break;
        }
        skip(next_ - from);
        return true;
    }
    // A group is a heap block that points to an array that points to a block per entry, thousands of them: fetched ahead, step by step.
    void ahead(uint32_t i) const
    {
        const auto fetch = [](const void* p) { _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0); };
        const uint32_t n = uint32_t(groups_.size());
        if (i + 24 < n) fetch(groups_[i + 24]);
        Ring e;
        if (i + 16 < n) {
            std::memcpy(&e, groups_[i + 16], 0x14);
            fetch(e.data + size_t(e.first) * 8);
        }
        if (i + 8 < n) {
            std::memcpy(&e, groups_[i + 8], 0x14);
            if (e.data && e.first < e.cap)
                for (uint32_t k = e.first; k < e.cap && k < e.first + e.count && k < e.first + 8; k++) fetch(reinterpret_cast<uint8_t**>(e.data)[k]);
        }
    }
    void skip(uint32_t n)
    {
        if (!n) return;
        Ring now;
        std::memcpy(&now, body_ + game_->groups, 0x14);
        write(offsetof(Ring, first), uint32_t((uint64_t(now.first) + n) % ring_.cap));
        write(offsetof(Ring, count), now.count - n);
        moved_ = true;
    }
    void grow()
    {
        table_.assign(table_.size() * 2, 0);
        for (uint32_t r = 0; r < records_.size(); r++) {
            uint32_t& at = place(notes_[first_of_[r]].group + kGroupBoxAt);
            if (!at) at = r + 1;
        }
    }
    // The same box again: the same outside, unless oil was spilt meanwhile (then it may differ under water).
    bool as_before(const Record& r, const End& e, float y0, float y1, const double* point) const
    {
        End a = r.e, b = e;
        a.t = b.t = nullptr;
        if (r.wet && !game_spills_.empty()) return true;
        return !std::memcmp(&a, &b, offsetof(End, pad)) && !std::memcmp(r.tank, e.t, sizeof(Tank)) && !std::memcmp(&r.y0, &y0, 4) &&
               !std::memcmp(&r.y1, &y1, 4) && !std::memcmp(r.point, point, sizeof r.point);
    }

    void add(const Record& r, float amount)
    {
        alignas(16) double at[3];
        std::memcpy(at, r.point, sizeof at);
        game_->add(r.grid, at, amount, r.id);
        c.spills++;
    }
    // The outside of a box as it is now.
    bool again(uint32_t number, Outside& o)
    {
        const Record& r = records_[number];
        alignas(16) uint8_t tank[kTankAsked], out[sizeof(End) + 16] = {};
        std::memcpy(tank, r.asked.tank, kTankAsked);
        ask_(with_, r.asked, out, tank);
        c.refreshed++;
        std::memcpy(&o.e, out, sizeof o.e);
        std::memcpy(&o.t, tank, sizeof o.t);
        return reinterpret_cast<uint8_t*>(o.e.t) == tank;
    }
    // The noted groups from this one on by the game's own pair loop, each with its outside as it is now.
    void run_game(size_t from)
    {
        for (size_t i = from; i < notes_.size(); i++) {
            const Record& r = records_[notes_[i].record];
            alignas(16) uint8_t tank[kTankAsked];
            std::memcpy(tank, r.tank, kTankAsked);
            Outside o{r.e, {}, r.y0, r.y1, r.wet};
            if (r.wet && again(notes_[i].record, o)) std::memcpy(tank, &o.t, sizeof o.t);
            o.e.t = reinterpret_cast<Tank*>(tank);
            alignas(16) double at[3];
            std::memcpy(at, r.point, sizeof at);
            game_->pair(body_, notes_[i].group, &o.e, r.y0, r.y1, at, r.grid, r.id);
        }
    }

    bool compare()
    {
        c.checked++, c.checked_pairs += work_.pairs(), c.spills += game_spills_.size();
        work_.work();
        if (!work_.sane()) return c.by_game++, c.why = "a result that is no number", true;
        std::vector<Comp*> to(copies_);
        work_.finish(to.data());
        bool same = !same_box_differs_ && notes_.size() == ring_.count && work_.spills.size() == game_spills_.size();
        for (size_t i = 0; same && i < copy_.size(); i++) same = !std::memcmp(&copy_[i], comps_[i], sizeof(Comp));
        for (size_t i = 0; same && i < game_spills_.size(); i++) {
            const Spill& s = work_.spills[i];
            const Record& r = records_[notes_[s.group].record];
            same = !std::memcmp(&s.amount, &game_spills_[i].amount, 4) && !std::memcmp(r.point, game_spills_[i].point, sizeof r.point) && r.id == game_spills_[i].id;
        }
        if (!same) c.different++;
        return same;
    }
};

} // namespace breach_pairs
