#include "arrivals_core.h"
#include "bullet_rtti.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_finally.h"
#include "resolve.h"
#include "save_files.h"
#include "sdk.h"
#include "standalone_fast_spawn.h"

#include <windows.h>
#include <atomic>
#include <cmath>

namespace {
using namespace arrivals;

constexpr uintptr_t kTakeOver = 0x1405dafa0;     // (pass, ?, ?, players, objects, lists, ?, ?, ?), every host tick
constexpr uintptr_t kCollect = 0x1405d67b0;      // (pass, ?, ?, objects, lists, players, arriving, leaving, moving), every 60th
constexpr uintptr_t kGrow = 0x1405d91c0;         // (as the one above): each group takes in what touches it; vehicles that come are read
constexpr uintptr_t kJoin = 0x1405dad60;         // (?, ring of groups, lists): groups that touch become one
constexpr uintptr_t kTilesPending = 0x1405867f0; // (tile grids) -> a tile is on its way: nothing is taken over
constexpr uintptr_t kRingRemove = 0x1408af080;   // (ring of groups, index): the group is freed
constexpr uintptr_t kRingResize = 0x1408de0b0;   // (ring of pointers, room)
constexpr uintptr_t kTaskWait = 0x14017d2c0;     // (task): until its run is over
constexpr uintptr_t kMtxUnlock = 0x14095ab54;

using u64 = uint64_t;
using TakeOver_t = u64 (*)(Pass*, u64, u64, const uint8_t* players, uint8_t* objects, void* const* lists, u64, u64, u64);
using Collect_t = u64 (*)(Pass*, u64, u64, u64 objects, void* const* lists, const uint8_t* players, u64, u64, u64);
using Grow_t = u64 (*)(Pass*, u64, u64, u64 objects, void* const* lists, const uint8_t* players, Ring<Group*>* arriving, Ring<Group*>* leaving, Ring<Group*>* moving);
using Join_t = void (*)(u64, Ring<Group*>*, void* const* lists);
using TilesPending_t = bool (*)(const void*);
using Distance_t = float (*)(u64, const uint8_t* players, const void* vehicles, const double* place); // -> squared
using TaskWait_t = void (*)(void* task);
using RingRemove_t = void (*)(Ring<Group*>*, uint32_t);
using RingResize_t = void (*)(void*, uint32_t);

TakeOver_t g_take_orig;
Collect_t g_collect_orig;
Grow_t g_grow_orig;
Join_t g_join;
TilesPending_t g_tiles_pending;
Distance_t g_distance;
TaskWait_t g_task_wait;
RingRemove_t g_remove;
RingResize_t g_resize;

bool g_on = true, g_log = false;
double g_ms = 8;
constexpr double kAllWithin = 60;  // ticks: the more there is to do, the more a tick may take, so that most of it is done in about this many
constexpr uint32_t kOverdue = 300;  // a group that was passed over this many times goes first (new ones nearer to a player could keep it waiting for ever)

std::atomic<double> g_spawning{0}; // when the Spawning screen was last drawn
StillLoading g_loading;
bool g_loading_ready = false; // its lock has a real one's kind
Instance g_later;             // stands for "loaded already" for a vehicle that is read in a later pass

#ifndef ARRIVALS_NOW // the test has a clock of its own
double now_ms()
{
    static const double tick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * tick;
}
#else
double now_ms() { return ARRIVALS_NOW; }
#endif
double ms_since(double t) { return now_ms() - t; }
bool nobody_watches() // the local player's Spawning screen is up
{
    const double t = g_spawning.load(std::memory_order_relaxed);
    return t > 0 && ms_since(t) < 1000;
}

Cost g_take_cost{3.0, 5.0, 6.0}, g_leave_cost{2.0, 2.0, 2.0}, g_read_cost{3.5, 0, 0};
Credit g_credit;
Grown g_grown;
std::vector<const void*> g_no_ground; // vehicles and objects taken over in the last tick although all players have gone from there: no ground is left
double g_to_take = 0, g_to_leave = 0, g_to_read = 0, g_to_grow = 0; // ms of work that waits, as guessed when it was last looked at

Step g_step;
uintptr_t g_step_vtable = 0;
Jumps g_jumps;
Ground g_ground;
std::atomic<bool> g_ground_stays{false};

struct Waiting { // groups that were ready and passed over, and how often
    const Group* group;
    uint32_t times;
};
std::vector<Waiting> g_waiting;

// Vehicles that were let through and still aren't loaded: their file can't be read. The game asks for them again every 60 ticks; they get no
// place in the passes in between, or the ones behind them would never come.
std::vector<uint32_t> g_unreadable;
bool g_extra_pass = false; // the next pass is one of ours, not the game's 60th tick

bool g_looked = false; // in this tick the pass looked for those that have to come or go
double g_grow_each = 1; // ms a group takes to look around, on average

struct Tally {
    double from = 0, last = 0;
    uint32_t ticks = 0, groups = 0, vehicles = 0, objects = 0, held = 0;
    uint64_t parts = 0;
    double ms = 0, longest = 0, waited = 0;
    void add(uint32_t g, uint32_t v, uint32_t o, uint64_t p, uint32_t later, double took, double wait = 0)
    {
        waited += wait;
        last = now_ms();
        if (from <= 0) from = last - took;
        ticks++, groups += g, vehicles += v, objects += o, parts += p, held = std::max(held, later);
        ms += took, longest = std::max(longest, took);
    }
};
Tally g_come, g_go, g_read;

void tell(Tally& t, const char* what)
{
    if (t.from <= 0 || ms_since(t.last) < 1000) return;
    if (t.vehicles >= 8 || t.longest >= 50)
        swlog("arrivals: %s: %u vehicles (%llu parts) and %u objects in %u groups, %.0f ms in %u ticks, the longest %.0f ms, over %.1f s; up to %u waited; %.0f ms for physics steps to end",
              what, t.vehicles, static_cast<unsigned long long>(t.parts), t.objects, t.groups, t.ms, t.ticks, t.longest, (t.last - t.from) / 1000,
              t.held, t.waited);
    t = Tally{};
}

struct Size {
    uint32_t vehicles, objects;
    uint64_t parts;
};
Size size_of(const Group& g)
{
    Size s{g.vehicles.count, g.objects.count, 0};
    for (uint32_t i = 0; i < g.vehicles.count; i++)
        if (const Instance* v = g.vehicles[i]->instance; v && v->vehicle) s.parts += vehicle_part_count(v->vehicle);
    return s;
}

// How far the nearest player is from a group: from its middle, less what it reaches.
double player_distance(const Group& g, const uint8_t* players, const void* vehicles)
{
    double middle[3];
    return std::max(0.0, std::sqrt(double(g_distance(0, players, vehicles, place(g, middle)))) - reach(g));
}

double share() { return std::max(g_ms, (g_to_take + g_to_leave + g_to_read + g_to_grow) / kAllWithin); }

// Groups that have to leave and don't fit into this tick are given back to the world. -> the size of what leaves now
Size hold_leaving(Pass& pass, uint8_t* objects, uint32_t& groups, uint32_t& later)
{
    Size now{};
    std::vector<Item> items(pass.leaving.count);
    std::vector<Size> sizes(items.size());
    double all = 0;
    bool possible = true;
    for (uint32_t i = 0; i < items.size(); i++) {
        const Group* g = pass.leaving[i];
        if (!sane(g)) return now;
        sizes[i] = size_of(*g);
        items[i].ms = g_leave_cost.guess(sizes[i].vehicles, sizes[i].parts, sizes[i].objects);
        items[i].distance = i; // as they come
        const auto fell = [](const void* p) { return std::find(g_no_ground.begin(), g_no_ground.end(), p) != g_no_ground.end(); };
        for (uint32_t k = 0; !g_no_ground.empty() && k < g->objects.count; k++) items[i].overdue |= fell(g->objects[k]);
        for (uint32_t k = 0; !g_no_ground.empty() && k < g->vehicles.count; k++) items[i].overdue |= fell(g->vehicles[k]);
        all += items[i].ms;
        possible &= can_stay(*g);
    }
    g_to_leave = 0;
    if (g_on && possible && all > g_credit.left && !nobody_watches()) {
        if (g_credit.open()) pick(items, g_credit.left);
        for (Item& i : items) i.now |= i.overdue;
        auto& in_world = *reinterpret_cast<Ring<Object*>*>(objects + 0x20);
        for (uint32_t i = static_cast<uint32_t>(items.size()); i-- > 0;) {
            if (items[i].now) continue;
            stay(*pass.leaving[i], [&](Object* o) {
                if (in_world.count == in_world.cap) g_resize(&in_world, std::max(in_world.cap * 2, 32u));
                in_world.count++;
                in_world.data[(in_world.head + in_world.count - 1) % in_world.cap] = o;
            });
            g_remove(&pass.leaving, i);
            g_to_leave += items[i].ms;
            later++;
        }
    } else {
        for (Item& i : items) i.now = true;
    }
    for (uint32_t i = 0; i < items.size(); i++)
        if (items[i].now) groups++, now.vehicles += sizes[i].vehicles, now.objects += sizes[i].objects, now.parts += sizes[i].parts;
    return now;
}

// The stand-in for a vehicle that is still loading needs a lock like a real one's: seen in the first vehicle that is loaded. Nothing that arrives is
// held back before that.
void find_lock(const Pass& pass)
{
    for (uint32_t i = 0; !g_loading_ready && i < pass.arriving.count; i++) {
        const Group* g = pass.arriving[i];
        for (uint32_t k = 0; !g_loading_ready && k < g->vehicles.count; k++)
            if (const Instance* v = g->vehicles[k]->instance; v && v->state == kLoading && v->load) {
                memcpy(g_loading.load + 0x10, v->load->mutex, 0x10); // kind, and the lock object's functions
                memset(g_loading.load + 0x10 + save_files::kMutexOwner, 0xff, 4);
                g_loading_ready = true;
            }
    }
}
bool held_back() { return g_on && g_loading_ready && !nobody_watches(); }

// Groups that came new take in what touches them, one after another as long as the time lasts, the nearest to a player first.
void grow(Pass& pass, u64 b, u64 c, uint8_t* objects, void* const* lists, const uint8_t* players, double budget)
{
    g_grown.keep_only(pass.arriving);
    g_to_grow = 0;
    std::vector<Group*> todo;
    std::vector<double> distance;
    for (uint32_t i = 0; i < pass.arriving.count; i++)
        if (!g_grown.has(pass.arriving[i])) todo.push_back(pass.arriving[i]), distance.push_back(player_distance(*pass.arriving[i], players, lists[2]));
    if (todo.empty()) return;
    const bool all = !held_back();
    std::vector<uint32_t> order(todo.size());
    for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
    std::sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) { return distance[x] < distance[y]; });
    const double t0 = now_ms();
    size_t done = 0;
    uint32_t vehicles = 0;
    Ring<Group*> none{};
    while (done < order.size() && (all || (budget > 0 && ms_since(t0) < budget))) {
        Group* one = todo[order[done++]];
        const uint32_t before = one->vehicles.count;
        Ring<Group*> just{&one, 1, 0, 1, 0};
        // The players may have gone since the group was made (the game does this in the same tick): what touches it belongs to it all the same.
        const float around = pass.around;
        if (distance[order[done - 1]] > std::sqrt(double(pass.start_radius2)) * 1.05) pass.around = 1e7f;
        native_finally([&] { return g_grow_orig(&pass, b, c, reinterpret_cast<u64>(objects), lists, players, &just, &none, &none); },
                       [&] { pass.around = around; });
        not_fresh(just);
        vehicles += one->vehicles.count - before;
        g_grown.add(one);
    }
    if (done) g_join(0, &pass.arriving, lists);
    const double took = ms_since(t0);
    if (!done) return void(g_to_grow = double(todo.size()) * g_grow_each);
    g_grow_each = g_grow_each * 0.8 + 0.2 * took / double(done);
    g_to_grow = double(todo.size() - done) * g_grow_each;
    g_credit.spend(took);
    g_read.add(static_cast<uint32_t>(done), vehicles, 0, 0, static_cast<uint32_t>(todo.size() - done), took);
    if (g_log) swlog("arrivals tick: %zu groups looked around, %u vehicles read, %zu wait, %.1f ms", done, vehicles, todo.size() - done, took);
}

