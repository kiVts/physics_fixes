
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "ring_segments.h"
#include "stub_frame.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr uintptr_t kJumpTable = 0x1408639dc, kCase94 = 0x14086113a, kCaseDone = 0x14085b184, kApplyMessages = 0x14085aeb0;
constexpr int kType = 0x94;
constexpr uintptr_t kFindVehicle = 0x140549fc0, kVehicleValid = 0x140546af0;
size_t g_game_vehicles = 0;
size_t game_vehicles() { return g_game_vehicles; }
constexpr size_t kMsgVehicleId = 0x10, kVehicleBodies = 8, kBodyComponents = 0x3f0;
size_t g_body_components = kBodyComponents; // read from the case's own code where it is found that way (read_case)
constexpr size_t kCompCastSlot = 0x118, kRadarDef = 0x58, kDefType = 0xe70, kRadarFlag = 0x6d8;
size_t g_def_type = kDefType; // the server's own, from its code (find_server_case)
constexpr int kRadarType = 0x38;

using Find_t = uint8_t*(__fastcall*)(uint8_t* table, int id);
using Valid_t = bool(__fastcall*)(uint8_t* vehicle);
using Cast_t = uint8_t*(__fastcall*)(uint8_t* component);
using Apply_t = void(__fastcall*)(void*, void*, void*, void*, void*, void*);

Find_t g_find = nullptr;
Valid_t g_valid = nullptr;
Apply_t o_apply = nullptr;

struct Ring {
    uint8_t** data;
    uint32_t cap, first, count;
};

Ring ring_at(uint8_t* p)
{
    Ring r;
    r.data = *reinterpret_cast<uint8_t***>(p);
    r.cap = *reinterpret_cast<uint32_t*>(p + 8);
    r.first = *reinterpret_cast<uint32_t*>(p + 0xc);
    r.count = *reinterpret_cast<uint32_t*>(p + 0x10);
    return r;
}
uint8_t* ring_get(const Ring& r, uint32_t i) { return r.data[(r.first + i) % r.cap]; }
// Entries but no capacity, or more entries than capacity: freed or half-rebuilt memory, not a ring. Walked as empty
// (ring_get would divide by zero), and the vehicle's result isn't cached.
bool ring_bad(const Ring& r) { return r.count && (!r.cap || r.count > r.cap); }

struct Cached {
    std::vector<uint8_t*> components; // every body's components in walk order, with a nullptr after each body
    std::vector<uint8_t*> radars;     // the cast results that are radars, in walk order
    uint32_t hits = 0;
    std::vector<uint64_t> shape; // per body: ring data pointer, capacity, first, count (cheap change check)
    uint64_t batch = 0;          // the message batch in which the radars were last flagged
};

std::unordered_map<uint8_t*, Cached> g_cache;
bool g_on = true, g_cache_off = false;
int g_verify_every = 8;
std::vector<uint8_t*> g_scratch, g_scratch_radars;

// stats
uint64_t g_msgs = 0, g_hits = 0, g_walks = 0, g_components_walked = 0, g_cycles = 0, g_verified = 0, g_batches = 0, g_repeat = 0;
std::unordered_set<uint8_t*> g_batch_seen;
uint64_t g_batch_id = 0;
uint64_t g_skipped = 0;
std::vector<uint64_t> g_shape;
ULONGLONG g_window = 0;
uint64_t g_window_tsc = 0;

// O(bodies): every body's component ring header. Equal shape within one batch = flags still set, nothing to do.
// false: a ring isn't one (ring_bad).
bool read_shape(uint8_t* bodies_ring, std::vector<uint64_t>& out)
{
    out.clear();
    Ring bodies = ring_at(bodies_ring);
    out.push_back(reinterpret_cast<uint64_t>(bodies.data) ^ (uint64_t(bodies.count) << 48));
    if (ring_bad(bodies)) return false;
    bool ok = true;
    for (uint32_t b = 0; b < bodies.count; b++) {
        Ring comps = ring_at(ring_get(bodies, b) + g_body_components);
        out.push_back(reinterpret_cast<uint64_t>(comps.data));
        out.push_back(uint64_t(comps.cap) | uint64_t(comps.first) << 32);
        out.push_back(comps.count);
        if (ring_bad(comps)) ok = false;
    }
    return ok;
}

