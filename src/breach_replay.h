#pragma once

#include "breach_flow.h"
#include "breach_skip.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace breach_replay {

using breach_flow::load;
using breach_flow::RingView;
using breach_flow::ring_at;
using breach_flow::ring_ptr;
constexpr size_t kTankAt = breach_flow::kTankAt, kTankBytes = breach_flow::kTankBytes, kTankBlend = breach_flow::kTankBlend;
constexpr uint32_t kMaxEntries = breach_flow::kMaxEntries;

struct Fns {
    float(__fastcall* pressure_big)(const uint8_t* tank) = nullptr;
    float(__fastcall* pressure_out)(const uint8_t* tank) = nullptr;
    breach_skip::GroupFns group;                                    // to free merged copies the game's way
    breach_flow::Poll_t poll = nullptr;
    void (*groups_changed)(const uint8_t* body) = nullptr;          // merged copies freed: the cleanup check forgets
    uint32_t masks[2] = {0xffffffffu, 0};                           // the mixing calls per entry and their fluid masks
    uint32_t n_masks = 1;
};

struct Counters {
    uint64_t calls = 0, copies = 0, runs = 0, replayed = 0, skipped = 0, merged = 0, kinds = 0, order_runs = 0;
    uint64_t verified = 0, different = 0, entered = 0, refused = 0, rereads = 0;
    uint64_t moved = 0, moves_kept = 0, moves_refused = 0; // copies replayed from a kept move; moves learned / refused
    uint64_t bypassed = 0, shrunk = 0; // bodies given back to the game (fail closed); rings shrunk after the call
    uint64_t aliased = 0;              // copies of kinds with two entries on one tank (always run)
    void add(const Counters& o)
    {
        bypassed += o.bypassed, shrunk += o.shrunk, aliased += o.aliased;
        rereads += o.rereads, moved += o.moved, moves_kept += o.moves_kept, moves_refused += o.moves_refused;
        calls += o.calls, copies += o.copies, runs += o.runs, replayed += o.replayed, skipped += o.skipped;
        merged += o.merged, kinds += o.kinds, order_runs += o.order_runs, verified += o.verified;
        different += o.different, entered += o.entered, refused += o.refused;
    }
};

// SSE scalar minss / maxss: the second operand when unordered.
inline float sse_min(float a, float b) { return a < b ? a : b; }
inline float sse_max(float a, float b) { return a > b ? a : b; }

class Engine {
public:
    uint32_t verify_every = 0; // every Nth copy that could be replayed is run by the game and compared
    uint32_t max_copies = 0;   // emergency valve (NOT exact): at most this many copies per kind (0: no limit)
    void (*different)(const char* what) = nullptr;
    void (*gave_back)(const char* why) = nullptr; // a body given back to the game (fail closed)
    char detail[160] = {}; // the last difference, described
    Counters c;
    bool off = false; // the replay is off (a difference): every copy runs, still deduplicated

    void begin(uint8_t* body, size_t groups_off, const Fns& fns)
    {
        body_ = body, groups_off_ = groups_off, fns_ = &fns;
        prepared_ = false, done_ = false, bypass_ = false, shrink_ = false;
        pending_ = -1, run_.active = false;
        version_ = fv_ = 1;
        gen_++;
        ids_gen_++;
        move_budget_ = kMoveBudget;
        c.calls++;
    }

    void end()
    {
        finish();
        if (!prepared_ && !b_ && body_ && !bypass_) unrun();
        if (prepared_) {
            const bool raised = load<uint32_t>(body_ + groups_off_ + 0x10) == kFakeCount;
            store_u32(body_ + groups_off_ + 0x10, real_count_);
            if (!raised && !bypass_) give_back("the group count changed during the flow loop");
            auto* ringp = reinterpret_cast<breach_skip::Ring*>(body_ + groups_off_);
            if (shrink_ && ringp->cap && ringp->count) {
                uint32_t cap = ringp->cap;
                while (ringp->count < (cap >> 1) && cap > 0x20) cap >>= 1;
                if (cap != ringp->cap) fns_->group.resize(ringp, cap), c.shrunk++;
            }
        }
        if (b_) b_->busy.store(false, std::memory_order_release), b_ = nullptr;
    }

    // The flow loop's head with group index `index`. false: run it (the game's code); true: don't, the loop goes on at
    // *slot + 1.
    bool head(uint32_t index, uint32_t* slot)
    {
        if (bypass_) return false;
        if (!prepared_) {
            if (index != 0) return give_back("the loop's first head wasn't group 0"), false;
            prepare();
            if (bypass_ || !prepared_) return false;
        }
        const RingView now = ring_at(body_ + groups_off_);
        if (now.data != loop_data_ || now.cap != loop_cap_ || now.first != loop_first_) {
            // the ring moved under the loop (not by us): end the loop here, the count back at end()
            give_back("the group ring moved during the flow loop");
            *slot = kFakeCount - 1;
            return true;
        }
        if (pending_ >= 0) {
            if (index == static_cast<uint32_t>(pending_)) { // the copy we asked the game to run
                pending_ = -1;
                return false;
            }
            give_back("the flow loop came to a group the replay didn't ask for");
            *slot = kFakeCount - 1;
            return true;
        }
        finish();
        scan_++;
        // copies until one has to run
        while (cur_run_ < b_->order.size()) {
            const Run& r = b_->order[cur_run_];
            Kind& k = b_->kinds[r.kind];
            if (cur_off_ >= r.count) {
                cur_run_++, cur_off_ = 0;
                continue;
            }
            c.copies++;
            const int how = decide(k);
            if (how == 0 || how == 3 || how == 5) { // the game runs it (3, 5: checked against the replay's prediction)
                cur_off_++;
                start(k, r.kind, how == 3, how == 5 ? cur_move_ : nullptr);
                pending_ = static_cast<int64_t>(k.ring_index);
                *slot = k.ring_index - 1; // the loop's tail increments it
                return true;
            }
            if (how == 1) c.skipped++;
            else if (how == 4) c.moved++, apply_move(k, *cur_move_);
            else c.replayed++, apply(k, k.call.consts);
            cur_off_++;
        }
        *slot = kFakeCount - 1; // done: the tail's increment ends the loop
        return true;
    }