// The game's own call in its pass: new groups wait for grow() above; the ones that have grown look around again, as ever, and so do those that leave.
u64 grow_detour(Pass* pass, u64 b, u64 c, u64 objects, void* const* lists, const uint8_t* players, Ring<Group*>* arriving, Ring<Group*>* leaving, Ring<Group*>* moving)
{
    const double t0 = now_ms();
    if (!held_back() || !arriving->sane(kMostGroups)) {
        const u64 r = g_grow_orig(pass, b, c, objects, lists, players, arriving, leaving, moving);
        if (arriving->sane(kMostGroups)) not_fresh(*arriving);
        for (uint32_t i = 0; i < arriving->count; i++) g_grown.add((*arriving)[i]);
        g_credit.spend(ms_since(t0));
        return r;
    }
    std::vector<Group*> grown;
    for (uint32_t i = 0; i < arriving->count; i++)
        if (g_grown.has((*arriving)[i])) grown.push_back((*arriving)[i]);
    Ring<Group*> those{grown.data(), static_cast<uint32_t>(grown.size()), 0, static_cast<uint32_t>(grown.size()), 0};
    const u64 r = g_grow_orig(pass, b, c, objects, lists, players, &those, leaving, moving);
    not_fresh(those);
    for (Group* g : grown) g_grown.add(g);
    const double took = ms_since(t0);
    g_credit.spend(took);
    if (g_log && took > 2) swlog("arrivals tick: %u groups that leave and %zu that wait looked around, %.1f ms", leaving->count, grown.size(), took);
    return r;
}

