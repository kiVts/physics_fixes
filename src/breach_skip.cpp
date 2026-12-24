
#include "damage_settings.h"
#include "breach_flow.h"
#include "breach_share.h"
#include "breach_skip.h"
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

uint32_t g_ring = 0;
std::atomic<uint64_t> g_calls{0}, g_ran{0};
breach_skip::Incremental* g_inc = nullptr; // [breach_cleanup] incremental=1
breach_skip::ListCap* g_cap = nullptr;     // [breach_flow] max_copies=K (merge=1: K = 1)
breach_skip::GroupFns g_group_fns;
breach_skip::Shared* g_share = nullptr;    // [breach_cleanup] share=1
void(__fastcall* o_destroy)(void* group) = nullptr;
constexpr uint32_t kDefaultMaxCopies = 0; // [breach_flow] max_copies default (0: every copy kept, as the game)
uint32_t g_verify_every = 0;
std::atomic<uint64_t> g_verify_n{0}, g_from_middle{0}, g_verified{0};
std::atomic<bool> g_inc_off{false};
std::atomic<bool> g_share_wrong{false};
std::atomic<bool> g_logging{false};
ULONGLONG g_last_log = 0;

void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    bool expected = false;
    if (!g_logging.compare_exchange_strong(expected, true)) return;
    if (now - g_last_log >= 5000) {
        if (g_last_log) {
            uint64_t calls = g_calls.exchange(0), ran = g_ran.exchange(0);
            double s = double(now - g_last_log) / 1000.0;
            const uint64_t middle = g_from_middle.exchange(0), verified = g_verified.exchange(0);
            swlog("breach cleanup 5s: %.1f bodies with breach groups/s, cleanup ran for %.1f/s (something to remove; "
                  "%.1f/s of them only over the groups added since), skipped for the rest; %llu checked against the full "
                  "walk",
                  calls / s, ran / s, middle / s, static_cast<unsigned long long>(verified));
            if (g_share && g_share->lists.load())
                swlog("breach cleanup 5s: %lld block lists of the breach groups share %lld arrays: %.1f MB, about %.1f if each had its own",
                      static_cast<long long>(g_share->lists.load()), static_cast<long long>(g_share->arrays.load()),
                      double(g_share->bytes.load()) / 1048576.0, double(g_share->instead.load()) / 1048576.0);
        }
        g_last_log = now;
    }
    g_logging.store(false);
}

void __fastcall destroy_detour(void* group)
{
    g_share->release(static_cast<breach_skip::Ring*>(group));
    o_destroy(group);
}

