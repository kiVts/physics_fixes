#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <algorithm>
#include <atomic>
#include <utility>
#include <vector>

#include "breach_flow_code.h"

namespace breach_flow {

constexpr size_t kTank = 0x4c;
constexpr size_t kTankWaterMark = 4, kTankWaterMark2 = 0x24, kTankPollution = 0x20;
constexpr uint32_t kWaterMark = 0xc4fa0000u /* -2000.0f */, kWaterMark2 = 0x41a00000u /* 20.0f */;

using Env_t = void(__fastcall*)(uint64_t ocean, uint64_t weather, uint64_t world, uint64_t pollution, const double* point,
                                uint8_t** out_tank, float* out_factor, uint64_t compartment, uint8_t* tank);
using Ray_t = double*(__fastcall*)(uint64_t ocean, double* out_pos, const double* point, float* out_normal, float* out_height);
using Poll_t = float(__fastcall*)(uint64_t pollution, const double* point);

using Query_t = void(__fastcall*)(uint8_t* out1, uint8_t* tank, const double* point, float height, float y, float a6,
                                  float pollution_value, uint64_t weather, uint64_t pollution);
constexpr size_t kQueryTank = 0x50, kQueryOut = 0x29, kQueryOutTank = 8, kQueryWaterMark = 0x24, kQueryPollution = 0x20;
constexpr uint32_t kQueryWater = 0x44fa0000u; // 2000.0f

struct Fns {
    Env_t env = nullptr;
    Ray_t ray = nullptr;
    Poll_t poll = nullptr;
    Query_t query = nullptr; // 1.15.28 on (then env is null)
    float query_scale = 0;   // the factor the query applies to the pollution read (kQueryScale's mulss operand)
};

struct Counters {
    uint64_t scopes = 0;
    uint64_t env_asked = 0;    // queries asked inside a scope
    uint64_t env_memo = 0;     // ... answered from the memo
    uint64_t env_reread = 0;   // pollution re-reads (under-water answers)
    uint64_t ray_asked = 0, ray_memo = 0;
    uint64_t verified = 0, different = 0;
    void add(const Counters& o)
    {
        scopes += o.scopes, env_asked += o.env_asked, env_memo += o.env_memo, env_reread += o.env_reread;
        ray_asked += o.ray_asked, ray_memo += o.ray_memo, verified += o.verified, different += o.different;
    }
};

template <typename T> inline T load(const void* p)
{
    T v;
    memcpy(&v, p, sizeof v);
    return v;
}

class Memo {
public:
    static constexpr uint32_t kSlots = 512, kProbes = 8; // ~140 KB per thread that runs the flow

    void begin()
    {
        gen_++;
        c.scopes++;
    }

    // verify_every: 0 never; N: every Nth answer from the memo is also computed by the game into scratch memory and
    // compared (the game's result is what the caller gets then). A difference calls *different (once per difference)
    // and the answer given is the game's.
    uint32_t verify_every = 0;
    void (*different)(const char* what, const double* point) = nullptr;
    Counters c;

    void env(const Fns& f, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, const double* point, uint8_t** out_tank,
             float* out_factor, uint64_t a8, uint8_t* tank)
    {
        c.env_asked++;
        if (a8 != 0) { // the query just points at the compartment's own tank: nothing to remember
            f.env(a1, a2, a3, a4, point, out_tank, out_factor, a8, tank);
            return;
        }
        Slot* s = find(point);
        if (s && s->env_ok && s->a[0] == a1 && s->a[1] == a2 && s->a[2] == a3 && s->a[3] == a4 &&
            !memcmp(s->tank_in, tank, kTank)) {
            bool same = true;
            if (water(s->tank_out)) {
                c.env_reread++;
                alignas(16) double p[3];
                memcpy(p, point, sizeof p);
                const float now = f.poll(a4, p);
                same = load<uint32_t>(&now) == load<uint32_t>(s->tank_out + kTankPollution);
            }
            if (same) {
                if (verify_due()) {
                    alignas(16) uint8_t t[kTank];
                    memcpy(t, tank, kTank);
                    uint8_t* tp = nullptr;
                    float fac = 0;
                    f.env(a1, a2, a3, a4, point, &tp, &fac, 0, t);
                    c.verified++;
                    if (tp != t || load<uint32_t>(&fac) != s->factor || memcmp(t, s->tank_out, kTank)) {
                        c.different++;
                        if (different) different("environment query", point);
                        memcpy(tank, t, kTank);
                        *out_tank = tank;
                        *out_factor = fac;
                        s->env_ok = false;
                        return;
                    }
                }
                memcpy(tank, s->tank_out, kTank);
                *out_tank = tank;
                memcpy(out_factor, &s->factor, 4);
                c.env_memo++;
                return;
            }
        }
        alignas(16) uint8_t in[kTank];
        memcpy(in, tank, kTank);
        f.env(a1, a2, a3, a4, point, out_tank, out_factor, a8, tank);
        if (*out_tank != tank) return; // not the shape answered here: don't remember
        if (!s) s = claim(point);
        s->a[0] = a1, s->a[1] = a2, s->a[2] = a3, s->a[3] = a4;
        memcpy(s->tank_in, in, kTank);
        memcpy(s->tank_out, tank, kTank);
        memcpy(&s->factor, out_factor, 4);
        s->env_ok = true;
    }

