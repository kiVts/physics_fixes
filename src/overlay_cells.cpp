
#include "cpus.h"
#include "damage_settings.h"
#include "call_stub.h"
#include "code_range_list.h"
#include "game.h"
#include "hooks.h"
#include "join_wait.h"
#include "log.h"
#include "overlay_build.h"
#include "overlay_cells.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <intrin.h>
#include <xmmintrin.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

// overlay_pool.cpp: the depot the parallel builds lend scratch buffers from
void overlay_pool_deposit();
void overlay_pool_withdraw(int per_class);

namespace {

constexpr uintptr_t kBodyPass = 0x1404995b0, kPartCells = 0x1404a0c50, kCellRebuild = 0x1404a2ad0, kBuild = 0x1404a30d0,
                    kReset = 0x1408b8a50;

using PartCells_t = void(__fastcall*)(uintptr_t body, uintptr_t mgr, uintptr_t part);
using CellRebuild_t = void(__fastcall*)(uintptr_t body, uintptr_t mgr, const int32_t* cell);
PartCells_t o_part = nullptr;
CellRebuild_t o_cell = nullptr;
void* g_pass_tramp = nullptr; // the body pass's original (the stub calls through it)

int g_mode = 0;
thread_local overlay_cells::Pass tl_pass;

// --- counts (added once per pass that rebuilt something) ----------------------------------------------------------
std::atomic<uint64_t> g_passes{0}, g_parts{0}, g_requests{0}, g_unique{0}, g_overflow{0}, g_abandoned{0}, g_cycles{0};
// parallel builds: cells built ahead, handed over, built again by the game (box differed), passes built serially
// because another pass had the workers; cycles of the parallel phase
std::atomic<uint64_t> g_built{0}, g_handed{0}, g_missed{0}, g_busy_passes{0}, g_par_cycles{0};

// --- parallel builds -----------------------------------------------------------------------------------------------
using Build_t = void(__fastcall*)(uintptr_t body, const int32_t* box, uint8_t* scratch);
using Reset_t = void(__fastcall*)(void* ring);
Build_t o_build = nullptr;
Reset_t g_reset = nullptr;     // the game's scratch reset (frees a prepared ring nobody took)
uintptr_t g_build_ret = 0;
bool g_parallel = false;
int g_helpers = 0;             // worker threads
constexpr size_t kBatch = 64;  // cells prepared at once (their meshes are held until their rebuild)
constexpr int kWithdraw = 2;   // pooled buffers per ring slot a build takes from the depot

struct Job {
    uintptr_t body = 0;
    overlay_build::Prepared* cells = nullptr;
    int n = 0;
    std::atomic<int> next{0};
    unsigned csr = 0;
};
Job g_job;
std::atomic<bool> g_job_busy{false};
std::mutex g_wm;
std::condition_variable g_wcv;
uint64_t g_wgen = 0;
int g_wanted = 0; // helpers 1..g_wanted take part in the current job
std::atomic<int> g_wdone{0};

void build_one(overlay_build::Prepared& p, uintptr_t body)
{
    alignas(16) uint8_t scratch[0x40] = {};
    overlay_pool_withdraw(kWithdraw);
    o_build(body, p.box, scratch);
    memcpy(&p.ring, scratch + overlay_build::kScratchRing, sizeof(p.ring));
    p.built = true;
    overlay_pool_deposit();
}

void run_cells()
{
    for (;;) {
        const int i = g_job.next.fetch_add(1, std::memory_order_relaxed);
        if (i >= g_job.n) return;
        build_one(g_job.cells[i], g_job.body);
    }
}

void worker(int index)
{
    using SetDesc_t = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    if (auto set = reinterpret_cast<SetDesc_t>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))) {
        wchar_t name[32];
        swprintf(name, 32, L"overlay_build_%d", index);
        set(GetCurrentThread(), name);
    }
    uint64_t seen = 0;
    for (;;) {
        bool take;
        {
            std::unique_lock<std::mutex> l(g_wm);
            g_wcv.wait(l, [&] { return g_wgen != seen; });
            seen = g_wgen;
            take = index <= g_wanted;
        }
        if (!take) continue;
        const unsigned old = _mm_getcsr();
        _mm_setcsr(g_job.csr); // the rounding / denormal mode the game's thread builds with
        run_cells();
        _mm_setcsr(old);
        g_wdone.fetch_add(1, std::memory_order_acq_rel);
    }
}