// Called by the stub with the body: -1 = nothing to remove (straight to the flow loop), else the group index the
// game's cleanup starts at.
int64_t __fastcall stub_need_cleanup(uintptr_t body)
{
    auto& groups = *reinterpret_cast<breach_skip::Ring*>(body + g_ring);
    breach_flow::t_cleanup_body = reinterpret_cast<const uint8_t*>(body);
    breach_flow::t_cleanup_start = -1;
    // the list cap first: copies past max_copies never reach the cleanup or the flow
    const bool cap = g_cap && !breach_flow::g_replay_on.load(std::memory_order_relaxed); // the replay caps itself
    const int64_t capped = cap ? g_cap->apply(reinterpret_cast<const uint8_t*>(body), &groups, g_group_fns) : -1;
    if (groups.count == 0) {
        if (g_inc) g_inc->start(reinterpret_cast<const uint8_t*>(body), groups); // nothing is remembered of an older body here
        breach_flow::t_cleanup_start = capped;
        return -1; // the game skips to the flow loop itself
    }
    int64_t start;
    if (g_inc && !g_inc_off.load(std::memory_order_relaxed)) {
        std::pair<uint32_t, uint32_t> checked;
        start = g_inc->start(reinterpret_cast<const uint8_t*>(body), groups, &checked);
        if (g_share) g_share->share(reinterpret_cast<const uint8_t*>(body), groups, checked.first, checked.second);
        if (g_verify_every && g_verify_n.fetch_add(1, std::memory_order_relaxed) % g_verify_every == 0) {
            // the full walk must agree: nothing to remove, or nothing before the start index
            g_verified.fetch_add(1, std::memory_order_relaxed);
            if (g_share)
                if (const uint32_t wrong = g_share->check(reinterpret_cast<const uint8_t*>(body), groups); wrong && !g_share_wrong.exchange(true))
                    swlog("breach cleanup: %u shared block lists of a body DIFFER from what they were left as (please report)", wrong);
            const bool full = breach_skip::need_cleanup(groups);
            const bool ok = start < 0 ? !full : (start == 0 || !breach_skip::need_cleanup_range(groups, 0, uint32_t(start)));
            if (!ok && !g_inc_off.exchange(true)) {
                swlog("breach cleanup: the incremental check said %lld, the full walk %s; incremental check off for this "
                      "session (please report)",
                      static_cast<long long>(start), full ? "finds something to remove" : "finds nothing");
                start = full ? 0 : -1;
            }
        }
    } else {
        start = breach_skip::need_cleanup(groups) ? 0 : -1;
    }
    if (g_share && start >= 0) g_share->before_cleanup(reinterpret_cast<const uint8_t*>(body), groups, uint32_t(start));
    if (cap && start >= 0) g_cap->note_cleanup(reinterpret_cast<const uint8_t*>(body), start);
    // for the flow's group caches: the lowest group index that may have changed in this call
    breach_flow::t_cleanup_start = start < 0 ? capped : capped < 0 ? start : std::min(start, capped);
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (start >= 0) g_ran.fetch_add(1, std::memory_order_relaxed);
    if (start > 0) g_from_middle.fetch_add(1, std::memory_order_relaxed);
    maybe_log();
    return start;
}

// The shared lists: the group's destructor from the cleanup's call, its code as it was read, and the frees it makes the
// ones the cleanup makes for the same arrays.
bool install_share(uintptr_t fn, const breach_flow_code::CleanupShape& shape)
{
    using breach_flow::call_target;
    const auto* p = reinterpret_cast<const uint8_t*>(fn);
    if (p[shape.destroy] != 0xE8 || p[shape.release] != 0xE8 || p[shape.free] != 0xE8) return false;
    const uintptr_t destroy = call_target(p, fn, shape.destroy), free_array = call_target(p, fn, shape.free);
    const auto* d = reinterpret_cast<const uint8_t*>(destroy);
    if (!breach_skip::is_group_destroy(d, destroy, free_array, call_target(p, fn, shape.release))) return false;
    auto* share = new breach_skip::Shared;
    share->free_array = reinterpret_cast<void(__fastcall*)(void*)>(free_array);
    g_share = share; // the hook uses it from its first call
    if (hook_address(destroy, reinterpret_cast<void*>(&destroy_detour), reinterpret_cast<void**>(&o_destroy))) return true;
    g_share = nullptr;
    delete share;
    return false;
}