    void query(const Fns& f, uint8_t* out1, uint8_t* tank, const double* point, float h, float y, float a6, float pv,
               uint64_t weather, uint64_t pollution)
    {
        c.env_asked++;
        const uint32_t in[4] = {load<uint32_t>(&h), load<uint32_t>(&y), load<uint32_t>(&a6), load<uint32_t>(&pv)};
        Slot* s = find(point);
        if (s && s->q_ok && !memcmp(s->q_in, in, sizeof in) && s->a[0] == weather && s->a[1] == pollution &&
            !memcmp(s->tank_in, tank, kQueryTank)) {
            bool same = true;
            if (load<uint32_t>(s->tank_out + kQueryWaterMark) == kQueryWater) {
                c.env_reread++;
                alignas(16) double p[3];
                memcpy(p, point, sizeof p);
                const float now = f.poll(pollution, p) * f.query_scale; // mulss, as the query does
                same = load<uint32_t>(&now) == load<uint32_t>(s->tank_out + kQueryPollution);
            }
            if (same) {
                if (verify_due()) {
                    alignas(16) uint8_t t[kQueryTank], o[kQueryOut + 7];
                    memcpy(t, tank, kQueryTank);
                    f.query(o, t, point, h, y, a6, pv, weather, pollution);
                    c.verified++;
                    if (memcmp(t, s->tank_out, kQueryTank) || memcmp(o, s->out1, kQueryOutTank) ||
                        memcmp(o + kQueryOutTank + 8, s->out1 + kQueryOutTank + 8, kQueryOut - kQueryOutTank - 8) ||
                        (load<uint8_t*>(o + kQueryOutTank) == t) != s->out1_tank) {
                        c.different++;
                        if (different) different("outside query", point);
                        s->q_ok = false;
                        f.query(out1, tank, point, h, y, a6, pv, weather, pollution); // the game's own answer
                        return;
                    }
                }
                memcpy(tank, s->tank_out, kQueryTank);
                memcpy(out1, s->out1, kQueryOut);
                if (s->out1_tank) memcpy(out1 + kQueryOutTank, &tank, 8);
                c.env_memo++;
                return;
            }
        }
        alignas(16) uint8_t before[kQueryTank];
        memcpy(before, tank, kQueryTank);
        f.query(out1, tank, point, h, y, a6, pv, weather, pollution);
        if (!s) s = claim(point);
        memcpy(s->q_in, in, sizeof in);
        s->a[0] = weather, s->a[1] = pollution;
        memcpy(s->tank_in, before, kQueryTank);
        memcpy(s->tank_out, tank, kQueryTank);
        memcpy(s->out1, out1, kQueryOut);
        s->out1_tank = load<uint8_t*>(out1 + kQueryOutTank) == tank;
        s->q_ok = true;
    }

    double* ray(const Fns& f, uint64_t ocean, double* out_pos, const double* point, float* out_normal, float* out_height)
    {
        c.ray_asked++;
        Slot* s = find(point);
        if (s && s->ray_ok && s->ocean == ocean) {
            if (verify_due()) {
                alignas(16) double p[3];
                float n[3], h;
                double* r = f.ray(ocean, p, point, n, &h);
                c.verified++;
                if (r != p || memcmp(p, s->pos, sizeof p) || memcmp(n, s->normal, sizeof n) || memcmp(&h, &s->height, 4)) {
                    c.different++;
                    if (different) different("wave ray", point);
                    memcpy(out_pos, p, sizeof p);
                    memcpy(out_normal, n, sizeof n);
                    memcpy(out_height, &h, 4);
                    s->ray_ok = false;
                    return out_pos;
                }
            }
            memcpy(out_pos, s->pos, sizeof s->pos);
            memcpy(out_normal, s->normal, sizeof s->normal);
            memcpy(out_height, &s->height, 4);
            c.ray_memo++;
            return out_pos;
        }
        double* r = f.ray(ocean, out_pos, point, out_normal, out_height);
        if (r != out_pos) return r; // not the shape answered here
        if (!s) s = claim(point);
        s->ocean = ocean;
        memcpy(s->pos, out_pos, sizeof s->pos);
        memcpy(s->normal, out_normal, sizeof s->normal);
        memcpy(&s->height, out_height, 4);
        s->ray_ok = true;
        return r;
    }

