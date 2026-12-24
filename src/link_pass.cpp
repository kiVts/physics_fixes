#include "game.h"
#include "hooks.h"
#include "log.h"
#include "patch_stub.h"
#include "resolve.h"
#include "standalone_fast_spawn.h"

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace {

int g_mode = 1;
LARGE_INTEGER g_freq{};

struct CallState {
    const uint8_t* owner = nullptr;
    uint64_t sum = 0;
    uint32_t bodies = 0, links_first = 0;
    uint64_t run = 0, skipped = 0, changed = 0, changed_skippable = 0;
    LONGLONG start = 0;
    bool last_ran = false;       // the previous pass of this call ran
    uint64_t start_hash = 0;     // the link list's hash when the last pass that ran started
    bool prev_skippable = false; // verify mode: the previous pass would have been skipped
    bool logged = false;
};
thread_local CallState t_call;

struct Ring {
    uintptr_t data;
    uint32_t cap, head, count;
};
Ring ring_at(const uint8_t* p)
{
    Ring r;
    memcpy(&r.data, p, 8);
    memcpy(&r.cap, p + 8, 4);
    memcpy(&r.head, p + 0xc, 4);
    memcpy(&r.count, p + 0x10, 4);
    return r;
}

// Where a body keeps its component count: read at install from the game's own check in the outer loop (it moves with
// game updates).
uint32_t g_body_components = 0;

uint64_t component_sum(const uint8_t* owner)
{
    Ring b = ring_at(owner);
    if (!b.data || !b.cap) return 0;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < b.count; i++) {
        auto body = *reinterpret_cast<const uint8_t* const*>(b.data + uint64_t((b.head + i) % b.cap) * 8);
        if (body) sum += *reinterpret_cast<const uint32_t*>(body + g_body_components);
    }
    return sum;
}

uint64_t link_hash(const uint8_t* owner)
{
    Ring l = ring_at(owner + 0x50);
    uint64_t h = 1469598103934665603ull ^ l.count;
    if (!l.data || !l.cap) return h;
    for (uint32_t i = 0; i < l.count; i++) {
        auto e = reinterpret_cast<const uint8_t*>(l.data + uint64_t((l.head + i) % l.cap) * 0x30);
        for (int k = 0; k < 0x30; k++) h = (h ^ e[k]) * 1099511628211ull;
    }
    return h;
}

void finish(CallState& s)
{
    if (!s.owner || s.logged || (s.bodies < 64 && !s.changed && !s.changed_skippable)) return;
    s.logged = true;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double ms = double(now.QuadPart - s.start) * 1000.0 / double(g_freq.QuadPart);
    if (g_mode == 2) {
        swlog("link pass (verify): %u bodies, %u links, %llu passes run (%llu changed the links), %llu would have been "
              "skipped; %llu of those changed the links%s; %.0f ms to the last pass",
              s.bodies, s.links_first, static_cast<unsigned long long>(s.run), static_cast<unsigned long long>(s.changed),
              static_cast<unsigned long long>(s.skipped), static_cast<unsigned long long>(s.changed_skippable),
              s.changed_skippable ? " (NOT SAFE TO SKIP)" : "", ms);
    } else {
        swlog("link pass: %u bodies, %u links, %llu passes run (%llu changed the links), %llu repeats skipped; %.0f ms "
              "to the last pass",
              s.bodies, s.links_first, static_cast<unsigned long long>(s.run), static_cast<unsigned long long>(s.changed),
              static_cast<unsigned long long>(s.skipped), ms);
    }
}

// Called from the stub at the start of every link pass (links present). true = run it.
extern "C" bool __cdecl link_pass_decide(const uint8_t* owner, const uint8_t* site_rsp)
{
    CallState& s = t_call;
    uint32_t outer = *reinterpret_cast<const uint32_t*>(site_rsp + 0x28);
    uint64_t sum = component_sum(owner);
    Ring b = ring_at(owner);
    if (outer == 0 || s.owner != owner) {
        finish(s);
        s = CallState{};
        s.owner = owner;
        s.bodies = b.count;
        s.links_first = ring_at(owner + 0x50).count;
        QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&s.start));
        s.sum = sum;
        s.run = 1;
        s.last_ran = true;
        s.start_hash = link_hash(owner);
        if (b.count == 1) finish(s);
        return true;
    }
    // Did the last pass change the link list? Only a pass that ran can have (nothing else writes the list), so the
    // list is hashed only after one.
    bool changed_by_last = false;
    uint64_t h = 0;
    if (s.last_ran) {
        h = link_hash(owner);
        changed_by_last = h != s.start_hash;
        if (changed_by_last) s.changed++;
    }
    if (g_mode == 2 && s.prev_skippable && changed_by_last) s.changed_skippable++;
    bool skippable = sum == s.sum && !changed_by_last;
    bool last = outer + 1 >= b.count;
    bool run = g_mode == 2 || !skippable;
    if (skippable) s.skipped++;
    if (run) {
        s.run++;
        s.start_hash = s.last_ran ? h : link_hash(owner);
    }
    s.prev_skippable = skippable;
    s.last_ran = run;
    s.sum = sum;
    if (last) finish(s);
    return run;
}