    // The query's answer for the running copy: own = the loop's outside tank as the game filled it; otherwise the copy
    // works on a tank the replay doesn't watch, and its run is unknown.
    void env_seen(const double* point, uint64_t a4, const uint8_t* tank_out, bool own)
    {
        if (!run_.active) return;
        if (!own) {
            run_.unknown = true;
            return;
        }
        Kind& k = b_->kinds[run_.kind];
        PerCall& p = k.call;
        if (p.has_env && memcmp(p.env, tank_out, kTankBytes)) { // what was learned was on another answer
            p.stable_fv = 0, p.noop_version = 0;
            run_.verify = false, run_.predict = false, run_.check = nullptr; // nothing to check this run against
        }
        memcpy(p.env, tank_out, kTankBytes);
        p.has_env = true;
        p.env_id = kNoId;
        p.water = breach_flow::Memo::water(tank_out);
        memcpy(p.point, point, sizeof p.point);
        p.a4 = a4;
        p.poll = load<uint32_t>(tank_out + breach_flow::kTankPollution);
        p.scan = 0;
    }
    void polluted() { run_.polluted = true; }
    void mixed(float fac, const uint8_t* src, const uint8_t* dst, uint32_t mask)
    {
        if (!run_.active || !(run_.learn || run_.check)) return; // only a run that may become (or check) a move
        if (run_.n_mix >= 2) {
            run_.n_mix = 3; // more than a two-entry copy makes: not a move
            return;
        }
        RunState::Mix& m = run_.mix[run_.n_mix++];
        const float ss = masked_sum(src, mask), sd = masked_sum(dst, mask);
        m.ok = 0.0001f < ss && 0.0001f < sd;
        float f = sd <= ss ? sd : ss;
        if (!(f <= fac)) f = fac;
        m.f = f, m.src = src, m.dst = dst;
    }

    // The body's group list is being cleared (its destructor): its state goes with it.
    static void forget(const uint8_t* body)
    {
        Store& st = store();
        AcquireSRWLockExclusive(&st.lock);
        auto it = st.bodies.find(body);
        if (it != st.bodies.end()) {
            Body& b = *it->second;
            bool expected = false;
            while (!b.busy.compare_exchange_weak(expected, true, std::memory_order_acquire)) expected = false;
            st.bodies.erase(it);
        }
        ReleaseSRWLockExclusive(&st.lock);
    }
    // The body's destructor: its state and its exclusion go.
    static void destroyed(const uint8_t* body)
    {
        forget(body);
        Store& st = store();
        AcquireSRWLockExclusive(&st.lock);
        st.excluded.erase(body);
        ReleaseSRWLockExclusive(&st.lock);
    }
    static void forget_all()
    {
        Store& st = store();
        AcquireSRWLockExclusive(&st.lock);
        st.bodies.clear();
        st.excluded.clear();
        ReleaseSRWLockExclusive(&st.lock);
    }
    // Bodies with state, and the memory it holds (kinds, order runs).
    static void footprint(uint64_t* bodies, uint64_t* kinds, uint64_t* runs, uint64_t* bytes)
    {
        Store& st = store();
        AcquireSRWLockShared(&st.lock);
        *bodies = st.bodies.size(), *kinds = *runs = *bytes = 0;
        for (auto& [k, v] : st.bodies) {
            (void)k;
            *kinds += v->kinds.size(), *runs += v->order.size();
            *bytes += sizeof(Body) + v->kinds.capacity() * sizeof(Kind) + v->order.capacity() * sizeof(Run) +
                      v->table.capacity() * sizeof(uint32_t) + v->contents.capacity() * sizeof(Content) +
                      v->ctable.capacity() * sizeof(uint32_t) + v->moves.capacity() * sizeof(Move) +
                      v->mtable.capacity() * sizeof(uint32_t);
            for (const Kind& kk : v->kinds) *bytes += kk.sig.capacity() * sizeof(uint64_t);
        }
        ReleaseSRWLockShared(&st.lock);
    }

private:
    static constexpr uint32_t kFakeCount = 0x7fffffffu;
    static constexpr uint32_t kOutside = 0xffffffffu;

    struct Step { // one non-source entry of a copy
        int8_t dst = 0;
        bool transfer = false, mix = false;
        float b = 0;            // the transfer's blend factor (amount / destination volume)
        bool ok[2] = {};        // per mixing call: both masked sums above 0.0001
        float fs[2] = {}, fd[2] = {}; // the mixing's factors over the source's and the destination's volume
    };
    struct Consts {
        int8_t src = 0;
        uint8_t n = 0;
        Step steps[kMaxEntries];
    };
    struct PerCall {
        uint64_t gen = 0;
        uint64_t noop_version = 0, stable_fv = 0;
        bool has_env = false;
        uint8_t env[kTankBytes] = {};
        Consts consts;
        uint8_t* tank[kMaxEntries] = {}; // compartment tanks (nullptr: the outside)
        bool water = false;              // the query's last answer was under water: its pollution read
        double point[3] = {};
        uint64_t a4 = 0;
        uint32_t poll = 0;
        uint64_t scan = 0;
        bool scan_same = false;
        uint32_t env_id = kNoId; // the query's answer interned (moves)
        bool alias = false;      // two entries on one tank (a compartment twice, or the outside twice): always run
        uint64_t env_epoch = 0;
    };
    struct Kind {
        const uint8_t* rep = nullptr;
        std::vector<uint64_t> sig;
        uint32_t n = 0;
        uint32_t comp[kMaxEntries] = {};
        bool shaped = false; // n <= kMaxEntries
        uint32_t ring_index = 0;
        uint64_t copies = 0;
        bool alive = true;
        uint64_t key = 0; // its signature's hash (moves)
        PerCall call;
    };
    struct Run {
        uint32_t kind, count;
    };
    static constexpr size_t kFluid = 0x44;
    static constexpr uint32_t kNoId = 0xffffffffu;
    static constexpr size_t kMaxContents = 4096, kMaxMoves = 4096; // per body; full: both emptied at the next call
    struct Content {
        uint8_t b[kFluid];
    };
    struct Move {
        uint64_t kind_key;
        uint32_t pre[2], env, post[2];
        int8_t src;
        Step step;
    };
    struct Body {
        std::atomic<bool> busy{false};
        std::vector<Kind> kinds;
        std::vector<Run> order;
        std::vector<uint32_t> table; // kind id + 1 by signature hash, 0 free
        // moves: tank contents interned, and per (kind, start contents) the move a run made from them
        uint64_t epoch = 1;
        std::vector<Content> contents;
        std::vector<uint32_t> ctable; // content id + 1 by hash
        std::vector<Move> moves;
        std::vector<uint32_t> mtable; // move id + 1 by hash
    };
    struct Store {
        SRWLOCK lock = SRWLOCK_INIT;
        std::unordered_map<const uint8_t*, std::unique_ptr<Body>> bodies;
        std::unordered_set<const uint8_t*> excluded; // given back to the game until their destructor
    };
    static Store& store()
    {
        static Store s;
        return s;
    }
    // The body's state (created empty), held: one thread per body at a time.
    static Body* acquire(const uint8_t* body)
    {
        Store& st = store();
        Body* b = nullptr;
        AcquireSRWLockShared(&st.lock);
        auto it = st.bodies.find(body);
        if (it != st.bodies.end()) b = it->second.get();
        ReleaseSRWLockShared(&st.lock);
        if (!b) {
            AcquireSRWLockExclusive(&st.lock);
            auto& slot = st.bodies[body];
            if (!slot) slot = std::make_unique<Body>();
            b = slot.get();
            ReleaseSRWLockExclusive(&st.lock);
        }
        bool expected = false;
        while (!b->busy.compare_exchange_weak(expected, true, std::memory_order_acquire)) expected = false;
        return b;
    }