    static bool water(const uint8_t* tank_out)
    {
        return load<uint32_t>(tank_out + kTankWaterMark) == kWaterMark && load<uint32_t>(tank_out + kTankWaterMark2) == kWaterMark2;
    }

private:
    struct Slot {
        uint64_t gen = 0; // scope that filled it (0: never)
        uint64_t key[3] = {};
        bool env_ok = false, ray_ok = false, q_ok = false, out1_tank = false;
        uint64_t a[4] = {};
        uint32_t q_in[4] = {};             // the query's four floats (1.15.28 on)
        uint8_t tank_in[kQueryTank] = {};  // kTank bytes for the old query, kQueryTank for the new one
        uint8_t tank_out[kQueryTank] = {};
        uint8_t out1[kQueryOut] = {};
        uint32_t factor = 0;
        uint64_t ocean = 0;
        double pos[3] = {};
        float normal[3] = {}, height = 0;
    };
    Slot slots_[kSlots];
    uint64_t gen_ = 0;
    uint64_t verify_count_ = 0;

    bool verify_due()
    {
        return verify_every && ++verify_count_ % verify_every == 0;
    }

    static uint32_t hash(const uint64_t k[3])
    {
        uint64_t h = k[0] * 0x9e3779b97f4a7c15ull;
        h ^= (k[1] + (h >> 29)) * 0xc2b2ae3d27d4eb4full;
        h ^= (k[2] + (h >> 31)) * 0x165667b19e3779f9ull;
        h ^= h >> 32;
        return static_cast<uint32_t>(h);
    }

    // The slot holding this point in this scope, or nullptr.
    Slot* find(const double* point)
    {
        uint64_t k[3];
        memcpy(k, point, sizeof k);
        const uint32_t h = hash(k);
        for (uint32_t i = 0; i < kProbes; i++) {
            Slot& s = slots_[(h + i) & (kSlots - 1)];
            if (s.gen != gen_) return nullptr; // probing stops at the first slot not used in this scope
            if (s.key[0] == k[0] && s.key[1] == k[1] && s.key[2] == k[2]) return &s;
        }
        return nullptr;
    }