// false: a ring isn't one (ring_bad); its components are left out.
bool read_components(uint8_t* bodies_ring, std::vector<uint8_t*>& out)
{
    out.clear();
    Ring bodies = ring_at(bodies_ring);
    if (ring_bad(bodies)) return false;
    bool ok = true;
    for (uint32_t b = 0; b < bodies.count; b++) {
        Ring comps = ring_at(ring_get(bodies, b) + g_body_components);
        if (ring_bad(comps)) {
            ok = false;
        } else if (comps.count && comps.first >= comps.cap) {
            for (uint32_t c = 0; c < comps.count; c++) out.push_back(ring_get(comps, c));
        } else {
            for (const auto part : physics::ring_segments(comps.data, comps.cap, comps.first, comps.count))
                if (!part.empty()) out.insert(out.end(), part.begin(), part.end());
        }
        out.push_back(nullptr);
    }
    return ok;
}

// The game's walk: radar cast results in order (flags not set here).
void walk(const std::vector<uint8_t*>& components, std::vector<uint8_t*>& radars)
{
    radars.clear();
    for (uint8_t* c : components) {
        if (!c) continue;
        auto cast = (*reinterpret_cast<Cast_t**>(c))[kCompCastSlot / 8];
        uint8_t* r = cast(c);
        if (r && *reinterpret_cast<int*>(*reinterpret_cast<uint8_t**>(r + kRadarDef) + g_def_type) == kRadarType) radars.push_back(r);
    }
    g_walks++;
    g_components_walked += components.size();
}

void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (!g_window) {
        g_window = now;
        g_window_tsc = __rdtsc();
        return;
    }
    if (now - g_window < 5000) return;
    double secs = (now - g_window) / 1000.0;
    double cyc_per_ms = double(__rdtsc() - g_window_tsc) / (secs * 1000.0);
    swlog("radar msgs 5s: %.0f messages/s (%.1f per tick, %.0f%% repeat a vehicle already flagged that tick, %.0f%% skipped), %.0f%% cache hits,"
          " %.0f walks/s of %.0f components avg, %.3f ms/s, %llu verified, %zu vehicles cached%s",
          g_msgs / secs, g_batches ? double(g_msgs) / g_batches : 0.0, g_msgs ? 100.0 * g_repeat / g_msgs : 0.0,
          g_msgs ? 100.0 * g_skipped / g_msgs : 0.0, g_msgs ? 100.0 * g_hits / g_msgs : 0.0, g_walks / secs, g_walks ? double(g_components_walked) / g_walks : 0.0,
          g_cycles / cyc_per_ms / secs, static_cast<unsigned long long>(g_verified), g_cache.size(), g_cache_off ? " (cache off)" : "");
    g_skipped = 0;
    g_msgs = g_hits = g_walks = g_components_walked = g_cycles = g_batches = g_repeat = 0;
    g_window = now;
    g_window_tsc = __rdtsc();
}

void __fastcall radar_message(uint8_t* game, uint8_t* msg)
{
    uint64_t t0 = __rdtsc();
    g_msgs++;
    uint8_t* vehicle = g_find(game + game_vehicles(),*reinterpret_cast<int*>(msg + kMsgVehicleId));
    if (!vehicle || !g_valid(vehicle)) return;
    uint8_t* bodies = *reinterpret_cast<uint8_t**>(vehicle + kVehicleBodies);
    if (!bodies) return;
    if (!g_batch_seen.insert(vehicle).second) g_repeat++;

    const bool shape_ok = read_shape(bodies, g_shape);
    if (!g_cache_off && shape_ok) {
        auto it = g_cache.find(vehicle);
        if (it != g_cache.end() && it->second.batch == g_batch_id && it->second.shape == g_shape) {
            g_skipped++; // flagged earlier in this batch, same components: setting 1 again changes nothing
            g_cycles += __rdtsc() - t0;
            return;
        }
    }
    if (!read_components(bodies, g_scratch) || !shape_ok) {
        // a ring that isn't one (ring_bad): the walk without it, nothing cached for this vehicle
        g_cache.erase(vehicle);
        walk(g_scratch, g_scratch_radars);
        for (uint8_t* r : g_scratch_radars) r[kRadarFlag] = 1;
        g_cycles += __rdtsc() - t0;
        return;
    }
    std::vector<uint8_t*>* radars = nullptr;
    if (!g_cache_off) {
        auto it = g_cache.find(vehicle);
        if (it != g_cache.end() && it->second.components == g_scratch) {
            Cached& c = it->second;
            if (g_verify_every > 0 && ++c.hits % g_verify_every == 0) {
                walk(g_scratch, g_scratch_radars);
                g_verified++;
                if (g_scratch_radars != c.radars) {
                    swlog("radar msgs: cached radar list of a vehicle differs from a fresh walk (%zu vs %zu); cache off",
                          c.radars.size(), g_scratch_radars.size());
                    g_cache_off = true;
                    g_cache.clear();
                    radars = &g_scratch_radars;
                }
            } else {
                g_hits++;
            }
            if (!radars) radars = &c.radars;
        } else {
            Cached& c = g_cache[vehicle];
            c.components = g_scratch;
            walk(g_scratch, c.radars);
            c.hits = 0;
            radars = &c.radars;
        }
    } else {
        walk(g_scratch, g_scratch_radars);
        radars = &g_scratch_radars;
    }
    for (uint8_t* r : *radars) r[kRadarFlag] = 1;
    if (!g_cache_off) {
        auto it = g_cache.find(vehicle);
        if (it != g_cache.end()) {
            it->second.shape = g_shape;
            it->second.batch = g_batch_id;
        }
    }
    g_cycles += __rdtsc() - t0;
}

