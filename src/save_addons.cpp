
#include "save_addons.h"
#include "save_files.h"

#include "bullet_rtti.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace save_addons;

constexpr uintptr_t kSave = 0x1407749e0;
constexpr uintptr_t kWalk = 0x14059bac0; // a table on a script's stack into a document; the writer's own callee calls it

constexpr uintptr_t kAlignedMalloc = 0x1409b2d6c;
constexpr uintptr_t kAlignedFree = 0x1409b2d50;

using Write_t = Text*(__fastcall*)(void* script, Text* out, uint64_t, uint64_t);
using Submit_t = uint64_t(__fastcall*)(void* threads, void* job, uint64_t, uint64_t);
using Malloc_t = void*(__fastcall*)(size_t, size_t);
using Free_t = void(__fastcall*)(void*);
Write_t g_write = nullptr;
Submit_t g_submit = nullptr;
Malloc_t g_new = nullptr;
Free_t g_free = nullptr;

bool g_ok = false;     // game thread
bool g_every_second = false;
uint32_t g_saves = 0;
size_t g_list = 0;     // where in a job the texts are, once found
int g_check = 4;
uint64_t g_checked = 0, g_written = 0;

struct Job { // one addon's text
    void* script = nullptr;
    char mark[24]{};
    uint32_t mark_size = 0;
    std::atomic<bool> taken{false};
    int state = 0; // 1: written, -1: it failed on that thread
    Text text{};
    double ms = 0;
    void* helper = nullptr;
};
struct Save {
    uint64_t game = 0;
    const uint8_t* job = nullptr;
    uint32_t calls = 0; // addons asked for so far
    std::string first;  // the first one's text, while the place isn't known
    std::vector<std::unique_ptr<Job>> jobs; // one for each call; null: written the game's way
};
thread_local Save* tl_save = nullptr;

double now_ms()
{
    static const double tick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1000.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * tick;
}

int write_safe(Job& j)
{
    __try {
        g_write(j.script, &j.text, 0, 0);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1; // what it had made is left
    }
}

void work(void* arg)
{
    Job& j = *static_cast<Job*>(arg);
    if (j.taken.exchange(true)) return;
    const double t0 = now_ms();
    j.state = write_safe(j);
    j.ms = now_ms() - t0;
}

