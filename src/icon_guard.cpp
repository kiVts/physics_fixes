
#include "icon_guard.h"
#include "icon_keep.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using namespace icon_guard;

using Pass_t = void(__fastcall*)(uintptr_t editor, uintptr_t a2, uintptr_t a3);
using Draw9_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                  uintptr_t);
using Draw5_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

Pass_t g_pass = nullptr;
void* g_draw[kMaxDraws] = {};
uint32_t g_flag = 0;
ListAt g_list; // the definition list the pass walks (found in its code at install)
State g_state;                 // the pass and its draws run on the main thread; the lock covers a draw from elsewhere
SRWLOCK g_lock = SRWLOCK_INIT;
uint64_t (*g_now)() = &GetTickCount64;
int g_lines = 0;
uint64_t g_last_summary = 0, g_summary_skips = 0;

// icons kept: main thread only (the pass and the making of render targets)
using Make_t = void(__fastcall*)(uintptr_t target);
bool g_keep = false, g_keep_check = false;
icon_keep::Offsets g_keep_at;
uintptr_t g_target_class = 0;
Make_t g_make = nullptr;
icon_keep::Kept g_kept;
icon_keep::Look g_before, g_after;
int g_keep_lines = 0, g_unknown_lines = 0;

void skip_draw()
{
    AcquireSRWLockExclusive(&g_lock);
    draw_allowed(g_state, 0);
    ReleaseSRWLockExclusive(&g_lock);
}

template <int S>
void __fastcall draw9(uintptr_t a1, uintptr_t mesh, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7,
                      uintptr_t a8, uintptr_t a9)
{
    if (!mesh) return skip_draw();
    reinterpret_cast<Draw9_t>(g_draw[S])(a1, mesh, a3, a4, a5, a6, a7, a8, a9);
}

template <int S>
void __fastcall draw5(uintptr_t a1, uintptr_t mesh, uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    if (!mesh) return skip_draw();
    reinterpret_cast<Draw5_t>(g_draw[S])(a1, mesh, a3, a4, a5);
}

void summary(uint64_t now)
{
    const uint64_t skips = g_state.skipped_in_pass + g_state.skipped_outside;
    if (skips == g_summary_skips || now - g_last_summary < 60000) return;
    g_last_summary = now;
    g_summary_skips = skips;
    swlog("part icon guard 60s: %llu icon draws skipped in %llu of %llu icon passes, %llu other draws skipped; %llu "
          "passes asked for again (%llu held back while the definition list changed), given up %llu times",
          static_cast<unsigned long long>(g_state.skipped_in_pass), static_cast<unsigned long long>(g_state.passes_missed),
          static_cast<unsigned long long>(g_state.passes), static_cast<unsigned long long>(g_state.skipped_outside),
          static_cast<unsigned long long>(g_state.rearms), static_cast<unsigned long long>(g_state.postponed),
          static_cast<unsigned long long>(g_state.gave_up));
}

