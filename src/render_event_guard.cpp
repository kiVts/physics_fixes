
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace render_event_guard {

// The game's ring queue header.
struct Ring {
    uintptr_t* data;
    uint32_t cap, head, count;
};

uint32_t rd32(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

bool has(const uint8_t* f, size_t n, std::initializer_list<uint8_t> bytes)
{
    const size_t m = bytes.size();
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(f + i, bytes.begin(), m) == 0) return true;
    return false;
}

struct Site {
    size_t at = 0;
    uint32_t packet = 0; // simulation state: the current packet pointer
    uint32_t ring = 0;   // packet: the event ring
};
constexpr size_t kSiteBytes = 14;
constexpr size_t kLoopBytes = 0x40;

bool scan_handoff(const uint8_t* f, size_t n, Site& out)
{
    int found = 0;
    Site s;
    for (size_t i = 0; i + 26 + kLoopBytes <= n; i++) {
        if (!(f[i] == 0x48 && f[i + 1] == 0x8D && f[i + 2] == 0x8D && f[i + 7] == 0xE8 && f[i + 12] == 0x48 &&
              f[i + 13] == 0x8B && f[i + 14] == 0xBD && f[i + 19] == 0x48 && f[i + 20] == 0x81 && f[i + 21] == 0xC7))
            continue;
        const uint32_t packet = rd32(f + i + 3), ring = rd32(f + i + 22);
        if (packet != rd32(f + i + 15)) continue;
        const uint8_t* loop = f + i + 26;
        if (!has(loop, kLoopBytes, {0x39, 0x77, 0x10}) || !has(loop, kLoopBytes, {0x8B, 0x47, 0x0C}) ||
            !has(loop, kLoopBytes, {0xF7, 0x77, 0x08}) || !has(loop, kLoopBytes, {0x48, 0x8B, 0x07}) ||
            !has(loop, kLoopBytes, {0x48, 0x8B, 0x0C, 0xD0}) || !has(loop, kLoopBytes, {0x48, 0x8B, 0x01}) ||
            !has(loop, kLoopBytes, {0xFF, 0x50, 0x08}))
            continue;
        s.at = i + 12;
        s.packet = packet;
        s.ring = ring;
        found++;
    }
    // both are pointer-sized fields: 8-aligned
    if (found != 1 || s.packet < 0x10 || s.packet > 0x10000 || s.ring < 0x10 || s.ring > 0x10000 || (s.packet & 7) ||
        (s.ring & 7))
        return false;
    out = s;
    return true;
}

// What happened to one ring.
struct Result {
    uint32_t before = 0, kept = 0; // entries the game would have run (at most the capacity), entries left
    uint32_t bad_pointer = 0, not_event = 0, deleted = 0, duplicate = 0;
    bool bad_header = false;
    // the first entry taken out
    uint32_t first_index = UINT32_MAX;
    uintptr_t first_value = 0, first_vtable = 0;
    int first_reason = 0;
};

enum Reason { kKeep = 0, kBadPointer, kNotEvent, kDeleted, kDuplicate, kHeader };
enum Kind { kEvent = 0, kDeletedEvent, kOther };

using ReadFn = bool (*)(uintptr_t address, uintptr_t* value); // reads one qword, false if it can't
using ClassifyFn = int (*)(uintptr_t object, uintptr_t vtable); // Kind of a readable object

// A ring bigger than this is a broken header (131,072 entries were seen after a long main-thread stall).
constexpr uint32_t kMaxEntries = 1u << 20;

// Reused from call to call (no allocation once grown).
struct Scratch {
    std::vector<std::pair<uintptr_t, uint32_t>> live; // value, index of the entries that are events
    std::vector<uint8_t> why;                         // per index: Reason
    std::vector<uintptr_t> vtable;                    // per index: what it pointed at (for the log)
};

// Keeps the entries that point at a readable object `classify` calls an event, in their order, the first occurrence of
// each pointer only. A header the game's loop can't walk sanely (no storage, storage not readable at both ends, more than
// kMaxEntries, a head the 32-bit slot sum would wrap) runs nothing: count 0, every entry left alone. O(n log n).
// Allocates (scratch) before it changes anything, so an exception leaves the ring as it was.
Result sanitize(Ring* r, ReadFn read, ClassifyFn classify, Scratch& sc)
{
    Result res;
    res.before = r->count;
    if (!r->count) return res;
    uint32_t n = r->count < r->cap ? r->count : r->cap; // the slots past the capacity are the same slots again
    uintptr_t probe = 0;
    const bool header_ok = r->data && r->cap && r->count <= kMaxEntries && r->cap <= 4 * kMaxEntries &&
                           !(reinterpret_cast<uintptr_t>(r->data) & 7) &&
                           read(reinterpret_cast<uintptr_t>(r->data), &probe) &&
                           read(reinterpret_cast<uintptr_t>(r->data + (r->cap - 1)), &probe) &&
                           uint64_t(r->head) + n <= 0xFFFFFFFFull;
    if (!header_ok) {
        res.bad_header = true;
        res.first_index = 0;
        res.first_reason = kHeader;
        r->count = 0; // nothing the loop could read safely
        return res;
    }
    if (r->count > r->cap) res.bad_header = true;
    res.before = n;
    // the game's slot: uint32(head + i) % capacity (no 32-bit wrap here, checked above)
    auto at = [&](uint32_t i) -> uintptr_t& { return r->data[uint32_t(r->head + i) % r->cap]; };
    sc.live.clear();
    sc.why.assign(n, kKeep);
    sc.vtable.assign(n, 0);
    sc.live.reserve(n);
    for (uint32_t i = 0; i < n; i++) {
        const uintptr_t v = at(i);
        uintptr_t vt = 0;
        if (v < 0x10000 || v >= 0x7FFFFFFF0000ull || (v & 7) || !read(v, &vt)) sc.why[i] = kBadPointer;
        else {
            const int kind = classify(v, vt);
            if (kind == kEvent) sc.live.emplace_back(v, i);
            else sc.why[i] = uint8_t(kind == kDeletedEvent ? kDeleted : kNotEvent);
        }
        sc.vtable[i] = vt;
    }
    std::sort(sc.live.begin(), sc.live.end());
    for (size_t k = 1; k < sc.live.size(); k++)
        if (sc.live[k].first == sc.live[k - 1].first) sc.why[sc.live[k].second] = kDuplicate; // a later copy
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++) {
        const int why = sc.why[i];
        if (why != kKeep) {
            if (res.first_index == UINT32_MAX) {
                res.first_index = i;
                res.first_value = at(i);
                res.first_vtable = sc.vtable[i];
                res.first_reason = why;
            }
            (why == kBadPointer ? res.bad_pointer
             : why == kNotEvent ? res.not_event
             : why == kDeleted  ? res.deleted
                                : res.duplicate)++;
            continue;
        }
        if (kept != i) at(kept) = at(i); // kept < i: that slot was already read
        kept++;
    }
    if (res.bad_header && res.first_index == UINT32_MAX) {
        res.first_index = n;
        res.first_reason = kHeader;
    }
    r->count = kept;
    res.kept = kept;
    return res;
}