// One message batch per call: drop cache entries of vehicles that are gone (pointer reuse) once a batch.
void __fastcall apply_detour(void* a, void* b, void* c, void* d, void* e, void* f)
{
    g_batch_seen.clear();
    g_batches++;
    g_batch_id++;
    o_apply(a, b, c, d, e, f);
    if (g_cache.size() > 4096) g_cache.clear();
    maybe_log();
}

uint8_t* alloc_above(uintptr_t base, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = 0x10000000; d < 0xF0000000; d += gran) {
        uintptr_t a = (base + d) & ~(gran - 1);
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
            return static_cast<uint8_t*>(p);
    }
    return nullptr;
}

int32_t rel32_at(const uint8_t* p)
{
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}
uint32_t u32_at(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

// One occurrence of what in [from, to): its address, else nullptr (none or several).
const uint8_t* find_once(const uint8_t* from, const uint8_t* to, std::initializer_list<uint8_t> what)
{
    const uint8_t* hit = nullptr;
    const size_t n = what.size();
    for (const uint8_t* q = from; q + n <= to; q++)
        if (!memcmp(q, what.begin(), n)) {
            if (hit) return nullptr;
            hit = q;
        }
    return hit;
}

struct ServerCase {
    uint32_t* entry = nullptr; // the jump table entry
    int type = 0;              // its message number
    uintptr_t done = 0, find = 0, valid = 0;
    uint32_t vehicles = 0, def_type = 0, components = 0;
    uint8_t game_reg = 0;
};

// The radar case at t, if t is one: its offsets, calls and done label (else false).
bool read_case(uintptr_t t, uintptr_t fn, uintptr_t end, ServerCase* c)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(t);
    if (t < fn || t + 0x100 > end || p[0] != 0x49 || p[1] != 0x8D) return false;
    int n = 0;
    if (p[2] == 0x8C && p[3] == 0x24) c->game_reg = 0xE1, n = 4;
    else if (p[2] == 0x8D) c->game_reg = 0xE9, n = 3;
    else return false;
    c->vehicles = u32_at(p + n);
    p += n + 4;
    static const uint8_t a[] = {0x8B, 0x50, 0x10, 0xE8};
    static const uint8_t b[] = {0x48, 0x8B, 0xD8, 0x48, 0x85, 0xC0, 0x0F, 0x84};
    static const uint8_t d[] = {0x48, 0x8B, 0xC8, 0xE8};
    static const uint8_t e[] = {0x84, 0xC0, 0x0F, 0x84};
    static const uint8_t f[] = {0x48, 0x8D, 0x4B, 0x08, 0xE8};
    if (memcmp(p, a, sizeof a)) return false;
    c->find = reinterpret_cast<uintptr_t>(p + 8) + rel32_at(p + 4);
    p += 8;
    if (memcmp(p, b, sizeof b)) return false;
    c->done = reinterpret_cast<uintptr_t>(p + 12) + rel32_at(p + 8);
    p += 12;
    if (memcmp(p, d, sizeof d)) return false;
    c->valid = reinterpret_cast<uintptr_t>(p + 8) + rel32_at(p + 4);
    p += 8;
    if (memcmp(p, e, sizeof e) || reinterpret_cast<uintptr_t>(p + 8) + rel32_at(p + 4) != c->done) return false;
    p += 8;
    if (memcmp(p, f, sizeof f)) return false;
    static const uint8_t deref[] = {0x48, 0x8B, 0x01, 0xC3};
    if (memcmp(reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(p + 9) + rel32_at(p + 5)), deref, sizeof deref)) return false;
    const uint8_t* w = p + 9;
    const uint8_t* we = w + 0xa0;
    const uint8_t* comps = nullptr;
    for (const uint8_t* q = w; q + 7 <= we; q++)
        if (q[0] == 0x48 && q[1] == 0x8D && (q[2] & 0xC7) == 0x80 && u32_at(q + 3) >= 0x100 && u32_at(q + 3) < 0x1000) {
            if (comps) return false;
            comps = q;
        }
    if (comps) c->components = u32_at(comps + 3);
    if (!comps || !find_once(w, we, {0xFF, 0x92, 0x18, 0x01, 0x00, 0x00}) || !find_once(w, we, {0x48, 0x8B, 0x48, 0x58}) ||
        !find_once(w, we, {0xC6, 0x80, 0xD8, 0x06, 0x00, 0x00, 0x01}))
        return false;
    const uint8_t* cmp = nullptr;
    for (const uint8_t* q = w; q + 7 <= we; q++)
        if (q[0] == 0x83 && q[1] == 0xB9 && q[6] == kRadarType) {
            if (cmp) return false;
            cmp = q;
        }
    if (!cmp) return false;
    c->def_type = u32_at(cmp + 2);
    return c->vehicles >= 0x8000 && c->vehicles <= 0x40000 && c->def_type >= 0x800 && c->def_type <= 0x2000 && c->done > fn &&
           c->done < end && c->find != c->valid;
}