// Builds cells[0, n) on the workers and this thread; false (nothing built) when another pass has the workers.
bool build_parallel(uintptr_t body, overlay_build::Prepared* cells, int n)
{
    bool expected = false;
    if (!g_job_busy.compare_exchange_strong(expected, true)) return false;
    const int helpers = std::min(g_helpers, n - 1);
    overlay_pool_deposit(); // this thread's pooled buffers, for every build
    g_job.body = body;
    g_job.cells = cells;
    g_job.n = n;
    g_job.next.store(0, std::memory_order_relaxed);
    g_job.csr = _mm_getcsr();
    {
        std::lock_guard<std::mutex> l(g_wm);
        g_wdone.store(0, std::memory_order_relaxed);
        g_wanted = helpers;
        g_wgen++;
    }
    g_wcv.notify_all();
    run_cells();
    wait_for_workers("damage overlay builds", [helpers] { return g_wdone.load(std::memory_order_acquire) >= helpers; });
    g_job_busy.store(false, std::memory_order_release);
    return true;
}

// The prepared builds of the batch this thread is rebuilding (build_detour hands them over).
struct Hand {
    overlay_build::Prepared* preps = nullptr;
    int n = 0, cursor = 0;
    uintptr_t body = 0;
};
thread_local Hand tl_hand;
thread_local std::vector<overlay_build::Prepared> tl_preps;
std::atomic<bool> g_logging{false};
ULONGLONG g_last_log = 0;
uint32_t g_last_tick = 0;
bool g_have_tick = false;
double g_cyc_per_ms = 0;

double cycles_per_ms()
{
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    uint64_t c0 = __rdtsc();
    Sleep(20);
    QueryPerformanceCounter(&q1);
    uint64_t c1 = __rdtsc();
    double ms = double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(f.QuadPart);
    return double(c1 - c0) / ms;
}

void log_now()
{
    uint32_t tick = 0;
    bool have = host_tick(tick);
    double ticks = have && g_have_tick && tick > g_last_tick ? double(tick - g_last_tick) : 0.0;
    g_have_tick = have;
    g_last_tick = tick;
    uint64_t passes = g_passes.exchange(0), parts = g_parts.exchange(0), req = g_requests.exchange(0), uniq = g_unique.exchange(0),
             over = g_overflow.exchange(0), aband = g_abandoned.exchange(0), cyc = g_cycles.exchange(0);
    double per = ticks > 0 ? ticks : 5.0;
    const char* unit = ticks > 0 ? "tick" : "s (no tick count)";
    double saved = req ? 100.0 * double(req - (uniq < req ? uniq : req)) / double(req) : 0.0;
    swlog("damage overlay 5s (%s): per %s %.1f body passes with rebuilds, %.1f part rebuilds asked for %.1f cells, %.1f distinct "
          "(%.0f%% %s), %.3f ms rebuilding at pass end; %llu over the cell cap, %llu passes abandoned",
          g_mode == 1 ? "once per pass" : "measure only", unit, passes / per, parts / per, req / per, uniq / per, saved,
          g_mode == 1 ? "saved" : "would be saved", g_cyc_per_ms > 0 ? cyc / g_cyc_per_ms / per : 0.0,
          static_cast<unsigned long long>(over), static_cast<unsigned long long>(aband));
    if (g_parallel) {
        uint64_t built = g_built.exchange(0), handed = g_handed.exchange(0), missed = g_missed.exchange(0),
                 busy = g_busy_passes.exchange(0), pcyc = g_par_cycles.exchange(0);
        swlog("damage overlay 5s: per %s %.1f cells built on %d threads (%.3f ms of the rebuild time above), %.1f handed over, "
              "%llu built again by the game (box differed), %llu passes built alone (workers busy)",
              unit, built / per, g_helpers + 1, g_cyc_per_ms > 0 ? pcyc / g_cyc_per_ms / per : 0.0, handed / per,
              static_cast<unsigned long long>(missed), static_cast<unsigned long long>(busy));
    }
}