    // A slot for a point find() didn't see: the first one not used in this scope, else (all probed in use) the first.
    Slot* claim(const double* point)
    {
        uint64_t k[3];
        memcpy(k, point, sizeof k);
        const uint32_t h = hash(k);
        Slot* s = &slots_[h & (kSlots - 1)];
        for (uint32_t i = 0; i < kProbes; i++) {
            Slot& t = slots_[(h + i) & (kSlots - 1)];
            if (t.gen != gen_) {
                s = &t;
                break;
            }
        }
        s->gen = gen_;
        memcpy(s->key, k, sizeof k);
        s->env_ok = s->ray_ok = s->q_ok = false;
        return s;
    }
};

// --- the code ----------------------------------------------------------------------------------------------------
// A "??"-masked byte pattern (breach_flow_code.h) parsed once.
struct Pattern {
    uint8_t byte[0xc00];
    bool keep[0xc00];
    size_t len = 0;
    bool parse(const char* s, size_t want)
    {
        len = 0;
        while (*s) {
            if (*s == ' ') {
                s++;
                continue;
            }
            if (!s[1] || len >= sizeof byte) return false;
            if (s[0] == '?') {
                keep[len] = false, byte[len] = 0;
            } else {
                auto nib = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
                keep[len] = true, byte[len] = static_cast<uint8_t>(nib(s[0]) << 4 | nib(s[1]));
            }
            len++;
            s += 2;
        }
        return len == want;
    }
    bool match(const uint8_t* p) const
    {
        for (size_t i = 0; i < len; i++)
            if (keep[i] && p[i] != byte[i]) return false;
        return true;
    }
};

inline uintptr_t call_target(const uint8_t* code, uintptr_t at, size_t off)
{
    return at + off + 5 + static_cast<intptr_t>(load<int32_t>(code + off + 1));
}

struct Sites {
    size_t env_call = 0, ray_call = 0;
    uintptr_t env = 0, ray = 0, poll = 0;
};

template <typename Read>
inline bool find_sites(const uint8_t* flow, uintptr_t at, size_t n, Read read, const Pattern& env, const Pattern& ray,
                       size_t env_ray_call, size_t env_poll_call, Sites* out)
{
    Sites s;
    size_t envs = 0;
    for (size_t i = 0; i + 5 <= n; i++) {
        if (flow[i] != 0xE8) continue;
        const uintptr_t t = call_target(flow, at, i);
        if (t == s.env && s.env) {
            envs++;
            continue;
        }
        const uint8_t* p = read(t, env.len);
        if (!p || !env.match(p)) continue;
        if (s.env) return false; // two different functions look like the query
        s.env = t, s.env_call = i, envs++;
    }
    if (envs != 1) return false;
    const uint8_t* e = read(s.env, env.len);
    if (!e || e[env_ray_call] != 0xE8 || e[env_poll_call] != 0xE8) return false;
    s.ray = call_target(e, s.env, env_ray_call);
    s.poll = call_target(e, s.env, env_poll_call);
    const uint8_t* r = read(s.ray, ray.len);
    if (!r || !ray.match(r)) return false;
    size_t rays = 0;
    for (size_t i = 0; i + 5 <= n; i++)
        if (flow[i] == 0xE8 && call_target(flow, at, i) == s.ray) rays++, s.ray_call = i;
    if (rays != 1) return false;
    *out = s;
    return true;
}

// 1.15.28 on: the outside query and the wave ray in the breach flow (n bytes at `at`): the query is the only call target
// matching query (exactly one call to it), its second call (query_poll_call) the pollution read; the ray is the only call
// target matching ray, called exactly once, before the query.
struct QuerySites {
    size_t query_call = 0, ray_call = 0;
    uintptr_t query = 0, ray = 0, poll = 0;
};
template <typename Read>
inline bool find_query_sites(const uint8_t* flow, uintptr_t at, size_t n, Read read, const Pattern& query,
                             const Pattern& ray, size_t query_poll_call, QuerySites* out)
{
    QuerySites s;
    size_t queries = 0, rays = 0;
    for (size_t i = 0; i + 5 <= n; i++) {
        if (flow[i] != 0xE8) continue;
        const uintptr_t t = call_target(flow, at, i);
        if (s.query && t == s.query) {
            queries++;
            continue;
        }
        if (s.ray && t == s.ray) {
            rays++;
            continue;
        }
        if (const uint8_t* p = read(t, query.len); p && query.match(p)) {
            if (s.query) return false; // two different functions look like the query
            s.query = t, s.query_call = i, queries++;
        } else if (const uint8_t* r = read(t, ray.len); r && ray.match(r)) {
            if (s.ray) return false;
            s.ray = t, s.ray_call = i, rays++;
        }
    }
    if (queries != 1 || rays != 1 || s.ray_call > s.query_call) return false;
    const uint8_t* q = read(s.query, query.len);
    if (!q || q[query_poll_call] != 0xE8) return false;
    s.poll = call_target(q, s.query, query_poll_call);
    *out = s;
    return true;
}

// The scale the query applies to the pollution read: the float operand of its "mulss xmm0, [rip + d]" at off.
template <typename Read> inline bool query_scale(const uint8_t* q, uintptr_t at, size_t off, Read read, float* out)
{
    if (memcmp(q + off, "\xF3\x0F\x59\x05", 4)) return false;
    const uint8_t* v = read(at + off + 8 + static_cast<intptr_t>(load<int32_t>(q + off + 4)), 4);
    if (!v) return false;
    *out = load<float>(v);
    return *out == *out && *out > 0; // a positive number
}

// The thunk an E8 site is pointed at: jmp [rip] to the handler (a normal function with the callee's signature, so the
// stack arguments are where the callee expects them).
constexpr size_t kThunkSize = 16;
inline void build_thunk(uint8_t* out, uint64_t handler)
{
    static const uint8_t code[] = {0xFF, 0x25, 0, 0, 0, 0}; // jmp [rip + 0]
    memcpy(out, code, sizeof code);
    memcpy(out + 6, &handler, 8);
    out[14] = out[15] = 0xCC;
}

constexpr size_t kGroupBox = 0x24, kEntryCompartment = 0x18, kCompartments = 0xf80, kTankAt = 0x30;
constexpr size_t kTankBlend = 0x44;
constexpr size_t kTankBytes = 0x4c;
constexpr uint32_t kMaxEntries = 8;  // groups with more entries always run

struct RingView {
    const uint8_t* data;
    uint32_t cap, first, count;
};
inline RingView ring_at(const uint8_t* p)
{
    return {load<const uint8_t*>(p), load<uint32_t>(p + 8), load<uint32_t>(p + 0xc), load<uint32_t>(p + 0x10)};
}
inline const uint8_t* ring_ptr(const RingView& r, uint32_t i)
{
    return load<const uint8_t*>(r.data + size_t((r.first + i) % r.cap) * 8); // the game's (first + i) % cap, 32 bits
}

struct SkipCounters {
    uint64_t groups = 0, skipped = 0, capped = 0, settled = 0, noop_runs = 0, verified = 0, different = 0;
    void add(const SkipCounters& o)
    {
        groups += o.groups, skipped += o.skipped, capped += o.capped, settled += o.settled, noop_runs += o.noop_runs, verified += o.verified,
            different += o.different;
    }
};

inline std::atomic<bool> g_replay_on{false};
// breach_skip.cpp's incremental cleanup check: forget a body whose groups the replay freed or moved
inline std::atomic<void (*)(const uint8_t* body)> g_cleanup_forget{nullptr};
inline thread_local const uint8_t* t_cleanup_body = nullptr;
inline thread_local int64_t t_cleanup_start = -2;

class GroupSkip {
public:
    static constexpr uint32_t kUnknown = 0xffffffffu;
    uint32_t verify_every = 0;
    // Not exact (a gameplay change, [breach_flow] max_copies=K; merge=1 is K = 1): of the copies of a group (same box,
    // same entry list) in one call at most K run, whatever the rest would have done (exact no-op copies are skipped
    // first and don't count); a breach hit many times at one spot then lets fluid through at most K times per tick.
    uint32_t max_copies = 0;
    bool settle = false;
    void (*different)(const char* what, const double* point) = nullptr;
    SkipCounters c;