// Dedicated server: the radar case of the server's tick-message handler fn, through its own jump table.
bool find_server_case(uintptr_t fn, ServerCase* out)
{
    DWORD64 image = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(fn, &image, nullptr);
    if (!rf || image + rf->BeginAddress != fn) return false;
    const uintptr_t end = image + rf->EndAddress;
    const uint8_t* b = reinterpret_cast<const uint8_t*>(fn);
    const uint8_t* e = reinterpret_cast<const uint8_t*>(end);
    const uint8_t* jt = nullptr;
    for (const uint8_t* q = b; q + 20 <= e; q++) {
        if (q[0] != 0x4C || q[1] != 0x8D || (q[2] & 0xC7) != 0x05) continue;
        const uint8_t reg = (q[2] >> 3) & 7;
        if (reinterpret_cast<uintptr_t>(q + 7) + rel32_at(q + 3) != image) continue;
        if (q[7] != 0x41 || q[8] != 0x8B || q[9] != 0x94 || q[10] != (0x88 | reg) || q[15] != 0x49 || q[16] != 0x03 ||
            q[17] != (0xD0 | reg) || q[18] != 0xFF || q[19] != 0xE2)
            continue;
        if (jt) return false;
        jt = q;
    }
    if (!jt) return false;
    const uint8_t* cmp = nullptr;
    for (const uint8_t* q = jt - 0x20; q < jt; q++)
        if (q[0] == 0x81 && q[1] == 0xF9) cmp = q;
    if (!cmp) return false;
    const uint32_t count = u32_at(cmp + 2) + 1;
    if (count < 0x40 || count > 0x400) return false;
    uint32_t* table = reinterpret_cast<uint32_t*>(image + u32_at(jt + 11));
    int found = 0;
    for (uint32_t i = 0; i < count; i++) {
        ServerCase c;
        if (!read_case(image + table[i], fn, end, &c)) continue;
        c.entry = &table[i];
        c.type = static_cast<int>(i) + 1;
        *out = c;
        found++;
    }
    return found == 1;
}

