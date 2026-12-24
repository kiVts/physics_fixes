
#include "damage_settings.h"
#include "breach_flow.h"
#include "breach_flow_code.h"
#include "breach_pairs_check.h"
#include "breach_pairs_code.h"
#include "breach_pairs_loop.h"
#include "breach_replay.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

constexpr uintptr_t kBreachFlow = 0x14049cbc0;
constexpr uintptr_t kGroupClear = 0x1408b8840;
constexpr int kDefaultReplay = 1;

using Flow_t = void(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
Flow_t o_flow = nullptr;
breach_flow::Fns g_fns;
uint32_t g_verify_every = 0;
uint32_t g_count = 0;
std::atomic<bool> g_off{false};      // the memo
std::atomic<bool> g_skip_off{true};  // the group skip (on once installed)

constexpr int kDefaultSettle = 0;
bool g_settle = false; // [breach_flow] settle=1 (gameplay change; max_copies caps the group list in breach_skip.cpp)
using PollAdd_t = void(__fastcall*)(uint64_t, const double*, float, uint32_t);
PollAdd_t g_poll_add = nullptr;      // the pollution add the flow loop calls
size_t g_groups_off = 0;

struct Thread {
    breach_flow::Memo memo;
    breach_flow::GroupSkip skip;
    breach_replay::Engine replay;
    breach_pairs::Loop pairs;
    uint32_t pairs_turn = 0, pairs_large = 0;
    bool replaying = false; // this scope's groups go through the replay
    int depth = 0;
};

breach_replay::Fns g_replay_fns;
std::atomic<bool> g_replay_ready{false};    // installed: every scope replays
std::atomic<bool> g_replay_diff{false};     // a replayed copy differed: copies all run (still kept once per kind)
uint32_t g_max_copies = 0;                  // [breach_flow] max_copies (the replay's emergency valve)
breach_replay::Counters g_replay_total;     // under g_lock
using Clear_t = void(__fastcall*)(void*);
Clear_t o_clear = nullptr;
using Mix_t = void(__fastcall*)(float fac, uint8_t* src, uint8_t* dst, uint32_t mask);
Mix_t g_mix = nullptr;
thread_local Thread* t_state = nullptr;
thread_local bool t_active = false;

breach_pairs::Loop::Game g_pairs;       // the game's pair loop and pollution add, their constants
std::atomic<bool> g_pairs_on{false};
constexpr uint32_t kPairsCheck = 256;
uint32_t g_pairs_check = kPairsCheck;   // [breach_flow] pairs_check
breach_pairs::Counts g_pairs_total;     // under g_lock
thread_local std::vector<breach_pairs::Added>* t_trial = nullptr; // the trial at install: spills end here

breach_flow::Counters g_total; // under g_lock
breach_flow::SkipCounters g_skip_total;
uint64_t g_groups = 0, g_max_groups = 0, g_bodies = 0;
SRWLOCK g_lock = SRWLOCK_INIT;
ULONGLONG g_last_log = 0;

void on_different(const char* what, const double* p)
{
    if (!g_off.exchange(true))
        swlog("breach flow: the %s at (%.3f, %.3f, %.3f) gave a different answer than the memo; memo off for this session "
              "(please report)",
              what, p[0], p[1], p[2]);
}

void on_skip_different(const char* what, const double* p)
{
    if (!g_skip_off.exchange(true))
        swlog("breach flow: a %s at (%.3f, %.3f, %.3f) changed something when run anyway; group skip off for this session "
              "(please report)",
              what, p[0], p[1], p[2]);
}

void on_replay_different(const char* what)
{
    if (!g_replay_diff.exchange(true))
        swlog("breach flow: %s differed from the game's run of the same copy; replay off for this session (every copy "
              "runs; please report)",
              what);
}

std::atomic<uint32_t> g_gave_back{0};
void on_replay_gave_back(const char* why)
{
    const uint32_t n = g_gave_back.fetch_add(1) + 1;
    if (n <= 8)
        swlog("breach flow: %s; this body's groups are the game's again until it is destroyed (please report)%s", why,
              n == 8 ? " (further ones counted in the 5s lines)" : "");
}

void flush(Thread& t, bool body_with_groups, uint32_t groups)
{
    AcquireSRWLockExclusive(&g_lock);
    g_total.add(t.memo.c);
    g_skip_total.add(t.skip.c);
    g_replay_total.add(t.replay.c);
    g_pairs_total.add(t.pairs.c);
    if (body_with_groups) {
        g_bodies++;
        g_groups += groups;
        if (groups > g_max_groups) g_max_groups = groups;
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_last_log >= 5000) {
        if (g_last_log && g_pairs_total.calls) {
            const double s = double(now - g_last_log) / 1000.0;
            LARGE_INTEGER hz;
            QueryPerformanceFrequency(&hz);
            const breach_pairs::Counts& p = g_pairs_total;
            swlog("breach flow 5s: pairs worked out here: %.1f bodies/s, %.0f groups/s (%.0f different boxes), %.0f pairs/s, %.2f side by side, "
                  "%.1f ms/s (%.0f ns a pair); %.1f/s spills, %llu bodies group after group (%llu outsides asked again), %llu worked out twice; %llu bodies left "
                  "to the game's own loop%s%s; %llu bodies (%llu pairs) checked against it, %llu different",
                  p.calls / s, p.groups / s, p.boxes / s, p.pairs / s, p.batches ? double(p.pairs - p.checked_pairs) / p.batches : 0.0,
                  1000.0 * p.ticks / hz.QuadPart / s, p.pairs > p.checked_pairs ? 1e9 * p.ticks / hz.QuadPart / (p.pairs - p.checked_pairs) : 0.0,
                  p.spills / s, static_cast<unsigned long long>(p.ordered), static_cast<unsigned long long>(p.refreshed),
                  static_cast<unsigned long long>(p.again), static_cast<unsigned long long>(p.by_game), p.by_game ? ", the last for " : "", p.by_game ? p.why : "", static_cast<unsigned long long>(p.checked),
                  static_cast<unsigned long long>(p.checked_pairs), static_cast<unsigned long long>(p.different));
        }
        if (g_last_log && g_total.env_asked) {
            const double s = double(now - g_last_log) / 1000.0;
            const breach_flow::Counters& c = g_total;
            swlog("breach flow 5s: %.1f bodies with breach groups/s (%.0f groups each after the cleanup, up to %llu); environment queries "
                  "%.0f/s, %.1f%% from the memo (%.1f%% of those under water: pollution re-read); wave rays %.0f/s, %.1f%% "
                  "from the memo; %.1f queries per body still asked of the game; verified %llu (%llu different)",
                  g_bodies / s, g_bodies ? double(g_groups) / g_bodies : 0.0, static_cast<unsigned long long>(g_max_groups),
                  c.env_asked / s, 100.0 * c.env_memo / c.env_asked, c.env_memo ? 100.0 * c.env_reread / c.env_memo : 0.0,
                  c.ray_asked / s, c.ray_asked ? 100.0 * c.ray_memo / c.ray_asked : 0.0,
                  g_bodies ? double(c.env_asked - c.env_memo) / g_bodies : 0.0, static_cast<unsigned long long>(c.verified),
                  static_cast<unsigned long long>(c.different));
            const breach_flow::SkipCounters& k = g_skip_total;
            if (k.groups)
                swlog("breach flow 5s: groups %.0f/s, %.0f/s run, %.0f/s skipped exactly (their copy changed nothing), "
                      "%.0f/s settled (settle=1: their copy moved no fluid); skips run anyway and compared %llu (%llu "
                      "different)",
                      k.groups / s, (k.groups - k.skipped - k.capped - k.settled) / s, k.skipped / s, k.settled / s,
                      static_cast<unsigned long long>(k.verified), static_cast<unsigned long long>(k.different));
            const breach_replay::Counters& r = g_replay_total;
            if (r.copies) {
                uint64_t bodies = 0, kinds = 0, runs = 0, bytes = 0;
                breach_replay::Engine::footprint(&bodies, &kinds, &runs, &bytes);
                swlog("breach flow 5s: copies %.0f/s: %.0f/s run by the game, %.0f/s replayed (moved no fluid), %.0f/s "
                      "skipped (changed nothing); %.0f/s new copies merged; %.1f kinds and %.1f order runs per body call; "
                      "kept: %llu bodies, %llu kinds, %llu order runs, %.1f KB; under water re-reads %.0f/s; entered %llu, "
                      "refused %llu; checked against the game %llu (%llu different); moves %.0f/s (%llu kept, %llu "
                      "refused); rings shrunk %llu; bodies given back %llu",
                      r.copies / s, r.runs / s, r.replayed / s, r.skipped / s, r.merged / s,
                      r.calls ? double(r.kinds) / r.calls : 0.0, r.calls ? double(r.order_runs) / r.calls : 0.0,
                      static_cast<unsigned long long>(bodies), static_cast<unsigned long long>(kinds),
                      static_cast<unsigned long long>(runs), bytes / 1024.0, r.rereads / s,
                      static_cast<unsigned long long>(r.entered), static_cast<unsigned long long>(r.refused),
                      static_cast<unsigned long long>(r.verified), static_cast<unsigned long long>(r.different),
                      r.moved / s, static_cast<unsigned long long>(r.moves_kept),
                      static_cast<unsigned long long>(r.moves_refused), static_cast<unsigned long long>(r.shrunk),
                      static_cast<unsigned long long>(r.bypassed));
            }
        }
        g_total = {};
        g_skip_total = {};
        g_replay_total = {};
        g_pairs_total = {};
        g_groups = g_max_groups = g_bodies = 0;
        g_last_log = now;
    }
    ReleaseSRWLockExclusive(&g_lock);
    t.memo.c = {};
    t.skip.c = {};
    t.replay.c = {};
    t.pairs.c = {};
}

// The outside query once more, for a group under water after a spill: as the flow would have asked it.
void ask_again(void* with, const breach_pairs::Asked& a, uint8_t* out, uint8_t* tank)
{
    Thread& t = *static_cast<Thread*>(with);
    alignas(16) double point[3];
    memcpy(point, a.point, sizeof point);
    if (g_off.load(std::memory_order_relaxed))
        g_fns.query(out, tank, point, a.height, a.y, a.top, a.value, a.weather, a.grid);
    else
        t.memo.query(g_fns, out, tank, point, a.height, a.y, a.top, a.value, a.weather, a.grid);
}

// The flow has returned: its noted groups' pairs.
void end_pairs(Thread& t, bool check)
{
    LARGE_INTEGER from, to;
    QueryPerformanceCounter(&from);
    const bool same = t.pairs.end();
    QueryPerformanceCounter(&to);
    if (!check) t.pairs.c.ticks += to.QuadPart - from.QuadPart;
    if (!same && g_pairs_on.exchange(false))
        swlog("breach flow: a body's breach groups worked out here differ from the game's own results (which it keeps); pairs off for "
              "this session (please report)");
}

// Is this body's turn to go through the game's pair loop too? With thousands of groups that takes tens of milliseconds, in one tick:
// of bodies over 1,000 only every 16th whose turn it is, and none over 3,000, unless pairs_check asks for more than the default.
bool check_due(Thread& t, const uint8_t* body)
{
    if (!g_pairs_check || ++t.pairs_turn % g_pairs_check) return false;
    if (g_pairs_check < kPairsCheck) return true;
    // The compare runs inside the tick: 34 ms for a wreck with 25,000 groups.
    const auto groups = breach_flow::load<uint32_t>(body + g_pairs.groups + 0x10);
    return groups <= 1000 || (groups <= 3000 && ++t.pairs_large % 16 == 0);
}

void __fastcall flow_detour(uint64_t body, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    if (!t_state) t_state = new Thread;
    Thread& t = *t_state;
    const uint64_t asked = t.memo.c.env_asked, copies = t.replay.c.copies;
    if (t.depth++ == 0) {
        t.memo.verify_every = g_verify_every;
        t.memo.different = &on_different;
        t.memo.begin();
        t.replaying = body && g_replay_ready.load(std::memory_order_acquire);
        if (t.replaying) {
            t.replay.verify_every = g_verify_every;
            t.replay.max_copies = g_max_copies;
            t.replay.different = &on_replay_different;
            t.replay.gave_back = &on_replay_gave_back;
            t.replay.off = g_replay_diff.load(std::memory_order_relaxed);
            t.replay.begin(reinterpret_cast<uint8_t*>(body), g_groups_off, g_replay_fns);
        } else {
            t.skip.verify_every = g_verify_every;
            t.skip.different = &on_skip_different;
            t.skip.settle = g_settle;
            t.skip.begin(reinterpret_cast<const uint8_t*>(body), g_groups_off);
        }
        t_active = true;
    }
    const bool pairs = t.depth == 1 && body && g_pairs_on.load(std::memory_order_acquire);
    const bool check = pairs && check_due(t, reinterpret_cast<const uint8_t*>(body));
    if (pairs) t.pairs.begin(g_pairs, reinterpret_cast<uint8_t*>(body), check, &ask_again, &t);
    o_flow(body, a2, a3, a4, a5, a6);
    if (pairs) end_pairs(t, check);
    if (--t.depth == 0) {
        if (t.replaying) t.replay.end();
        else t.skip.end();
        t_active = false;
        const uint32_t groups = g_count && body ? *reinterpret_cast<const uint32_t*>(body + g_count) : 0;
        const bool with_groups = t.memo.c.env_asked != asked || t.skip.c.groups || t.replay.c.copies != copies;
        if (with_groups || GetTickCount64() - g_last_log >= 5000) flush(t, with_groups, groups);
    }
}

// The flow loop's two calls. Outside a scope (or with the memo off) straight to the game.
void __fastcall env_handler(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, const double* point, uint8_t** out_tank,
                            float* out_factor, uint64_t a8, uint8_t* tank)
{
    if (!t_active) return g_fns.env(a1, a2, a3, a4, point, out_tank, out_factor, a8, tank);
    if (g_off.load(std::memory_order_relaxed))
        g_fns.env(a1, a2, a3, a4, point, out_tank, out_factor, a8, tank);
    else
        t_state->memo.env(g_fns, a1, a2, a3, a4, point, out_tank, out_factor, a8, tank);
    if (t_state->replaying) t_state->replay.env_seen(point, a4, *out_tank, a8 == 0 && *out_tank == tank);
    else if (a8 == 0 && *out_tank == tank) t_state->skip.env_seen(point, a4, tank);
}

// The group loop's head: the replay's next copy, or skip this group? (only inside a scope)
bool __fastcall head_handler(const uint8_t*, uint32_t index, uint32_t* slot)
{
    if (!t_active) return false;
    if (t_state->replaying) return t_state->replay.head(index, slot);
    if (g_skip_off.load(std::memory_order_relaxed)) return false;
    return t_state->skip.head(index, g_fns.poll, slot);
}

// The flow loop's pollution add: a group that calls it changed something.
void __fastcall pollution_handler(uint64_t a1, const double* point, float amount, uint32_t a4)
{
    if (t_active) {
        if (t_state->replaying) t_state->replay.polluted();
        else t_state->skip.polluted();
    }
    g_poll_add(a1, point, amount, a4);
}

// The flow loop's mixing calls: the replay takes their factor from the tanks as they are at the call.
void __fastcall mix_handler(float fac, uint8_t* src, uint8_t* dst, uint32_t mask)
{
    if (t_active && t_state->replaying) t_state->replay.mixed(fac, src, dst, mask);
    g_mix(fac, src, dst, mask);
}

// The body's destructor clears its group list: the replay's state for the body goes with it.
void __fastcall clear_detour(void* ring)
{
    if (ring) {
        const auto* body = static_cast<const uint8_t*>(ring) - g_groups_off;
        breach_replay::Engine::destroyed(body);
        if (auto f = breach_flow::g_cleanup_forget.load(std::memory_order_acquire)) f(body); // a new body may come here
    }
    o_clear(ring);
}

double* __fastcall ray_handler(uint64_t ocean, double* out_pos, const double* point, float* out_normal, float* out_height)
{
    if (!t_active || g_off.load(std::memory_order_relaxed)) return g_fns.ray(ocean, out_pos, point, out_normal, out_height);
    return t_state->memo.ray(g_fns, ocean, out_pos, point, out_normal, out_height);
}

// 1.15.28 on: the breach flow's outside query. Outside a scope (or with the memo off) straight to the game.
void __fastcall query_handler(uint8_t* out1, uint8_t* tank, const double* point, float h, float y, float a6, float pv,
                              uint64_t weather, uint64_t pollution)
{
    if (t_active && t_state->pairs.on()) t_state->pairs.asked(tank, point, h, y, a6, pv, weather, pollution);
    if (!t_active || g_off.load(std::memory_order_relaxed))
        return g_fns.query(out1, tank, point, h, y, a6, pv, weather, pollution);
    t_state->memo.query(g_fns, out1, tank, point, h, y, a6, pv, weather, pollution);
}

// 1.15.28 on: the flow's call to the pair loop, and the pair loop's to the pollution add.
void __fastcall pair_handler(uint8_t* body, uint8_t* group, breach_pairs::End* outside, float y0, float y1, const double* point, uint64_t grid,
                             uint32_t id)
{
    if (t_active && t_state->pairs.on()) t_state->pairs.pair(body, group, outside, y0, y1, point, grid, id);
    else g_pairs.pair(body, group, outside, y0, y1, point, grid, id);
}
void __fastcall spill_handler(uint64_t grid, const double* point, float amount, uint32_t id)
{
    if (t_trial) return t_trial->push_back({{point[0], point[1], point[2]}, amount, id});
    if (t_active) t_state->pairs.spilt(point, amount, id);
    g_pairs.add(grid, point, amount, id);
}

// The function's own extent from its unwind entry (0 when unknown).
size_t function_size(uintptr_t fn)
{
    DWORD64 image = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(fn, &image, nullptr);
    if (!rf || image + rf->BeginAddress != fn) return 0;
    return rf->EndAddress - rf->BeginAddress;
}

breach_flow::Pattern g_env_pat, g_ray_pat, g_query_pat;

// 1.15.28 on: the memo for the flow's outside query and wave ray; the group skip / merge / settle / replay are retired
// on these builds (see the top).
template <class Read>
bool install_query(uintptr_t fn, size_t n, const breach_flow::QuerySites& q, float scale, bool memo, bool group_parts, bool pairs, const Read& read)
{
    if (group_parts)
        swlog("breach flow: the group skip, merge / max_copies, settle and the replay are not on this game version (its "
              "breach flow pairs each group's entries in a new loop they weren't built for); every group runs");
    if (!memo && !pairs) {
        swlog("breach flow: off ([breach_flow] memo=0, pairs=0)");
        return true;
    }
    breach_pairs::Found game;
    if (pairs) {
        pairs = false;
        for (const breach_pairs::Row* row : breach_pairs::kRows) pairs = pairs || breach_pairs::find(fn, n, game_base(), read, *row, game);
        if (!pairs) game_code_missing("the hull breach flow's pair loop isn't the code it is worked out for here ([breach_flow] pairs)");
    }
    g_fns.ray = reinterpret_cast<breach_flow::Ray_t>(q.ray);
    g_fns.query = reinterpret_cast<breach_flow::Query_t>(q.query);
    g_fns.poll = reinterpret_cast<breach_flow::Poll_t>(q.poll);
    g_fns.query_scale = scale;
    {
        const auto* p = reinterpret_cast<const uint8_t*>(fn);
        size_t found = 0;
        uint32_t count = 0;
        for (size_t i = 0; i + 13 <= n; i++)
            if (p[i] == 0x45 && p[i + 1] == 0x3B && p[i + 2] == 0xB5 && p[i + 7] == 0x0F && p[i + 8] == 0x82)
                found++, count = breach_flow::load<uint32_t>(p + i + 3);
        if (found == 1 && count >= 0x10 && count < 0x10000) g_count = count;
    }
    uint8_t* thunks = swml4::patch::allocate_near(fn, 4096);
    if (!thunks) {
        swlog("breach flow: no memory near the game for the call thunks; off");
        return false;
    }
    breach_flow::build_thunk(thunks, reinterpret_cast<uint64_t>(&query_handler));
    breach_flow::build_thunk(thunks + breach_flow::kThunkSize, reinterpret_cast<uint64_t>(&ray_handler));
    FlushInstructionCache(GetCurrentProcess(), thunks, 2 * breach_flow::kThunkSize);
    auto rel_to = [&](size_t site, const uint8_t* thunk, int32_t* rel) {
        const int64_t d = reinterpret_cast<int64_t>(thunk) - static_cast<int64_t>(fn + site + 5);
        if (d < INT32_MIN || d > INT32_MAX) return false;
        *rel = static_cast<int32_t>(d);
        return true;
    };
    int32_t query_rel = 0, ray_rel = 0;
    if (!rel_to(q.query_call, thunks, &query_rel) || !rel_to(q.ray_call, thunks + breach_flow::kThunkSize, &ray_rel))
        return false;
    uint8_t *pair_thunk = thunks + 2 * breach_flow::kThunkSize, *spill_thunk = thunks + 3 * breach_flow::kThunkSize;
    int32_t pair_rel = 0, spill_rel = 0;
    if (pairs) {
        const uintptr_t spill_site = game.fn[0] + game.spill_call;
        const int64_t d = reinterpret_cast<int64_t>(spill_thunk) - static_cast<int64_t>(spill_site + 5);
        pairs = rel_to(game.row->pair_call, pair_thunk, &pair_rel) && d >= INT32_MIN && d <= INT32_MAX;
        spill_rel = static_cast<int32_t>(d);
        breach_flow::build_thunk(pair_thunk, reinterpret_cast<uint64_t>(&pair_handler));
        breach_flow::build_thunk(spill_thunk, reinterpret_cast<uint64_t>(&spill_handler));
        FlushInstructionCache(GetCurrentProcess(), thunks, 4096);
        g_pairs.pair = reinterpret_cast<breach_pairs::PairLoop>(game.fn[0]);
        g_pairs.add = reinterpret_cast<breach_pairs::PollutionAdd>(game.fn[breach_pairs::kPollutionAdd]);
        g_pairs.groups = game.groups, g_pairs.comps = game.comps, g_pairs.k = game.k;
        pairs = pairs && swml4::patch::write_code(reinterpret_cast<void*>(spill_site + 1), &spill_rel, 4);
        if (pairs) { // the trial: made-up bodies through the game's pair loop and ours
            std::vector<breach_pairs::Added> added;
            breach_pairs::SelfCheck trial(1);
            t_trial = &added;
            for (int i = 0; i < 300 && pairs; i++) pairs = trial.body(g_pairs.k, g_pairs.comps, g_pairs.pair, added);
            t_trial = nullptr;
            pairs = pairs && trial.pairs > 1000 && trial.refused < 100;
            if (!pairs) swlog("breach flow: pairs off: a trial body came out unlike the game's own pair loop does it (please report)");
        }
    }
    // The scope first (the handlers pass everything straight through outside one), then the calls.
    if (!hook_game(kBreachFlow, reinterpret_cast<void*>(&flow_detour), reinterpret_cast<void**>(&o_flow))) return false;
    if (!swml4::patch::write_code(reinterpret_cast<void*>(fn + q.query_call + 1), &query_rel, 4) ||
        !swml4::patch::write_code(reinterpret_cast<void*>(fn + q.ray_call + 1), &ray_rel, 4))
        return false;
    if (pairs && swml4::patch::write_code(reinterpret_cast<void*>(fn + game.row->pair_call + 1), &pair_rel, 4)) g_pairs_on.store(true);
    swlog("breach flow: %s (calls at +0x%zx / +0x%zx)%s; %s; \"breach flow 5s\" lines",
          memo ? "repeated outside queries and wave rays answered from a per-body memo" : "memo off", q.query_call, q.ray_call,
          g_verify_every ? ", verifying every Nth answer" : "",
          g_pairs_on.load() ? "a body's breach groups worked out together by our own code (pairs), every pairs_check-th body compared with the game's"
                            : "every group through the game's pair loop");
    return true;
}

bool install()
{
    if (!damage_faster_on()) {
        swlog("breach flow: off ([damage] faster=0: the game's own code)");
        return true;
    }
    const bool memo = GetPrivateProfileIntW(L"breach_flow", L"memo", 1, settings_ini()) != 0;
    g_settle = GetPrivateProfileIntW(L"breach_flow", L"settle", kDefaultSettle, settings_ini()) != 0;
    const bool skip = GetPrivateProfileIntW(L"breach_flow", L"skip", 0, settings_ini()) != 0 || g_settle;
    const bool replay = GetPrivateProfileIntW(L"breach_flow", L"replay", kDefaultReplay, settings_ini()) != 0;
    g_max_copies = GetPrivateProfileIntW(L"breach_flow", L"max_copies", 0, settings_ini());
    if (GetPrivateProfileIntW(L"breach_flow", L"merge", 0, settings_ini())) g_max_copies = 1;
    const bool pairs = GetPrivateProfileIntW(L"breach_flow", L"pairs", 1, settings_ini()) != 0;
    g_pairs_check = GetPrivateProfileIntW(L"breach_flow", L"pairs_check", kPairsCheck, settings_ini());
    if (!memo && !skip && !replay && !pairs) {
        swlog("breach flow: off in settings.ini ([breach_flow] memo=1 answers repeated environment queries and wave rays "
              "of the hull breach flow from a per-body memo; skip=1 skips copies of a group whose run changed nothing)");
        return true;
    }
    g_off.store(!memo);
    g_verify_every = GetPrivateProfileIntW(L"breach_flow", L"verify_every", 0, settings_ini());
    const uintptr_t fn = game_live(kBreachFlow);
    if (!fn) return false;
    const size_t n = function_size(fn);
    const uintptr_t base = game_base();
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const uintptr_t image_end = base + nt->OptionalHeader.SizeOfImage;
    auto read = [&](uintptr_t at, size_t len) -> const uint8_t* {
        return at >= base && at + len <= image_end ? reinterpret_cast<const uint8_t*>(at) : nullptr;
    };
    breach_flow::Sites s;
    if (!n || !g_env_pat.parse(breach_flow_code::kEnvPattern, breach_flow_code::kEnvLen) ||
        !g_ray_pat.parse(breach_flow_code::kRayPattern, breach_flow_code::kRayLen) ||
        !g_query_pat.parse(breach_flow_code::kQueryPattern, breach_flow_code::kQueryLen)) {
        game_code_missing("the hull breach flow's code patterns");
        return false;
    }
    if (!breach_flow::find_sites(reinterpret_cast<const uint8_t*>(fn), fn, n, read, g_env_pat, g_ray_pat,
                                 breach_flow_code::kEnvRayCall, breach_flow_code::kEnvPollutionCall, &s)) {
        // 1.15.28 on: the outside query and the ray called by the flow itself
        breach_flow::QuerySites q;
        float scale = 0;
        const uint8_t* qc = nullptr;
        if (!breach_flow::find_query_sites(reinterpret_cast<const uint8_t*>(fn), fn, n, read, g_query_pat, g_ray_pat,
                                           breach_flow_code::kQueryPollutionCall, &q) ||
            !(qc = read(q.query, breach_flow_code::kQueryLen)) ||
            !breach_flow::query_scale(qc, q.query, breach_flow_code::kQueryScale, read, &scale)) {
            game_code_missing("the hull breach flow's environment query and wave ray (FUN_14049cbc0 -> FUN_140311f20, "
                              "FUN_1402bbbb0; from 1.15.28 the outside query and the ray) aren't the expected code");
            return false;
        }
        return install_query(fn, n, q, scale, memo, skip || replay || g_max_copies, pairs, read);
    }
    g_fns.env = reinterpret_cast<breach_flow::Env_t>(s.env);
    g_fns.ray = reinterpret_cast<breach_flow::Ray_t>(s.ray);
    g_fns.poll = reinterpret_cast<breach_flow::Poll_t>(s.poll);
    {
        static const uint8_t t0[] = {0x41, 0x8B, 0x85}, t1[] = {0x44, 0x3B, 0xF8, 0x0F, 0x82};
        const auto* p = reinterpret_cast<const uint8_t*>(fn);
        size_t found = 0;
        uint32_t count = 0;
        for (size_t i = 0; i + 12 <= 0x600 && i + 12 <= n; i++)
            if (!memcmp(p + i, t0, 3) && !memcmp(p + i + 7, t1, 5)) found++, count = breach_flow::load<uint32_t>(p + i + 3);
        if (found == 1 && count >= 0x10 && count < 0x10000) g_count = count;
    }

    uint8_t* thunks = swml4::patch::allocate_near(fn, 4096);
    if (!thunks) {
        swlog("breach flow: no memory near the game for the call thunks; off");
        return false;
    }
    breach_flow::build_thunk(thunks, reinterpret_cast<uint64_t>(&env_handler));
    breach_flow::build_thunk(thunks + breach_flow::kThunkSize, reinterpret_cast<uint64_t>(&ray_handler));
    FlushInstructionCache(GetCurrentProcess(), thunks, 2 * breach_flow::kThunkSize);
    auto rel_to = [&](size_t site, const uint8_t* thunk, int32_t* rel) {
        const int64_t d = reinterpret_cast<int64_t>(thunk) - static_cast<int64_t>(fn + site + 5);
        if (d < INT32_MIN || d > INT32_MAX) return false;
        *rel = static_cast<int32_t>(d);
        return true;
    };
    int32_t env_rel = 0, ray_rel = 0;
    if (!rel_to(s.env_call, thunks, &env_rel) || !rel_to(s.ray_call, thunks + breach_flow::kThunkSize, &ray_rel)) return false;

    // The group skip: only on a flow loop whose code is one of the analysed shapes (breach_flow_code.h), checked before
    // anything of ours is written into it.
    const auto* fnb = reinterpret_cast<const uint8_t*>(fn);
    const breach_flow_code::FlowShape* shape =
        skip || replay ? breach_flow::match_shape(fnb, static_cast<uint32_t>(fn - base), n) : nullptr;
    int32_t poll_rel = 0;
    uint8_t head_jmp[16];
    uint8_t* stub = thunks + 4 * breach_flow::kThunkSize;
    if (shape && fnb[shape->poll] == 0xE8 && shape->head_len <= sizeof head_jmp) {
        g_groups_off = shape->count - 0x10;
        g_poll_add = reinterpret_cast<PollAdd_t>(breach_flow::call_target(fnb, fn, shape->poll));
        breach_flow::build_thunk(thunks + 2 * breach_flow::kThunkSize, reinterpret_cast<uint64_t>(&pollution_handler));
        uint8_t *frame = nullptr, *frame_end = nullptr;
        breach_flow::build_head_stub(stub, reinterpret_cast<uint64_t>(&head_handler), static_cast<uint8_t>(shape->idx),
                                     fnb + shape->head, shape->head_len, fn + shape->head + shape->head_len, fn + shape->tail,
                                     &frame, &frame_end);
        FlushInstructionCache(GetCurrentProcess(), thunks, 4096);
        stub_frame::Table unwind(thunks, thunks + 2048, thunks + 4096, 1); // before the head's jump is written
        unwind.add(frame, frame_end, stub_frame::frame_info(unwind));
        if (!unwind.commit()) swlog("breach flow: the head stub's unwind data couldn't be registered");
        const int64_t d = reinterpret_cast<int64_t>(stub) - static_cast<int64_t>(fn + shape->head + 5);
        if (!rel_to(shape->poll, thunks + 2 * breach_flow::kThunkSize, &poll_rel) || d < INT32_MIN || d > INT32_MAX)
            shape = nullptr;
        memset(head_jmp, 0x90, sizeof head_jmp);
        head_jmp[0] = 0xE9;
        const int32_t d32 = static_cast<int32_t>(d);
        memcpy(head_jmp + 1, &d32, 4);
    } else if (skip || replay) {
        swlog("breach flow: the flow loop isn't one of the analysed shapes; %s off", replay ? "replay" : "group skip");
        shape = nullptr;
    }

    // The replay: the pressure functions and the mixing masks from the flow loop's code, the group removal's calls from
    // the cleanup's (an analysed cleanup shape; breach_skip.cpp's jump is before it), and the body destructor's clear of
    // the group list, which must call the group destructor the cleanup calls.
    uintptr_t clear = 0;
    if (replay && shape) {
        const breach_flow_code::CleanupShape* cs = nullptr;
        for (const auto& c : breach_flow_code::kCleanupShapes)
            if (!cs && c.cont + c.len < n) cs = breach_flow::match_cleanup(fnb, c.cont, c.cont + c.len);
        bool ok = cs && fnb[shape->press_big] == 0xE8 && fnb[shape->press_out] == 0xE8 && shape->n_masks >= 1 &&
                  shape->n_masks <= 2;
        for (uint32_t o : {cs ? cs->destroy : 0u, cs ? cs->release : 0u, cs ? cs->free : 0u, cs ? cs->resize : 0u})
            ok = ok && o && fnb[o] == 0xE8;
        // the mixing calls: one function, called at the shape's sites
        for (uint32_t i = 0; ok && i < shape->n_masks; i++) {
            ok = fnb[shape->mix[i]] == 0xE8;
            const uintptr_t t = ok ? breach_flow::call_target(fnb, fn, shape->mix[i]) : 0;
            if (i == 0) g_mix = reinterpret_cast<Mix_t>(t);
            ok = ok && t && t == reinterpret_cast<uintptr_t>(g_mix);
        }
        int32_t r = 0;
        for (uint32_t i = 0; ok && i < shape->n_masks; i++)
            ok = rel_to(shape->mix[i], thunks + 3 * breach_flow::kThunkSize, &r);
        if (ok) {
            g_replay_fns.pressure_big = reinterpret_cast<float(__fastcall*)(const uint8_t*)>(
                breach_flow::call_target(fnb, fn, shape->press_big));
            g_replay_fns.pressure_out = reinterpret_cast<float(__fastcall*)(const uint8_t*)>(
                breach_flow::call_target(fnb, fn, shape->press_out));
            g_replay_fns.n_masks = shape->n_masks;
            g_replay_fns.masks[0] = shape->masks[0], g_replay_fns.masks[1] = shape->masks[1];
            g_replay_fns.poll = g_fns.poll;
            g_replay_fns.groups_changed = [](const uint8_t* body) {
                if (auto f = breach_flow::g_cleanup_forget.load(std::memory_order_acquire)) f(body);
            };
            auto& gf = g_replay_fns.group;
            gf.destroy = reinterpret_cast<void(__fastcall*)(void*)>(breach_flow::call_target(fnb, fn, cs->destroy));
            gf.release = reinterpret_cast<void(__fastcall*)(void*, size_t)>(breach_flow::call_target(fnb, fn, cs->release));
            gf.free = reinterpret_cast<void(__fastcall*)(void*)>(breach_flow::call_target(fnb, fn, cs->free));
            gf.resize = reinterpret_cast<void(__fastcall*)(void*, uint32_t)>(breach_flow::call_target(fnb, fn, cs->resize));
            clear = game_live(kGroupClear);
            const size_t cn = clear ? function_size(clear) : 0;
            bool calls_destroy = false;
            for (size_t i = 0; i + 5 <= cn && !calls_destroy; i++)
                calls_destroy = reinterpret_cast<const uint8_t*>(clear)[i] == 0xE8 &&
                                breach_flow::call_target(reinterpret_cast<const uint8_t*>(clear), clear, i) ==
                                    reinterpret_cast<uintptr_t>(gf.destroy);
            if (!calls_destroy) {
                game_code_missing("the hull breach group list's clear (FUN_1408b8840) isn't the expected code; replay off");
                clear = 0;
            }
        } else {
            swlog("breach flow: the flow loop's pressure / mixing calls or the cleanup's group removal aren't the analysed "
                  "code; replay off");
        }
    }

    // The scope first (the handlers pass everything straight through outside one), then the calls and the head. Mod
    // init: the flow loop isn't running, so the writes can't be seen half done.
    if (!hook_game(kBreachFlow, reinterpret_cast<void*>(&flow_detour), reinterpret_cast<void**>(&o_flow))) return false;
    if (!swml4::patch::write_code(reinterpret_cast<void*>(fn + s.env_call + 1), &env_rel, 4) ||
        !swml4::patch::write_code(reinterpret_cast<void*>(fn + s.ray_call + 1), &ray_rel, 4))
        return false;
    // the replay's list clear first (no state may outlive its body), then its mixing calls
    bool replay_hooked =
        clear && hook_game(kGroupClear, reinterpret_cast<void*>(&clear_detour), reinterpret_cast<void**>(&o_clear));
    if (replay_hooked) {
        breach_flow::build_thunk(thunks + 3 * breach_flow::kThunkSize, reinterpret_cast<uint64_t>(&mix_handler));
        FlushInstructionCache(GetCurrentProcess(), thunks + 3 * breach_flow::kThunkSize, breach_flow::kThunkSize);
        for (uint32_t i = 0; replay_hooked && i < shape->n_masks; i++) {
            int32_t r = 0;
            replay_hooked = rel_to(shape->mix[i], thunks + 3 * breach_flow::kThunkSize, &r) &&
                            swml4::patch::write_code(reinterpret_cast<void*>(fn + shape->mix[i] + 1), &r, 4);
        }
    }
    if (shape && swml4::patch::write_code(reinterpret_cast<void*>(fn + shape->poll + 1), &poll_rel, 4) &&
        swml4::patch::write_code(reinterpret_cast<void*>(fn + shape->head), head_jmp, shape->head_len)) {
        if (replay_hooked) {
            g_replay_ready.store(true, std::memory_order_release);
            breach_flow::g_replay_on.store(true);
        } else if (skip) {
            g_skip_off.store(false);
        }
    }
    char valve[96] = "";
    if (g_replay_ready.load() && g_max_copies)
        snprintf(valve, sizeof valve, "; at most %u copies of each kind (max_copies; NOT exact)", g_max_copies);
    swlog("breach flow: %s (calls at +0x%zx / +0x%zx); %s%s%s; \"breach flow 5s\" lines",
          memo ? "repeated environment queries and wave rays answered from a per-body memo" : "memo off", s.env_call,
          s.ray_call,
          g_replay_ready.load() ? "breach group copies kept once per kind with the game's order, copies known exactly "
                                  "(changing nothing, or moving no fluid) replayed instead of run (replay)"
          : g_skip_off.load()   ? "group skip off"
          : g_settle            ? "copies of a group whose run changed nothing are skipped, and copies of one that moved no "
                                  "fluid (settle=1: only the tanks' +0x44 / +0x48 then follow more slowly)"
                                : "copies of a group whose run changed nothing are skipped",
          valve, g_verify_every ? ", verifying every Nth answer, skip and replay" : "");
    return true;
}

HookRegistrar reg{{"breach_flow", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
