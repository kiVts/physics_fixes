
#include "bullet_rtti.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "save_addons.h"
#include "save_files.h"
#include "sdk.h"

#include <atomic>
#include <intrin.h>
#include <utility>
#pragma intrinsic(_ReturnAddress)

namespace {
using namespace save_files;

// The server's own writer and copier take one argument less, so its port data has them under their server addresses.
constexpr uintptr_t kWriteFile = 0x1401ed2c0;  // (file system, path, bytes[, the path is absolute]) -> written
constexpr uintptr_t kPackWrite = 0x1401ecf30;  // (file system, path, text): path.bin packed, path itself deleted
constexpr uintptr_t kCopyFolder = 0x1401edf40; // (file system, from, to, 4[, 4]) -> copied
constexpr uintptr_t kDelete = 0x1401ef740;     // (file system, path, a folder with all in it); no result
constexpr uintptr_t kEmpty = 0x1401ef8b0;      // (file system, folder): everything in it deleted; no result
constexpr size_t kPendingCap = size_t(128) << 20;

using WriteFile_t = uint64_t(__fastcall*)(void* files, const Str* path, const Str* bytes, uint64_t absolute);
using CopyFolder_t = uint64_t(__fastcall*)(void* files, const Str* from, const Str* to, uint64_t what, uint64_t what_to);
using PackWrite_t = uint64_t(__fastcall*)(void* files, const Str* path, const Str* text);
using Delete_t = void(__fastcall*)(void* files, const Str* path, uint64_t folder);
WriteFile_t g_write = nullptr;
Delete_t g_delete = nullptr;
using Empty_t = void(__fastcall*)(void* files, const Str* folder);
Empty_t g_empty = nullptr;
bool g_empty_on = false;
std::atomic<DWORD> g_game_thread{0}; // the one that saves (save_files_begin)
PackWrite_t g_pack_write = nullptr;
CopyFolder_t g_copy = nullptr;
Queue g_queue;
AfterSave g_after;
const void* g_task_copied = nullptr; // the save task's own copy call returns here
bool g_server = false;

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

// ---- the ground's files ----
std::atomic<bool> g_reader{false}; // somebody asks new_file()
bool g_files_on = false, g_kept_on = false, g_spawns_on = false, g_removes_on = false, g_packs = false;
thread_local bool tl_in_save = false, tl_in_spawn = false;
NewFiles g_new;
thread_local const Write* tl_packing = nullptr; // the writer thread, inside the game's packing of this one
SRWLOCK g_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_more = CONDITION_VARIABLE_INIT;
std::deque<Write> g_pending;
size_t g_pending_bytes = 0;
uint32_t g_save_files = 0; // this save's, game thread
size_t g_save_bytes = 0;

bool write_safe(void* stand_in, const Write& w)
{
    __try {
        const Str path{reinterpret_cast<const uint8_t*>(w.path.c_str()), static_cast<uint32_t>(w.path.size()),
                       static_cast<uint32_t>(w.path.size() + 1)};
        if (w.gone) {
            g_delete(stand_in, &path, 0);
            return true;
        }
        const Str bytes{w.bytes.data(), static_cast<uint32_t>(w.bytes.size()), static_cast<uint32_t>(w.bytes.size())};
        if (w.pack) return (g_pack_write(stand_in, &path, &bytes) & 0xff) != 0;
        return (g_write(stand_in, &path, &bytes, 0) & 0xff) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

DWORD WINAPI writer_thread(void*)
{
    alignas(16) uint8_t stand_in[kFilesSize];
    uint32_t files = 0, failed = 0;
    double began = 0;
    for (;;) {
        AcquireSRWLockExclusive(&g_lock);
        while (g_pending.empty()) {
            if (files) {
                ReleaseSRWLockExclusive(&g_lock);
                const double ms = now_ms() - began;
                if (ms >= 20 || failed)
                    swlog("serialize: %u files left to this thread were on the disk after %.1f ms (%u failed); %u new ones read from memory so far", files, ms,
                          failed, g_new.handed_out());
                files = failed = 0;
                AcquireSRWLockExclusive(&g_lock);
                continue;
            }
            const bool kept = g_kept_on && !g_new.empty();
            if (!SleepConditionVariableSRW(&g_more, &g_lock, kept ? DWORD(NewFiles::kOld) : INFINITE, 0) && kept) {
                ReleaseSRWLockExclusive(&g_lock);
                g_new.old_ones(GetTickCount64()); // spawned far from every player: nobody reads them back
                AcquireSRWLockExclusive(&g_lock);
            }
        }
        const Write w = std::move(g_pending.front());
        g_pending.pop_front();
        g_pending_bytes -= w.bytes.size();
        ReleaseSRWLockExclusive(&g_lock);
        if (!files++) began = now_ms();
        wait_for(g_queue, w.files, w.number);
        make_stand_in(stand_in, static_cast<const uint8_t*>(w.files)); // new each time: a write that failed leaves its number taken
        tl_packing = w.kept ? &w : nullptr;
        failed += !write_safe(stand_in, w);
        tl_packing = nullptr;
        if (w.kept) g_new.none(w.path + ".bin", w.kept); // (nothing where the bytes came)
        done_with(g_queue, w.files); // whatever happened: everybody behind it waits for this
    }
}

bool later(void* files, const Str* path, const Str* bytes, bool pack, bool gone = false)
{
    if (!files || !path || !path->ptr || !path->size || path->size > 1024 || !bytes || (!bytes->ptr && bytes->size)) return false;
    try {
        Write w{files, 0, std::string(reinterpret_cast<const char*>(path->ptr), path->size), {}, pack, gone};
        if (gone ? !leaves_the_world(w.path) : !pack && w.path.find("/tiles/tile_") == std::string::npos) return false; // the one kind looked at in the game's code
        // (text: its own end is read past by nobody, the size counts)
        w.bytes.assign(bytes->ptr, bytes->ptr + bytes->size);
        const std::string packed = pack && g_kept_on && g_reader ? w.path + ".bin" : std::string();
        if (!packed.empty()) w.kept = g_new.expect(packed, GetTickCount64());
        AcquireSRWLockExclusive(&g_lock);
        bool taken = false;
        try {
            if (g_pending_bytes + bytes->size <= kPendingCap) {
                g_pending.push_back(std::move(w));
                g_pending.back().number = take_number(g_queue, files); // after everything that can fail
                g_pending_bytes += bytes->size;
                taken = true;
            }
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&g_lock);
        if (!taken) {
            if (!packed.empty()) g_new.forget(packed);
            return false;
        }
        WakeConditionVariable(&g_more);
        if (!pack && !gone) g_save_files++, g_save_bytes += bytes->size;
        return true;
    } catch (...) { // no memory: the game writes it
        return false;
    }
}

Held g_held;
void delete_now(const std::vector<Held::File>& list)
{
    const Str nothing{};
    for (const auto& f : list) {
        const Str p{reinterpret_cast<const uint8_t*>(f.path.c_str()), static_cast<uint32_t>(f.path.size()), static_cast<uint32_t>(f.path.size() + 1)};
        if (!later(f.files, &p, &nothing, false, true)) g_delete(f.files, &p, 0);
    }
}

std::string text_of(const Str* s) { return s && s->ptr && s->size < 1024 ? std::string(reinterpret_cast<const char*>(s->ptr), s->size) : std::string(); }

// What is known of a path is over: somebody else writes or deletes it. A folder: all of it.
void changes(const Str* path, bool folder)
{
    if (!g_kept_on || g_new.empty()) return;
    try {
        folder ? g_new.clear() : g_new.forget(text_of(path));
    } catch (...) {
        g_new.clear();
    }
}

// What is held of this vehicle goes before its number is used again, a folder: all of it; in the order it would have had.
void held_before(const Str* path, bool folder)
{
    // (Only a spawn makes files for another vehicle. The save thread writes a destroyed one's from its own list, first every vehicle's packed file, then
    // every state: all of them wait for the copy, and are deleted then.)
    if (!g_held.empty()) delete_now(folder ? g_held.all(false) : tl_in_spawn ? g_held.of(text_of(path)) : g_held.same(text_of(path)));
}

Str packed_name(const Str* path)
{
    thread_local std::string name;
    name = text_of(path) + ".bin";
    return {reinterpret_cast<const uint8_t*>(name.c_str()), static_cast<uint32_t>(name.size()), static_cast<uint32_t>(name.size() + 1)};
}

uint64_t __fastcall write_detour(void* files, const Str* path, const Str* bytes, uint64_t absolute)
{
    if (const Write* w = tl_packing) g_new.give(text_of(path), w->kept, bytes->ptr, bytes->size); // the packed vehicle on its way to the disk
    else held_before(path, false), changes(path, false);
    // The server's function has no fourth argument.
    if (tl_in_save && g_files_on && (g_server || !(absolute & 0xff)) && later(files, path, bytes, false)) return 1; // the save looks at no result
    return g_write(files, path, bytes, absolute);
}

uint64_t __fastcall pack_write_detour(void* files, const Str* path, const Str* text)
{
    held_before(path, false);
    if (g_kept_on && !g_new.empty()) { // what comes now is the newer one, whoever writes it
        const Str packed = packed_name(path);
        changes(&packed, false);
    }
    if (tl_in_spawn) text = spawn_text(text);
    if (tl_in_spawn && g_spawns_on && later(files, path, text, true)) return 1; // nor do the spawns
    return g_pack_write(files, path, text);
}

void __fastcall delete_detour(void* files, const Str* path, uint64_t folder)
{
    const Str nothing{};
    changes(path, (folder & 0xff) != 0);
    if (folder & 0xff) held_before(path, true);
    if (g_removes_on && !(folder & 0xff)) {
        const std::string p = text_of(path);
        if (leaves_the_world(p) && g_held.keep(files, p, GetTickCount64())) return;
        if (later(files, path, &nothing, false, true)) return;
    }
    g_delete(files, path, folder);
}

void __fastcall empty_detour(void* files, const Str* folder)
{
    const DWORD game = g_game_thread.load(std::memory_order_relaxed);
    if (!g_empty_on || !files || !folder || !folder->ptr || folder->size <= 6 || memcmp(folder->ptr, "saves/", 6) != 0 || !game || game == GetCurrentThreadId())
        return delete_now(g_held.all(false)), g_empty(files, folder);
    alignas(16) uint8_t stand_in[kFilesSize];
    make_stand_in(stand_in, static_cast<const uint8_t*>(files));
    const double t0 = now_ms();
    g_empty(stand_in, folder);
    if (const double ms = now_ms() - t0; ms >= 50) swlog("serialize: world save: the old save's folder was emptied in %.0f ms (nothing waited for it)", ms);
}

// ---- the second copy ----
bool g_copy_on = false;
uint64_t g_job_before = 0;
SRWLOCK g_copy_lock = SRWLOCK_INIT;
std::string g_wanted; // the folder this save's second copy goes to
struct Copied {
    std::string from, to;
    uint64_t result;
};
std::vector<Copied> g_copied; // what the save thread copied for this save

uint64_t copy_from(const void* ret, void* files, const Str* from, const Str* to, uint64_t what, uint64_t what_to)
{
    if ((!g_new.empty() || !g_held.empty()) && text_of(to).compare(0, 6, "saves/") != 0) { // a world on its way into the working folder
        g_new.clear();
        delete_now(g_held.all(true));
    }
    if (!g_copy_on || (ret != g_after.copied && ret != g_task_copied)) return g_copy(files, from, to, what, what_to);
    const std::string f = text_of(from), t = text_of(to);
    if (ret == g_after.copied) { // the game thread, a save an addon asked for
        uint64_t result = 0;
        bool there = false;
        AcquireSRWLockExclusive(&g_copy_lock);
        for (const Copied& c : g_copied)
            if (!f.empty() && c.from == f && c.to == t) result = c.result, there = true;
        g_copied.clear();
        g_wanted.clear();
        ReleaseSRWLockExclusive(&g_copy_lock);
        if (there) return result;
        const double t0 = now_ms();
        result = g_copy(files, from, to, what, what_to);
        swlog("serialize: world save: copied to %s by the game thread in %.1f ms", t.c_str(), now_ms() - t0);
        return result;
    }
    struct Made { ~Made() { delete_now(g_held.all(true)); } } made; // when both copies are
    const uint64_t own = g_copy(files, from, to, what, what_to);
    AcquireSRWLockExclusive(&g_copy_lock);
    const std::string second = std::exchange(g_wanted, {});
    if (!f.empty() && !t.empty()) g_copied.push_back({f, t, own});
    ReleaseSRWLockExclusive(&g_copy_lock);
    if (second.empty() || second == t || f.empty()) return own;
    const Str to2{reinterpret_cast<const uint8_t*>(second.c_str()), static_cast<uint32_t>(second.size()), static_cast<uint32_t>(second.size() + 1)};
    const double t0 = now_ms();
    const uint64_t result = g_copy(files, from, &to2, what, what_to);
    const double ms = now_ms() - t0;
    AcquireSRWLockExclusive(&g_copy_lock);
    g_copied.push_back({f, second, result});
    ReleaseSRWLockExclusive(&g_copy_lock);
    swlog("serialize: world save: copied to %s by the save thread too (%.1f ms the game thread doesn't wait)%s", second.c_str(), ms,
          (result & 0xff) ? "" : "; that copy FAILED");
    return own;
}

uint64_t __fastcall copy_detour(void* files, const Str* from, const Str* to, uint64_t what, uint64_t what_to)
{
    return copy_from(_ReturnAddress(), files, from, to, what, what_to);
}

uint64_t job_safe(uint64_t game)
{
    __try {
        return *reinterpret_cast<const uint64_t*>(game + g_after.job);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The addon's wish and its name for the save (server.save("name")); an empty name is the game's own folder.
uint32_t wish_safe(uint64_t game, char (&name)[256])
{
    __try {
        const uint64_t world = *reinterpret_cast<const uint64_t*>(game);
        const auto* s = reinterpret_cast<const Str*>(world + g_after.name);
        if (!*reinterpret_cast<const uint8_t*>(world + g_after.wish) || !s->ptr || !s->size || s->size >= sizeof name || s->ptr[s->size]) return 0;
        memcpy(name, s->ptr, s->size);
        return s->size;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool text_section(const uint8_t*& lo, const uint8_t*& hi)
{
    const uintptr_t base = game_base();
    if (!base) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (memcmp(sec[i].Name, ".text", 6) != 0) continue;
        lo = reinterpret_cast<const uint8_t*>(base + sec[i].VirtualAddress);
        hi = lo + sec[i].Misc.VirtualSize;
        return true;
    }
    return false;
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_server = dedicated_server();
    const int fast = fast_saves(ini);
    g_packs = hook_game(kPackWrite, reinterpret_cast<void*>(&pack_write_detour), reinterpret_cast<void**>(&g_pack_write)); // (also for spawn_text() alone)
    const bool files = GetPrivateProfileIntW(L"serialize", L"save_files", fast, ini) != 0;
    const bool spawns = GetPrivateProfileIntW(L"serialize", L"spawn_files", fast, ini) != 0;
    const bool removes = GetPrivateProfileIntW(L"serialize", L"remove_files", fast, ini) != 0;
    const bool copy = GetPrivateProfileIntW(L"serialize", L"save_copy", fast, ini) != 0 || removes; // (what is deleted is held until the copies are made)
    if (files || spawns || removes) {
        const uintptr_t fn = g_server ? game_live_server_native(0x6afb8253, 0x14012a960) : game_live(kWriteFile), end = fn ? bullet_rtti::function_end(fn) : 0;
        g_queue = end > fn ? read_queue(reinterpret_cast<const uint8_t*>(fn), reinterpret_cast<const uint8_t*>(end)) : Queue{};
        const bool known = g_queue && known_mutex(reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(g_queue.unlock)));
        if (!known) g_queue = Queue{}; // (save_empty below needs the lock too: its stand-in has one)
        HANDLE t = known && hook_address(fn, reinterpret_cast<void*>(&write_detour), reinterpret_cast<void**>(&g_write))
                       ? CreateThread(nullptr, 1 << 20, &writer_thread, nullptr, 0, nullptr)
                       : nullptr;
        if (t) CloseHandle(t);
        g_files_on = files && t;
        g_spawns_on = spawns && t && g_packs;
        g_kept_on = g_spawns_on && GetPrivateProfileIntW(L"serialize", L"spawn_files_kept", fast, ini) != 0;
        const uintptr_t gone = g_server ? game_live_server_native(0x6afb8253, 0x14012c690) : game_live(kDelete);
        g_removes_on = removes && t && gone && hook_address(gone, reinterpret_cast<void*>(&delete_detour), reinterpret_cast<void**>(&g_delete));
        if (removes && !gone) game_code_missing("the game's deleting of files");
        if (fn && !known) game_code_missing("the order of the game's file operations");
    }
    if (GetPrivateProfileIntW(L"serialize", L"save_empty", fast, ini) != 0 && g_queue)
        g_empty_on = hook_game(kEmpty, reinterpret_cast<void*>(&empty_detour), reinterpret_cast<void**>(&g_empty));
    if (copy) {
        const uintptr_t fn = g_server ? game_live_server_native(0x6afb8253, 0x14012b220) : game_live(kCopyFolder);
        const uint8_t *lo = nullptr, *hi = nullptr;
        if (fn && text_section(lo, hi)) {
            g_after = read_after_save(lo, hi, reinterpret_cast<const uint8_t*>(fn), &g_task_copied);
            g_copy_on = g_after && g_task_copied && hook_address(fn, reinterpret_cast<void*>(&copy_detour), reinterpret_cast<void**>(&g_copy));
            if (!g_after || !g_task_copied) game_code_missing("the copy after a save an addon asked for");
        }
    }
    swlog("serialize: the files of a vehicle that leaves the world are deleted by %s", g_removes_on ? "another thread" : "the game thread");
    swlog("serialize: a spawned vehicle's working copy is packed and written by %s%s", g_spawns_on ? "another thread" : "the game thread",
          g_kept_on ? "; the game reads it back from memory" : "");
    swlog("serialize: world saves: ground files %s; the copy for an addon's save %s",
          g_files_on ? "written by another thread" : files ? "written by the game thread (code not recognised)" : "written by the game thread (off in settings.ini)",
          g_copy_on ? "made by the save thread" : copy ? "made by the game thread (code not recognised)" : "made by the game thread (off in settings.ini)");
    return true;
}

HookRegistrar reg{{"world saves (ground files and the second copy on other threads)", true, &install}};

} // namespace

bool new_file(const char* path, size_t n, std::vector<uint8_t>& bytes)
{
    if (!g_kept_on || g_new.empty()) return false;
    try {
        return g_new.take(std::string(path, n), GetTickCount64(), bytes);
    } catch (...) {
        return false;
    }
}
void new_files_off() { g_kept_on = false, g_new.clear(); }
void new_files_reader() { g_reader = true; }
uint64_t save_files_job(uint64_t game) { return g_after.job ? job_safe(game) : 0; }
bool save_files_packs() { return g_packs; }
bool save_files_spawn(bool on) { return std::exchange(tl_in_spawn, on); }

void save_files_begin(uint64_t game)
{
    g_save_files = 0;
    g_save_bytes = 0;
    tl_in_save = true;
    g_game_thread = GetCurrentThreadId();
    if (!g_copy_on) return;
    AcquireSRWLockExclusive(&g_copy_lock);
    g_wanted.clear();
    g_copied.clear();
    ReleaseSRWLockExclusive(&g_copy_lock);
    g_job_before = job_safe(game);
}

void save_files_end(uint64_t game)
{
    tl_in_save = false;
    if (g_save_files)
        swlog("serialize: world save: %u ground files (%.2f MB) left to another thread", g_save_files, double(g_save_bytes) / 1048576.0);
    if (!g_copy_on) return;
    // A new job is there: the one before had ended (the game's save waits for it), so the save thread's next copy is this one's.
    const uint64_t job = job_safe(game);
    if (job && job != g_job_before && g_removes_on && g_empty_on) {
        if (!g_held.empty()) delete_now(g_held.all(true)); // (held for the one before, whose copy never came)
        g_held.begin(GetTickCount64());
    }
    char name[256];
    const uint32_t n = job && job != g_job_before ? wish_safe(game, name) : 0;
    if (!n) return;
    AcquireSRWLockExclusive(&g_copy_lock);
    g_wanted = "saves/" + std::string(name, n) + "/";
    ReleaseSRWLockExclusive(&g_copy_lock);
}