    void begin(const uint8_t* body, size_t groups_off)
    {
        body_ = body, groups_off_ = groups_off;
        version_ = 1, settle_version_ = 1, scan_ = 0;
        run_.active = false;
        prepared_ = false;
        t_cleanup_body = nullptr, t_cleanup_start = -2;
    }
    void end()
    {
        finish();
        if (cache_) cache_->busy.store(false, std::memory_order_release), cache_ = nullptr;
    }

    // At the group loop's head, group `index` next. true: skip it; then, with slot (the loop's index variable), the
    // groups after it that would be skipped too are passed over at once (*slot = the last of them; the loop's tail
    // increments it).
    bool head(uint32_t index, Poll_t poll, uint32_t* slot = nullptr)
    {
        finish();
        if (!prepared_) prepare();
        c.groups++;
        const uint32_t sid = index < cache_->sig_of.size() ? cache_->sig_of[index] : kUnknown;
        int d = decide(sid, poll);
        if (d == 1 && (force_verify_ || verify_due())) d = 0, verifying_ = true;
        force_verify_ = false;
        if (d) {
            count(d);
            if (slot) {
                const uint32_t n = static_cast<uint32_t>(cache_->sig_of.size());
                uint32_t j = index + 1;
                scan_++;
                for (; j < n; j++) {
                    const int e = decide(cache_->sig_of[j], poll);
                    if (!e) break;
                    if (e == 1 && verify_due()) {
                        force_verify_ = true;
                        break;
                    }
                    c.groups++;
                    count(e);
                }
                *slot = j - 1;
            }
            return true;
        }
        if (sid == kUnknown) { // not a shape remembered here: it runs, and counts as a change (its tanks aren't watched)
            run_ = Run{};
            run_.active = true, run_.unknown = true;
            verifying_ = false;
            return false;
        }
        Rec& r = rec(sid);
        if (max_copies) r.runs++;
        start(sid, verifying_);
        verifying_ = false;
        return false;
    }

    // The query answered for the running group (after the call: the tank as the game filled it).
    void env_seen(const double* point, uint64_t a4, const uint8_t* tank_out)
    {
        if (!run_.active) return;
        run_.env = true;
        memcpy(run_.point, point, sizeof run_.point);
        run_.a4 = a4;
        run_.water = Memo::water(tank_out);
        run_.poll = load<uint32_t>(tank_out + kTankPollution);
    }
    // The running group calls the pollution add.
    void polluted() { run_.polluted = true; }