// Groups that are ready and don't fit into this tick are hidden. -> the size of what is taken over now
Size hold_arriving(Pass& pass, const uint8_t* players, const void* vehicles, double budget, Hidden& hidden, uint32_t& groups)
{
    Size now{};
    std::vector<uint32_t> at;
    std::vector<Item> items;
    std::vector<Size> sizes;
    double all = 0;
    std::vector<Waiting> waiting;
    for (uint32_t i = 0; i < pass.arriving.count; i++) {
        const Group* g = pass.arriving[i];
        if (!sane(g)) return now;
        if (!ready(*g)) continue;
        if (held_back() && !g_grown.has(g)) {
            hidden.hide(pass.arriving[i]);
            continue;
        }
        Item item;
        const Size s = size_of(*g);
        item.ms = g_take_cost.guess(s.vehicles, s.parts, s.objects);
        item.distance = player_distance(*g, players, vehicles);
        uint32_t times = 0;
        for (const Waiting& w : g_waiting)
            if (w.group == g) times = w.times;
        item.overdue = times > kOverdue;
        waiting.push_back({g, times + (budget > 0)});
        all += item.ms;
        at.push_back(i), items.push_back(item), sizes.push_back(s);
    }
    g_to_take = 0;
    if (held_back() && all > budget) {
        if (budget > 0) pick(items, budget);
    } else {
        for (Item& i : items) i.now = true;
    }
    g_waiting.clear();
    const double gone = std::sqrt(double(pass.leave_radius2));
    for (size_t i = 0; i < items.size(); i++) {
        if (items[i].now && g_on && items[i].distance > gone) {
            const Group* g = pass.arriving[at[i]];
            for (uint32_t k = 0; k < g->objects.count; k++) g_no_ground.push_back(g->objects[k]);
            for (uint32_t k = 0; k < g->vehicles.count; k++) g_no_ground.push_back(g->vehicles[k]);
        }
        if (items[i].now) {
            groups++, now.vehicles += sizes[i].vehicles, now.objects += sizes[i].objects, now.parts += sizes[i].parts;
        } else {
            hidden.hide(pass.arriving[at[i]]);
            g_to_take += items[i].ms;
            g_waiting.push_back(waiting[i]);
        }
    }
    return now;
}