// Another thread may write this one's tables: it has a state, and no finalizer in it (Lua 5.3: the objects that have one, those waiting for theirs).
bool can_leave(const void* script)
{
    __try {
        const auto* lua = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(script) + 8);
        const auto* all = lua ? *reinterpret_cast<const uint8_t* const*>(lua + 0x18) : nullptr;
        return all && !*reinterpret_cast<const uint64_t*>(all + 0x68) && !*reinterpret_cast<const uint64_t*>(all + 0x98);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ring_safe(const uint8_t* job, Ring& r)
{
    __try {
        memcpy(&r, job + g_list, sizeof r);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
Entry* entry_safe(const Ring& r, uint32_t i)
{
    __try {
        return entry(r, i);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
bool same_safe(const Entry* e, const char* p, size_t n)
{
    __try {
        return e && same(e->text, p, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void off(const char* why)
{
    if (g_ok) swlog("serialize: world saves: the addons' tables are written by the game thread again: %s", why);
    g_ok = false;
}

// Is what the game did with the texts so far as expected? Every one we gave it in its place, nothing else in the list.
bool as_expected(const Save& s)
{
    Ring r;
    if (!g_list || !s.job || !ring_safe(s.job, r) || r.count != s.calls) return false;
    if (!s.calls) return true;
    const Job* last = s.jobs[s.calls - 1].get();
    return !last || same_safe(entry_safe(r, s.calls - 1), last->mark, last->mark_size);
}

// Every text that was left to somebody else into its place, before the save thread gets the job.
void finish(Save& s)
{
    int left = 0, checked = 0;
    bool differed = false;
    double work_ms = 0, longest = 0;
    uint64_t bytes = 0;
    const double t0 = now_ms();
    for (const auto& j : s.jobs)
        if (j) work(j.get()); // the ones nobody has begun
    for (const auto& j : s.jobs)
        if (j) helper_job_end(j->helper);
    const double waited = now_ms() - t0;
    Ring r{};
    const bool there = ring_safe(s.job, r);
    for (uint32_t i = 0; i < s.jobs.size(); i++) {
        Job* j = s.jobs[i].get();
        if (!j) continue;
        Entry* e = there ? entry_safe(r, i) : nullptr;
        for (uint32_t k = 0; k < r.count && !same_safe(e, j->mark, j->mark_size); k++) e = entry_safe(r, k);
        if (!same_safe(e, j->mark, j->mark_size)) { // (looked at after every addon: the last one's place is the only one not seen before)
            off("a text's place in the save isn't there");
            continue;
        }
        if (j->state != 1) {
            off("writing one on another thread failed");
            j->text = Text{};
            g_write(j->script, &j->text, 0, 0);
        } else if (differed || (g_check > 0 && (g_check >= 1000 || j->text.size <= 100000))) { // (once one differed, all that come after it)
            if (g_check > 0 && g_check < 1000) g_check--;
            Text own{};
            g_write(j->script, &own, 0, 0);
            checked++;
            g_checked++;
            if (own.size != j->text.size || memcmp(own.ptr, j->text.ptr, own.size) != 0) {
                swlog("serialize: world save: an addon's tables written on another thread DIFFER from the game's own (%u vs %u bytes)", j->text.size, own.size);
                off("they differed");
                differed = true;
                std::swap(own, j->text);
            }
            if (own.ptr) g_free(own.ptr);
        }
        g_free(e->text.ptr);
        e->text = j->text;
        left++, work_ms += j->ms, bytes += j->text.size;
        longest = longest > j->ms ? longest : j->ms;
    }
    g_written += left;
    if (left)
        swlog("serialize: world save: %d addons' tables (%.2f MB) written beside the vehicles: %.1f ms of work, the longest %.1f; the game thread did or waited for the last "
              "%.1f ms of it; %d compared (%llu so far, equal)", left, static_cast<double>(bytes) / 1048576.0, work_ms, longest, waited, checked,
              static_cast<unsigned long long>(g_checked));
}

// Where the job has the texts, once it has one.
void learn(Save& s)
{
    if (g_list || !g_ok || s.calls != 1 || s.first.empty()) return;
    g_list = list_in(s.job, s.first.data(), s.first.size());
    s.first = {};
    if (!g_list) off("the first one's text wasn't found in the save's job");
}

Text* write_own(Save& s, void* script, Text* out, uint64_t c, uint64_t d)
{
    s.jobs.emplace_back();
    s.calls++;
    return g_write(script, out, c, d);
}

Text* __fastcall write_detour(void* script, Text* out, uint64_t c, uint64_t d)
{
    Save* s = tl_save;
    if (!s || !g_ok) return g_write(script, out, c, d);
    if (!s->calls) s->job = reinterpret_cast<const uint8_t*>(save_files_job(s->game));
    if (!s->job) {
        off("its job isn't known");
        return g_write(script, out, c, d);
    }
    learn(*s);
    if (!g_list) {
        Text* r = write_own(*s, script, out, c, d);
        if (g_ok && s->calls == 1 && r && r->ptr) s->first.assign(reinterpret_cast<const char*>(r->ptr), r->size);
        return r;
    }
    if (!as_expected(*s)) {
        off("the save's list of them isn't as expected");
        return write_own(*s, script, out, c, d); // (what was left so far still gets its text: finish())
    }
    if (!can_leave(script)) return write_own(*s, script, out, c, d);
    auto j = std::make_unique<Job>();
    j->script = script;
    j->mark_size = static_cast<uint32_t>(std::snprintf(j->mark, sizeof j->mark, "\x01swml addon %u", s->calls));
    auto* p = static_cast<uint8_t*>(g_new(0x20, 0x10));
    j->helper = p ? helper_job(&work, j.get(), 0x40000000) : nullptr;
    if (!j->helper) {
        if (p) g_free(p);
        return write_own(*s, script, out, c, d);
    }
    memcpy(p, j->mark, j->mark_size + 1);
    *out = Text{p, j->mark_size, 0x20};
    s->jobs.push_back(std::move(j));
    s->calls++;
    return out;
}

uint64_t __fastcall submit_detour(void* threads, void* job, uint64_t c, uint64_t d)
{
    if (Save* s = tl_save; s && !s->jobs.empty() && job == s->job) {
        learn(*s); // (a world with one addon)
        finish(*s);
        s->jobs.clear();
        s->calls = 0;
    }
    return g_submit(threads, job, c, d);
}

uintptr_t end_of(uintptr_t fn) { return bullet_rtti::function_start(fn) ? bullet_rtti::function_end(fn) : 0; }
Code find_code_safe(uintptr_t save, uintptr_t walk)
{
    __try {
        return find_code(&end_of, save, walk);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return {};
    }
}

// The save's one call of the game's push goes to submit_detour. Not a hook on the push itself: unlocked Lua runs only while the code it can reach is
// the game's own, and the push is part of it (lua_gate.h).
bool lead_submit(uintptr_t save, uintptr_t submit)
{
    const uintptr_t end = end_of(save);
    uintptr_t site = 0;
    int calls = 0;
    for (uintptr_t p = save; p + 5 <= end; ++p) {
        int32_t rel;
        memcpy(&rel, reinterpret_cast<const void*>(p + 1), 4);
        if (*reinterpret_cast<const uint8_t*>(p) == 0xE8 && p + 5 + intptr_t(rel) == submit) site = p, ++calls;
    }
    uint8_t* mem = calls == 1 ? swml4::patch::allocate_near(site, 4096) : nullptr;
    if (!mem) return false;
    const uint64_t to = reinterpret_cast<uint64_t>(&submit_detour);
    const uint8_t jump[6] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(mem, jump, 6), memcpy(mem + 6, &to, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 14);
    const intptr_t d = reinterpret_cast<intptr_t>(mem) - intptr_t(site + 5);
    const int32_t rel = int32_t(d);
    g_submit = reinterpret_cast<Submit_t>(submit);
    return d == rel && swml4::patch::write_code(reinterpret_cast<void*>(site + 1), &rel, 4);
}

bool install()
{
    const wchar_t* ini = settings_ini();
    const UINT on = GetPrivateProfileIntW(L"serialize", L"save_addons", fast_saves(ini), ini);
    g_every_second = on == 2;
    if (!on) {
        swlog("serialize: world saves: the addons' tables are written by the game thread (off in settings.ini)");
        return true;
    }
    g_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"save_addons_check", 4, ini));
    const uintptr_t save = game_live(kSave), walk = game_live(kWalk);
    const Code code = save && walk ? find_code_safe(save, walk) : Code{};
    g_new = game_live_if_mapped(kAlignedMalloc) ? game_ptr<Malloc_t>(kAlignedMalloc) : nullptr;
    g_free = game_live_if_mapped(kAlignedFree) ? game_ptr<Free_t>(kAlignedFree) : nullptr;
    if (!code.write || !g_new || !g_free) {
        game_code_missing("how a world save writes the addons' tables");
        return false;
    }
    g_ok = lead_submit(save, code.submit) &&
           hook_address(code.write, reinterpret_cast<void*>(&write_detour), reinterpret_cast<void**>(&g_write));
    swlog("serialize: world saves: the addons' tables are written %s", g_ok ? "beside the vehicles (first ones compared)" : "by the game thread (hook failed)");
    return true;
}

HookRegistrar reg{{"world saves (addons' tables on other threads)", true, &install}};

} // namespace

void save_addons_begin(uint64_t game)
{
    if (!g_ok || (g_every_second && ++g_saves % 2 == 0)) return;
    delete tl_save;
    tl_save = new Save();
    tl_save->game = game;
}

void save_addons_end()
{
    Save* s = std::exchange(tl_save, nullptr);
    if (!s) return;
    if (!s->jobs.empty())
        for (const auto& j : s->jobs)
            if (j) { // the save ended without giving its job to a thread: whatever it did, no text of ours may stay in it
                finish(*s);
                off("a save ended another way");
                break;
            }
    delete s;
}