    static void forget_all()
    {
        for (size_t i = 0; i < kBodies; i++) bodies()[i].reset(nullptr);
    }

private:
    struct Sig {
        int32_t box[6];
        uint32_t n;
        uint32_t idx[kMaxEntries];
    };
    // Per body, kept between calls: every group's signature id (groups never change but by the cleanup).
    struct Body {
        std::atomic<bool> busy{false};
        const uint8_t* body = nullptr;
        const uint8_t* data = nullptr; // the group ring as seen
        uint32_t cap = 0, first = 0;
        std::vector<const uint8_t*> groups;
        std::vector<std::pair<const uint8_t*, uint32_t>> entries; // per group: its entry ring's data and count
        std::vector<uint32_t> sig_of;
        std::vector<Sig> sigs;
        std::vector<uint32_t> table; // sig id + 1 by hash, 0 = free
        void reset(const uint8_t* b)
        {
            body = b, data = nullptr, cap = first = 0;
            groups.clear(), entries.clear(), sig_of.clear(), sigs.clear(), table.clear();
        }
    };
    static constexpr size_t kBodies = 1024;
    static Body* bodies()
    {
        static Body b[kBodies];
        return b;
    }

    struct Rec {
        uint64_t gen = 0;
        uint64_t noop_version = 0;
        uint64_t settled_version = 0;
        uint32_t runs = 0;            // copies run in this call (max_copies)
        bool water = false;
        double point[3] = {};
        uint64_t a4 = 0;
        uint32_t poll = 0;
        uint64_t scan = 0;
        bool scan_same = false;
    };
    struct Run {
        bool active = false, verifying = false, env = false, polluted = false, water = false, unknown = false;
        uint32_t sid = kUnknown;
        uint32_t n_tanks = 0;
        uint8_t* tank[kMaxEntries] = {};
        uint8_t before[kMaxEntries][kTankBytes] = {};
        double point[3] = {};
        uint64_t a4 = 0;
        uint32_t poll = 0;
    };
    const uint8_t* body_ = nullptr;
    size_t groups_off_ = 0;
    uint64_t gen_ = 0, version_ = 1, settle_version_ = 1, verify_count_ = 0, scan_ = 0;
    bool prepared_ = false, force_verify_ = false, verifying_ = false;
    Body* cache_ = nullptr;
    Run run_;
    std::vector<Rec> recs_;

    bool verify_due() { return verify_every && ++verify_count_ % verify_every == 0; }

    void count(int d)
    {
        if (d == 1) c.skipped++;
        else if (d == 2) c.settled++;
        else c.capped++;
    }

    Rec& rec(uint32_t sid)
    {
        if (recs_.size() <= sid) recs_.resize(sid + 1);
        Rec& r = recs_[sid];
        if (r.gen != gen_) r = Rec{}, r.gen = gen_;
        return r;
    }

    bool water_ok(Rec& r, Poll_t poll)
    {
        if (!r.water) return true;
        if (r.scan == scan_ && scan_) return r.scan_same;
        alignas(16) double p[3];
        memcpy(p, r.point, sizeof p);
        const float now = poll(r.a4, p);
        r.scan = scan_;
        r.scan_same = load<uint32_t>(&now) == r.poll;
        return r.scan_same;
    }

    // 0 run, 1 skip: its copy changed nothing (exact), 2 skip: settled (settle=1), 3 skip: over max_copies
    int decide(uint32_t sid, Poll_t poll)
    {
        if (sid == kUnknown) return 0;
        Rec& r = rec(sid);
        if (r.noop_version == version_ && water_ok(r, poll)) return 1;
        if (settle && r.settled_version == settle_version_ && water_ok(r, poll)) return 2;
        if (max_copies && r.runs >= max_copies) return 3;
        return 0;
    }

    static uint32_t hash(const Sig& s)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        const auto* p = reinterpret_cast<const uint8_t*>(&s);
        for (size_t i = 0; i < sizeof s; i++) h = (h ^ p[i]) * 0x100000001b3ull;
        return static_cast<uint32_t>(h ^ (h >> 32));
    }

    uint32_t intern(Body& b, const Sig& s)
    {
        if (b.table.empty() || (b.sigs.size() + 1) * 2 > b.table.size()) {
            b.table.assign(b.table.empty() ? 64 : b.table.size() * 2, 0);
            for (uint32_t i = 0; i < b.sigs.size(); i++) {
                size_t k = hash(b.sigs[i]) & (b.table.size() - 1);
                while (b.table[k]) k = (k + 1) & (b.table.size() - 1);
                b.table[k] = i + 1;
            }
        }
        size_t k = hash(s) & (b.table.size() - 1);
        while (b.table[k]) {
            if (!memcmp(&b.sigs[b.table[k] - 1], &s, sizeof s)) return b.table[k] - 1;
            k = (k + 1) & (b.table.size() - 1);
        }
        b.sigs.push_back(s);
        b.table[k] = static_cast<uint32_t>(b.sigs.size());
        return static_cast<uint32_t>(b.sigs.size() - 1);
    }