bool bytes_at(const uint8_t* p, const char* hex)
{
    for (; *hex; hex++) {
        if (*hex == ' ') continue;
        auto nib = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
        if (*p++ != uint8_t(nib(hex[0]) << 4 | nib(hex[1]))) return false;
        hex++;
    }
    return true;
}

const uint8_t* find_in(const uint8_t* lo, const uint8_t* hi, const char* hex, size_t len)
{
    const uint8_t* found = nullptr;
    for (const uint8_t* p = lo; p + len <= hi; p++) {
        if (!bytes_at(p, hex)) continue;
        if (found) return nullptr;
        found = p;
    }
    return found;
}

// Where the stub continues: the game's "no links / skip" exit, or its link loop.
const uint8_t* g_after = nullptr;
const uint8_t* g_loop = nullptr;
extern "C" const uint8_t* __cdecl link_pass_entry(const uint8_t* owner, const uint8_t* site_rsp)
{
    if (*reinterpret_cast<const uint32_t*>(owner + 0x60) == 0) return g_after; // the game's own test
    return link_pass_decide(owner, site_rsp) ? g_loop : g_after;
}

bool link_pass_patch(uint8_t* site, const uint8_t* after, uint8_t* mem)
{
    patch_stub::Emit e{mem};
    patch_stub::stub(e, "48 89 F1 48 8D 55 10", reinterpret_cast<const void*>(&link_pass_entry));
    const size_t end = e.n;
    g_after = after;
    g_loop = site + 10;
    if (!e.range || !patch_stub::finish(mem, e.n, {{0, end}})) return false;
    return patch_stub::write_call(site, 10, mem);
}

bool install()
{
    if (standalone_fast_spawn("vehicle link pass")) return true;
    g_mode = static_cast<int>(GetPrivateProfileIntW(L"load", L"link_pass", 1, settings_ini()));
    if (g_mode <= 0) {
        swlog("link pass: off in settings.ini");
        return true;
    }
    if (g_mode > 2) g_mode = 1;
    QueryPerformanceFrequency(&g_freq);

    uintptr_t hit = native_find_pattern("c7 44 24 20 00 00 00 00 83 7e 60 00 0f 86 ?? ?? ?? ?? 4c 8d 46 50");
    if (!hit) {
        swlog("link pass: the game's link section wasn't found (game update?), left as it is");
        return true;
    }
    auto* site = reinterpret_cast<uint8_t*>(hit + 8);
    uintptr_t fb = 0, fe = 0;
    if (!native_function_bounds(hit, &fb, &fe) || fe - fb > 0x4000) {
        swlog("link pass: no function bounds for the link section, left as it is");
        return true;
    }
    auto* lo = reinterpret_cast<const uint8_t*>(fb);
    auto* hi = reinterpret_cast<const uint8_t*>(fe);
    int32_t jbe_rel;
    memcpy(&jbe_rel, site + 6, 4);
    const uint8_t* after = site + 10 + jbe_rel;
    const uint8_t* count_check = nullptr;
    for (const uint8_t* p = lo; p + 7 <= site; p++) {
        if (!bytes_at(p, "41 39 88") || p[5] || p[6]) continue;
        count_check = count_check ? reinterpret_cast<const uint8_t*>(1) : p;
    }
    if (count_check > reinterpret_cast<const uint8_t*>(1)) memcpy(&g_body_components, count_check + 3, 4);
    bool ok = find_in(lo, site, "89 4c 24 28 3b c8 0f 84", 8) &&
              find_in(lo, site, "8b 46 0c 03 c1 33 d2 f7 76 08 48 8b 06 4c 8b 04 d0", 17) &&
              g_body_components >= 0x100 && g_body_components < 0x1000 && (g_body_components & 3) == 0 &&
              bytes_at(site + 10, "4c 8d 46 50") && bytes_at(site + 0x19, "41 8b 40 0c 03 44 24 20 33 d2 41 f7 70 08") &&
              bytes_at(site + 0x33, "44 8b 6e 10") && after > site && after < hi &&
              bytes_at(after, "8b 4c 24 28 ff c1 8b 44 24 38 e9");
    if (!ok) {
        swlog("link pass: the code around the link section differs from the known builds, left as it is");
        return true;
    }

    uint8_t* mem = patch_stub::alloc_near(reinterpret_cast<uintptr_t>(site), 0x1000);
    if (!mem) {
        swlog("link pass: no memory near the game's code, left as it is");
        return true;
    }
    if (!link_pass_patch(site, after, mem)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        swlog("link pass: couldn't write the jump (memory out of range or protection), left as it is");
        return true;
    }
    swlog("link pass: %s (vehicle bodies' link list resolved once per change instead of once per body; game+%#llx)",
          g_mode == 2 ? "verify mode, every pass still runs" : "on",
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(site) - game_base()));
    return true;
}

HookRegistrar reg{{"vehicle link pass", /*needs_known_build=*/false, &install}};

} // namespace