// The definition list's header {data, capacity, count}, hashed; false when it can't be read.
bool list_sig(uintptr_t editor, uint64_t* sig)
{
    if (!g_list.found) return false;
    __try {
        const uint8_t* world = *reinterpret_cast<const uint8_t* const*>(editor + g_list.world);
        if (!world) return false;
        const uint8_t* count = world + g_list.count;
        const uint64_t data = *reinterpret_cast<const volatile uint64_t*>(count - 0x10);
        const uint32_t cap = *reinterpret_cast<const volatile uint32_t*>(count - 8);
        const uint32_t n = *reinterpret_cast<const volatile uint32_t*>(count);
        *sig = (data * 0x9E3779B97F4A7C15ull) ^ (uint64_t(cap) << 32 | n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void look_safe(uintptr_t editor, icon_keep::Look& out)
{
    __try {
        icon_keep::look(editor, g_list, g_keep_at, g_target_class, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out.known = false;
    }
}

void __fastcall make_detour(uintptr_t target)
{
    icon_keep::made(g_kept, target);
    g_make(target);
}

void read_icons(const icon_keep::Look& l, std::vector<std::vector<uint32_t>>& out)
{
    using Bind = void(__stdcall*)(uint32_t, uint32_t);
    using Get = void(__stdcall*)(uint32_t, int*);
    using Image = void(__stdcall*)(uint32_t, int, uint32_t, uint32_t, void*);
    static const HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    static const auto bind = reinterpret_cast<Bind>(GetProcAddress(gl, "glBindTexture"));
    static const auto get = reinterpret_cast<Get>(GetProcAddress(gl, "glGetIntegerv"));
    static const auto image = reinterpret_cast<Image>(GetProcAddress(gl, "glGetTexImage"));
    out.clear();
    if (!bind || !get || !image) return;
    int was = 0;
    get(0x8069, &was);
    for (uint32_t i = 0; i < l.count; i++) {
        const uint8_t* t = reinterpret_cast<const uint8_t*>(l.targets[i]);
        const uint32_t w = rd32(t + 0x2c), h = rd32(t + 0x30);
        if (!w || !h || w > 2048 || h > 2048) continue;
        std::vector<uint32_t> px(size_t(w) * h);
        bind(0x0DE1, rd32(t + 0x48));
        image(0x0DE1, 0, 0x1908, 0x1401, px.data());
        out.push_back(std::move(px));
    }
    bind(0x0DE1, uint32_t(was));
}

void check_kept(uintptr_t editor, uintptr_t a2, uintptr_t a3)
{
    std::vector<std::vector<uint32_t>> kept, drawn;
    read_icons(g_before, kept);
    g_pass(editor, a2, a3);
    read_icons(g_before, drawn);
    size_t other = 0, blank = 0;
    for (size_t i = 0; i < kept.size() && i < drawn.size(); i++) {
        other += kept[i] != drawn[i];
        blank += std::all_of(drawn[i].begin(), drawn[i].end(), [&](uint32_t v) { return v == drawn[i][0]; });
    }
    swlog("part icons check: %zu icons kept, %zu drawn again, %zu differ, %zu of one colour", kept.size(), drawn.size(), other, blank);
}

void __fastcall pass_detour(uintptr_t editor, uintptr_t a2, uintptr_t a3)
{
    if (!editor) return g_pass(editor, a2, a3);
    uint8_t* flag = reinterpret_cast<uint8_t*>(editor + g_flag);
    const uint64_t now = g_now();
    uint64_t sig = 0;
    const bool known = list_sig(editor, &sig);
    AcquireSRWLockExclusive(&g_lock);
    note_list(g_state, known, sig, now);
    before_pass(g_state, editor, flag, now);
    ReleaseSRWLockExclusive(&g_lock);
    bool ran = *flag == 0;
    if (ran && g_keep) {
        look_safe(editor, g_before);
        if (icon_keep::can_skip(g_kept, g_before)) {
            g_kept.skipped++;
            if (g_keep_lines < 20) {
                g_keep_lines++;
                swlog("part icons: %u kept, not drawn again (%llu times; drawn %llu times)", g_before.count, g_kept.skipped, g_kept.passes);
            }
            if (g_keep_check) check_kept(editor, a2, a3);
            *flag = 1;
            ran = false;
        }
    }
    g_pass(editor, a2, a3);
    AcquireSRWLockExclusive(&g_lock);
    const uint32_t missed = g_state.missed;
    const After r = after_pass(g_state, editor, ran, now);
    const int retry = g_state.retries;
    const bool settled = g_state.list_known && now - g_state.list_since >= icon_keep::kSettledMs;
    summary(now);
    ReleaseSRWLockExclusive(&g_lock);
    if (ran && g_keep) {
        look_safe(editor, g_after);
        icon_keep::drew(g_kept, g_before, g_after, !missed && settled);
        if (settled && !g_after.known && g_unknown_lines++ < 3)
            swlog("part icons: drawn, and not kept: the parts' pictures aren't as expected (after %u of them)", g_after.count);
    }
    if (r == After::retry && g_lines < 20) {
        g_lines++;
        swlog("part icon guard: %u part icons skipped, their mesh isn't on the GPU yet (component types a vehicle "
              "brought are still loading); drawing the icons again in %llu ms (%d of %d)",
              missed, static_cast<unsigned long long>(kRetryMs), retry, kMaxRetries);
    } else if (r == After::give_up) {
        swlog("part icon guard: %u part icons still have no mesh on the GPU after %d more passes; they stay blank until "
              "the editor is opened again",
              missed, kMaxRetries);
    }
}

// A function start of the game's own code (its primary unwind unit, not a chained fragment) and its extent.
bool game_function(uintptr_t address, uintptr_t* begin, uintptr_t* end)
{
    DWORD64 image = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(address, &image, nullptr);
    if (!rf || image != game_base()) return false;
    const auto* unwind = reinterpret_cast<const uint8_t*>(image + (rf->UnwindData & ~1u));
    if ((unwind[0] >> 3) & UNW_FLAG_CHAININFO) return false;
    *begin = static_cast<uintptr_t>(image + rf->BeginAddress);
    *end = static_cast<uintptr_t>(image + rf->EndAddress);
    return true;
}

bool live_target(uintptr_t address, Target* out, void*)
{
    uintptr_t b = 0, e = 0;
    if (!game_function(address, &b, &e) || b != address || e <= b) return false;
    out->code = reinterpret_cast<const uint8_t*>(b);
    out->size = size_t(e - b);
    return true;
}

bool find_live(Found& f, uintptr_t& fn)
{
    __try {
        const uintptr_t check = native_find_pattern(kPassPattern);
        uintptr_t end = 0;
        if (!check || !game_function(check, &fn, &end) || check - fn > kPassCheckMax) {
            f.why = "the icon pass isn't in this game";
            return false;
        }
        if (!scan(reinterpret_cast<const uint8_t*>(fn), size_t(end - fn), fn, size_t(check - fn), &live_target, nullptr, f))
            return false;
        g_list = find_list(reinterpret_cast<const uint8_t*>(fn), size_t(end - fn));
        g_keep_at = icon_keep::find(reinterpret_cast<const uint8_t*>(fn), size_t(end - fn));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        f.why = "reading the game's code faulted";
        return false;
    }
}

void* detour_for(const Draw& d, int slot)
{
    if (d.kind == kDraw9) return slot ? reinterpret_cast<void*>(&draw9<1>) : reinterpret_cast<void*>(&draw9<0>);
    return slot ? reinterpret_cast<void*>(&draw5<1>) : reinterpret_cast<void*>(&draw5<0>);
}

// The making of a render target: its class's second virtual function. Off (icons drawn each time) when anything isn't as expected.
void install_keep()
{
    if (!GetPrivateProfileIntW(L"fixes", L"icon_keep", 1, settings_ini())) {
        swlog("part icons: drawn again at every way in and out of a workbench (off in settings.ini)");
        return;
    }
    g_target_class = g_list.found && g_keep_at.found ? native_find_vtable("mm_resource_target") : 0;
    const uintptr_t make = g_target_class ? reinterpret_cast<const uintptr_t*>(g_target_class)[1] : 0;
    uintptr_t b = 0, e = 0;
    if (!make || !game_function(make, &b, &e) || b != make) {
        swlog("part icons: the icon pass or the render targets aren't as expected; the icons are drawn each time");
        return;
    }
    if (hook_address_yielding(make, reinterpret_cast<void*>(&make_detour), reinterpret_cast<void**>(&g_make)) != HookYield::hooked) {
        swlog("part icons: drawn each time, another mod already changes the making of render targets");
        return;
    }
    g_keep_check = GetPrivateProfileIntW(L"fixes", L"icon_keep_check", 0, settings_ini()) != 0;
    g_keep = true;
    swlog("part icons: kept between visits to a workbench (editor colour +0x%x, picture +0x%x)%s", g_keep_at.colour, g_keep_at.target,
          g_keep_check ? ", each time compared with newly drawn ones" : "");
}

bool install()
{
    if (!GetPrivateProfileIntW(L"fixes", L"icon_guard", 1, settings_ini())) {
        swlog("part icon guard: off in settings.ini");
        return true;
    }
    Found f;
    uintptr_t fn = 0;
    if (!find_live(f, fn)) {
        swlog("part icon guard: %s; off", f.why ? f.why : "the icon pass isn't as expected");
        game_code_missing("the vehicle editor's part icon pass (part icon guard)");
        return false;
    }
    if (!f.unguarded) {
        swlog("part icon guard: not needed, the game checks the part meshes in its icon pass itself");
        f.ndraws = 0; // the pass alone, for the kept icons
    }
    g_flag = f.flag;
    const HookYield p = hook_address_yielding(fn, reinterpret_cast<void*>(&pass_detour), reinterpret_cast<void**>(&g_pass));
    if (p != HookYield::hooked) {
        if (p == HookYield::stepped_aside) swlog("part icon guard: off, another mod already changes the editor's icon pass");
        return p == HookYield::stepped_aside;
    }
    for (int i = 0; i < f.ndraws; i++) {
        const HookYield h = hook_address_yielding(f.draws[i].fn, detour_for(f.draws[i], i), &g_draw[i]);
        if (h != HookYield::hooked) { // all or nothing
            for (int k = 0; k < i; k++) unhook_address(f.draws[k].fn);
            unhook_address(fn);
            if (h == HookYield::stepped_aside) swlog("part icon guard: off, another mod already changes the icon draws");
            return h == HookYield::stepped_aside;
        }
    }
    install_keep();
    char list[96];
    if (g_list.found)
        snprintf(list, sizeof list, "once the definition list (editor +0x%x -> +0x%x) has been unchanged for %llu s",
                 g_list.world, g_list.count, static_cast<unsigned long long>(kQuietMs / 1000));
    else
        snprintf(list, sizeof list, "with a growing delay (the definition list isn't found in the pass)");
    if (f.unguarded) swlog("part icon guard: on (icon pass +%llx, editor flag +0x%x, %d draw%s from %d call%s): part icons whose mesh "
          "isn't on the GPU yet are skipped and drawn again %s; it steps aside if another mod changes the same code",
          static_cast<unsigned long long>(fn - game_base()), f.flag, f.ndraws, f.ndraws == 1 ? "" : "s", f.unguarded,
          f.unguarded == 1 ? "" : "s", list);
    return true;
}

HookRegistrar reg{{"part icon guard", /*needs_known_build=*/false, &install, HookSide::client}}; // the main thread

} // namespace