    // The body's signature ids, brought up to date: groups the cleanup may have changed (from its start index on; all
    // of them when unknown) and the groups added since are read again; the rest only have their pointer compared.
    void prepare()
    {
        prepared_ = true;
        gen_++;
        const size_t h = (reinterpret_cast<uintptr_t>(body_) >> 4) * 0x9e3779b97f4a7c15ull >> 54;
        Body& b = bodies()[h & (kBodies - 1)];
        bool expected = false;
        while (!b.busy.compare_exchange_weak(expected, true, std::memory_order_acquire)) expected = false;
        cache_ = &b;
        if (b.body != body_) b.reset(body_);
        const RingView g = ring_at(body_ + groups_off_);
        uint32_t keep = static_cast<uint32_t>(b.groups.size());
        if (g.data != b.data || g.cap != b.cap || g.first != b.first || g.count < keep || !g.cap) keep = 0;
        const bool known = t_cleanup_body == body_ && t_cleanup_start >= -1;
        if (known && t_cleanup_start >= 0) keep = std::min<uint32_t>(keep, static_cast<uint32_t>(t_cleanup_start));
        uint32_t gi = g.cap ? g.first % g.cap : 0;
        for (uint32_t i = 0; i < keep; i++) {
            const uint8_t* grp = load<const uint8_t*>(g.data + size_t(gi) * 8);
            if (grp != b.groups[i]) {
                keep = i;
                break;
            }
            if (!known) { // the cleanup may have changed any group: its entry ring too
                const RingView e = ring_at(grp);
                if (e.data != b.entries[i].first || e.count != b.entries[i].second) {
                    keep = i;
                    break;
                }
            }
            if (++gi == g.cap) gi = 0;
        }
        b.groups.resize(keep), b.entries.resize(keep), b.sig_of.resize(keep);
        b.data = g.data, b.cap = g.cap, b.first = g.first;
        gi = g.cap ? (g.first + keep) % g.cap : 0;
        for (uint32_t i = keep; i < g.count; i++) {
            const uint8_t* grp = load<const uint8_t*>(g.data + size_t(gi) * 8);
            const RingView e = ring_at(grp);
            b.groups.push_back(grp);
            b.entries.emplace_back(e.data, e.count);
            Sig s{};
            memcpy(s.box, grp + kGroupBox, sizeof s.box);
            if (!e.cap || e.count > kMaxEntries) {
                b.sig_of.push_back(kUnknown);
            } else {
                s.n = e.count;
                for (uint32_t k = 0; k < e.count; k++) s.idx[k] = load<uint32_t>(ring_ptr(e, k) + kEntryCompartment);
                b.sig_of.push_back(intern(b, s));
            }
            if (++gi == g.cap) gi = 0;
        }
    }

    // Snapshot the group's tanks before it runs.
    void start(uint32_t sid, bool verifying)
    {
        const Sig& s = cache_->sigs[sid];
        run_ = Run{};
        run_.active = true, run_.verifying = verifying, run_.sid = sid;
        const RingView comps = ring_at(body_ + kCompartments);
        for (uint32_t e = 0; e < s.n; e++) {
            if (s.idx[e] >= comps.count || !comps.cap) continue; // the outside: the query's tank on the stack
            uint8_t* t = const_cast<uint8_t*>(ring_ptr(comps, s.idx[e])) + kTankAt;
            run_.tank[run_.n_tanks] = t;
            memcpy(run_.before[run_.n_tanks], t, kTankBytes);
            run_.n_tanks++;
        }
    }