void maybe_log()
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_log < 5000) return;
    bool expected = false;
    if (!g_logging.compare_exchange_strong(expected, true)) return;
    if (now - g_last_log >= 5000) {
        if (g_last_log) log_now();
        else g_have_tick = host_tick(g_last_tick); // first call: baseline only
        g_last_log = now;
    }
    g_logging.store(false);
}

void __fastcall pass_enter(uint32_t, const uintptr_t* args)
{
    overlay_cells::Pass& p = tl_pass;
    uint64_t aband = p.abandoned;
    p.defer = g_mode == 1;
    p.begin(args[0], args[3]);
    if (p.abandoned != aband) g_abandoned.fetch_add(1, std::memory_order_relaxed);
}

// The pass's cells, in order: built ahead in batches, then rebuilt one after another as the game does.
void rebuild_parallel(uintptr_t body, uintptr_t mgr, const std::vector<overlay_cells::Cell>& cells)
{
    std::vector<overlay_build::Prepared>& preps = tl_preps;
    for (size_t done = 0; done < cells.size();) {
        const size_t n = std::min(kBatch, cells.size() - done);
        preps.assign(n, overlay_build::Prepared{});
        for (size_t i = 0; i < n; i++) {
            const int32_t cell[3] = {cells[done + i].x, cells[done + i].y, cells[done + i].z};
            overlay_build::box_of(cell, preps[i].box);
        }
        const uint64_t t0 = __rdtsc();
        const bool built = n >= 2 && build_parallel(body, preps.data(), static_cast<int>(n));
        if (built) {
            g_par_cycles.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
            g_built.fetch_add(n, std::memory_order_relaxed);
            tl_hand = Hand{preps.data(), static_cast<int>(n), 0, body};
        } else if (n >= 2) {
            g_busy_passes.fetch_add(1, std::memory_order_relaxed);
        }
        for (size_t i = 0; i < n; i++) {
            int32_t cell[3] = {cells[done + i].x, cells[done + i].y, cells[done + i].z};
            o_cell(body, mgr, cell);
        }
        tl_hand = Hand{};
        for (overlay_build::Prepared& pr : preps)
            if (pr.built && !pr.used) g_reset(&pr.ring); // not taken: freed as the game frees a scratch
        done += n;
    }
}