bool install()
{
    g_on = GetPrivateProfileIntW(L"radar", L"cache_messages", 1, settings_ini()) != 0;
    g_verify_every = static_cast<int>(GetPrivateProfileIntW(L"radar", L"verify_every", 64, settings_ini()));
    if (!g_on) {
        swlog("radar msgs: off in settings.ini");
        return true;
    }
    uintptr_t base = game_base();
    uint32_t* entry = nullptr;
    uintptr_t done = 0;
    uint8_t game_reg = 0xE9;
    const bool server = dedicated_server();
    if (server || game_build() >= kGameBuild_1_15_28) {
        const uintptr_t apply = game_live(kApplyMessages);
        if (!apply) return false; // logged and counted: not ported to this build
        ServerCase c;
        if (!find_server_case(apply, &c)) {
            game_code_missing("the radar case of the tick-message handler (not the expected code)");
            return false;
        }
        g_game_vehicles = c.vehicles, g_def_type = c.def_type, g_body_components = c.components;
        g_find = reinterpret_cast<Find_t>(c.find);
        g_valid = reinterpret_cast<Valid_t>(c.valid);
        entry = c.entry, done = c.done, game_reg = c.game_reg;
        swlog("radar msgs: message 0x%x's case found in the %s's own handler (vehicle table +0x%x, body components +0x%x, "
              "definition type +0x%x)", c.type, server ? "server" : "game", c.vehicles, c.components, c.def_type);
    } else {
        g_game_vehicles = game_field("game", 0x16a48);
        if (!g_game_vehicles) {
            swlog("radar msgs: the game object's vehicle table can't be located on this build; off");
            return true;
        }
        // translate the table, then index it (only the table's start is in the port table)
        // The message number differs between builds. On a later build this guess is checked against the ported case
        // address below, so a renumbered message switches the part off.
        const int type = per_build(kType, kType + 1);
        entry = reinterpret_cast<uint32_t*>(game_ptr<uint8_t*>(kJumpTable) + (type - 1) * 4);
        if (*entry != static_cast<uint32_t>(game_live(kCase94) - base)) {
            swlog("radar msgs: jump table entry for 0x94 is 0x%x, not the expected case; off", *entry);
            return true;
        }
        g_find = game_ptr<Find_t>(kFindVehicle);
        g_valid = game_ptr<Valid_t>(kVehicleValid);
        done = game_live_if_mapped(kCaseDone); // builds before 1.15.28 only (see above)
        if (!done) {
            game_code_missing("the radar case's done label");
            return false;
        }
    }
    uint8_t* stub = alloc_above(base, 4096);
    if (!stub || reinterpret_cast<uintptr_t>(stub) - base > 0xFFFFFF00ull) {
        swlog("radar msgs: no memory within 4 GB above the game; off");
        return true;
    }
    if (!hook_game(kApplyMessages, reinterpret_cast<void*>(&apply_detour), reinterpret_cast<void**>(&o_apply))) return false;

    uint8_t* p = stub;
    auto emit = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t x : bytes) *p++ = x;
    };
    auto emit64 = [&](uint64_t v) {
        memcpy(p, &v, 8);
        p += 8;
    };
    emit({0x4C, 0x89, game_reg});
    emit({0x48, 0x89, 0xC2});
    uint8_t* frame = nullptr;
    p = stub_frame::enter(p, static_cast<uint64_t>(done), &frame);
    emit({0x48, 0xB8});
    emit64(reinterpret_cast<uint64_t>(&radar_message));
    emit({0xFF, 0xD0});
    p = stub_frame::leave(p);
    uint8_t* frame_end = p;
    emit({0x48, 0xB8});
    emit64(static_cast<uint64_t>(done));
    emit({0xFF, 0xE0});
    FlushInstructionCache(GetCurrentProcess(), stub, p - stub);
    stub_frame::Table unwind(stub, stub + 2048, stub + 4096, 1);
    unwind.add(frame, frame_end, stub_frame::frame_info(unwind));
    if (!unwind.commit()) swlog("radar msgs: the stub's unwind data couldn't be registered");

    DWORD old;
    if (!VirtualProtect(entry, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    *entry = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(stub) - base);
    VirtualProtect(entry, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), entry, 4);
    swlog("radar msgs: tick message 0x94 handled with a per-vehicle radar list (verify every %d hits; \"radar msgs 5s\" lines)",
          g_verify_every);
    return true;
}

HookRegistrar reg{{"radar_msg", /*needs_known_build=*/true, &install}};

} // namespace