    // The previous group finished: did it change anything?
    void finish()
    {
        if (!run_.active) return;
        run_.active = false;
        bool unchanged = !run_.polluted && !run_.unknown;
        for (uint32_t i = 0; unchanged && i < run_.n_tanks; i++) unchanged = !memcmp(run_.before[i], run_.tank[i], kTankBytes);
        bool fluids = !run_.polluted && !run_.unknown;
        for (uint32_t i = 0; fluids && i < run_.n_tanks; i++) fluids = !memcmp(run_.before[i], run_.tank[i], kTankBlend);
        if (run_.verifying) {
            c.verified++;
            if (!unchanged) {
                c.different++;
                if (different) different("skipped breach group", run_.point);
            }
        }
        if (!fluids) settle_version_++;
        if (!unchanged) version_++; // everything recorded so far is stale
        else c.noop_runs++;
        if (run_.sid == kUnknown || !run_.env) return;
        Rec& r = rec(run_.sid);
        if (unchanged) r.noop_version = version_;
        if (fluids) r.settled_version = settle_version_;
        r.water = run_.water;
        memcpy(r.point, run_.point, sizeof r.point);
        r.a4 = run_.a4;
        r.poll = run_.poll;
        r.scan = 0;
    }
};

constexpr size_t kHeadStubSize = 96;
inline size_t build_head_stub(uint8_t* out, uint64_t fn, uint8_t idx, const uint8_t* head, size_t head_len, uint64_t resume,
                              uint64_t tail)
{
    uint8_t* p = out;
    auto emit = [&](std::initializer_list<uint8_t> b) {
        for (uint8_t x : b) *p++ = x;
    };
    emit({0x4C, 0x89, 0xE9});                     // mov rcx, r13
    emit({0x8B, 0x54, 0x24, idx});                // mov edx, [rsp + idx]
    emit({0x4C, 0x8D, 0x44, 0x24, idx});
    emit({0x48, 0x83, 0xEC, 0x20});               // sub rsp, 0x20
    emit({0x48, 0xB8});                           // mov rax, fn
    memcpy(p, &fn, 8), p += 8;
    emit({0xFF, 0xD0});                           // call rax
    emit({0x48, 0x83, 0xC4, 0x20});               // add rsp, 0x20
    emit({0x84, 0xC0});                           // test al, al
    emit({0x75, static_cast<uint8_t>(head_len + 14)}); // jnz skip (over the head and its jmp [rip], dq)
    memcpy(p, head, head_len), p += head_len;     // the head's instructions
    emit({0xFF, 0x25, 0, 0, 0, 0});               // jmp [rip] -> resume
    memcpy(p, &resume, 8), p += 8;
    emit({0xFF, 0x25, 0, 0, 0, 0});               // skip: jmp [rip] -> tail
    memcpy(p, &tail, 8), p += 8;
    return static_cast<size_t>(p - out);
}

// FNV-1a over a flow loop as breach_flow_code.h's shapes describe it (fn: the function's code at fn_rva in the image).
inline uint64_t shape_hash(const uint8_t* fn, uint32_t fn_rva, const breach_flow_code::FlowShape& s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t span = 0, rel = 0;
    for (uint32_t o = s.start; o < s.start + s.len; o++) {
        uint8_t b = fn[o];
        while (span < s.n_spans && o >= s.spans[2 * span] + s.spans[2 * span + 1]) span++;
        if (span < s.n_spans && o >= s.spans[2 * span]) b = 0;
        while (rel < s.n_rel && o >= s.rel[rel] + 4) rel++;
        if (rel < s.n_rel && o >= s.rel[rel]) {
            const uint32_t v = load<uint32_t>(fn + s.rel[rel]) - fn_rva;
            b = static_cast<uint8_t>(v >> (8 * (o - s.rel[rel])));
        }
        h = (h ^ b) * 0x100000001b3ull;
    }
    return h;
}

// The cleanup loop [cont, flow) as one of breach_flow_code.h's cleanup shapes (breach_skip's incremental start).
inline const breach_flow_code::CleanupShape* match_cleanup(const uint8_t* fn, size_t cont, size_t flow)
{
    for (const auto& s : breach_flow_code::kCleanupShapes) {
        if (s.cont != cont || s.cont + s.len != flow) continue;
        uint64_t h = 0xcbf29ce484222325ull;
        uint32_t span = 0;
        for (uint32_t o = s.cont; o < s.cont + s.len; o++) {
            uint8_t b = fn[o];
            while (span < s.n_spans && o >= s.spans[2 * span] + s.spans[2 * span + 1]) span++;
            if (span < s.n_spans && o >= s.spans[2 * span]) b = 0;
            h = (h ^ b) * 0x100000001b3ull;
        }
        if (h == s.hash) return &s;
    }
    return nullptr;
}

inline const breach_flow_code::FlowShape* match_shape(const uint8_t* fn, uint32_t fn_rva, size_t fn_len)
{
    for (const auto& s : breach_flow_code::kShapes)
        if (s.start + s.len == fn_len && shape_hash(fn, fn_rva, s) == s.hash) return &s;
    return nullptr;
}

} // namespace breach_flow