// Nothing is taken over or put away while the scene's physics step runs. -> ms it took to end
double let_step_end()
{
    if (!g_step.running()) return 0;
    const double t0 = now_ms();
    g_task_wait(g_step.task);
    return ms_since(t0);
}

// What is left for later: a look at it as soon as there is time for some of it, instead of in up to 60 ticks.
void next_tick(Pass& pass)
{
    g_credit.tick(share());
    if (!g_on || (g_to_leave <= 0 && g_to_read <= 0)) return;
    const int ticks = g_credit.closed_for();
    if (pass.countdown <= ticks) return; // the game's own look comes first
    pass.countdown = ticks;
    g_extra_pass = true;
}

u64 take_detour(Pass* pass, u64 b, u64 c, const uint8_t* players, uint8_t* objects, void* const* lists, u64 g, u64 h, u64 i)
{
    if (g_on && !g_step.find(static_cast<uint8_t*>(lists[3]), g_step_vtable)) {
        g_on = false;
        swlog("arrivals: the scene's physics task wasn't found: off, the game takes all over at once");
        game_code_missing("the scene's physics task (arrivals a few at a time)");
    }
    const bool jumped = g_on && g_jumps.any(*reinterpret_cast<const Ring<const uint8_t*>*>(players + 0x1c0));
    const bool idle = (!pass->arriving.count && !pass->leaving.count) || !all_sane(*pass);
    Hidden hidden(g_loading);
    uint32_t come_groups = 0, go_groups = 0, go_later = 0;
    Size come{}, go{};
    double go_ms = 0;
    const double t0 = now_ms();
    if (idle) {
        g_waiting.clear(), g_grown.clear();
        g_to_take = g_to_grow = 0;
        if (g_looked) g_no_ground.clear();
    } else {
        find_lock(*pass);
        if (pass->leaving.count) go = hold_leaving(*pass, objects, go_groups, go_later);
        if (g_looked) g_no_ground.clear();
        if (go_groups) go_ms = g_leave_cost.guess(go.vehicles, go.parts, go.objects);
        if (g_on && pass->arriving.count) grow(*pass, b, c, objects, lists, players, g_credit.left - go_ms);
        if (pass->arriving.count && !g_tiles_pending(lists[11])) come = hold_arriving(*pass, players, lists[2], g_credit.left - go_ms, hidden, come_groups);
    }
    const uint32_t later = static_cast<uint32_t>(hidden.count());
    const double own = ms_since(t0);
    const double waited = g_on && (come_groups || go_groups || pass->moving.count) ? let_step_end() : 0;
    const double t1 = now_ms();
    const u64 r = native_finally([&] { return g_take_orig(pass, b, c, players, objects, lists, g, h, i); }, [&] { hidden.show(); });
    const double took = ms_since(t1);
    g_grown.keep_only(pass->arriving); // the ones taken over are freed: a new group may get their place, and their box
    if (come_groups && !go_groups) g_take_cost.learn(g_take_cost.raw(come.vehicles, come.parts, come.objects), took);
    if (go_groups && !come_groups) g_leave_cost.learn(g_leave_cost.raw(go.vehicles, go.parts, go.objects), took);
    if (come_groups) g_come.add(come_groups, come.vehicles, come.objects, come.parts, later, took, waited);
    if (go_groups) g_go.add(go_groups, go.vehicles, go.objects, go.parts, go_later, took, come_groups ? 0 : waited);
    if (come_groups || go_groups) g_credit.spend(took + waited);
    if (g_log && (come_groups || go_groups))
        swlog("arrivals tick: came %u groups (%u vehicles, %llu parts, %u objects), %u wait; went %u (%u, %llu, %u), %u wait; %.1f ms, choosing %.2f, the step %.1f ms", come_groups,
              come.vehicles, static_cast<unsigned long long>(come.parts), come.objects, later, go_groups, go.vehicles, static_cast<unsigned long long>(go.parts),
              go.objects, go_later, took, own, waited);
    tell(g_come, "came"), tell(g_go, "went"), tell(g_read, "read");
    next_tick(*pass);
    if (jumped) g_ground.jumped();
    if (jumped || !g_no_ground.empty()) pass->countdown = 0, g_extra_pass = false; // looked at in the next tick
    g_looked = false;
    g_ground.tick(g_to_leave > 0);
    g_ground_stays.store(g_ground.stays(), std::memory_order_relaxed);
    return r;
}