    struct RunState {
        bool active = false, polluted = false, unknown = false;
        uint32_t kind = 0;
        uint8_t before[kMaxEntries][kTankBytes] = {};
        uint8_t* tank[kMaxEntries] = {};
        bool verify = false;
        Consts consts; // the prediction checked against this run (verify, or entering the replay)
        bool predict = false;
        float pred44[kMaxEntries] = {}, pred48[kMaxEntries] = {};
        const Move* check = nullptr; // verify: the kept move this run must reproduce
        uint32_t pre[2] = {kNoId, kNoId};
        bool learn = false;
        struct Mix {
            bool ok;
            float f;
            const uint8_t *src, *dst;
        } mix[2] = {};
        uint32_t n_mix = 0;
    };

    uint8_t* body_ = nullptr;
    size_t groups_off_ = 0;
    const Fns* fns_ = nullptr;
    Body* b_ = nullptr;
    bool prepared_ = false, done_ = false;
    uint32_t real_count_ = 0;
    int64_t pending_ = -1;
    size_t cur_run_ = 0;
    uint32_t cur_off_ = 0;
    uint64_t gen_ = 0, version_ = 1, fv_ = 1, verify_count_ = 0, scan_ = 0;
    RunState run_;
    bool bypass_ = false, shrink_ = false;
    const uint8_t* loop_data_ = nullptr; // the ring as the loop loaded it (prepare)
    uint32_t loop_cap_ = 0, loop_first_ = 0;
    const Move* cur_move_ = nullptr;
    std::vector<uint64_t> tid_; // per compartment index: (ids_gen_ << 32 | content id) of its tank this call
    uint32_t ids_gen_ = 1;
    int64_t move_budget_ = 0;   // moves still worth learning this call (spent on learning, earned back by hits)
    static constexpr int64_t kMoveBudget = 32, kMoveBudgetMax = 4096;
    uint32_t last_pre_[2] = {kNoId, kNoId};
    bool learn_ = false;     // decide() looked for a move: the run may teach one
    uint32_t move_probe_ = 0;

    static void store_u32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