const char* reason_text(int why)
{
    switch (why) {
    case kBadPointer: return "not a readable object";
    case kNotEvent: return "not a render event";
    case kDeleted: return "an event already deleted";
    case kDuplicate: return "the same event again";
    case kHeader: return "ring header out of range";
    default: return "?";
    }
}

// The distinct targets of the E8 calls in f (code at va), in order.
void direct_calls(const uint8_t* f, size_t n, uintptr_t va, std::vector<uintptr_t>& out)
{
    out.clear();
    for (size_t i = 0; i + 5 <= n; i++) {
        if (f[i] != 0xE8) continue;
        const uintptr_t t = va + i + 5 + uintptr_t(intptr_t(int32_t(rd32(f + i + 1))));
        if (std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
    }
}

} // namespace render_event_guard

namespace {

using namespace render_event_guard;

constexpr const char* kEventClasses[] = {
    "event_create_object_atlas@c_resource_manager_deferred",
    "event_create_object_geometry@c_resource_manager_deferred",
    "event_create_object_instance_buffer@c_resource_manager_deferred",
    "event_create_object_target@c_resource_manager_deferred",
    "event_create_object_target_multisample@c_resource_manager_deferred",
    "event_create_object_texture@c_resource_manager_deferred",
    "event_create_object_texture_from_data@c_resource_manager_deferred",
    "event_destroy_object@c_resource_manager_deferred",
    "event_update_object_geometry_index@c_resource_manager_deferred",
    "event_update_object_geometry_vertex@c_resource_manager_deferred",
    "event_update_object_instance_buffer_subdata@c_resource_manager_deferred",
    "event_update_object_texture@c_resource_manager_deferred",
    "event_update_object_texture_region@c_resource_manager_deferred",
};
constexpr size_t kNumClasses = sizeof kEventClasses / sizeof kEventClasses[0];
constexpr const char* kEventBase = "event@c_resource_manager_deferred";
uintptr_t g_vtables[kNumClasses] = {};
uintptr_t g_base_vtable = 0; // the abstract base: an event's destructor puts it back before the delete
Site g_site;
std::atomic<bool> g_active{false};

// counters (main thread writes, the summary reads)
std::atomic<uint64_t> g_frames{0}, g_bad_frames{0}, g_dropped{0}, g_pointer{0}, g_not_event{0}, g_deleted{0}, g_dup{0},
    g_header{0};
int g_detail_logged = 0, g_unknown_logged = 0;
ULONGLONG g_last_summary = 0;
uint64_t g_summary_dropped = 0;

bool read_qword(uintptr_t a, uintptr_t* out)
{
    __try {
        *out = *reinterpret_cast<const volatile uintptr_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int classify_live(uintptr_t object, uintptr_t vtable)
{
    if (std::find(g_vtables, g_vtables + kNumClasses, vtable) != g_vtables + kNumClasses) return kEvent;
    if (vtable == g_base_vtable) return kDeletedEvent;
    if (native_object_is_a(reinterpret_cast<const void*>(object), kEventBase)) {
        if (g_unknown_logged < 5) {
            g_unknown_logged++;
            swlog("render event guard: an event class it doesn't list (vtable %p) kept; it is checked by RTTI from now on",
                  reinterpret_cast<void*>(vtable));
        }
        return kEvent;
    }
    return kOther;
}

void report(const Ring& r, const Result& res)
{
    if (g_detail_logged < 10) {
        g_detail_logged++;
        swlog("render event guard: took %u of %u entries out of this frame's render events before the game ran them "
              "(capacity %u, head %u): first at %u, %s (value %p, vtable %p); %u not readable, %u not events, "
              "%u already deleted, %u repeated%s; nothing freed",
              res.before - res.kept, res.before, r.cap, r.head, res.first_index, reason_text(res.first_reason),
              reinterpret_cast<void*>(res.first_value), reinterpret_cast<void*>(res.first_vtable), res.bad_pointer,
              res.not_event, res.deleted, res.duplicate, res.bad_header ? ", bad ring header" : "");
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_last_summary >= 60000) {
        g_last_summary = now;
        const uint64_t dropped = g_dropped.load();
        swlog("render event guard 60s: %llu entries taken out in all (%llu since the last line) over %llu of %llu "
              "frames: %llu not readable, %llu not events, %llu already deleted, %llu repeated, %llu bad ring headers",
              static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(dropped - g_summary_dropped),
              static_cast<unsigned long long>(g_bad_frames.load()), static_cast<unsigned long long>(g_frames.load()),
              static_cast<unsigned long long>(g_pointer.load()), static_cast<unsigned long long>(g_not_event.load()),
              static_cast<unsigned long long>(g_deleted.load()), static_cast<unsigned long long>(g_dup.load()),
              static_cast<unsigned long long>(g_header.load()));
        g_summary_dropped = dropped;
    }
}

void handoff_handler(swml4::patch::Registers& regs)
{
    if (!g_active.load(std::memory_order_acquire) || regs.rdi < 0x10000) return;
    static Scratch scratch; // main thread only
    Ring* r = reinterpret_cast<Ring*>(regs.rdi);
    g_frames.fetch_add(1, std::memory_order_relaxed);
    uintptr_t count = 0;
    if (!read_qword(regs.rdi + 0x10, &count) || !uint32_t(count)) return;
    Result res;
    try {
        res = sanitize(r, &read_qword, &classify_live, scratch);
    } catch (...) { // out of memory for the scratch: the ring is unchanged, the game runs it as it would have
        g_active.store(false, std::memory_order_release);
        swlog("render event guard: out of memory checking %u render events; off for this session", uint32_t(count));
        return;
    }
    if (res.kept == res.before && !res.bad_header) return;
    g_bad_frames.fetch_add(1, std::memory_order_relaxed);
    g_dropped.fetch_add(res.before - res.kept, std::memory_order_relaxed);
    g_pointer.fetch_add(res.bad_pointer, std::memory_order_relaxed);
    g_not_event.fetch_add(res.not_event, std::memory_order_relaxed);
    g_deleted.fetch_add(res.deleted, std::memory_order_relaxed);
    g_dup.fetch_add(res.duplicate, std::memory_order_relaxed);
    if (res.bad_header) g_header.fetch_add(1, std::memory_order_relaxed);
    report(*r, res);
}

bool scan_live(uintptr_t f, uintptr_t end, Site& s)
{
    __try {
        return scan_handoff(reinterpret_cast<const uint8_t*>(f), size_t(end - f), s);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool find_handoff(uintptr_t& fn, Site& site)
{
    const uintptr_t vt = native_find_vtable("c_game_state_simulation");
    if (!vt) return false;
    const uintptr_t slot7 = reinterpret_cast<const uintptr_t*>(vt)[7];
    uintptr_t b = 0, e = 0;
    if (!native_function_bounds(slot7, &b, &e) || b != slot7 || e - b > 0x4000) return false;
    std::vector<uintptr_t> targets; // stray E8 bytes inside other instructions give targets that aren't function starts
    direct_calls(reinterpret_cast<const uint8_t*>(b), size_t(e - b), b, targets);
    int found = 0;
    for (uintptr_t t : targets) {
        uintptr_t tb = 0, te = 0;
        if (!native_function_bounds(t, &tb, &te) || tb != t || te - tb > 0x4000) continue;
        Site s;
        if (!scan_live(t, te, s)) continue;
        fn = t;
        site = s;
        found++;
    }
    return found == 1;
}

bool install()
{
    if (!GetPrivateProfileIntW(L"fixes", L"render_event_guard", 1, settings_ini())) {
        swlog("render event guard: off in settings.ini");
        return true;
    }
    for (size_t i = 0; i < kNumClasses; i++) {
        g_vtables[i] = native_find_vtable(kEventClasses[i]);
        if (!g_vtables[i]) {
            swlog("render event guard: the render event class %s isn't in this game; off", kEventClasses[i]);
            game_code_missing("the render event classes (render event guard)");
            return false;
        }
    }
    g_base_vtable = native_find_vtable(kEventBase);
    if (!g_base_vtable) {
        game_code_missing("the render event base class (render event guard)");
        return false;
    }
    uintptr_t fn = 0;
    Site s;
    if (!find_handoff(fn, s)) {
        game_code_missing("the render packet handoff (render event guard)");
        return false;
    }
    uint8_t expected[kSiteBytes] = {0x48, 0x8B, 0xBD, 0, 0, 0, 0, 0x48, 0x81, 0xC7};
    memcpy(expected + 3, &s.packet, 4);
    memcpy(expected + 10, &s.ring, 4);
    g_site = s;
    if (!swml4::patch::mid_hook(reinterpret_cast<uint8_t*>(fn + s.at), expected, kSiteBytes, &handoff_handler)) {
        swlog("render event guard: the handoff couldn't be patched (another mod changed it?); left as it was");
        return false;
    }
    g_active.store(true, std::memory_order_release);
    swlog("render event guard: on (render packet at simulation +0x%x, its events at +0x%x, %zu event classes; entries "
          "that aren't live render events are taken out before the game runs them)",
          s.packet, s.ring, kNumClasses);
    return true;
}

HookRegistrar reg{{"render event guard", /*needs_known_build=*/false, &install, HookSide::client}}; // the main thread

} // namespace