u64 collect_detour(Pass* pass, u64 b, u64 c, u64 objects, void* const* lists, const uint8_t* players, u64 g, u64 h, u64 i)
{
    const bool extra = std::exchange(g_extra_pass, false);
    if (!extra) g_unreadable.clear();
    g_to_leave = 0; // whoever still has to go is found again now
    g_ground.looked();
    g_looked = true;
    std::vector<Record*> due, hidden;
    std::vector<Item> items;
    const double t0 = now_ms();
    const auto& records = *reinterpret_cast<const Ring<Record*>*>(static_cast<const uint8_t*>(lists[1]) + 0x20);
    if (g_on && !nobody_watches() && records.sane(1u << 20)) {
        for (uint32_t k = 0; k < records.count; k++) {
            Record* r = records[k];
            if (r->instance) continue;
            const float d = g_distance(0, players, lists[2], r->pos);
            if (!(d < pass->start_radius2) && !r->always) continue;
            if (std::find(g_unreadable.begin(), g_unreadable.end(), r->id) != g_unreadable.end()) {
                hidden.push_back(r);
                continue;
            }
            due.push_back(r);
            items.push_back({d, g_read_cost.guess(1, 0, 0)});
        }
    }
    double all = 0;
    for (const Item& k : items) all += k.ms;
    const double budget = g_credit.left / 2; // the other half for those that leave: what stands on ground that goes away can't wait
    if (all <= budget) {
        for (Item& k : items) k.now = true;
    } else if (g_credit.open()) {
        pick(items, budget);
    }
    uint32_t now = 0, later = 0;
    g_to_read = 0;
    for (size_t k = 0; k < items.size(); k++) {
        if (items[k].now) now++;
        else later++, g_to_read += items[k].ms, hidden.push_back(due[k]);
    }
    const double own = ms_since(t0);
    for (Record* r : hidden) r->instance = &g_later;
    const double t1 = now_ms();
    const u64 result = native_finally([&] { return g_collect_orig(pass, b, c, objects, lists, players, g, h, i); },
                                      [&] {
                                          for (Record* r : hidden)
                                              if (r->instance == &g_later) r->instance = nullptr;
                                      });
    const double took = ms_since(t1);
    for (size_t k = 0; k < items.size(); k++)
        if (items[k].now && !due[k]->instance) g_unreadable.push_back(due[k]->id);
    if (now) {
        g_read_cost.learn(g_read_cost.raw(now, 0, 0), took);
        g_read.add(now, now, 0, 0, later, took);
    }
    if (now || extra) g_credit.spend(took + own);
    if (g_log && (now || took + own > 2)) swlog("arrivals tick: reading %u vehicles, %u wait, %.1f ms, choosing %.2f ms (%u known)", now, later, took, own, records.count);
    return result;
}