    static void signature(const uint8_t* g, std::vector<uint64_t>& out)
    {
        out.clear();
        for (int i = 0; i < 3; i++) out.push_back(load<uint64_t>(g + breach_flow::kGroupBox + 8 * i));
        const RingView e = ring_at(g);
        out.push_back(e.count);
        for (uint32_t j = 0; j < e.count && e.cap; j++) {
            const uint8_t* en = ring_ptr(e, j);
            const RingView bl = ring_at(en);
            out.push_back(uint64_t(load<uint32_t>(en + breach_flow::kEntryCompartment)) << 32 | bl.count);
            for (uint32_t k = 0; k < bl.count && bl.cap; k++)
                out.push_back(load<uint64_t>(bl.data + size_t((bl.first + k) % bl.cap) * 0x18));
        }
    }
    static uint64_t hash(const std::vector<uint64_t>& v)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint64_t x : v) h = (h ^ x) * 0x100000001b3ull, h ^= h >> 29;
        return h;
    }
    static void shape(Kind& k)
    {
        const RingView e = ring_at(k.rep);
        k.n = e.count;
        k.shaped = e.cap && e.count <= kMaxEntries;
        for (uint32_t j = 0; k.shaped && j < e.count; j++) k.comp[j] = load<uint32_t>(ring_ptr(e, j) + breach_flow::kEntryCompartment);
    }
    void rebuild_table()
    {
        b_->table.assign(64, 0);
        while (b_->table.size() < b_->kinds.size() * 2) b_->table.resize(b_->table.size() * 2, 0);
        std::fill(b_->table.begin(), b_->table.end(), 0);
        for (uint32_t i = 0; i < b_->kinds.size(); i++) {
            size_t j = hash(b_->kinds[i].sig) & (b_->table.size() - 1);
            while (b_->table[j]) j = (j + 1) & (b_->table.size() - 1);
            b_->table[j] = i + 1;
        }
    }
    int64_t find_kind(const std::vector<uint64_t>& sig) const
    {
        if (b_->table.empty()) return -1;
        size_t j = hash(sig) & (b_->table.size() - 1);
        while (b_->table[j]) {
            if (b_->kinds[b_->table[j] - 1].sig == sig) return b_->table[j] - 1;
            j = (j + 1) & (b_->table.size() - 1);
        }
        return -1;
    }
    void append(uint32_t kind)
    {
        if (!b_->order.empty() && b_->order.back().kind == kind) b_->order.back().count++;
        else b_->order.push_back({kind, 1});
        b_->kinds[kind].copies++;
    }

    // After the game's cleanup, before the first copy runs: the kinds as the cleanup left them, the new groups merged.
    // Fail closed: the body goes back to the game (its ring as it is now) until its destructor.
    void give_back(const char* why)
    {
        bypass_ = true;
        run_.active = false; // nothing to learn from what runs now
        c.bypassed++;
        if (b_) b_->busy.store(false, std::memory_order_release), b_ = nullptr;
        Store& st = store();
        forget(body_);
        AcquireSRWLockExclusive(&st.lock);
        st.excluded.insert(body_);
        ReleaseSRWLockExclusive(&st.lock);
        if (gave_back) gave_back(why);
    }

    // The ring as the flow loop will read it, and the body's state, as they must be (checked before anything changes).
    const char* check_ring(const RingView& ring, const Body& b) const
    {
        if (!ring.data || !ring.cap || ring.cap > (1u << 26) || ring.first >= ring.cap) return "the group ring isn't valid";
        if (!ring.count || ring.count > ring.cap) return "the group count isn't valid";
        for (uint32_t i = 0; i < ring.count; i++)
            if (!ring_ptr(ring, i)) return "an empty slot in the group ring";
        uint64_t copies = 0;
        for (const Run& r : b.order) {
            if (r.kind >= b.kinds.size() || !r.count) return "the replay's order isn't valid";
            copies += r.count;
        }
        for (const Kind& k : b.kinds)
            if (!k.rep) return "a kind without its group";
        uint64_t kept = 0;
        for (const Kind& k : b.kinds) kept += k.copies;
        if (copies > kept) return "the replay's order has more copies than its kinds";
        return nullptr;
    }

    void prepare()
    {
        {
            Store& st = store();
            AcquireSRWLockShared(&st.lock);
            const bool excluded = st.excluded.count(body_) != 0;
            ReleaseSRWLockShared(&st.lock);
            if (excluded) { // given back to the game earlier
                bypass_ = true;
                return;
            }
        }
        prepared_ = true;
        Body& b = *acquire(body_);
        b_ = &b;
        RingView ring = ring_at(body_ + groups_off_);
        if (const char* bad = check_ring(ring, b)) {
            prepared_ = false;
            give_back(bad);
            return;
        }
        loop_data_ = ring.data, loop_cap_ = ring.cap, loop_first_ = ring.first;
        // the kinds' groups are the ring's first ones, in order, but for those the cleanup removed
        std::vector<const uint8_t*> live;
        live.reserve(ring.count);
        for (uint32_t i = 0; i < ring.count && ring.cap; i++) live.push_back(ring_ptr(ring, i));
        size_t i = 0;
        bool dead = false;
        for (Kind& k : b.kinds) {
            if (i < live.size() && live[i] == k.rep) {
                i++;
                continue;
            }
            k.alive = false, dead = true;
        }
        if (dead) { // drop the removed kinds and their copies; renumber
            std::vector<uint32_t> remap(b.kinds.size(), 0xffffffffu);
            std::vector<Kind> kept;
            for (uint32_t k = 0; k < b.kinds.size(); k++)
                if (b.kinds[k].alive) remap[k] = static_cast<uint32_t>(kept.size()), kept.push_back(std::move(b.kinds[k]));
            b.kinds.swap(kept);
            std::vector<Run> order;
            for (const Run& r : b.order) {
                const uint32_t k = remap[r.kind];
                if (k == 0xffffffffu) continue;
                if (!order.empty() && order.back().kind == k) order.back().count += r.count;
                else order.push_back({k, r.count});
            }
            b.order.swap(order);
        }
        // what the cleanup may have changed in the kinds' groups: their signatures again
        for (Kind& k : b.kinds) signature(k.rep, k.sig), shape(k), k.key = hash(k.sig);
        if (b.contents.size() >= kMaxContents || b.moves.size() >= kMaxMoves || dead) clear_moves(b);
        rebuild_table();
        // the new groups, in order: merged into their kind (their own group freed), or a new kind
        std::vector<uint64_t> sig;
        std::vector<const uint8_t*> keep(live.begin(), live.begin() + static_cast<std::ptrdiff_t>(i));
        bool freed = false;
        for (size_t n = i; n < live.size(); n++) {
            const uint8_t* g = live[n];
            signature(g, sig);
            const int64_t k = find_kind(sig);
            if (k >= 0) {
                if (!max_copies || b.kinds[size_t(k)].copies < max_copies) append(static_cast<uint32_t>(k)), c.merged++;
                fns_->group.destroy(const_cast<uint8_t*>(g));
                fns_->group.release(const_cast<uint8_t*>(g), 0x40);
                freed = true;
                continue;
            }
            Kind nk;
            nk.rep = g;
            nk.sig = sig;
            nk.key = hash(sig);
            shape(nk);
            b.kinds.push_back(std::move(nk));
            rebuild_table();
            append(static_cast<uint32_t>(b.kinds.size() - 1));
            keep.push_back(g);
        }
        if (freed || dead) { // the ring: the kinds' groups only, in order, in place (the loop holds the array)
            auto* ringp = reinterpret_cast<breach_skip::Ring*>(body_ + groups_off_);
            uint8_t** data = reinterpret_cast<uint8_t**>(const_cast<uint8_t*>(ringp->data));
            for (uint32_t n = 0; n < keep.size(); n++) data[(ringp->first + n) % ringp->cap] = const_cast<uint8_t*>(keep[n]);
            for (uint32_t n = static_cast<uint32_t>(keep.size()); n < ringp->count; n++) // past the count: unread
                data[(ringp->first + n) % ringp->cap] = nullptr;
            ringp->count = static_cast<uint32_t>(keep.size()); // never 0: a live group is kept or becomes a kind
            shrink_ = true; // after the call (end())
            if (fns_->groups_changed) fns_->groups_changed(body_); // their addresses will be handed out again
            ring = ring_at(body_ + groups_off_);
        }
        for (uint32_t k = 0; k < b.kinds.size(); k++) b.kinds[k].ring_index = k;
        c.kinds += b.kinds.size(), c.order_runs += b.order.size();
        real_count_ = ring.count;
        cur_run_ = 0, cur_off_ = 0;
        if (ring.count) store_u32(body_ + groups_off_ + 0x10, kFakeCount);
        else prepared_ = false, real_count_ = 0; // nothing to run (the loop isn't entered)
        if (!ring.count) b.busy.store(false, std::memory_order_release), b_ = nullptr;
    }

    // The loop didn't run (no groups after the cleanup, or the function returned before it): the state still follows
    // the list, so that a kind's group freed by the cleanup is never taken for a new group at its address.
    void unrun()
    {
        Store& st = store();
        AcquireSRWLockShared(&st.lock);
        const bool known = st.bodies.count(body_) != 0;
        ReleaseSRWLockShared(&st.lock);
        if (!known) return;
        if (!ring_at(body_ + groups_off_).count) {
            forget(body_);
            return;
        }
        prepare();
    }

    PerCall& call(Kind& k)
    {
        if (k.call.gen != gen_) {
            k.call = PerCall{};
            k.call.gen = gen_;
            const RingView comps = ring_at(body_ + breach_flow::kCompartments);
            for (uint32_t e = 0; k.shaped && e < k.n; e++)
                k.call.tank[e] = k.comp[e] < comps.count && comps.cap
                                     ? const_cast<uint8_t*>(ring_ptr(comps, k.comp[e])) + kTankAt
                                     : nullptr;
            // the blends and moves keep one value per entry: entries sharing a tank write each other's in the game
            for (uint32_t a = 0; k.shaped && a < k.n; a++)
                for (uint32_t b = a + 1; b < k.n; b++)
                    if (k.call.tank[a] == k.call.tank[b]) k.call.alias = true;
        }
        return k.call;
    }

    bool verify_due() { return verify_every && ++verify_count_ % verify_every == 0; }

    // Under water: the pollution read at the kind's point still the bits its answer had (once per head).
    bool water_ok(PerCall& p)
    {
        if (p.scan == scan_) return p.scan_same;
        alignas(16) double pt[3];
        memcpy(pt, p.point, sizeof pt);
        const float now = fns_->poll(p.a4, pt);
        p.scan = scan_;
        p.scan_same = load<uint32_t>(&now) == p.poll;
        c.rereads++;
        return p.scan_same;
    }

    // 0: the game runs it; 1: it changes nothing; 2: replay its blends; 3: the game runs it, checked against the replay;
    // 4: replay a kept move (cur_move_); 5: the game runs it, checked against that move
    int decide(Kind& k)
    {
        last_pre_[0] = last_pre_[1] = kNoId;
        learn_ = false;
        if (!k.shaped) return 0;
        PerCall& p = call(k);
        if (p.alias) return c.aliased++, 0;
        if (p.water && !water_ok(p)) return 0;
        if (p.noop_version == version_) return 1;
        if (!off && p.stable_fv == fv_) return verify_due() ? 3 : 2;
        // moves: while they pay (a hit earns what a miss spends); otherwise one copy in 128 still looks and learns, so
        // a body whose contents settle into a cycle after a while finds it
        if (!off && k.n == 2 && (move_budget_ > 0 || (++move_probe_ & 127) == 0)) {
            learn_ = true;
            if ((cur_move_ = find_move(k, p)) != nullptr) {
                if (move_budget_ < kMoveBudgetMax) move_budget_++;
                return verify_due() ? 5 : 4;
            }
        }
        return 0;
    }

    // --- moves -----------------------------------------------------------------------------------------------------
    static uint64_t content_hash(const uint8_t* t)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < kFluid; i += 4) h = (h ^ load<uint32_t>(t + i)) * 0x100000001b3ull;
        return h ^ (h >> 31);
    }
    void clear_moves(Body& b)
    {
        b.contents.clear(), b.ctable.clear(), b.moves.clear(), b.mtable.clear();
        b.epoch++;
        ids_gen_++;
    }
    // The id of these contents (kNoId: not kept, and add = false or the table is full).
    uint32_t intern(const uint8_t* t, bool add)
    {
        Body& b = *b_;
        if (b.ctable.empty()) {
            if (!add) return kNoId;
            b.ctable.assign(2 * kMaxContents, 0);
        }
        const size_t mask = b.ctable.size() - 1;
        size_t j = content_hash(t) & mask;
        while (b.ctable[j]) {
            const uint32_t id = b.ctable[j] - 1;
            if (!memcmp(b.contents[id].b, t, kFluid)) return id;
            j = (j + 1) & mask;
        }
        if (!add || b.contents.size() >= kMaxContents) return kNoId;
        b.contents.emplace_back();
        memcpy(b.contents.back().b, t, kFluid);
        b.ctable[j] = static_cast<uint32_t>(b.contents.size());
        return static_cast<uint32_t>(b.contents.size() - 1);
    }
    uint32_t& tid(uint32_t comp)
    {
        if (tid_.size() <= comp) tid_.resize(size_t(comp) + 1, 0);
        uint64_t& v = tid_[comp];
        if (uint32_t(v >> 32) != ids_gen_) v = uint64_t(ids_gen_) << 32 | kNoId;
        return *(reinterpret_cast<uint32_t*>(&v)); // the low half (little endian)
    }
    // The contents' ids the kind's copy would start from (computed as needed; kNoId if not kept).
    bool start_ids(Kind& k, PerCall& p, uint32_t* pre, uint32_t* env, bool add)
    {
        *env = kNoId;
        for (uint32_t e = 0; e < 2; e++) {
            if (p.tank[e]) {
                uint32_t& id = tid(k.comp[e]);
                if (id == kNoId) id = intern(p.tank[e], add);
                pre[e] = id;
            } else {
                if (!p.has_env) return false;
                if (p.env_epoch != b_->epoch) p.env_id = kNoId, p.env_epoch = b_->epoch;
                if (p.env_id == kNoId) p.env_id = intern(p.env, add);
                pre[e] = *env = p.env_id;
            }
            if (pre[e] == kNoId) return false;
        }
        return true;
    }
    static uint64_t move_hash(uint64_t key, const uint32_t* pre, uint32_t env)
    {
        uint64_t h = key ^ (uint64_t(pre[0]) * 0x9e3779b97f4a7c15ull) ^ (uint64_t(pre[1]) << 21) ^ (uint64_t(env) << 42);
        h = (h ^ (h >> 29)) * 0xbf58476d1ce4e5b9ull;
        return h ^ (h >> 32);
    }
    const Move* find_move(Kind& k, PerCall& p)
    {
        Body& b = *b_;
        uint32_t pre[2], env;
        if (b.mtable.empty() || !start_ids(k, p, pre, &env, false)) return nullptr;
        last_pre_[0] = pre[0], last_pre_[1] = pre[1];
        const size_t mask = b.mtable.size() - 1;
        size_t j = move_hash(k.key, pre, env) & mask;
        while (b.mtable[j]) {
            const Move& m = b.moves[b.mtable[j] - 1];
            if (m.kind_key == k.key && m.pre[0] == pre[0] && m.pre[1] == pre[1] && m.env == env) return &m;
            j = (j + 1) & mask;
        }
        return nullptr;
    }
    void keep_move(const Move& m)
    {
        Body& b = *b_;
        if (b.moves.size() >= kMaxMoves) return;
        if (b.mtable.empty()) b.mtable.assign(2 * kMaxMoves, 0);
        const size_t mask = b.mtable.size() - 1;
        size_t j = move_hash(m.kind_key, m.pre, m.env) & mask;
        while (b.mtable[j]) j = (j + 1) & mask;
        b.moves.push_back(m);
        b.mtable[j] = static_cast<uint32_t>(b.moves.size());
        c.moves_kept++;
    }
    static bool same_step(const Step& a, const Step& b)
    {
        auto bits = [](float x) { return load<uint32_t>(&x); };
        bool same = a.dst == b.dst && a.transfer == b.transfer && a.mix == b.mix && (!a.transfer || bits(a.b) == bits(b.b));
        for (int m = 0; same && m < 2; m++)
            same = a.ok[m] == b.ok[m] && (!a.ok[m] || (bits(a.fs[m]) == bits(b.fs[m]) && bits(a.fd[m]) == bits(b.fd[m])));
        return same;
    }
    static void blend_step(int s, const Step& st, float* t44, float* t48)
    {
        Consts cs;
        cs.src = static_cast<int8_t>(s);
        cs.n = 1;
        cs.steps[0] = st;
        blends(cs, t44, t48, nullptr);
    }
    // A kept move on the live tanks: the contents it ended in, its blends.
    void apply_move(Kind& k, const Move& m)
    {
        PerCall& p = call(k);
        float t44[2], t48[2];
        for (uint32_t e = 0; e < 2; e++) {
            const uint8_t* t = p.tank[e] ? p.tank[e] : p.env;
            t44[e] = load<float>(t + 0x44), t48[e] = load<float>(t + 0x48);
        }
        blend_step(m.src, m.step, t44, t48);
        bool fluids = false, temps = false;
        for (uint32_t e = 0; e < 2; e++) {
            uint8_t* t = p.tank[e];
            if (!t) continue;
            if (m.post[e] != m.pre[e]) {
                memcpy(t, b_->contents[m.post[e]].b, kFluid);
                fluids = true;
            }
            tid(k.comp[e]) = m.post[e];
            if (memcmp(t + 0x44, &t44[e], 4) || memcmp(t + 0x48, &t48[e], 4)) temps = true;
            memcpy(t + 0x44, &t44[e], 4);
            memcpy(t + 0x48, &t48[e], 4);
        }
        if (fluids) fv_++;
        if (fluids || temps) version_++;
        else p.noop_version = version_; // changed nothing, as the game's run would have: the next copies are skips
    }
    // The run the game just made of a two-entry copy: keep it as a move (or check it against the kept one).
    void learn_move(Kind& k, PerCall& p)
    {
        const Move* check = run_.check;
        uint32_t pre[2] = {run_.pre[0], run_.pre[1]}, env = kNoId;
        // the start contents (the tanks as they were; the outside as the query answered)
        for (uint32_t e = 0; e < 2; e++) {
            if (run_.tank[e]) {
                if (pre[e] == kNoId) pre[e] = intern(run_.before[e], true);
            } else {
                if (!p.has_env) return;
                if (p.env_epoch != b_->epoch) p.env_id = kNoId, p.env_epoch = b_->epoch;
                if (p.env_id == kNoId) p.env_id = intern(p.env, true);
                pre[e] = env = p.env_id;
            }
            if (pre[e] == kNoId) return;
        }
        // the constants from the start, the mixing's from its calls
        const uint8_t* t[2] = {run_.tank[0] ? run_.before[0] : p.env, run_.tank[1] ? run_.before[1] : p.env};
        const bool is_tank[2] = {run_.tank[0] != nullptr, run_.tank[1] != nullptr};
        Consts cs;
        consts_at(t, is_tank, 2, cs);
        Step& st = cs.steps[0];
        const uint32_t calls = st.mix ? fns_->n_masks : 0;
        bool ok = cs.n == 1 && run_.n_mix == calls;
        const uint8_t* src_live = run_.tank[cs.src];
        const uint8_t* dst_live = run_.tank[st.dst];
        for (uint32_t m = 0; ok && m < calls; m++) {
            const RunState::Mix& x = run_.mix[m];
            ok = (!src_live || x.src == src_live) && (!dst_live || x.dst == dst_live);
            st.ok[m] = x.ok;
            if (x.ok) st.fs[m] = x.f / load<float>(t[cs.src] + 8), st.fd[m] = x.f / load<float>(t[st.dst] + 8);
        }
        for (uint32_t m = calls; m < 2; m++) st.ok[m] = false;
        float t44[2], t48[2];
        for (uint32_t e = 0; e < 2; e++) t44[e] = load<float>(t[e] + 0x44), t48[e] = load<float>(t[e] + 0x48);
        if (ok) blend_step(cs.src, st, t44, t48);
        for (uint32_t e = 0; ok && e < 2; e++)
            if (run_.tank[e])
                ok = !memcmp(run_.tank[e] + 0x44, &t44[e], 4) && !memcmp(run_.tank[e] + 0x48, &t48[e], 4);
        Move mv{};
        mv.kind_key = k.key, mv.env = env, mv.src = cs.src, mv.step = st;
        for (uint32_t e = 0; e < 2; e++) {
            mv.pre[e] = pre[e];
            mv.post[e] = run_.tank[e] ? intern(run_.tank[e], ok) : pre[e];
            if (run_.tank[e]) tid(k.comp[e]) = mv.post[e];
            if (mv.post[e] == kNoId) ok = false;
        }
        if (check) { // verify: the kept move must be this run
            c.verified++;
            const bool same = ok && check->post[0] == mv.post[0] && check->post[1] == mv.post[1] && check->src == mv.src &&
                              same_step(check->step, mv.step);
            if (!same) {
                c.different++;
                off = true;
                if (different) different("a replayed breach group move");
            }
            return;
        }
        if (!ok) {
            c.moves_refused++;
            return;
        }
        keep_move(mv);
    }

    void start(Kind& k, uint32_t kind, bool verify, const Move* check)
    {
        run_ = RunState{};
        run_.active = true, run_.kind = kind;
        run_.check = check;
        run_.learn = learn_;
        run_.pre[0] = last_pre_[0], run_.pre[1] = last_pre_[1];
        if (!k.shaped) return;
        PerCall& p = call(k);
        for (uint32_t e = 0; e < k.n; e++) {
            run_.tank[e] = p.tank[e];
            if (p.tank[e]) memcpy(run_.before[e], p.tank[e], kTankBytes);
        }
        // a kind whose blends are known: predict this run (verify mode)
        if (verify) {
            run_.verify = true;
            predict(k, p.consts);
        }
    }

    void predict(Kind& k, const Consts& cs)
    {
        PerCall& p = call(k);
        float t44[kMaxEntries], t48[kMaxEntries];
        for (uint32_t e = 0; e < k.n; e++) {
            const uint8_t* t = p.tank[e] ? p.tank[e] : p.env;
            t44[e] = load<float>(t + 0x44), t48[e] = load<float>(t + 0x48);
        }
        blends(cs, t44, t48, p.env);
        for (uint32_t e = 0; e < k.n; e++) run_.pred44[e] = t44[e], run_.pred48[e] = t48[e];
        run_.predict = true;
    }

    // The blends of one copy, in the game's order and float operations, on t44 / t48 (the entries' values; an outside
    // entry starts from the query's answer every copy).
    static void blends(const Consts& cs, float* t44, float* t48, const uint8_t*)
    {
        const int s = cs.src;
        for (uint32_t i = 0; i < cs.n; i++) {
            const Step& st = cs.steps[i];
            const int d = st.dst;
            if (st.transfer) {
                float x = t44[s];
                x = x - t44[d];
                x = x * st.b;
                x = x + t44[d];
                t44[d] = x;
                float y = t48[s];
                y = y - t48[d];
                y = y * st.b;
                y = y + t48[d];
                t48[d] = y;
            }
            if (!st.mix) continue;
            for (int m = 0; m < 2; m++) {
                if (!st.ok[m]) continue;
                float a = t44[d];
                a = a - t44[s];
                a = a * st.fs[m];
                a = a + t44[s];
                t44[s] = a;
                float b2 = t48[d];
                b2 = b2 - t48[s];
                b2 = b2 * st.fs[m];
                b2 = b2 + t48[s];
                t48[s] = b2;
                float c2 = t44[s];
                c2 = c2 - t44[d];
                c2 = c2 * st.fd[m];
                c2 = c2 + t44[d];
                t44[d] = c2;
                float d2 = t48[s];
                d2 = d2 - t48[d];
                d2 = d2 * st.fd[m];
                d2 = d2 + t48[d];
                t48[d] = d2;
            }
        }
    }

    // A replayed copy on the live tanks.
    void apply(Kind& k, const Consts& cs)
    {
        PerCall& p = call(k);
        float t44[kMaxEntries], t48[kMaxEntries];
        for (uint32_t e = 0; e < k.n; e++) {
            const uint8_t* t = p.tank[e] ? p.tank[e] : p.env;
            t44[e] = load<float>(t + 0x44), t48[e] = load<float>(t + 0x48);
        }
        blends(cs, t44, t48, p.env);
        bool changed = false;
        for (uint32_t e = 0; e < k.n; e++) {
            if (!p.tank[e]) continue; // the outside's tank: the query's, fresh every copy
            uint8_t* t = p.tank[e];
            if (memcmp(t + 0x44, &t44[e], 4) || memcmp(t + 0x48, &t48[e], 4)) changed = true;
            memcpy(t + 0x44, &t44[e], 4);
            memcpy(t + 0x48, &t48[e], 4);
        }
        if (changed) version_++;
        else p.noop_version = version_; // changed nothing, as the game's run would have: the next copies are skips
    }

    // The pressure the flow loop computes for a compartment's tank (or the outside's, after choosing its source).
    float pressure(const uint8_t* t) const
    {
        const float vol = load<float>(t + 8);
        if (!(vol <= 8.0f)) { // comiss 8.0, vol; jb: above 8, or unordered
            float x = fns_->pressure_big(t);
            x = x * 60.0f;
            return x * 0.125f;
        }
        float x = load<float>(t + 0x40);
        x = x * 60.0f;
        return x / vol;
    }

    static float masked_sum(const uint8_t* t, uint32_t mask)
    {
        float s = 0.0f;
        for (int i = 0; i < 13; i++)
            if (mask & (1u << i)) s = s + load<float>(t + 0xc + 4 * i);
        return s;
    }

    // The constants of a copy that moves no fluid: from the fluids, totals and volumes only.
    bool consts(Kind& k, Consts& cs)
    {
        PerCall& p = call(k);
        const uint8_t* t[kMaxEntries];
        bool is_tank[kMaxEntries];
        for (uint32_t e = 0; e < k.n; e++) {
            if (!p.tank[e] && !p.has_env) return false;
            t[e] = p.tank[e] ? p.tank[e] : p.env;
            is_tank[e] = p.tank[e] != nullptr;
        }
        consts_at(t, is_tank, k.n, cs);
        return true;
    }

    // The constants from these contents (the mixing's sums as they are here: exact when no fluid moves before it).
    void consts_at(const uint8_t* const* t, const bool* is_tank, uint32_t n, Consts& cs) const
    {
        // the source: the first entry with the strictly highest pressure above 0
        float best = 0.0f;
        uint32_t src = 0;
        for (uint32_t e = 0; e < n; e++) {
            const float pr = is_tank[e] ? pressure(t[e]) : fns_->pressure_out(t[e]);
            const float prev = best;
            if (pr > best) best = pr;
            if (pr > prev) src = e;
        }
        cs = Consts{};
        cs.src = static_cast<int8_t>(src);
        const uint8_t* s = t[src];
        const float p_src = pressure(s); // after choosing, the loop computes the source's pressure the compartment way
        for (uint32_t e = 0; e < n; e++) {
            if (e == src) continue;
            const uint8_t* d = t[e];
            Step& st = cs.steps[cs.n++];
            st.dst = static_cast<int8_t>(e);
            const float p_dst = is_tank[e] ? pressure(d) : fns_->pressure_out(d);
            float dp = p_src - p_dst;
            dp = dp * 0.1f;
            const float src_total = load<float>(s + 0x40);
            float room = load<float>(d + 8);
            room = room - load<float>(d + 0x40);
            const float m1 = sse_min(room, src_total);
            const float amount = sse_min(m1, dp);
            st.transfer = src_total > 0.0f && dp > 0.0f && m1 > 0.0f;
            if (st.transfer) st.b = amount / load<float>(d + 8);
            float x = dp * 0.1f;
            x = std::fabs(x);
            float m = 1.0f - x;
            m = sse_max(m, 0.0f);
            m = sse_min(m, 1.0f);
            st.mix = m > 0.0f;
            if (!st.mix) continue;
            const float fac = m * 0.1f;
            for (uint32_t c2 = 0; c2 < fns_->n_masks && c2 < 2; c2++) {
                const float ss = masked_sum(s, fns_->masks[c2]), sd = masked_sum(d, fns_->masks[c2]);
                st.ok[c2] = ss > 0.0001f && sd > 0.0001f;
                if (!st.ok[c2]) continue;
                const float f = sse_min(fac, sse_min(ss, sd));
                st.fs[c2] = f / load<float>(s + 8);
                st.fd[c2] = f / load<float>(d + 8);
            }
        }
    }

    // The copy the game just ran: what did it change?
    void finish()
    {
        if (!run_.active) return;
        run_.active = false;
        Kind& k = b_->kinds[run_.kind];
        c.runs++;
        if (!k.shaped || run_.unknown || call(k).alias) {
            version_++, fv_++;
            ids_gen_++; // tanks it may have written aren't known
            if (run_.check) c.verified++, run_.check = nullptr; // nothing to compare
            return;
        }
        PerCall& p = call(k);
        bool all_same = !run_.polluted, fluids_same = !run_.polluted;
        for (uint32_t e = 0; e < k.n; e++) {
            if (!run_.tank[e]) continue;
            if (memcmp(run_.before[e], run_.tank[e], kTankBytes)) all_same = false;
            if (memcmp(run_.before[e], run_.tank[e], kTankBlend)) fluids_same = false;
            if (memcmp(run_.before[e], run_.tank[e], kFluid)) tid(k.comp[e]) = kNoId;
        }
        if (run_.check && run_.polluted) { // a pollution add: the kept move never had one
            c.verified++;
            c.different++;
            off = true;
            if (different) different("a replayed breach group move (pollution)");
        } else if (k.n == 2 && !off && !run_.polluted && (run_.check || run_.learn)) {
            if (!run_.check && move_budget_ > -1) move_budget_--;
            learn_move(k, p);
        }
        if (run_.verify) { // the replay's prediction against the game's run
            c.verified++;
            bool ok = fluids_same;
            for (uint32_t e = 0; ok && e < k.n; e++) {
                if (!run_.tank[e]) continue;
                ok = !memcmp(run_.tank[e] + 0x44, &run_.pred44[e], 4) && !memcmp(run_.tank[e] + 0x48, &run_.pred48[e], 4);
            }
            if (!ok) {
                c.different++;
                off = true;
                int w = snprintf(detail, sizeof detail, "replayed breach group blends (n %u, fluids %s; entries", k.n,
                                 fluids_same ? "same" : "moved");
                for (uint32_t e = 0; e < k.n && w > 0 && size_t(w) < sizeof detail; e++)
                    w += snprintf(detail + w, sizeof detail - size_t(w), " %u", k.comp[e]);
                if (w > 0 && size_t(w) < sizeof detail) snprintf(detail + w, sizeof detail - size_t(w), ")");
                if (different) different(detail);
            }
        }
        if (!fluids_same) fv_++;
        if (!all_same) version_++;
        if (all_same) {
            p.noop_version = version_;
            return;
        }
        if (!fluids_same || off) return;
        // fluids unchanged: the blends' constants, checked against this run before they are trusted
        if (p.stable_fv == fv_) return; // already known (this was a verify run)
        Consts cs;
        if (!consts(k, cs)) return;
        // predict this run from its start and compare
        float t44[kMaxEntries], t48[kMaxEntries];
        for (uint32_t e = 0; e < k.n; e++) {
            const uint8_t* t = run_.tank[e] ? run_.before[e] : p.env;
            t44[e] = load<float>(t + 0x44), t48[e] = load<float>(t + 0x48);
        }
        blends(cs, t44, t48, p.env);
        for (uint32_t e = 0; e < k.n; e++) {
            if (!run_.tank[e]) continue;
            if (memcmp(run_.tank[e] + 0x44, &t44[e], 4) || memcmp(run_.tank[e] + 0x48, &t48[e], 4)) {
                c.refused++;
                return;
            }
        }
        p.consts = cs;
        p.stable_fv = fv_;
        c.entered++;
    }
};

} // namespace breach_replay