void __fastcall build_detour(uintptr_t body, const int32_t* box, uint8_t* scratch)
{
    Hand& h = tl_hand;
    if (h.preps && body == h.body && scratch && box && reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_build_ret) {
        auto& ring = *reinterpret_cast<overlay_build::Ring*>(scratch + overlay_build::kScratchRing);
        for (int k = 0; k < h.n; k++) {
            const int i = (h.cursor + k) % h.n;
            if (overlay_build::can_hand_over(h.preps[i], box, ring)) {
                ring = h.preps[i].ring;
                h.preps[i].used = true;
                h.cursor = i + 1;
                g_handed.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        g_missed.fetch_add(1, std::memory_order_relaxed);
        overlay_pool_withdraw(kWithdraw); // this thread's pool went to the depot
    }
    o_build(body, box, scratch);
}

void __fastcall pass_leave(uint32_t)
{
    overlay_cells::Pass& p = tl_pass;
    const uintptr_t body = p.body, mgr = p.mgr;
    bool flush = p.end();
    if (p.components) {
        uint64_t t0 = __rdtsc();
        if (flush && g_parallel && p.cells.size() >= 2)
            rebuild_parallel(body, mgr, p.cells);
        else if (flush)
            for (const overlay_cells::Cell& c : p.cells) {
                int32_t cell[3] = {c.x, c.y, c.z};
                o_cell(body, mgr, cell);
            }
        g_cycles.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
        g_passes.fetch_add(1, std::memory_order_relaxed);
        g_parts.fetch_add(p.components, std::memory_order_relaxed);
        g_requests.fetch_add(p.requests, std::memory_order_relaxed);
        g_unique.fetch_add(p.cells.size(), std::memory_order_relaxed);
        g_overflow.fetch_add(p.overflow, std::memory_order_relaxed);
        p.components = 0;
    }
    p.done();
    maybe_log();
}

void __fastcall part_detour(uintptr_t body, uintptr_t mgr, uintptr_t part)
{
    overlay_cells::Pass& p = tl_pass;
    if (!p.enter_component(body, mgr)) {
        o_part(body, mgr, part);
        return;
    }
    o_part(body, mgr, part);
    p.leave_component();
}

void __fastcall cell_detour(uintptr_t body, uintptr_t mgr, const int32_t* cell)
{
    if (tl_pass.request(body, mgr, overlay_cells::Cell{cell[0], cell[1], cell[2]})) return;
    o_cell(body, mgr, cell);
}

// --- install ------------------------------------------------------------------------------------------------------
// Direct calls (E8 rel32) from [from, from + len) to `to`.
int calls_to(uintptr_t from, size_t len, uintptr_t to)
{
    int n = 0;
    const uint8_t* q = reinterpret_cast<const uint8_t*>(from);
    for (size_t i = 0; i + 5 <= len; i++) {
        if (q[i] != 0xE8) continue;
        int32_t rel;
        memcpy(&rel, q + i + 1, 4);
        if (from + i + 5 + static_cast<intptr_t>(rel) == to) n++;
    }
    return n;
}

// The function's own extent from its unwind entry (the first fragment's end; 0 when unknown).
size_t fragment_size(uintptr_t fn)
{
    DWORD64 image = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(fn, &image, nullptr);
    if (!rf || image + rf->BeginAddress != fn) return 0;
    return rf->EndAddress - rf->BeginAddress;
}

constexpr size_t kBodyPassScan = 0x700;

uint8_t* g_block = nullptr;
RUNTIME_FUNCTION* g_pdata = nullptr;
const char* g_names[1] = {"overlay_cells body pass"};

// Return addresses of the direct calls to `to` in [from, from + len): how many (the first in *ret).
int call_returns(uintptr_t from, size_t len, uintptr_t to, uintptr_t* ret)
{
    int n = 0;
    const uint8_t* q = reinterpret_cast<const uint8_t*>(from);
    for (size_t i = 0; i + 5 <= len; i++) {
        if (q[i] != 0xE8) continue;
        int32_t rel;
        memcpy(&rel, q + i + 1, 4);
        if (from + i + 5 + static_cast<intptr_t>(rel) != to) continue;
        if (!n) *ret = from + i + 5;
        n++;
    }
    return n;
}

// Parallel builds: the build call, the code check, the workers, the build hook. Off (with a line why) when any fails.
void install_parallel(uintptr_t cell)
{
    const wchar_t* ini = settings_ini();
    if (!GetPrivateProfileIntW(L"damage_overlay", L"parallel", 1, ini)) {
        swlog("damage overlay: parallel builds off in settings.ini ([damage_overlay] parallel=1 builds a pass's cells on several threads)");
        return;
    }
    const uintptr_t build = game_live(kBuild), reset = game_live(kReset);
    const size_t cell_len = fragment_size(cell);
    if (!build || !reset || !cell_len || call_returns(cell, cell_len, build, &g_build_ret) != 1) {
        swlog("damage overlay: parallel builds off (FUN_1404a2ad0's build call FUN_1404a30d0 not found)");
        return;
    }
    const HMODULE exe = GetModuleHandleW(nullptr);
    overlay_build::Image img;
    if (!overlay_build::image_of(reinterpret_cast<const uint8_t*>(exe), reinterpret_cast<uintptr_t>(exe), img)) {
        swlog("damage overlay: parallel builds off (the game's image headers)");
        return;
    }
    overlay_build::Checker check(img);
    const overlay_build::Result r = check.run(static_cast<uint32_t>(build - reinterpret_cast<uintptr_t>(exe)));
    if (!r.ok) {
        swlog("damage overlay: parallel builds off: %s (at image +0x%x) isn't the code they were checked on "
              "(tools/overlay_build_shapes.py)",
              r.failed ? r.failed : "?", r.failed_rva);
        return;
    }
    int threads = static_cast<int>(GetPrivateProfileIntW(L"damage_overlay", L"threads", 0, ini));
    if (threads <= 0) threads = auto_threads(4);
    threads = std::max(1, std::min(threads, 16));
    g_reset = reinterpret_cast<Reset_t>(reset);
    for (int i = 1; i <= threads; i++) std::thread(worker, i).detach();
    g_helpers = threads;
    if (!hook_address(build, reinterpret_cast<void*>(&build_detour), reinterpret_cast<void**>(&o_build))) {
        swlog("damage overlay: parallel builds off (the build hook failed)");
        g_helpers = 0;
        return;
    }
    g_parallel = true;
    swlog("damage overlay: a pass's cells built on %d worker threads and the pass's own (%zu game functions and %zu component "
          "vtables checked)",
          threads, r.functions, r.vtables);
}

bool install()
{
    if (!damage_faster_on()) {
        swlog("damage overlay: off ([damage] faster=0: the game's own code)");
        return true;
    }
    g_mode =static_cast<int>(GetPrivateProfileIntW(L"damage_overlay", L"mode", 1, settings_ini()));
    if (g_mode != 1 && g_mode != 2) {
        swlog("damage overlay: off in settings.ini ([damage_overlay] mode=1 rebuilds each overlay cell once per body pass, 2 measures)");
        return true;
    }
    uintptr_t pass = game_live(kBodyPass), part = game_live(kPartCells), cell = game_live(kCellRebuild);
    if (!pass || !part || !cell) return false;
    size_t part_len = fragment_size(part);
    if (!part_len || calls_to(part, part_len, cell) != 1 || calls_to(pass, kBodyPassScan, part) != 2) {
        game_code_missing("the damage overlay's rebuild calls (FUN_1404995b0 -> FUN_1404a0c50 -> FUN_1404a2ad0) aren't the expected code");
        return false;
    }
    g_block = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_block) {
        swlog("damage overlay: no memory for the body pass stub; off");
        return true;
    }
    constexpr size_t kUnwindAt = 256, kPdataAt = 272;
    size_t len = call_stub::make_call_stub(g_block, 0, &g_pass_tramp, reinterpret_cast<void*>(&pass_enter), reinterpret_cast<void*>(&pass_leave));
    call_stub::make_call_stub_unwind(g_block + kUnwindAt);
    g_pdata = reinterpret_cast<RUNTIME_FUNCTION*>(g_block + kPdataAt);
    g_pdata[0].BeginAddress = 0;
    g_pdata[0].EndAddress = static_cast<DWORD>(len);
    g_pdata[0].UnwindData = static_cast<DWORD>(kUnwindAt);
    FlushInstructionCache(GetCurrentProcess(), g_block, 4096);
    if (!RtlAddFunctionTable(g_pdata, 1, reinterpret_cast<DWORD64>(g_block)))
        swlog("damage overlay: RtlAddFunctionTable failed (exceptions can't unwind through the stub)");
    publish_code_range(SwmlCodeRange{reinterpret_cast<uintptr_t>(g_block), reinterpret_cast<uintptr_t>(g_block) + kPdataAt + sizeof(RUNTIME_FUNCTION),
                                     g_pdata, 1, g_names, "physics_fixes overlay_cells"});
    g_cyc_per_ms = cycles_per_ms();
    if (g_mode == 1) install_parallel(cell);
    // Each thread's pass state defers only once all three hooks are in: the cell hook first (a request is recorded
    // only inside a part rebuild of an open pass), then the part hook, the pass stub last.
    if (!hook_address(cell, reinterpret_cast<void*>(&cell_detour), reinterpret_cast<void**>(&o_cell)) ||
        !hook_address(part, reinterpret_cast<void*>(&part_detour), reinterpret_cast<void**>(&o_part)) ||
        !hook_address(pass, g_block, &g_pass_tramp))
        return false;
    swlog("damage overlay: %s (\"damage overlay 5s\" lines)",
          g_mode == 1 ? "each overlay cell rebuilt once per body pass" : "measuring how many overlay cell rebuilds a body pass repeats");
    return true;
}

HookRegistrar reg{{"damage_overlay", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

// far_body.cpp: the stub this part puts in front of the per-body pass (its detour's target), 0 before / without it.
// [client] far_body_parts accepts this one detour on the code it checks: the stub's calls (pass_enter / pass_leave and the
// game's own rebuilds) don't read a body's part rings.
uintptr_t overlay_cells_pass_stub() { return g_pass_tramp ? reinterpret_cast<uintptr_t>(g_block) : 0; }