bool install()
{
    if (!damage_faster_on()) {
        swlog("breach cleanup: off ([damage] faster=0: the game's own code)");
        return true;
    }
    if (!GetPrivateProfileIntW(L"breach_cleanup", L"skip", 1, settings_ini())) {
        swlog("breach cleanup: off in settings.ini ([breach_cleanup] skip=1 runs it only when it has something to remove)");
        return true;
    }
    const uintptr_t fn = game_live(kBreachFlow);
    if (!fn) return false;
    breach_skip::Site s;
    if (!breach_skip::find_site(reinterpret_cast<const uint8_t*>(fn), 0x600, &s)) {
        game_code_missing("the hull breach cleanup in FUN_14049cbc0 isn't the expected code");
        return false;
    }
    g_ring = s.count - 0x10;
    const uintptr_t site = fn + s.site;
    // Incremental: starting the cleanup at a later group needs the analysed cleanup loop (its shape's hash)
    const breach_flow_code::CleanupShape* shape = breach_flow::match_cleanup(reinterpret_cast<const uint8_t*>(fn), s.cont, s.flow);
    // The list cap (gameplay change): at most max_copies identical breach groups per body (merge=1: one)
    uint32_t k = GetPrivateProfileIntW(L"breach_flow", L"max_copies", kDefaultMaxCopies, settings_ini());
    if (GetPrivateProfileIntW(L"breach_flow", L"merge", 0, settings_ini())) k = 1;
    if (k && game_build() >= kGameBuild_1_15_28) {
        // its copies-per-kind rule and the breach group layout it compares were studied on the old flow loop only
        swlog("breach cleanup: max_copies / merge not used on game 1.15.28 and later (flooding rewritten); every copy kept");
        k = 0;
    }
    if (k && shape) {
        const auto* p = reinterpret_cast<const uint8_t*>(fn);
        const uint32_t at[4] = {shape->destroy, shape->release, shape->free, shape->resize};
        bool calls = true;
        for (uint32_t o : at) calls = calls && p[o] == 0xE8;
        if (calls) {
            g_group_fns.destroy = reinterpret_cast<void(__fastcall*)(void*)>(breach_flow::call_target(p, fn, shape->destroy));
            g_group_fns.release = reinterpret_cast<void(__fastcall*)(void*, size_t)>(breach_flow::call_target(p, fn, shape->release));
            g_group_fns.free = reinterpret_cast<void(__fastcall*)(void*)>(breach_flow::call_target(p, fn, shape->free));
            g_group_fns.resize = reinterpret_cast<void(__fastcall*)(void*, uint32_t)>(breach_flow::call_target(p, fn, shape->resize));
            g_cap = new breach_skip::ListCap;
            g_cap->k = k;
            swlog("breach cleanup: at most %u copies of each breach group kept per body (max_copies; gameplay change)", k);
        }
    } else if (k) {
        swlog("breach cleanup: the cleanup loop isn't a known shape; max_copies off");
    }
    if (GetPrivateProfileIntW(L"breach_cleanup", L"incremental", 1, settings_ini())) {
        if (shape) {
            g_inc = new breach_skip::Incremental;
            breach_flow::g_cleanup_forget.store([](const uint8_t* body) { g_inc->forget(body); });
            g_verify_every = GetPrivateProfileIntW(L"breach_cleanup", L"verify_every", 0, settings_ini());
            // (not with the old builds' list cap and replay: they free and compare groups themselves)
            if (s.index_r12 && GetPrivateProfileIntW(L"breach_cleanup", L"share", 1, settings_ini()) && !install_share(fn, *shape))
                swlog("breach cleanup: the breach groups' destructor isn't the expected code; every group keeps block lists of its own");
        } else {
            swlog("breach cleanup: the cleanup loop isn't a known shape; every group is checked every call");
        }
    }
    uint8_t* stub = swml4::patch::allocate_near(site, 4096);
    if (!stub) {
        swlog("breach cleanup: no memory near the game for the stub; off");
        return false;
    }
    uint8_t *frame = nullptr, *frame_end = nullptr;
    breach_skip::build_stub(stub, reinterpret_cast<uint64_t>(&stub_need_cleanup), s.count, fn + s.cont, fn + s.flow,
                            s.index_r12, &frame, &frame_end);
    FlushInstructionCache(GetCurrentProcess(), stub, breach_skip::kStubSize);
    stub_frame::Table unwind(stub, stub + 2048, stub + 4096, 1);
    unwind.add(frame, frame_end, stub_frame::frame_info(unwind));
    if (!unwind.commit()) swlog("breach cleanup: the stub's unwind data couldn't be registered");
    const int64_t rel = reinterpret_cast<int64_t>(stub) - static_cast<int64_t>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) return false;
    uint8_t jmp[5] = {0xE9};
    const int32_t rel32 = static_cast<int32_t>(rel);
    memcpy(jmp + 1, &rel32, 4);
    if (!swml4::patch::write_code(reinterpret_cast<void*>(site), jmp, sizeof jmp)) return false; // mod init: not running
    swlog("breach cleanup: runs only when it has something to remove (site +0x%zx, groups at body +0x%x; %s%s; \"breach "
          "cleanup 5s\" lines)",
          s.site, g_ring,
          g_inc ? "groups checked once, then only their parts and the groups added since" : "every group checked every call",
          g_share ? "; groups with the same block lists share them" : "");
    return true;
}

HookRegistrar reg{{"breach_cleanup", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