bool install()
{
    if (standalone_fast_spawn("arrivals a few at a time")) return true;
    const wchar_t* ini = settings_ini();
    g_on = GetPrivateProfileIntW(L"spawn", L"arrivals", 0, ini) != 0;
    g_log = GetPrivateProfileIntW(L"spawn", L"arrivals_log", 0, ini) != 0;
    g_ms = std::clamp(int(GetPrivateProfileIntW(L"spawn", L"arrivals_ms", 8, ini)), 1, 1000);
    if (!g_on && !g_log) {
        swlog("arrivals: off, the game takes all over at once");
        return true;
    }
    g_tiles_pending = game_ptr<TilesPending_t>(kTilesPending);
    const uintptr_t collect = game_live(kCollect), collect_end = collect ? bullet_rtti::function_end(collect) : 0;
    if (collect_end > collect) {
        const uint8_t* fn = distance_function(reinterpret_cast<const uint8_t*>(collect), collect_end - collect);
        if (fn && bullet_rtti::function_start(reinterpret_cast<uintptr_t>(fn)) && is_distance_function(fn)) g_distance = reinterpret_cast<Distance_t>(reinterpret_cast<uintptr_t>(fn));
    }
    g_remove = game_ptr<RingRemove_t>(kRingRemove);
    g_resize = game_ptr<RingResize_t>(kRingResize);
    g_join = game_ptr<Join_t>(kJoin);
    g_task_wait = game_ptr<TaskWait_t>(kTaskWait);
    g_step_vtable = native_find_vtable("update_thread_task@c_scene");
    const auto* unlock = game_ptr<const uint8_t*>(kMtxUnlock);
    if (!g_tiles_pending || !g_remove || !g_resize || !g_join || !g_task_wait || !g_step_vtable || !unlock || !collect || !game_live(kTakeOver) || !game_live(kGrow)) return false;
    if (!g_distance) {
        swlog("arrivals: how far the nearest player is isn't asked as expected: off");
        game_code_missing("the distance to the nearest player (arrivals a few at a time)");
        return false;
    }
    if (!save_files::known_mutex(unlock)) {
        swlog("arrivals: the game's locks aren't as expected: off");
        game_code_missing("the game's locks (arrivals a few at a time)");
        return false;
    }
    g_credit.begin(g_ms);
    if (!hook_game(kGrow, reinterpret_cast<void*>(&grow_detour), reinterpret_cast<void**>(&g_grow_orig)) ||
        !hook_game(kCollect, reinterpret_cast<void*>(&collect_detour), reinterpret_cast<void**>(&g_collect_orig)) ||
        !hook_game(kTakeOver, reinterpret_cast<void*>(&take_detour), reinterpret_cast<void**>(&g_take_orig))) {
        g_on = g_log = false; // the ones that are hooked pass everything on
        return false;
    }
    swlog("arrivals: %s, about %.0f ms a tick", g_on ? "vehicles come into the world and leave it a few at a time" : "only counted", g_ms);
    return true;
}

HookRegistrar reg{{"arrivals a few at a time", /*needs_known_build=*/true, &install}};

} // namespace

bool arrivals_ground_stays() { return g_ground_stays.load(std::memory_order_relaxed); }
void arrivals_spawning_screen() { g_spawning.store(now_ms(), std::memory_order_relaxed); }
