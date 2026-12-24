
#include "cpus.h"
#include "game.h"
#include "hooks.h"
#include "bullet_rtti.h"
#include "log.h"
#include "sdk.h"

#include "libdeflate.h"
#include "phys_pool.h"
#include "request_spread.h"
#include "resolve.h"
#include "save_addons.h"
#include "save_arriving.h"
#include "save_files.h"
#include "state_ahead.h"
#include "arrivals_core.h"
#include "world.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

void* rp_serialize_heap_enter(); // render_mt.cpp
void rp_serialize_heap_leave(void* prev);
bool rp_serialize_heap_ready();
void rp_serialize_pool_stats(uint32_t* slabs, uint64_t* blocks);

namespace {

constexpr uintptr_t kWriteXml = 0x14090da80;    // (writer, ctx, doc, element name, object): object -> XML element
constexpr uintptr_t kWriteState = 0x1404c5030;  // (vehicle, ctx, writer, ?): vehicle state -> binary
constexpr uintptr_t kVehicleRequest = 0x140784820; // host: client request 0x1b, one vehicle's data for one player
constexpr uintptr_t kWorldSave = 0x1407749e0;   // world save: the scene document, on the calling thread
constexpr uintptr_t kVehicleStateText = 0x1404c11a0; // world save: one vehicle's state as text (body, W+ctx_b, W+ctx_a, string)
constexpr uintptr_t kSpawnTick = 0x140782110;   // host, every tick: workbench spawns (writes each new vehicle's XML to disk)
constexpr uintptr_t kVehicleFileXml = 0x1404c1050;
constexpr uintptr_t kPrintXml = 0x1409382f0;
constexpr uintptr_t kStringCapacity = 0x14017cbb0;
constexpr uintptr_t kReadFile = 0x1401ed8a0;    // (file system, path string, byte buffer, 1) -> read whole
constexpr uintptr_t kCompress = 0x14017da20;    // (dst, u32* dst_len in/out, src, src_len) -> 0 ok / miniz error
constexpr uintptr_t kRequests = 0x140851630;    // host: one player's bundle of requests (game, ?, session, bundle, ?)
constexpr uintptr_t kDocText = 0x1401f2e70;     // (document holder, Buf* out): the document as text
constexpr uintptr_t kPack = 0x14021a9b0;        // (const Buf* in, Buf* out): u32 length + zlib stream
constexpr uintptr_t kSizedDelete = 0x14095881c, kAlignedFree = 0x1409b2d50;
constexpr uintptr_t kWriteBody = 0x1404adb90;   // (body, ctx, writer, element, version): one body of a vehicle (timing only)

using Fn6 = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
using Fn2 = uint64_t(__fastcall*)(uint64_t, uint64_t);
using Compress_t = int(__fastcall*)(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t src_len);
using New_t = void*(__fastcall*)(size_t);
using DocCtor_t = void*(__fastcall*)(void* mem, uint32_t flag);
using Reset_t = void(__fastcall*)(void** slot, void* doc); // the holder's document: deletes the old one
using SizedDelete_t = void(__fastcall*)(void* p, size_t n);
using Free_t = void(__cdecl*)(void* p);
using VehicleFileXml_t = void(__fastcall*)(uint64_t vehicle, uint64_t defs, uint64_t ctx, void* out);
using PrintXml_t = void(__fastcall*)(void* result, void* out, void* doc, uint32_t compact, uint32_t depth);

Fn6 g_xml_orig = nullptr, g_state_orig = nullptr, g_request_orig = nullptr, g_save_orig = nullptr, g_spawn_orig = nullptr;
Fn6 g_requests_orig = nullptr, g_body_orig = nullptr;
Fn2 g_text_orig = nullptr, g_pack_orig = nullptr;
Compress_t g_compress_orig = nullptr;
Compress_t g_inflate_orig = nullptr;
VehicleFileXml_t g_file_xml_orig = nullptr;
PrintXml_t g_print_xml = nullptr;

bool g_private_heap = true, g_fast_compress = true;
int g_level = 6;
std::atomic<int> g_verify_left{64};
std::atomic<bool> g_fast_ok{true};
double g_log_ms = 20;
double g_tick_ms = 0;

double now_ms()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * g_tick_ms;
}

// What one request / save spent where (this thread; nested writer calls count once).
struct Episode {
    double xml = 0, state = 0, compress = 0, verify = 0; // verify: the first calls' self-check, not in compress
    uint64_t in = 0, out = 0;
    int compresses = 0;
    int bodies = 0;
    double body_max = 0;      // the slowest one
    int built = 0;            // components built on several threads
    double build = 0;
};
thread_local Episode tl_ep;
thread_local int tl_outer = 0, tl_xml = 0, tl_state = 0;

uint64_t run_writer(Fn6 orig, int& depth, double Episode::*slot, uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                    uint64_t e, uint64_t f)
{
    void* heap = g_private_heap ? rp_serialize_heap_enter() : nullptr;
    double t0 = depth++ == 0 ? now_ms() : 0;
    uint64_t r;
    __try {
        r = orig(a, b, c, d, e, f);
    } __finally {
        if (--depth == 0) tl_ep.*slot += now_ms() - t0;
        if (g_private_heap) rp_serialize_heap_leave(heap);
    }
    return r;
}

// Per-body timing inside the XML writer: whether one vehicle's write could be split over threads by body.
uint64_t __fastcall body_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (tl_xml == 0) return g_body_orig(a, b, c, d, e, f);
    double t0 = now_ms();
    uint64_t r = g_body_orig(a, b, c, d, e, f);
    double ms = now_ms() - t0;
    tl_ep.bodies++;
    tl_ep.body_max = std::max(tl_ep.body_max, ms);
    return r;
}

bool packed_before(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t src_len); // share_files, below
void keep_packed(const uint8_t* dst, uint32_t dst_len, const uint8_t* src, uint32_t src_len);

int __fastcall compress_detour(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t src_len)
{
    if (packed_before(dst, dst_len, src, src_len)) return 0;
    double t0 = now_ms(), verify0 = tl_ep.verify;
    int r = -1;
    if (g_fast_compress && g_fast_ok.load(std::memory_order_relaxed) && dst && dst_len && (src || !src_len)) {
        thread_local libdeflate_compressor* c = nullptr; // one per thread (update thread, save thread, pool threads)
        if (!c) c = libdeflate_alloc_compressor(g_level);
        size_t n = c ? libdeflate_zlib_compress(c, src, src_len, dst, *dst_len) : 0;
        if (n) {
            if (g_verify_left.load(std::memory_order_relaxed) > 0) {
                g_verify_left.fetch_sub(1);
                double v0 = now_ms();
                std::vector<uint8_t> back(src_len);
                size_t got = 0;
                libdeflate_decompressor* dz = libdeflate_alloc_decompressor();
                bool same = dz && libdeflate_zlib_decompress(dz, dst, n, back.data(), back.size(), &got) == LIBDEFLATE_SUCCESS &&
                            got == src_len && memcmp(back.data(), src, src_len) == 0;
                if (dz) libdeflate_free_decompressor(dz);
                tl_ep.verify += now_ms() - v0;
                if (!same) {
                    g_fast_ok.store(false);
                    swlog("serialize: fast compression check FAILED (%u bytes); back to the game's compressor", src_len);
                    n = 0;
                }
            }
            if (n) {
                *dst_len = static_cast<uint32_t>(n);
                r = 0;
            }
        }
    }
    if (r != 0) r = g_compress_orig(dst, dst_len, src, src_len); // off, didn't fit, or failed the check
    tl_ep.compress += now_ms() - t0 - (tl_ep.verify - verify0);
    tl_ep.in += src_len;
    if (r == 0 && dst_len) tl_ep.out += *dst_len;
    tl_ep.compresses++;
    if (r == 0 && dst_len) keep_packed(dst, *dst_len, src, src_len);
    return r;
}

bool disjoint(const void* a, size_t a_len, const void* b, size_t b_len)
{
    const auto x = reinterpret_cast<uintptr_t>(a);
    const auto y = reinterpret_cast<uintptr_t>(b);
    return x < y ? y - x >= a_len : x - y >= b_len;
}

int __fastcall inflate_detour(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t src_len)
{
    // Vehicle streams include their uncompressed length. Keep the game's decoder for short
    // output, trailing bytes, and errors so those cases keep their original status and length.
    if (dst && dst_len && src && src_len >= 6 && *dst_len >= 1024 &&
        disjoint(dst, *dst_len, src, src_len) && disjoint(dst, *dst_len, dst_len, sizeof(*dst_len))) {
        struct Decoder {
            libdeflate_decompressor* value = libdeflate_alloc_decompressor();
            ~Decoder() { libdeflate_free_decompressor(value); }
        };
        thread_local Decoder decoder;
        size_t consumed = 0;
        if (decoder.value &&
            libdeflate_zlib_decompress_ex(decoder.value, src, src_len, dst, *dst_len, &consumed, nullptr) == LIBDEFLATE_SUCCESS &&
            consumed == src_len)
            return 0; // exact-size output, so the input length already holds the native result
    }
    return g_inflate_orig(dst, dst_len, src, src_len);
}

// ---- vehicle requests in parallel (parallel_requests, see the top) ----

struct Buf { // the game's byte buffer: _aligned_malloc'd, owned
    uint8_t* ptr;
    uint32_t size, pad;
};
using StringInit_t = void(__fastcall*)(Buf*);
using StringCapacity_t = void(__fastcall*)(Buf*, uint32_t);
StringInit_t g_init_request_xml = nullptr;
PrintXml_t g_print_request_xml = nullptr;
StringCapacity_t g_orig_string_capacity = nullptr;

constexpr bool string_capacity_unchanged(uint32_t capacity, uint32_t needed)
{
    return capacity >= 32 && needed <= capacity && (capacity == 32 || needed > capacity / 2) &&
           (capacity & (capacity - 1)) == 0;
}

void __fastcall string_capacity_detour(Buf* text, uint32_t needed)
{
    if (text && string_capacity_unchanged(text->pad, needed)) return;
    g_orig_string_capacity(text, needed);
}

struct Holder {
    uint8_t* buf;
    uint32_t n, pad0;
    void* p10; // a 0x18-byte object
    void* doc;
    uint32_t x;
    uint8_t flag, pad1[3];
};
struct WriteCtx {
    const uint8_t *a, *b;
    uint32_t five, pad;
};
// Read from the live handler at install.
struct Layout {
    size_t ring1 = 0, ring2 = 0, ctx_a = 0, ctx_b = 0;
    const void* name = nullptr;
    New_t fnew = nullptr;
    DocCtor_t ctor = nullptr;
    Reset_t reset = nullptr;
} g_lay;
SizedDelete_t g_sized_delete = nullptr;
Free_t g_free = nullptr;

constexpr uint32_t kVehicleData = 0x1b;
constexpr size_t kBundleRing = 0x18, kRequestKind = 8, kRequestVehicle = 0x10;
constexpr size_t kMaxBatch = 64;

struct Prep {
    const uint8_t* req = nullptr;
    uint32_t id = 0;
    int state = 0;      // 0 to do, 1 ready, 2 no such vehicle (the game's call returns early too), -1 failed, 3 done
    bool check = false; // the game's own call runs; its text is compared with this one
    bool split = false; // a body's components were written in chunks
    bool shared = false; // filled from share_tick's entries, not written
    bool no_check = false;  // share_prefetch's writes: no split check (nothing would compare it)
    bool keep_text = false; // share_tick: this write's text is kept for one checked use later
    bool for_others = false; // later bundles of the pass may take it: packed even when this use is compared
    uint32_t parts = 0;      // components (0: not known)
    Buf text{}, packed{};
    double ms = 0;
    double write_ms = 0, format_ms = 0, cleanup_ms = 0, pack_ms = 0;
};
struct Batch {
    std::vector<Prep> preps;
    const uint8_t* world = nullptr;
    std::atomic<int> next{0};
};

bool g_par = true;
std::atomic<bool> g_par_ok{true};
std::atomic<int> g_check_left{8};
uint32_t g_check_every = 0;
uint64_t g_check_count = 0, g_used = 0, g_checks_ok = 0;
thread_local const uint8_t* tl_bundle = nullptr;
thread_local Batch* tl_batch = nullptr;
thread_local Prep* tl_use = nullptr;   // this call takes the prepared buffer
thread_local Prep* tl_check = nullptr; // this call runs as before and is compared
thread_local int tl_phase = 0;         // tl_use: 0 before the XML step, 1 skipped it, 2 skipped the text, 3 handed over
thread_local bool tl_checked = false;

using AlignedMalloc_t = void*(__cdecl*)(size_t size, size_t align);
constexpr uintptr_t kAlignedMalloc = 0x1409b2d6c;
AlignedMalloc_t g_amalloc = nullptr;
struct Shared {
    uint32_t id;
    const uint8_t* world;
    uint64_t gen, tick;
    double at;
    Buf text, packed; // text only for an entry whose next use is checked
};
std::vector<Shared> g_share; // update thread
uint64_t g_pass = 0;
double g_bundle_end = -1e9;
bool g_bundle_changes = false; // this bundle holds a request that may change a vehicle: nothing shared inside it
size_t g_req_ring = 0;
const uint8_t* g_req_game = nullptr;
const uint8_t *g_spread_game = nullptr, *g_spread_world = nullptr; // spread_requests: the game object, and its world as the last vehicle request had it
bool g_prefetch = true;
uint64_t g_pre_writes = 0, g_pre_passes = 0, g_pre_lost = 0;
double g_pre_ms = 0;
uint32_t g_share_check_every = 256, g_share_check_n = 0;
int g_share_mode = 0;
uint32_t g_share_period_s = 60;
std::atomic<bool> g_share_ok{true};
std::atomic<int> g_share_check{8};
double g_step_wait_ms = 0; // vehicle requests waited for the physics step, all together (update thread); the tick waits for it anyway
uint64_t g_share_hits = 0, g_share_writes = 0, g_share_wait_ms = 0, g_share_pass_ms_x10 = 0;
uint64_t g_share_cl_gen = 0, g_share_cl_world = 0, g_share_cl_age = 0, g_share_cl_changes = 0, g_share_misses = 0,
         g_share_empty = 0;
struct Kinds {
    uint64_t bits[2];
    constexpr Kinds(uint64_t low, uint64_t high = 0) : bits{low, high} {}
    bool has(uint32_t kind) const { return kind < 128 && (bits[kind / 64] >> (kind % 64) & 1); }
    void add(uint32_t kind) { if (kind < 128) bits[kind / 64] |= 1ull << (kind % 64); }
};
Kinds g_share_read_only{(1ull << 0x29) | (1ull << 0x2f) | (1ull << 0x30) | (1ull << 0x34) | (1ull << 0x4),
                        (1ull << (0x64 - 64)) | (1ull << (0x65 - 64)) | (1ull << (0x66 - 64))};
uint32_t g_share_kinds[128] = {}; // other request kinds seen in bundles that cleared (127 = any above)
bool g_share_half = false;

struct FileKept {
    std::string path;
    uint64_t size = 0, written = 0;
    std::vector<uint8_t> bytes;
};
struct PackKept {
    std::vector<uint8_t> in, out;
};
using ReadFile_t = bool(__fastcall*)(void* files, const Buf* path, Buf* out, char flag);
constexpr size_t kFilesCap = 64u << 20; // all kept bytes of a pass
ReadFile_t g_read_orig = nullptr;
bool g_files_on = false;
std::vector<FileKept> g_files;
std::vector<PackKept> g_packs;
size_t g_files_bytes = 0;
int g_files_check = 8;
uint64_t g_files_uses = 0, g_file_hits = 0, g_file_reads = 0, g_file_hit_bytes = 0, g_pack_hits = 0;
thread_local bool tl_reply = false; // inside the game's handling of a vehicle request of a bundle

void files_clear()
{
    g_files.clear();
    g_packs.clear();
    g_files_bytes = 0;
}

bool file_stamp(const char* path, uint64_t& size, uint64_t& written)
{
    wchar_t wide[1024];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024)) return false;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    size = uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow;
    written = uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime;
    return true;
}

// The folder of the stored vehicles and the file system they are read with, as the game last did (state_ahead.h).
SRWLOCK g_stored_lock = SRWLOCK_INIT;
const void* g_stored_files = nullptr;
char g_stored_folder[128] = "";
void note_stored(const void* files, const Buf* path)
{
    const char* p = reinterpret_cast<const char*>(path->ptr);
    const size_t n = state_ahead::folder_length(p, path->size);
    if (!n || n >= sizeof g_stored_folder) return;
    AcquireSRWLockExclusive(&g_stored_lock);
    memcpy(g_stored_folder, p, n);
    g_stored_folder[n] = 0;
    g_stored_files = files;
    ReleaseSRWLockExclusive(&g_stored_lock);
}

std::atomic<int> g_reads_now{0};
std::atomic<int64_t> g_read_last{0}; // QPC
struct ReadMark {
    ReadMark() { g_reads_now.fetch_add(1); }
    ~ReadMark()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_read_last.store(t.QuadPart);
        g_reads_now.fetch_sub(1);
    }
};

bool fill(Buf* out, const std::vector<uint8_t>& bytes) // the game's own order: free, allocate, set
{
    if (out->size != bytes.size()) {
        if (out->ptr) g_free(out->ptr);
        out->size = 0;
        out->ptr = static_cast<uint8_t*>(g_amalloc(bytes.size(), 16));
        if (!out->ptr) return false;
        out->size = static_cast<uint32_t>(bytes.size());
    }
    memcpy(out->ptr, bytes.data(), bytes.size());
    return true;
}

// A spawned vehicle's packed copy, read back by the game right after the spawn: from memory (save_files.cpp, spawn_files_kept). The first
// spawn_files_check of them and one in 256 are read from the disk as well and compared.
int g_kept_check = 8;
std::atomic<uint64_t> g_kept_uses{0};
bool kept_read(void* files, const Buf* path, Buf* out)
{
    std::vector<uint8_t> bytes;
    if (!new_file(reinterpret_cast<const char*>(path->ptr), path->size, bytes)) return false;
    const uint64_t use = g_kept_uses++;
    if (use < uint64_t(g_kept_check) || use % 256 == 0) {
        const bool ok = g_read_orig(files, path, out, 0);
        if (ok && (out->size != bytes.size() || memcmp(out->ptr, bytes.data(), bytes.size()) != 0)) {
            new_files_off();
            swlog("serialize: a spawned vehicle's copy kept in memory DIFFERS from its file: read from the disk from now on");
        }
        return ok;
    }
    return fill(out, bytes);
}

bool __fastcall read_file_detour(void* files, const Buf* path, Buf* out, char flag)
{
    const ReadMark mark;
    if (!flag && path && path->ptr && path->size < 1024) note_stored(files, path); // (0: a path below the game's own folder)
    if (!flag && path && path->ptr && path->size < 1024 && out && kept_read(files, path, out)) return true;
    uint64_t size = 0, written = 0;
    if (!tl_reply || !g_files_on || !flag || !path || !path->ptr || !out || !file_stamp(reinterpret_cast<const char*>(path->ptr), size, written))
        return g_read_orig(files, path, out, flag);
    const char* name = reinterpret_cast<const char*>(path->ptr);
    for (size_t i = 0; i < g_files.size(); i++) {
        const FileKept& k = g_files[i];
        if (k.size != size || k.written != written || k.path != name) continue;
        const uint64_t use = g_files_uses++;
        if (use < uint64_t(g_files_check) || use % 256 == 0) {
            const bool ok = g_read_orig(files, path, out, flag);
            if (!ok || out->size != k.bytes.size() || memcmp(out->ptr, k.bytes.data(), k.bytes.size()) != 0) {
                g_files_on = false;
                files_clear();
                swlog("serialize: share_files: a vehicle's file kept in memory DIFFERS from the file; each reply reads it again");
            }
            return ok;
        }
        if (!fill(out, k.bytes)) return g_read_orig(files, path, out, flag);
        g_file_hits++, g_file_hit_bytes += size;
        return true;
    }
    const bool ok = g_read_orig(files, path, out, flag);
    g_file_reads++;
    uint64_t size2 = 0, written2 = 0;
    if (ok && out->ptr && out->size == size && size && g_files_bytes + size <= kFilesCap && file_stamp(name, size2, written2) &&
        size2 == size && written2 == written) {
        g_files.push_back(FileKept{name, size, written, std::vector<uint8_t>(out->ptr, out->ptr + out->size)});
        g_files_bytes += size;
    }
    return ok;
}

bool read_ahead_safe(void* files, const Buf& path, Buf& out)
{
    __try {
        return g_read_orig(files, &path, &out, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {}; // left: what state it is in isn't known
        return false;
    }
}

bool packed_before(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t src_len)
{
    if (!tl_reply || !g_files_on || !dst || !dst_len || !src || !src_len) return false;
    for (const PackKept& k : g_packs) {
        if (k.in.size() != src_len || k.out.size() > *dst_len || memcmp(k.in.data(), src, src_len) != 0) continue;
        memcpy(dst, k.out.data(), k.out.size());
        *dst_len = static_cast<uint32_t>(k.out.size());
        g_pack_hits++;
        return true;
    }
    return false;
}

void keep_packed(const uint8_t* dst, uint32_t dst_len, const uint8_t* src, uint32_t src_len)
{
    if (!tl_reply || !g_files_on || !src || !src_len || g_files_bytes + src_len + dst_len > kFilesCap) return;
    g_packs.push_back(PackKept{std::vector<uint8_t>(src, src + src_len), std::vector<uint8_t>(dst, dst + dst_len)});
    g_files_bytes += size_t(src_len) + dst_len;
}

// share_states: a reply also carries the vehicle's live state (damage, tanks, switches, logic values). When the player's
// copy has loaded, the game sends that again, and then where the bodies are and how fast they move. It writes each of them
// anew for every player who asks, though nothing about the player goes into them. Here the later players of a request
// pass get a copy of the bytes. State changes more easily than the vehicle's file, so:
//  - Handed out only once two writes in a row gave the same bytes. A write can change what the next one says: some
//    out-of-range values are put right after they were written, and a modded part's script runs on every write. A block
//    that differs twice stays the game's own for the rest of the pass.
//  - Only within one pass (told exactly: the loop's ring of bundles must be known), while no physics step has begun or
//    runs, never in or across a bundle that may change a vehicle, and only for a vehicle that has finished loading
//    (another thread is still building the others).
//  - The first states_check uses, then one in 256, are written by the game as well and compared; a difference switches this
//    off for the session. States inside a reply, states outside one and motions each count their own uses.
// On servers the hook is mapped as a wrapper that always calls on. It may leave the call out: the game uses nothing of
// the writer but its bytes, and the code behind the objects read here is checked at install (state_code_in).
// Update thread only. [serialize] share_states=1, states_check=8; needs share_tick.
constexpr uint32_t kLiveState = 4, kMotionState = 2; // WriteCtx::five: what is written
struct ByteStream { // Holder::p10 of a writer without a document
    Holder* owner;
    uint8_t* at;
    uint32_t left;
    uint8_t writing;
};
static_assert(offsetof(Holder, n) == 8 && offsetof(Holder, p10) == 0x10 && offsetof(Holder, doc) == 0x18 &&
              offsetof(Holder, x) == 0x20 && offsetof(Holder, flag) == 0x24);
static_assert(offsetof(ByteStream, at) == 8 && offsetof(ByteStream, left) == 0x10 && offsetof(ByteStream, writing) == 0x14);
static_assert(offsetof(WriteCtx, b) == 8 && offsetof(WriteCtx, five) == 0x10);
constexpr size_t kEntryVehicle = 8, kEntryState = 0x10; // the vehicle table's entries (Layout::ring1)
constexpr int kEntryLoaded = 5;
struct StateWrite { // one write as the request handler asks for it
    const uint8_t* world;
    uint8_t* data;
    uint32_t room, what;
};
struct StateKept {
    uint64_t vehicle, gen;
    StateWrite w;
    std::vector<uint8_t> bytes;
    bool settled = false; // two writes in a row were the same
    int misses = 0;
};
constexpr size_t kStatesCap = 64u << 20; // all kept bytes of a pass
bool g_states_on = false;
bool g_pass_known = false; // the loop's ring has shown a pass's first bundle
int g_states_check = 8;
std::vector<StateKept> g_states;
size_t g_states_bytes = 0;
uint64_t g_state_uses[3] = {}; // a reply's state, one asked for later, motion
uint64_t g_state_writes = 0, g_state_hits = 0, g_state_hit_bytes = 0, g_state_same = 0, g_state_unsettled = 0;
double g_state_write_ms = 0, g_state_hit_ms = 0;

void states_clear()
{
    g_states.clear();
    g_states_bytes = 0;
}

bool world_still(uint64_t gen) { return gen && !physics_step_running() && physics_step_starts() == gen; }

// A write into a fresh buffer of its own, for the world the replies are about. Anything else: the game's own way.
bool state_start_safe(uint64_t ctx, uint64_t holder, uint64_t element, StateWrite& w)
{
    __try {
        const auto* x = reinterpret_cast<const WriteCtx*>(ctx);
        const auto* h = reinterpret_cast<const Holder*>(holder);
        if (!x || !h || element || h->x != 1 || h->flag != 1 || h->doc || !h->buf || !h->n) return false;
        const auto* s = static_cast<const ByteStream*>(h->p10);
        if (!s || s->owner != h || s->at != h->buf || s->left != h->n || s->writing != 1) return false;
        if (x->five != kLiveState && x->five != kMotionState) return false;
        if (!x->a || !x->b || x->a - g_lay.ctx_a != x->b - g_lay.ctx_b) return false;
        w = StateWrite{x->a - g_lay.ctx_a, h->buf, h->n, x->five};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The bytes written since; 0: not as expected, or the buffer ran (nearly) full, where the game leaves fields out.
uint32_t state_end_safe(uint64_t holder, const StateWrite& w)
{
    __try {
        const auto* h = reinterpret_cast<const Holder*>(holder);
        const auto* s = static_cast<const ByteStream*>(h->p10);
        if (h->buf != w.data || h->n != w.room || !s || s->owner != h || s->at <= w.data || s->left < 64 || s->left > w.room) return 0;
        const auto n = static_cast<uint64_t>(s->at - w.data);
        return n + s->left == w.room ? static_cast<uint32_t>(n) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The buffer as the game's write leaves it. The position moves last: after a failure the game can still write its own.
bool state_hand_out_safe(uint64_t holder, const StateWrite& w, const uint8_t* bytes, uint32_t n)
{
    __try {
        auto* s = static_cast<ByteStream*>(reinterpret_cast<Holder*>(holder)->p10);
        memcpy(w.data, bytes, n);
        s->at += n;
        s->left -= n;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool vehicle_loaded_safe(const uint8_t* world, uint64_t vehicle)
{
    __try {
        const uint8_t* ring = world + g_lay.ring1;
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), head = *reinterpret_cast<const uint32_t*>(ring + 12),
                       count = *reinterpret_cast<const uint32_t*>(ring + 16);
        if (!data || !cap || count > cap) return false;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* e = data[(head + i) % cap];
            if (e && *reinterpret_cast<const uint64_t*>(e + kEntryVehicle) == vehicle)
                return *reinterpret_cast<const int*>(e + kEntryState) == kEntryLoaded;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

StateKept* states_find(uint64_t vehicle, const StateWrite& w)
{
    for (StateKept& k : g_states)
        if (k.vehicle == vehicle && k.w.what == w.what && k.w.room == w.room && k.w.world == w.world) return &k;
    return nullptr;
}

// Keeps the block the game just wrote: k's next one, or a new entry.
void states_keep(StateKept* k, uint64_t vehicle, uint64_t gen, const StateWrite& w, uint32_t n)
{
    try {
        if (g_states_bytes - (k ? k->bytes.size() : 0) + n > kStatesCap) return;
        if (!k) {
            g_states.push_back(StateKept{vehicle, gen, w, {}});
            k = &g_states.back();
        }
        g_states_bytes -= k->bytes.size();
        k->bytes.assign(w.data, w.data + n);
        g_states_bytes += n;
    } catch (...) { // out of memory: the reply has the game's own bytes already
        states_clear();
    }
}

// The game's own write, with its time.
uint64_t state_write(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const double before = tl_ep.state;
    const uint64_t r = run_writer(g_state_orig, tl_state, &Episode::state, a, b, c, d, e, f);
    g_state_write_ms += tl_ep.state - before;
    g_state_writes++;
    return r;
}

uint64_t __fastcall state_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (!tl_bundle || tl_state) return run_writer(g_state_orig, tl_state, &Episode::state, a, b, c, d, e, f);
    const uint64_t gen = physics_step_starts(); // read before the write
    StateWrite w{};
    if (!g_states_on || !g_share_half || !g_pass_known || g_bundle_changes || !world_still(gen) || !state_start_safe(b, c, d, w))
        return state_write(a, b, c, d, e, f);
    if (!g_states.empty() && g_states.front().gen != gen) states_clear(); // a new pass emptied it already
    StateKept* k = states_find(a, w);
    if (k && k->settled) {
        const uint64_t use = g_state_uses[w.what == kMotionState ? 2 : tl_reply ? 0 : 1]++;
        if (use >= static_cast<uint64_t>(g_states_check) && use % 256 != 0) {
            const double t0 = now_ms();
            const auto n = static_cast<uint32_t>(k->bytes.size());
            if (state_hand_out_safe(c, w, k->bytes.data(), n)) {
                g_state_hits++, g_state_hit_bytes += n;
                g_state_hit_ms += now_ms() - t0;
                return 0; // the writer returns nothing
            }
        }
    }
    if (k ? k->misses > 1 : !vehicle_loaded_safe(w.world, a)) return state_write(a, b, c, d, e, f);
    const uint64_t r = state_write(a, b, c, d, e, f); // whatever comes of it, these bytes go out
    if (!world_still(gen)) return r; // a step began meanwhile: nothing to keep, nothing to compare with
    const uint32_t n = state_end_safe(c, w);
    if (!k) {
        if (n) states_keep(nullptr, a, gen, w, n);
        return r;
    }
    const auto kept = static_cast<uint32_t>(k->bytes.size());
    if (n == kept && memcmp(w.data, k->bytes.data(), n) == 0) {
        k->settled = true;
        g_state_same++;
    } else if (k->settled) {
        uint32_t at = 0;
        while (at < n && at < kept && w.data[at] == k->bytes[at]) at++;
        g_states_on = false;
        states_clear();
        swlog("serialize: share_states: a vehicle's %s kept in a request pass DIFFERS from the game's own (%u vs %u bytes, first "
              "at %u); each reply writes it again",
              w.what == kMotionState ? "motion" : "state", kept, n, at);
    } else if (++k->misses > 1) {
        g_state_unsettled++;
    } else if (n) {
        states_keep(k, a, gen, w, n);
    }
    return r;
}

void states_log()
{
    static double last = 0;
    const double t = now_ms();
    if (last != 0 && t - last < 30000) return;
    if (last != 0 && (g_state_writes || g_state_hits))
        swlog("serialize: share_states 30s: %llu vehicle states and motions written by the game for players' requests in %.1f ms, "
              "%llu handed out again in %.1f ms (%.1f MB); %llu compared equal, %llu never the same twice (%s)",
              static_cast<unsigned long long>(g_state_writes), g_state_write_ms, static_cast<unsigned long long>(g_state_hits),
              g_state_hit_ms, double(g_state_hit_bytes) / 1048576.0, static_cast<unsigned long long>(g_state_same),
              static_cast<unsigned long long>(g_state_unsettled), g_states_on ? "on" : "off");
    last = t;
    g_state_writes = g_state_hits = g_state_hit_bytes = g_state_same = g_state_unsettled = 0;
    g_state_write_ms = g_state_hit_ms = 0;
}

// Which vehicles players ask for again: a vehicle a client drops and requests again costs a full write on the host (the
// update thread) and a full reply on the network. One "serialize: vehicle requests" line per bundle with vehicle requests:
// each id, its write time, the how-many-th request of that id it is and the seconds since the previous one. Update thread.
struct Seen {
    uint32_t count = 0;
    double last_ms = 0;
};
std::unordered_map<uint32_t, Seen> g_seen;
struct Asked {
    uint32_t id;
    double ms;
};
thread_local std::vector<Asked> tl_asked;

uint32_t request_vehicle_safe(const uint8_t* req)
{
    __try {
        return *reinterpret_cast<const uint32_t*>(req + 0x10);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void log_asked()
{
    if (tl_asked.empty()) return;
    double now = now_ms();
    std::string line;
    int repeats = 0;
    double total = 0;
    for (size_t i = 0; i < tl_asked.size(); i++) {
        const Asked& a = tl_asked[i];
        Seen& seen = g_seen[a.id];
        char part[96];
        if (seen.count)
            snprintf(part, sizeof part, " %u (%.1f ms, #%u, %.1f s after the last)", a.id, a.ms, seen.count + 1, (now - seen.last_ms) / 1000.0);
        else
            snprintf(part, sizeof part, " %u (%.1f ms, first)", a.id, a.ms);
        repeats += seen.count != 0;
        seen.count++;
        seen.last_ms = now;
        total += a.ms;
        if (i < 24) line += part;
    }
    swlog("serialize: vehicle requests: %zu in one bundle (%d asked before), %.1f ms written:%s%s", tl_asked.size(), repeats,
          total, line.c_str(), tl_asked.size() > 24 ? " ..." : "");
    tl_asked.clear();
}

void free_buf(Buf& b)
{
    if (b.ptr) g_free(b.ptr);
    b = Buf{};
}

const uint8_t* ring_find(const uint8_t* w, size_t ring, uint32_t id)
{
    const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(w + ring);
    uint32_t cap = *reinterpret_cast<const uint32_t*>(w + ring + 8), head = *reinterpret_cast<const uint32_t*>(w + ring + 12),
             count = *reinterpret_cast<const uint32_t*>(w + ring + 16);
    if (!data || !cap) return nullptr;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = data[(head + i) % cap];
        if (e && *reinterpret_cast<const uint32_t*>(e + 4) == id) return e;
    }
    return nullptr;
}

constexpr uintptr_t kWriteComponents = 0x1404b81f0;
constexpr size_t kFakeBody = 0x408; // the stand-in body: room for the ring at any offset up to kFakeBody - 0x18
size_t g_ring_off = 0;               // the body's component ring, read from the write loop at install
constexpr size_t kParent = 0x20, kFirst = 0x30, kLast = 0x38, kPrev = 0x50, kNext = 0x58;
Fn6 g_comp_orig = nullptr;
bool g_split = true;
uint32_t g_split_min = 600, g_split_chunk = 200;
int g_split_threads = 0;
int g_split_finer = 3; // pieces for each thread that may take part: the last one waits for a short piece, and whoever is late takes fewer
std::atomic<bool> g_split_ok{true};
std::atomic<int> g_split_verify{6}; // the first requests with a split body are always compared with the game's own
std::atomic<uint64_t> g_split_count{0}, g_split_comps{0}, g_split_us{0};
std::atomic<uint32_t> g_text_docs{0}; // split_text, below
thread_local bool tl_split_allowed = false;
thread_local bool tl_workbench_spawn = false;
constexpr DWORD kSplitFailure = 0xE0535701;
unsigned g_spawn_xml_checks = 0;
uint32_t g_spawn_check_bytes = 300u << 10; // spawned vehicles with more text than this aren't written a second time to compare
bool g_spawn_xml_ok = true;

using P = uint8_t*;
P& node(P n, size_t off) { return *reinterpret_cast<P*>(n + off); }

thread_local uint32_t tl_weight = 0; // of the vehicle this thread writes for a save

struct Chunk {
    alignas(16) uint8_t body[kFakeBody];
    Holder h{};
    alignas(8) uint8_t ctx[0x18];
    uint64_t version = 0;
    P comps = nullptr; // the <components> element it made
    bool ok = false;
};
struct Helped { // work the split threads can join
    void (*work)(Helped*) = nullptr;
    int refs = 0; // queued and running helpers, guarded by g_split_lock
    uint32_t weight = tl_weight; // the heaviest is helped first: the components of the vehicle it belongs to, in a save
};
struct Group : Helped {
    std::vector<Chunk> chunks;
    std::atomic<int> next{1};
};
struct Splice {
    P real = nullptr;  // the real <components>
    P last0 = nullptr; // its last child before the others were linked
    std::vector<Chunk> chunks; // 1.. (their documents and <components>)
};
thread_local std::vector<Splice> tl_splices;

SRWLOCK g_split_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_split_cv = CONDITION_VARIABLE_INIT;
CONDITION_VARIABLE g_split_done = CONDITION_VARIABLE_INIT;
std::vector<Helped*> g_split_queue;

bool chunk_run_seh(Chunk& c)
{
    __try {
        g_comp_orig(reinterpret_cast<uint64_t>(c.body), reinterpret_cast<uint64_t>(c.ctx), reinterpret_cast<uint64_t>(&c.h),
                    reinterpret_cast<uint64_t>(c.h.doc), c.version, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void chunk_run(Chunk& c)
{
    void* heap = g_private_heap ? rp_serialize_heap_enter() : nullptr;
    c.ok = chunk_run_seh(c);
    if (g_private_heap) rp_serialize_heap_leave(heap);
    if (c.ok) c.comps = node(static_cast<P>(c.h.doc), kLast); // the element it appended to its document
}

void group_work(Helped* h)
{
    auto* g = static_cast<Group*>(h);
    for (;;) {
        int k = g->next.fetch_add(1);
        if (k >= static_cast<int>(g->chunks.size())) return;
        chunk_run(g->chunks[k]);
    }
}

// The heaviest work that waits in the queue, of several the last one put there, done by this thread. `not_this`: left alone.
// g_split_lock is held, before and after; false: nothing there.
bool help_locked(void (*not_this)(Helped*))
{
    size_t at = g_split_queue.size();
    for (size_t i = g_split_queue.size(); i-- > 0;)
        if (g_split_queue[i]->work != not_this && (at == g_split_queue.size() || g_split_queue[i]->weight > g_split_queue[at]->weight)) at = i;
    if (at == g_split_queue.size()) return false;
    Helped* h = g_split_queue[at];
    g_split_queue.erase(g_split_queue.begin() + static_cast<ptrdiff_t>(at));
    ReleaseSRWLockExclusive(&g_split_lock);
    const uint32_t weight = std::exchange(tl_weight, h->weight); // what it hands on belongs to the same vehicle
    h->work(h);
    tl_weight = weight;
    AcquireSRWLockExclusive(&g_split_lock);
    if (--h->refs == 0) WakeAllConditionVariable(&g_split_done);
    return true;
}

DWORD WINAPI split_thread(void*)
{
    for (;;) {
        AcquireSRWLockExclusive(&g_split_lock);
        while (g_split_queue.empty()) SleepConditionVariableSRW(&g_split_cv, &g_split_lock, INFINITE, 0);
        help_locked(nullptr);
        ReleaseSRWLockExclusive(&g_split_lock);
    }
}

void call_helpers(Helped* group, int helpers)
{
    AcquireSRWLockExclusive(&g_split_lock);
    group->refs = helpers;
    for (int i = 0; i < helpers; i++) g_split_queue.push_back(group);
    ReleaseSRWLockExclusive(&g_split_lock);
    if (helpers) WakeAllConditionVariable(&g_split_cv);
}

void join_split(Helped* group)
{
    AcquireSRWLockExclusive(&g_split_lock);
    const auto tail = std::remove(g_split_queue.begin(), g_split_queue.end(), group);
    group->refs -= static_cast<int>(g_split_queue.end() - tail);
    g_split_queue.erase(tail, g_split_queue.end());
    while (group->refs)
        SleepConditionVariableSRW(&g_split_done, &g_split_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&g_split_lock);
}

uint64_t run_split_primary(Group* group, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    uint64_t result;
    __try {
        result = g_comp_orig(reinterpret_cast<uint64_t>(group->chunks[0].body), b, c, d, e, f);
        group_work(group);
    } __finally {
        // The helpers borrow game data. Drain their references even if the primary write faults.
        join_split(group);
        if (AbnormalTermination()) delete group;
    }
    return result;
}

// Documents nobody reads any more, deleted by a helper thread: 4 ms for a large vehicle's, and only their own memory. Without helper
// threads by this one.
std::vector<void*> g_trash; // guarded by g_split_lock
void trash_work(Helped*);
struct TrashWork : Helped {
    TrashWork() { work = &trash_work; }
} g_trash_work;
void trash_work(Helped*)
{
    AcquireSRWLockExclusive(&g_split_lock);
    std::vector<void*> docs = std::exchange(g_trash, {});
    ReleaseSRWLockExclusive(&g_split_lock);
    for (void* doc : docs) g_lay.reset(&doc, nullptr);
}

void delete_doc(Holder& h)
{
    if (!h.doc) return;
    if (!g_split_threads) return g_lay.reset(&h.doc, nullptr);
    AcquireSRWLockExclusive(&g_split_lock);
    g_trash.push_back(std::exchange(h.doc, nullptr));
    if (g_trash.size() == 1) {
        g_trash_work.refs++;
        g_split_queue.insert(g_split_queue.begin(), &g_trash_work); // taken last
    }
    ReleaseSRWLockExclusive(&g_split_lock);
    WakeConditionVariable(&g_split_cv);
}

// After formatting: the real list as chunk 0 left it, each chunk's elements back under their own
// <components>, the extra documents deleted.
void split_release()
{
    for (auto it = tl_splices.rbegin(); it != tl_splices.rend(); ++it) {
        Splice& s = *it;
        if (s.last0) node(s.last0, kNext) = nullptr;
        node(s.real, kLast) = s.last0;
        if (!s.last0) node(s.real, kFirst) = nullptr;
        for (Chunk& c : s.chunks) {
            P first = node(c.comps, kFirst), last = node(c.comps, kLast);
            for (P n = first; n; n = node(n, kNext)) {
                node(n, kParent) = c.comps;
                if (n == last) break;
            }
            if (first) node(first, kPrev) = nullptr;
            if (last) node(last, kNext) = nullptr;
            delete_doc(c.h);
        }
    }
    tl_splices.clear();
}

// After a failure inside prep_one: nothing is touched (the document's state is unknown); the extra documents leak.
void split_forget() { tl_splices.clear(); }

bool build_in_spawn(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e); // parallel_build, below

uint64_t __fastcall comp_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const uint8_t* body = reinterpret_cast<const uint8_t*>(a);
    const Holder* h = reinterpret_cast<const Holder*>(c);
    if (h && !h->flag && h->x == 0 && build_in_spawn(a, b, c, d, e)) return 0; // the caller looks at no result
    if (!tl_split_allowed || !g_split_ok.load(std::memory_order_relaxed) || !body || !h || !h->flag || h->x != 0 || !d || !b)
        return g_comp_orig(a, b, c, d, e, f);
    const uint8_t* ring = body + g_ring_off;
    uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), first = *reinterpret_cast<const uint32_t*>(ring + 0xc),
             count = *reinterpret_cast<const uint32_t*>(ring + 0x10);
    if (count < g_split_min || !cap) return g_comp_orig(a, b, c, d, e, f);
    int n = static_cast<int>(std::min<uint32_t>(count / g_split_chunk, static_cast<uint32_t>(g_split_finer * (g_split_threads + 1))));
    if (n < 2) return g_comp_orig(a, b, c, d, e, f);
    double t0 = now_ms();

    auto* g = new Group();
    g->work = &group_work;
    g->chunks.resize(n);
    uint32_t at = 0;
    for (int k = 0; k < n; k++) {
        Chunk& ch = g->chunks[k];
        uint32_t len = count / n + (static_cast<uint32_t>(k) < count % n ? 1u : 0u);
        memset(ch.body, 0, sizeof ch.body);
        memcpy(ch.body + g_ring_off, ring, 0x18);
        *reinterpret_cast<uint32_t*>(ch.body + g_ring_off + 0xc) = (first + at) % cap;
        *reinterpret_cast<uint32_t*>(ch.body + g_ring_off + 0x10) = len;
        at += len;
        memcpy(ch.ctx, reinterpret_cast<const void*>(b), sizeof ch.ctx);
        ch.version = e;
        if (k > 0) {
            ch.h = *h;
            ch.h.buf = nullptr;
            ch.h.n = 0;
            ch.h.p10 = nullptr;
            ch.h.doc = nullptr;
            g_lay.reset(&ch.h.doc, g_lay.ctor(g_lay.fnew(0x4a0), ch.h.flag));
        }
    }
    call_helpers(g, std::min(n - 1, g_split_threads));

    // chunk 0: the real call, on the real holder and element, with the first part of the ring
    P real_parent = reinterpret_cast<P>(d);
    uint64_t r = run_split_primary(g, b, c, d, e, f);
    P real = node(real_parent, kLast);

    bool ok = real != nullptr;
    for (int k = 1; k < n; k++) ok = ok && g->chunks[k].ok && g->chunks[k].comps;
    if (!ok) {
        g_split_ok.store(false);
        swlog("serialize: writing a body's components in chunks failed; one thread per vehicle again");
        for (int k = 1; k < n; k++) delete_doc(g->chunks[k].h);
        delete g;
        RaiseException(kSplitFailure, 0, 0, nullptr);
        return 0;
    }
    Splice s;
    s.real = real;
    s.last0 = node(real, kLast);
    P tail = s.last0;
    for (int k = 1; k < n; k++) {
        Chunk& ch = g->chunks[k];
        P cf = node(ch.comps, kFirst), cl = node(ch.comps, kLast);
        if (!cf) continue;
        for (P x = cf; x; x = node(x, kNext)) {
            node(x, kParent) = real;
            if (x == cl) break;
        }
        node(cf, kPrev) = tail;
        if (tail) node(tail, kNext) = cf;
        else node(real, kFirst) = cf;
        tail = cl;
    }
    node(real, kLast) = tail;
    s.chunks.assign(std::make_move_iterator(g->chunks.begin() + 1), std::make_move_iterator(g->chunks.end()));
    tl_splices.push_back(std::move(s));
    delete g;
    g_split_count.fetch_add(1, std::memory_order_relaxed);
    g_split_comps.fetch_add(count, std::memory_order_relaxed);
    g_split_us.fetch_add(static_cast<uint64_t>((now_ms() - t0) * 1000.0), std::memory_order_relaxed);
    return r;
}

void split_log(void*)
{
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    if (!last) last = now;
    if (now - last < 60000) return;
    last = now;
    if (const uint32_t docs = g_text_docs.exchange(0)) swlog("serialize: text in pieces 60s: %u big vehicles printed on up to %d threads", docs, g_split_threads + 1);
    uint64_t n = g_split_count.exchange(0), comps = g_split_comps.exchange(0), us = g_split_us.exchange(0);
    if (n)
        swlog("serialize: components in chunks 60s: %llu bodies (%llu components) written on up to %d threads, %.1f ms each",
              (unsigned long long)n, (unsigned long long)comps, g_split_threads + 1, us / 1000.0 / double(n));
}

bool build_spawn_doc(Holder& h, const WriteCtx& ctx, uint64_t vehicle)
{
    __try {
        tl_split_allowed = true;
        __try {
            run_writer(g_xml_orig, tl_xml, &Episode::xml, reinterpret_cast<uint64_t>(&h), reinterpret_cast<uint64_t>(&ctx),
                       reinterpret_cast<uint64_t>(h.doc), reinterpret_cast<uint64_t>(g_lay.name), vehicle, 0);
        } __finally {
            tl_split_allowed = false;
        }
        return true;
    } __except (GetExceptionCode() == kSplitFailure ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

constexpr size_t kNodeName = 0, kNodeNameLen = 0x10, kNodeType = 0x28, kNodeSize = 0x60;
constexpr char kMarkName[] = "\1";
constexpr size_t kMarkLen = 4; // <\1/>
struct TextRun {
    alignas(16) uint8_t doc[kNodeSize]{}, mark[kNodeSize]{};
    P parent = nullptr, first = nullptr, last = nullptr;
    uint32_t depth = 0;
    Buf text{};
    bool ok = false;
    TextRun() = default;
    TextRun(const TextRun&) = delete;
    ~TextRun()
    {
        if (text.ptr) g_free(text.ptr);
    }
};
struct TextCut : Helped {
    std::vector<std::unique_ptr<TextRun>> runs; // in the text's order
    uint32_t flags = 0, parts = 0;
    std::atomic<int> next{0};
};
bool g_text_split = false;
std::atomic<bool> g_text_ok{true};
std::atomic<int> g_text_check{4};
std::atomic<uint32_t> g_text_same{0};
extern uint32_t g_check_parts, g_save_check_parts;

bool node_named(P n, const char* name)
{
    const size_t len = strlen(name);
    const char* at = reinterpret_cast<const char*>(node(n, kNodeName));
    return at && *reinterpret_cast<const uint64_t*>(n + kNodeNameLen) == len && memcmp(at, name, len) == 0;
}
P child_named(P parent, const char* name)
{
    P n = node(parent, kFirst);
    while (n && !node_named(n, name)) n = node(n, kNext);
    return n;
}

PrintXml_t g_text_print = nullptr;

void text_init(Buf& b)
{
    b = Buf{static_cast<uint8_t*>(g_amalloc(0x20, 0x10)), 0, 0x20};
    if (b.ptr) b.ptr[0] = 0;
}

bool text_print_seh(Buf& out, void* nodes, uint32_t flags, uint32_t depth)
{
    if (!out.ptr) return false;
    __try {
        void* result = nullptr;
        g_text_print(&result, &out, nodes, flags, depth);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void text_work(Helped* h)
{
    auto* g = static_cast<TextCut*>(h);
    void* heap = g_private_heap ? rp_serialize_heap_enter() : nullptr;
    for (;;) {
        const int k = g->next.fetch_add(1);
        if (k >= static_cast<int>(g->runs.size())) break;
        TextRun& r = *g->runs[k];
        text_init(r.text);
        r.ok = text_print_seh(r.text, r.doc, g->flags, r.depth) && r.text.ptr && r.text.size;
    }
    if (g_private_heap) rp_serialize_heap_leave(heap);
}

// The runs taken out of the document; false: too small, or not a vehicle's (it is as it was).
bool text_cut(P doc, uint32_t flags, TextCut& cut)
{
    P bodies = nullptr;
    for (P v = node(doc, kFirst); v && !bodies; v = node(v, kNext)) bodies = child_named(v, "bodies");
    if (!bodies) return false;
    struct Body {
        P body, components;
        uint32_t count;
    };
    std::vector<Body> all;
    uint32_t parts = 0;
    for (P b = node(bodies, kFirst); b; b = node(b, kNext)) {
        Body e{b, child_named(b, "components"), 0};
        if (e.components)
            for (P c = node(e.components, kFirst); c; c = node(c, kNext)) e.count++;
        parts += e.count;
        all.push_back(e);
    }
    if (parts < g_split_min) return false;
    const uint32_t each = std::max(std::max(1u, g_split_chunk), parts / (4 * (static_cast<uint32_t>(g_split_threads) + 1)));
    const auto add = [&](P parent, P first, P last, uint32_t depth) {
        auto r = std::make_unique<TextRun>();
        r->parent = parent, r->first = first, r->last = last, r->depth = depth;
        cut.runs.push_back(std::move(r));
    };
    P from = nullptr, to = nullptr; // small bodies
    uint32_t n = 0;
    const auto small = [&] {
        if (from) add(bodies, from, to, 2);
        from = nullptr, n = 0;
    };
    for (const Body& e : all) {
        if (e.count < 2 * each) {
            if (!from) from = e.body;
            to = e.body;
            if ((n += e.count) >= each) small();
            continue;
        }
        small();
        const uint32_t k = e.count / each;
        P at = node(e.components, kFirst);
        for (uint32_t i = 0; i < k; i++) {
            const uint32_t len = e.count / k + (i < e.count % k ? 1u : 0u);
            P first = at, last = at;
            for (uint32_t j = 0; j < len; j++) last = at, at = node(at, kNext);
            add(e.components, first, last, 4);
        }
    }
    small();
    if (cut.runs.size() < 2) return cut.runs.clear(), false;
    for (auto& r : cut.runs) {
        P mark = r->mark, before = node(r->parent, kFirst) == r->first ? nullptr : node(r->first, kPrev), after = node(r->last, kNext);
        *reinterpret_cast<const char**>(mark + kNodeName) = kMarkName;
        *reinterpret_cast<uint64_t*>(mark + kNodeNameLen) = 1;
        *reinterpret_cast<uint32_t*>(mark + kNodeType) = 1; // an element; the stand-in document's type is 0
        node(mark, kParent) = r->parent;
        node(mark, kPrev) = before;
        node(mark, kNext) = after;
        (before ? node(before, kNext) : node(r->parent, kFirst)) = mark;
        (after ? node(after, kPrev) : node(r->parent, kLast)) = mark;
        node(r->last, kNext) = nullptr;
        node(r->doc, kFirst) = r->first;
        node(r->doc, kLast) = r->last;
    }
    cut.work = &text_work;
    cut.flags = flags;
    cut.parts = parts;
    return true;
}

// The document as it was. Backwards: a run's neighbour may be another run's mark.
void text_restore(TextCut& cut)
{
    for (auto it = cut.runs.rbegin(); it != cut.runs.rend(); ++it) {
        TextRun& r = **it;
        P before = node(r.mark, kPrev), after = node(r.mark, kNext);
        node(r.last, kNext) = after;
        (after ? node(after, kPrev) : node(r.parent, kLast)) = r.last;
        node(r.first, kPrev) = before;
        (before ? node(before, kNext) : node(r.parent, kFirst)) = r.first;
    }
}

// What was left of the document, printed, with the runs in their places.
bool text_join(const TextCut& cut, const Buf& rest, Buf& out)
{
    const bool lines = !(cut.flags & 1); // each node on a line of its own, `depth` tabs before it
    struct Gap {
        uint32_t from, to;
    };
    std::vector<Gap> gaps;
    uint64_t size = rest.size;
    const char* const text = reinterpret_cast<const char*>(rest.ptr);
    for (const char* p = text; p && (p = static_cast<const char*>(memchr(p, kMarkName[0], rest.size - (p - text)))); p++) {
        const auto at = static_cast<uint32_t>(p - text);
        if (!at || p[-1] != '<') continue; // in a value
        const size_t k = gaps.size();
        if (k == cut.runs.size() || at + 3 > rest.size || p[1] != '/' || p[2] != '>' || (!lines && at + 3 < rest.size && p[3] == '\n')) return false;
        const TextRun& r = *cut.runs[k];
        const uint32_t tabs = lines ? r.depth : 0;
        if (!r.ok || at < 1 + tabs) return false;
        for (uint32_t i = 0; i < tabs; i++)
            if (p[-2 - static_cast<int>(i)] != '\t') return false;
        const Gap g{at - 1 - tabs, at - 1 + static_cast<uint32_t>(kMarkLen) + (lines ? 1u : 0u)};
        if (g.to > rest.size || (lines && (text[g.to - 1] != '\n' || r.text.size < 2 || r.text.ptr[r.text.size - 1] != '\n' || r.text.ptr[r.text.size - 2] != '\n')))
            return false;
        gaps.push_back(g);
        size += r.text.size - (lines ? 1 : 0) - (g.to - g.from);
    }
    if (gaps.size() != cut.runs.size() || size >= 0x40000000) return false;
    uint32_t room = 32;
    while (room <= size) room *= 2;
    out.ptr = static_cast<uint8_t*>(g_amalloc(room, 0x10));
    if (!out.ptr) return false;
    uint8_t* to = out.ptr;
    uint32_t from = 0;
    for (size_t k = 0; k <= gaps.size(); k++) {
        const uint32_t end = k < gaps.size() ? gaps[k].from : rest.size;
        memcpy(to, rest.ptr + from, end - from);
        to += end - from;
        if (k == gaps.size()) break;
        const Buf& t = cut.runs[k]->text;
        const uint32_t n = t.size - (lines ? 1 : 0); // without the stand-in document's own line end
        memcpy(to, t.ptr, n);
        to += n;
        from = gaps[k].to;
    }
    *to = 0;
    out.size = static_cast<uint32_t>(size);
    out.pad = room;
    return true;
}

bool text_primary(TextCut& cut, void* doc, Buf& rest)
{
    bool ok;
    __try {
        ok = text_print_seh(rest, doc, cut.flags, 0);
        text_work(&cut);
    } __finally {
        join_split(&cut);
    }
    return ok;
}

bool text_splits() { return g_text_split && g_text_ok.load(std::memory_order_relaxed) && g_split_threads > 0 && g_text_print && g_amalloc; }

bool text_check(const TextCut& cut, void* doc, const Buf& out)
{
    if (cut.parts > g_check_parts || g_text_check.load(std::memory_order_relaxed) <= 0 || g_text_check.fetch_sub(1) <= 0) return true;
    Buf whole{};
    text_init(whole);
    const bool printed = text_print_seh(whole, doc, cut.flags, 0);
    const bool same = !printed || (whole.size == out.size && memcmp(whole.ptr, out.ptr, out.size) == 0);
    if (!same) {
        g_text_ok.store(false);
        swlog("serialize: a vehicle's text printed in pieces DIFFERS from one printed in one go (%u vs %u bytes); printed in one go again", out.size, whole.size);
    } else if (printed) {
        g_text_same.fetch_add(1, std::memory_order_relaxed);
    }
    free_buf(whole);
    return same;
}

// false: nothing printed, the document is as it was.
bool print_in_pieces(void* doc, uint32_t flags, Buf& out)
{
    if (!text_splits() || !doc) return false;
    TextCut cut;
    if (!text_cut(static_cast<P>(doc), flags, cut)) return false;
    call_helpers(&cut, std::min(static_cast<int>(cut.runs.size()), g_split_threads));
    Buf rest{}, joined{};
    text_init(rest);
    const bool ok = text_primary(cut, doc, rest);
    text_restore(cut);
    const bool together = ok && text_join(cut, rest, joined), right = together && text_check(cut, doc, joined);
    free_buf(rest);
    if (!right) {
        free_buf(joined);
        if (!together && g_text_ok.exchange(false)) swlog("serialize: a vehicle's text in pieces wasn't as expected; printed in one go again");
        return false;
    }
    out = joined;
    g_text_docs.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void report(const char* what, double total); // episodes, below

// The compact file writer owns its output and the vehicle being prepared for spawn. Use the native
// formatter on the completed document before releasing the workers' nodes.
bool spawn_file_xml(uint64_t vehicle, uint64_t defs, uint64_t ctx, Buf& out, bool& split)
{
    Holder h{};
    h.flag = 1;
    g_lay.reset(&h.doc, g_lay.ctor(g_lay.fnew(0x4a0), h.flag));
    WriteCtx c{reinterpret_cast<const uint8_t*>(ctx), reinterpret_cast<const uint8_t*>(defs), 1, 0};
    const bool ok = build_spawn_doc(h, c, vehicle) && h.x == 0 && h.doc;
    split = !tl_splices.empty();
    if (ok) {
        void* result = nullptr;
        if (!print_in_pieces(h.doc, 1, out)) g_print_xml(&result, &out, h.doc, 1, 0);
    }
    split_release();
    delete_doc(h);
    if (h.p10) g_sized_delete(h.p10, 0x18);
    if (h.buf) g_free(h.buf);
    return ok && out.ptr && out.size;
}

void __fastcall file_xml_detour(uint64_t vehicle, uint64_t defs, uint64_t ctx, void* output)
{
    auto* out = static_cast<Buf*>(output);
    if (!tl_workbench_spawn || !g_spawn_xml_ok || !g_split_ok.load(std::memory_order_relaxed) || tl_xml ||
        tl_split_allowed || !tl_splices.empty() || !out || out->size) {
        g_file_xml_orig(vehicle, defs, ctx, output);
        return;
    }

    Buf candidate{};
    bool split = false;
    if (!spawn_file_xml(vehicle, defs, ctx, candidate, split)) {
        free_buf(candidate);
        g_file_xml_orig(vehicle, defs, ctx, output);
        return;
    }
    // Compare the first split outputs and sample later ones. The comparison calls always use the
    // native output, including when a difference disables the optimized path.
    // (None over spawn_check_kb: the player who spawns a large ship waits for both.)
    if (split && candidate.size <= g_spawn_check_bytes && (++g_spawn_xml_checks <= 6 || g_spawn_xml_checks % 64 == 0)) {
        g_file_xml_orig(vehicle, defs, ctx, output);
        g_spawn_xml_ok = out->ptr && out->size == candidate.size && memcmp(out->ptr, candidate.ptr, out->size) == 0;
        swlog("serialize: workbench vehicle XML %s (%u bytes; comparison at split write %u)",
              g_spawn_xml_ok ? "matches the game's own" : "differs; workbench writes will use the game's writer",
              candidate.size, g_spawn_xml_checks);
        free_buf(candidate);
        return;
    }
    free_buf(*out);
    *out = candidate;
}

void request_text(Holder& h, Buf& out)
{
    if (h.x == 0 && h.doc && !out.ptr && !out.size && print_in_pieces(h.doc, 0, out)) {
        out.pad = 0;
        return;
    }
    if (!g_print_request_xml || h.x != 0 || !h.doc || out.ptr || out.size) {
        g_text_orig(reinterpret_cast<uint64_t>(&h), reinterpret_cast<uint64_t>(&out));
        return;
    }
    // The native formatter owns this string until it returns. Its allocation can go straight
    // to compression, which reads only the pointer and used byte count.
    g_init_request_xml(&out);
    void* result = nullptr;
    g_print_request_xml(&result, &out, h.doc, 0, 0);
    out.pad = 0;
    if (!out.size) free_buf(out);
}

uint32_t g_check_parts = 3000;
std::atomic<uint32_t> g_check_taken{0}; // of the running pass
// due(): whether one is wanted now (it counts down); only asked when there is room.
template <class Due> bool check_due(uint32_t parts, Due&& due)
{
    const uint32_t n = parts ? parts : 300; // not known
    if (n > g_check_parts) return false;
    if (g_check_taken.fetch_add(n) + n <= g_check_parts && due()) return true;
    g_check_taken.fetch_sub(n);
    return false;
}
uint32_t vehicle_parts_safe(uint64_t vehicle);
uint32_t request_parts_safe(const uint8_t* w, uint32_t id)
{
    __try {
        const uint8_t* e = w && g_lay.ring1 ? ring_find(w, g_lay.ring1, id) : nullptr;
        return e ? vehicle_parts_safe(*reinterpret_cast<const uint64_t*>(e + kEntryVehicle)) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int prep_one(Prep& p, const uint8_t* w)
{
    const uint8_t* e = ring_find(w, g_lay.ring1, p.id);
    if (!e || !ring_find(w, g_lay.ring2, p.id)) return 2;
    const double write_start = now_ms();
    Holder h{};
    h.flag = 1;
    void* doc = g_lay.ctor(g_lay.fnew(0x4a0), h.flag);
    g_lay.reset(&h.doc, doc);
    WriteCtx c{w + g_lay.ctx_a, w + g_lay.ctx_b, 5, 0};
    tl_split_allowed = g_split;
    run_writer(g_xml_orig, tl_xml, &Episode::xml, reinterpret_cast<uint64_t>(&h), reinterpret_cast<uint64_t>(&c),
               h.x == 0 ? reinterpret_cast<uint64_t>(h.doc) : 0, reinterpret_cast<uint64_t>(g_lay.name),
               *reinterpret_cast<const uint64_t*>(e + 8), 0);
    tl_split_allowed = false;
    const double format_start = now_ms();
    p.write_ms = format_start - write_start;
    request_text(h, p.text);
    const double cleanup_start = now_ms();
    p.format_ms = cleanup_start - format_start;
    p.split = !tl_splices.empty();
    split_release(); // before the document goes: its <components> lists only its own elements again
    if (p.split && !p.check && !p.no_check && g_split_verify.load(std::memory_order_relaxed) > 0 && check_due(p.parts, [] { return g_split_verify.fetch_sub(1) > 0; }))
        p.check = true;
    delete_doc(h);
    if (h.p10) g_sized_delete(h.p10, 0x18);
    if (h.n && h.buf) g_free(h.buf);
    const double pack_start = now_ms();
    p.cleanup_ms = pack_start - cleanup_start;
    // Verification compares XML and sends the native reply. Only prepare a compressed
    // buffer when the request can actually use it, or another player's one in the same tick.
    if (!p.check || p.for_others) {
        g_pack_orig(reinterpret_cast<uint64_t>(&p.text), reinterpret_cast<uint64_t>(&p.packed));
        if (!p.keep_text && !p.check) free_buf(p.text);
        p.pack_ms = now_ms() - pack_start;
    }
    return 1;
}

int prep_safe(Prep& p, const uint8_t* w)
{
    __try {
        return prep_one(p, w);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        tl_split_allowed = false;
        split_forget();
        return -1;
    }
}

void prep_worker(int, void* ctx)
{
    Batch* b = static_cast<Batch*>(ctx);
    for (;;) {
        int i = b->next.fetch_add(1);
        if (i >= static_cast<int>(b->preps.size())) return;
        Prep& p = b->preps[i];
        if (p.state) continue; // shared
        double t0 = now_ms();
        p.state = prep_safe(p, b->world);
        p.ms = now_ms() - t0;
    }
}

// The bundle's requests from `req` on, while they are vehicle requests (update thread): ids and pointers.
int collect_safe(const uint8_t* bundle, const uint8_t* req, const uint8_t** reqs, uint32_t* ids, int max)
{
    __try {
        const uint8_t* ring = bundle + kBundleRing;
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), head = *reinterpret_cast<const uint32_t*>(ring + 12),
                 count = *reinterpret_cast<const uint32_t*>(ring + 16);
        if (!data || !cap || count > 100000) return 0;
        uint32_t i = 0;
        while (i < count && data[(head + i) % cap] != req) i++;
        int n = 0;
        for (; i < count && n < max; i++) {
            const uint8_t* r = data[(head + i) % cap];
            if (!r || *reinterpret_cast<const uint32_t*>(r + kRequestKind) != kVehicleData) break;
            reqs[n] = r;
            ids[n++] = *reinterpret_cast<const uint32_t*>(r + kRequestVehicle);
        }
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

Prep* find_prep(const uint8_t* req)
{
    if (!tl_batch) return nullptr;
    for (Prep& p : tl_batch->preps)
        if (p.req == req) return &p;
    return nullptr;
}

void drop_batch()
{
    if (!tl_batch) return;
    for (Prep& p : tl_batch->preps) {
        free_buf(p.text);
        free_buf(p.packed);
    }
    delete tl_batch;
    tl_batch = nullptr;
}

bool check_request()
{
    if (g_check_left.load(std::memory_order_relaxed) > 0) return g_check_left.fetch_sub(1) > 0;
    return g_check_every && ++g_check_count % g_check_every == 0;
}

Buf copy_buf(const Buf& b)
{
    Buf o{};
    if (!b.ptr || !b.size || !g_amalloc) return o;
    const uint32_t cap = b.pad > b.size ? b.pad : b.size;
    o.ptr = static_cast<uint8_t*>(g_amalloc(cap, 0x10));
    if (!o.ptr) return Buf{};
    memcpy(o.ptr, b.ptr, b.size);
    o.size = b.size;
    o.pad = b.pad;
    return o;
}

void share_clear()
{
    for (Shared& e : g_share) {
        free_buf(e.text);
        free_buf(e.packed);
    }
    g_share.clear();
}

bool share_on()
{
    if (!g_share_mode || !g_share_ok.load(std::memory_order_relaxed) || !g_amalloc || !physics_step_starts()) return false;
    if (g_share_mode == 1) return true;
    return (GetTickCount64() / 1000 / (g_share_period_s ? g_share_period_s : 60)) % 2 == 0;
}

// A shared entry for this request, into p (state 1): the packed reply, or for a checked use the text to compare.
bool share_fill(Prep& p, const uint8_t* world)
{
    if (!g_share_half || g_bundle_changes) return false;
    if (g_share.empty()) {
        g_share_empty++;
        return false;
    }
    const uint64_t gen = physics_step_starts();
    if (g_share.front().gen != gen || g_share.front().world != world || g_share.front().tick != g_pass) {
        g_share_cl_gen += g_share.front().gen != gen;
        g_share_cl_world += g_share.front().world != world;
        g_share_cl_age += g_share.front().tick != g_pass;
        share_clear();
        return false;
    }
    for (Shared& e : g_share) {
        if (e.id != p.id) continue;
        if (e.text.ptr) {
            p.text = e.text; // the checked use takes it: the entry serves unchecked uses after this one
            e.text = Buf{};
            p.check = true;
        } else {
            p.packed = copy_buf(e.packed);
            if (!p.packed.ptr) return false;
            p.check = false;
        }
        p.shared = true;
        p.state = 1;
        g_share_hits++;
        return true;
    }
    g_share_misses++;
    return false;
}

bool share_text_due()
{
    if (!g_share_half) return false;
    if (g_share_check.load(std::memory_order_relaxed) > 0 && g_share_check.fetch_sub(1) > 0) return true;
    return g_share_check_every && ++g_share_check_n % g_share_check_every == 0;
}

void share_keep(Batch& b, uint64_t gen, bool move = false)
{
    if (!g_share_half || g_bundle_changes || physics_step_starts() != gen || physics_step_running()) return;
    if (!g_share.empty() && (g_share.front().gen != gen || g_share.front().world != b.world || g_share.front().tick != g_pass))
        share_clear();
    const double t = now_ms();
    for (Prep& p : b.preps) {
        // (one that is compared: its use runs before any later bundle, and a difference clears what is kept here)
        if (p.state != 1 || p.shared || !p.packed.ptr) continue;
        Shared e{p.id, b.world, gen, g_pass, t, p.check ? Buf{} : p.text, move ? p.packed : copy_buf(p.packed)}; // text: share_text_due
        if (!p.check) p.text = Buf{};
        if (move) p.packed = Buf{};
        if (!e.packed.ptr) {
            free_buf(e.text);
            continue;
        }
        g_share.push_back(e);
        g_share_writes++;
    }
}

void share_log()
{
    static double last = 0;
    const double t = now_ms();
    if (!g_share_mode || t - last < 30000) return;
    if (last == 0) {
        last = t;
        return;
    }
    last = t;
    swlog("serialize: share_tick 30s: %llu vehicle replies shared, %llu written for sharing, %llu ms waited for the "
          "physics step; looked up with nothing kept %llu, not kept %llu; cleared: a step began %llu, another world %llu, "
          "a host tick passed %llu, a bundle with other requests %llu (%s)",
          static_cast<unsigned long long>(g_share_hits), static_cast<unsigned long long>(g_share_writes),
          static_cast<unsigned long long>(g_share_wait_ms), static_cast<unsigned long long>(g_share_empty),
          static_cast<unsigned long long>(g_share_misses), static_cast<unsigned long long>(g_share_cl_gen),
          static_cast<unsigned long long>(g_share_cl_world), static_cast<unsigned long long>(g_share_cl_age),
          static_cast<unsigned long long>(g_share_cl_changes),
          g_share_mode == 2 ? (g_share_half ? "A/B: on half" : "A/B: off half") : "on");
    char kinds[400] = "";
    int at = 0;
    for (int k = 0; k < 128 && at < 360; k++)
        if (g_share_kinds[k]) at += snprintf(kinds + at, sizeof kinds - at, " 0x%x:%u", k, g_share_kinds[k]);
    if (at) swlog("serialize: share_tick 30s: other request kinds in bundles (kind:count):%s", kinds);
    if (g_req_ring && g_prefetch)
        swlog("serialize: share_tick 30s: %llu passes prefetched, %llu vehicles written at once in %.0f ms on the pool, %llu "
              "times the bundle wasn't in the loop's ring", static_cast<unsigned long long>(g_pre_passes),
              static_cast<unsigned long long>(g_pre_writes), g_pre_ms, static_cast<unsigned long long>(g_pre_lost));
    g_pre_passes = g_pre_writes = g_pre_lost = 0;
    g_pre_ms = 0;
    if (g_file_hits || g_file_reads)
        swlog("serialize: share_files 30s: %llu vehicle files read, %llu handed out again (%.1f MB), %llu packings reused",
              static_cast<unsigned long long>(g_file_reads), static_cast<unsigned long long>(g_file_hits),
              double(g_file_hit_bytes) / 1048576.0, static_cast<unsigned long long>(g_pack_hits));
    g_file_reads = g_file_hits = g_file_hit_bytes = g_pack_hits = 0;
    memset(g_share_kinds, 0, sizeof g_share_kinds);
    g_share_hits = g_share_writes = g_share_wait_ms = g_share_empty = g_share_misses = g_share_cl_gen = g_share_cl_world =
        g_share_cl_age = g_share_cl_changes = 0;
}

// A bundle holding any request of another kind than vehicle data (update thread).
bool bundle_changes_world(const uint8_t* bundle)
{
    __try {
        const uint8_t* ring = bundle + kBundleRing;
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), head = *reinterpret_cast<const uint32_t*>(ring + 12),
                 count = *reinterpret_cast<const uint32_t*>(ring + 16);
        if (!count) return false;
        if (!data || !cap || count > 100000) return true;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* r = data[(head + i) % cap];
            if (!r) return true;
            const uint32_t kind = *reinterpret_cast<const uint32_t*>(r + kRequestKind);
            if (kind != kVehicleData && !g_share_read_only.has(kind)) {
                g_share_kinds[kind < 127 ? kind : 127]++;
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

int pass_vehicles(const uint8_t* r, const uint8_t* current, const Kinds& read_only, uint32_t* ids, const uint8_t** reqs, int max)
{
    int n = 0;
    __try {
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(r);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(r + 8), head = *reinterpret_cast<const uint32_t*>(r + 12),
                       count = *reinterpret_cast<const uint32_t*>(r + 16);
        if (!data || !cap || count > 100000) return -1;
        uint32_t i = 0;
        while (i < count && data[(head + i) % cap] != current) i++;
        if (i == count) return -1;
        for (; i < count && n < max; i++) {
            const uint8_t* bundle = data[(head + i) % cap];
            if (!bundle) break;
            const uint8_t* br = bundle + kBundleRing;
            const uint8_t* const* bd = *reinterpret_cast<const uint8_t* const* const*>(br);
            const uint32_t bcap = *reinterpret_cast<const uint32_t*>(br + 8), bhead = *reinterpret_cast<const uint32_t*>(br + 12),
                           bcount = *reinterpret_cast<const uint32_t*>(br + 16);
            if (!bcount) continue;
            if (!bd || !bcap || bcount > 100000) break;
            const int before = n;
            bool stop = false;
            for (uint32_t k = 0; k < bcount && !stop; k++) {
                const uint8_t* q = bd[(bhead + k) % bcap];
                if (!q) {
                    stop = true;
                    break;
                }
                const uint32_t kind = *reinterpret_cast<const uint32_t*>(q + kRequestKind);
                if (kind == kVehicleData) {
                    const uint32_t id = *reinterpret_cast<const uint32_t*>(q + kRequestVehicle);
                    bool dup = false;
                    for (int j = 0; j < n && !dup; j++) dup = ids[j] == id;
                    if (!dup && n < max) {
                        ids[n] = id;
                        reqs[n++] = q;
                    }
                } else if (!read_only.has(kind))
                    stop = true;
            }
            if (stop) {
                n = before;
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return n;
}

int share_prefetch(const uint8_t* world)
{
    if (!g_prefetch || !g_req_ring || !g_req_game || !tl_bundle || !world) return 0;
    uint32_t ids[256];
    const uint8_t* reqs[256];
    const int n = pass_vehicles(g_req_game + g_req_ring, tl_bundle, g_share_read_only, ids, reqs, 256);
    if (n < 0) { // not the loop's ring after all: nothing
        g_pre_lost++;
        return 0;
    }
    if (n < 2) return 0;
    const double w0 = now_ms();
    while (physics_step_running() && now_ms() - w0 < 25) SwitchToThread();
    g_share_wait_ms += static_cast<uint64_t>(now_ms() - w0);
    g_step_wait_ms += now_ms() - w0;
    if (physics_step_running()) return 2;
    const uint64_t gen = physics_step_starts();
    auto* b = new Batch();
    b->world = world;
    b->preps.resize(n);
    for (int i = 0; i < n; i++) {
        b->preps[i].req = reqs[i];
        b->preps[i].id = ids[i];
        b->preps[i].no_check = true;
        b->preps[i].parts = request_parts_safe(world, ids[i]);
        b->preps[i].keep_text = check_due(b->preps[i].parts, &share_text_due);
    }
    const double t0 = now_ms();
    phys_pool_run(std::min(phys_pool_threads(), n) - 1, &prep_worker, b);
    g_pre_ms += now_ms() - t0;
    g_pre_passes++;
    int failed = 0;
    for (const Prep& q : b->preps) failed += q.state < 0;
    if (failed) {
        g_par_ok.store(false);
        swlog("serialize: share_tick: writing a pass's vehicles on the pool failed; vehicle requests one at a time again");
    } else {
        const uint64_t kept = g_share_writes;
        share_keep(*b, gen, true);
        g_pre_writes += g_share_writes - kept;
    }
    for (Prep& q : b->preps) {
        free_buf(q.text);
        free_buf(q.packed);
    }
    delete b;
    return failed ? -1 : 1;
}

void report_preparation(const Prep& p)
{
    if (p.state == 1 && p.ms >= g_log_ms)
        swlog("serialize: vehicle %u reply prepared in %.1f ms (XML tree %.1f, text %.1f, cleanup %.1f, packing %.1f)",
              p.id, p.ms, p.write_ms, p.format_ms, p.cleanup_ms, p.pack_ms);
}

void prepare_batch(const uint8_t* w38, const uint8_t* req)
{
    drop_batch(); // an earlier run in this bundle that ended (a request of another kind came between)
    const uint8_t* reqs[kMaxBatch];
    uint32_t ids[kMaxBatch];
    int n = collect_safe(tl_bundle, req, reqs, ids, static_cast<int>(kMaxBatch));
    if (n < 1 || reqs[0] != req) return;
    share_log();
    const uint64_t gen0 = physics_step_starts();
    const uint8_t* world = *reinterpret_cast<const uint8_t* const*>(w38);
    if (g_req_game == g_spread_game) g_spread_world = world;
    const int pre_status = g_share_half && !g_bundle_changes && g_share.empty() ? share_prefetch(world) : 0;
    if (pre_status < 0) return;
    const bool step_busy = pre_status == 2; // waited 25 ms for the physics step already
    int hits = 0;
    Batch* pre = nullptr;
    if (g_share_half) {
        pre = new Batch();
        pre->world = world;
        pre->preps.resize(n);
        for (int i = 0; i < n; i++) {
            Prep& p = pre->preps[i];
            p.req = reqs[i];
            p.id = ids[i];
            hits += share_fill(p, world);
        }
        if (hits == n) { // every vehicle of this bundle was written for an earlier one in this pass
            tl_batch = pre;
            return;
        }
        if (!hits) {
            delete pre;
            pre = nullptr;
        }
    }
    if (n == 1) {
        bool share = g_share_half;
        if (share) {
            const double w0 = now_ms();
            while (!step_busy && physics_step_running() && now_ms() - w0 < 25) SwitchToThread();
            g_share_wait_ms += static_cast<uint64_t>(now_ms() - w0);
            g_step_wait_ms += now_ms() - w0;
            share = !physics_step_running();
        }
        if (!share && (!g_split || !g_split_ok.load(std::memory_order_relaxed))) return;
        auto* b = new Batch();
        b->world = *reinterpret_cast<const uint8_t* const*>(w38);
        b->preps.resize(1);
        Prep& p = b->preps[0];
        p.req = reqs[0];
        p.id = ids[0];
        p.parts = request_parts_safe(world, p.id);
        p.check = check_due(p.parts, &check_request);
        p.for_others = share;
        p.keep_text = share && !p.check && check_due(p.parts, &share_text_due);
        prep_worker(0, b);
        report_preparation(p);
        if (p.state < 0) {
            g_par_ok.store(false);
            swlog("serialize: writing a vehicle request ahead failed; vehicle requests one at a time again");
        } else if (share)
            share_keep(*b, gen0);
        tl_batch = b;
        return;
    }
    // Bodies still moving and the pool in use while a step runs: wait for it (it's the same step the next simulate
    // waits for at zone 0x11).
    double w0 = now_ms();
    while (!step_busy && physics_step_running() && now_ms() - w0 < 25) SwitchToThread();
    double waited = now_ms() - w0;
    g_step_wait_ms += waited;
    if (physics_step_running()) {
        swlog("serialize: %d vehicle requests one at a time (the physics step still ran after %.1f ms)", n, waited);
        if (pre) {
            for (Prep& p : pre->preps) {
                free_buf(p.text);
                free_buf(p.packed);
            }
            delete pre;
        }
        return;
    }
    auto* b = pre ? pre : new Batch();
    b->world = world;
    b->preps.resize(n);
    for (int i = 0; i < n; i++) {
        Prep& p = b->preps[i];
        if (p.shared) continue;
        p.req = reqs[i];
        p.id = ids[i];
        p.parts = request_parts_safe(world, p.id);
        p.check = check_due(p.parts, &check_request);
        p.for_others = g_share_half && !g_bundle_changes;
        p.keep_text = !p.check && check_due(p.parts, &share_text_due);
    }
    int threads = std::min(phys_pool_threads(), n - hits);
    double t0 = now_ms();
    phys_pool_run(threads - 1, &prep_worker, b);
    double wall = now_ms() - t0, work = 0;
    int ready = 0, missing = 0, failed = 0;
    const Prep* slowest = nullptr;
    for (const Prep& p : b->preps) {
        work += p.ms;
        ready += p.state == 1;
        missing += p.state == 2;
        failed += p.state < 0;
        if (p.state == 1 && (!slowest || p.ms > slowest->ms)) slowest = &p;
    }
    swlog("serialize: %d vehicle requests from one player written in parallel: %.1f ms on up to %d threads (%.1f ms of "
          "work; waited %.1f ms for the physics step); %d ready, %d without a vehicle, %d failed",
          n, wall, threads, work, waited, ready, missing, failed);
    if (slowest) report_preparation(*slowest);
    if (failed) {
        g_par_ok.store(false);
        swlog("serialize: writing a vehicle on a pool thread failed; vehicle requests one at a time again");
    } else
        share_keep(*b, gen0);
    tl_batch = b;
}

// After the game's call for a prepared request.
void finish(Prep* p)
{
    if (tl_use == p && tl_phase == 3) g_used++;
    else if (tl_use == p && tl_phase != 0) { // skipped a step but never handed the buffer over
        g_par_ok.store(false);
        swlog("serialize: a prepared vehicle request stopped after step %d; vehicle requests one at a time again", tl_phase);
    }
    if (tl_check == p && !tl_checked) swlog("serialize: a checked vehicle request never reached the pack step");
    free_buf(p->text);
    free_buf(p->packed);
    p->state = 3;
    tl_use = tl_check = nullptr;
    tl_checked = false;
    tl_phase = 0;
}

constexpr uintptr_t kAttachPart = 0x1404b9be0; // (body, component, definition)
constexpr uintptr_t kAddonSpawn = 0x140551da0;
using Attach_t = void(__fastcall*)(uint64_t body, uint64_t part, uint64_t definition);
using Spawn11_t = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                        uint64_t);
Attach_t g_attach_orig = nullptr;
Spawn11_t g_addon_spawn_orig = nullptr;
bool g_build = false;
size_t g_unknown_off = 0; // the body's list of unknown definition names, the last thing the reader uses of it
std::atomic<uint64_t> g_build_bodies{0}, g_build_parts{0}, g_build_undone{0};
thread_local bool tl_build = false; // game thread, inside a spawn

struct Built {
    uint64_t part, definition;
};
struct BuildRun {
    alignas(16) uint8_t components[kNodeSize]{}, parent[kNodeSize]{}; // stand-ins: the reader looks for <components> in its element
    std::vector<uint8_t> body;
    alignas(8) uint8_t ctx[0x18]{};
    Holder h{};
    uint64_t version = 0;
    P first = nullptr, last = nullptr;
    uint32_t count = 0;
    std::vector<Built> built;    // by element; part 0: the maker gave none
    uint32_t made = 0;           // calls of the maker: one for every element whose definition is known
    std::vector<uint32_t> later; // the elements left out
    bool rest = false;           // makes such elements
    bool ok = false;
};
struct BuildGroup : Helped {
    std::vector<std::unique_ptr<BuildRun>> runs, rests; // rests[k]: what runs[k] left out
    std::atomic<int> next{0};
    SRWLOCK lock = SRWLOCK_INIT;
    std::vector<int> waiting; // runs whose rest nobody has made yet; guarded by lock, as the next
    int busy = 0;             // threads that make rests
};
int g_build_later = 2; // so many at a time; 0: every component where the reader finds it
thread_local BuildRun* tl_run = nullptr;

using Make_t = uint64_t(__fastcall*)(uint64_t body, uint32_t type);
Make_t g_make_orig = nullptr;
uintptr_t g_plain_tables[2] = {}; // the classes block and basic
std::atomic<uint8_t> g_plain_type[256] = {}; // what the maker gives for a definition's type: 0 not seen yet, 1 plain, 2 another class
SRWLOCK g_part_lock = SRWLOCK_INIT;
thread_local bool tl_part_locked = false;
thread_local int64_t tl_part_since = 0;
std::atomic<int64_t> g_part_held{0}, g_part_waited{0}; // what making the others one at a time costs (performance counter)
std::atomic<uint32_t> g_part_others{0};

int64_t counter()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

void part_done()
{
    if (!std::exchange(tl_part_locked, false)) return;
    g_part_held.fetch_add(counter() - tl_part_since, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_part_lock);
}

uint64_t __fastcall make_detour(uint64_t body, uint32_t type)
{
    BuildRun* r = tl_run;
    if (!r || body != reinterpret_cast<uint64_t>(r->body.data())) return g_make_orig(body, type);
    const uint32_t element = r->made++;
    std::atomic<uint8_t>* known = type < std::size(g_plain_type) ? &g_plain_type[type] : nullptr;
    if (!known || known->load(std::memory_order_acquire) != 1) { // also the first of a plain type: only its class tells
        const int64_t asked = counter();
        if (g_build_later && !r->rest) {
            // (type not seen yet: made now when nobody is in the way, or a rest finds out. The hull's two types are the first a vehicle has.)
            if (!known || known->load(std::memory_order_acquire) == 2 || !TryAcquireSRWLockExclusive(&g_part_lock)) {
                r->later.push_back(element);
                return 0;
            }
        } else {
            AcquireSRWLockExclusive(&g_part_lock);
        }
        tl_part_locked = true;
        tl_part_since = counter();
        g_part_waited.fetch_add(tl_part_since - asked, std::memory_order_relaxed);
        g_part_others.fetch_add(1, std::memory_order_relaxed);
    }
    const uint64_t part = g_make_orig(body, type);
    if (!tl_part_locked) return part;
    const uintptr_t table = part ? *reinterpret_cast<const uintptr_t*>(part) : 0;
    const bool plain = table && (table == g_plain_tables[0] || table == g_plain_tables[1]);
    if (known && part) known->store(plain ? 1 : 2, std::memory_order_release);
    if (plain || !part) part_done(); // nothing made: it isn't handed over either
    return part;
}

void __fastcall attach_detour(uint64_t body, uint64_t part, uint64_t definition)
{
    if (BuildRun* r = tl_run; r && body == reinterpret_cast<uint64_t>(r->body.data())) {
        part_done();
        r->built[r->made - 1] = {part, definition}; // (its maker was the last one called)
        return;
    }
    g_attach_orig(body, part, definition);
}

bool build_run_seh(BuildRun& r)
{
    __try {
        g_comp_orig(reinterpret_cast<uint64_t>(r.body.data()), reinterpret_cast<uint64_t>(r.ctx), reinterpret_cast<uint64_t>(&r.h),
                    reinterpret_cast<uint64_t>(r.parent), r.version, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// A run's stand-ins, for the elements from first to last.
void build_stand_ins(BuildRun& r, const uint8_t* list)
{
    memcpy(r.components, list, kNodeSize);
    node(r.components, kFirst) = r.first;
    node(r.components, kLast) = r.last;
    node(r.components, kNext) = nullptr;
    node(r.parent, kFirst) = node(r.parent, kLast) = r.components;
}

// What one run left out, made on this thread.
void build_rest(BuildRun& r, BuildRun& rest)
{
    std::vector<P> elements;
    std::vector<P> next; // what followed each of them
    P n = r.first;
    for (uint32_t i = 0, k = 0; k < r.later.size() && n; i++, n = node(n, kNext))
        if (i == r.later[k]) elements.push_back(n), next.push_back(node(n, kNext)), k++;
    if (elements.size() != r.later.size()) return; // not ok: undone
    rest.first = elements.front(), rest.last = elements.back();
    for (size_t k = 0; k < elements.size(); k++) node(elements[k], kNext) = k + 1 < elements.size() ? elements[k + 1] : nullptr;
    build_stand_ins(rest, r.components);
    BuildRun* prev = std::exchange(tl_run, &rest);
    rest.ok = build_run_seh(rest);
    part_done(); // (it faulted)
    tl_run = prev;
    for (size_t k = 0; k < elements.size(); k++) node(elements[k], kNext) = next[k];
    if (!rest.ok || rest.made != rest.count) return;
    for (uint32_t k = 0; k < rest.count; k++) r.built[r.later[k]] = rest.built[k];
}

// Rests until none waits; nothing when enough threads do that already: each looks again before it stops, so none is forgotten.
void build_rests(BuildGroup& g)
{
    AcquireSRWLockExclusive(&g.lock);
    if (g.busy < std::max(1, g_build_later)) {
        g.busy++;
        while (!g.waiting.empty()) {
            const int k = g.waiting.back();
            g.waiting.pop_back();
            ReleaseSRWLockExclusive(&g.lock);
            build_rest(*g.runs[k], *g.rests[k]);
            AcquireSRWLockExclusive(&g.lock);
        }
        g.busy--;
    }
    ReleaseSRWLockExclusive(&g.lock);
}

void build_work(Helped* h)
{
    auto* g = static_cast<BuildGroup*>(h);
    void* heap = g_private_heap ? rp_serialize_heap_enter() : nullptr;
    for (;;) {
        const int k = g->next.fetch_add(1);
        if (k >= static_cast<int>(g->runs.size())) break;
        BuildRun& r = *g->runs[k];
        BuildRun* prev = std::exchange(tl_run, &r);
        r.ok = build_run_seh(r);
        part_done(); // a component that faulted never got to its hand-over
        tl_run = prev;
        if (!r.ok || r.later.empty() || r.made != r.count) continue; // (a name nobody knows: all of it is undone)
        BuildRun& rest = *g->rests[k];
        rest.count = static_cast<uint32_t>(r.later.size());
        rest.built.resize(rest.count);
        AcquireSRWLockExclusive(&g->lock);
        g->waiting.push_back(k);
        ReleaseSRWLockExclusive(&g->lock);
        build_rests(*g);
    }
    if (g_private_heap) rp_serialize_heap_leave(heap);
}

void delete_part(uint64_t part)
{
    (**reinterpret_cast<void(__fastcall***)(uint64_t, uint32_t)>(part))(part, 1);
}

// The names an undone run put on its copy's list.
void free_unknown(BuildRun& r, const uint8_t* before)
{
    uint8_t* list = r.body.data() + g_unknown_off;
    if (memcmp(before + g_unknown_off, "\0\0\0\0\0\0\0\0", 8) != 0) return; // the body had one already: not ours to free
    Buf* data = *reinterpret_cast<Buf**>(list);
    const uint32_t cap = *reinterpret_cast<const uint32_t*>(list + 8), head = *reinterpret_cast<const uint32_t*>(list + 12),
                   count = *reinterpret_cast<const uint32_t*>(list + 16);
    if (!data || !cap || count > cap) return;
    for (uint32_t i = 0; i < count; i++) free_buf(data[(head + i) % cap]);
    g_free(data);
}

// true: the body has all its components.
bool build_in_runs(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    if (!d) return false;
    P list = node(reinterpret_cast<P>(d), kFirst);
    while (list && !node_named(list, "components")) list = node(list, kNext);
    if (!list) return false;
    uint32_t count = 0;
    for (P n = node(list, kFirst); n; n = node(n, kNext)) count++;
    const int threads = g_split_threads + 1;
    const int runs = static_cast<int>(std::min<uint32_t>(count / std::max(1u, g_split_chunk / 2), static_cast<uint32_t>(4 * threads)));
    if (count < g_split_min || runs < 2) return false;

    const double t0 = now_ms();
    BuildGroup g;
    g.work = &build_work;
    const auto* body = reinterpret_cast<const uint8_t*>(a);
    P at = node(list, kFirst);
    const auto fresh = [&] {
        auto r = std::make_unique<BuildRun>();
        r->body.assign(body, body + g_unknown_off + 0x18);
        memcpy(r->ctx, reinterpret_cast<const void*>(b), sizeof r->ctx);
        memcpy(&r->h, reinterpret_cast<const void*>(c), sizeof r->h);
        r->version = e;
        return r;
    };
    for (int k = 0; k < runs; k++) {
        auto r = fresh();
        r->count = count / runs + (static_cast<uint32_t>(k) < count % runs ? 1u : 0u);
        r->built.resize(r->count);
        r->first = at;
        for (uint32_t i = 0; i < r->count; i++) r->last = at, at = node(at, kNext);
        build_stand_ins(*r, list);
        g.runs.push_back(std::move(r));
        g.rests.push_back(fresh());
        g.rests.back()->rest = g.rests.back()->ok = true; // (nothing left out: nothing to go wrong)
    }
    g.waiting.reserve(runs);
    for (auto& r : g.runs) node(r->last, kNext) = nullptr; // each run ends where the next begins
    call_helpers(&g, std::min(runs - 1, g_split_threads));
    build_work(&g);
    join_split(&g);
    for (int k = 0; k + 1 < runs; k++) node(g.runs[k]->last, kNext) = g.runs[k + 1]->first;

    const auto clean = [&](const BuildRun& r) {
        return r.ok && r.made == r.count && memcmp(r.body.data(), body, r.body.size()) == 0 && memcmp(r.ctx, reinterpret_cast<const void*>(b), sizeof r.ctx) == 0 &&
               memcmp(&r.h, reinterpret_cast<const void*>(c), sizeof r.h) == 0;
    };
    bool ok = true;
    for (int k = 0; k < runs; k++) ok = ok && clean(*g.runs[k]) && clean(*g.rests[k]);
    if (!ok) {
        bool faulted = false;
        for (int k = 0; k < runs; k++) {
            BuildRun &r = *g.runs[k], &rest = *g.rests[k];
            faulted |= !r.ok || !rest.ok;
            for (const uint32_t i : r.later) r.built[i] = {}; // they are the rest's
            for (BuildRun* x : {&r, &rest}) {
                if (!x->ok) continue; // what state its last component is in is not known: they stay
                for (const Built& p : x->built)
                    if (p.part) delete_part(p.part);
                free_unknown(*x, body);
            }
        }
        if (g_build_undone.fetch_add(1) < 4 || faulted)
            swlog("serialize: a body with %u components is built by the game's own way (%s)", count,
                  faulted ? "a component failed on another thread; one thread per vehicle from now on" : "it has parts nobody knows");
        if (faulted) g_build = false;
        return false;
    }
    for (const auto& r : g.runs)
        for (const Built& p : r->built)
            if (p.part) g_attach_orig(a, p.part, p.definition);
    g_build_bodies.fetch_add(1, std::memory_order_relaxed);
    g_build_parts.fetch_add(count, std::memory_order_relaxed);
    tl_ep.built += count;
    tl_ep.build += now_ms() - t0;
    return true;
}

bool build_in_spawn(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) { return tl_build && g_build && !tl_run && build_in_runs(a, b, c, d, e); }

// Where the reader keeps the names of definitions nobody has: "add r, OFF" before the list grows. 0: not the known code.
size_t unknown_list(uintptr_t fn, uintptr_t end)
{
    __try {
        size_t found = 0;
        for (const auto* p = reinterpret_cast<const uint8_t*>(fn); p + 7 <= reinterpret_cast<const uint8_t*>(end); p++) {
            if (p[0] != 0x48 || p[1] != 0x81 || (p[2] & 0xF8) != 0xC0) continue; // add r64, imm32
            uint32_t v;
            memcpy(&v, p + 3, 4);
            if (v < 0x1000 || v > 0x4000) continue; // the stack frame is smaller
            if (found) return 0;
            found = v;
        }
        return found;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool g_spawn_split = false;
unsigned g_spawn_split_checks = 0;
VehicleFileXml_t g_file_text = nullptr; // (vehicle, definitions, context, text): the same text in one call
thread_local bool tl_addon_spawn = false;
thread_local uint64_t tl_written = 0; // the vehicle whose document is in pieces
thread_local WriteCtx tl_written_ctx{};
thread_local Buf tl_native_text{};
// Its text in pieces: the runs are taken out before the game prints the document and begun by the helper threads, and put into the
// text at the call that packs it.
thread_local TextCut* tl_spawn_cut = nullptr;
thread_local void* tl_spawn_doc = nullptr;
thread_local Buf tl_spawn_text{};

// The game's text of the document without its runs -> the whole vehicle's. Never fails: then the document is printed again.
const save_files::Str* spawn_join(const save_files::Str* text)
{
    std::unique_ptr<TextCut> cut(std::exchange(tl_spawn_cut, nullptr));
    void* const doc = std::exchange(tl_spawn_doc, nullptr);
    if (!cut) return text;
    text_work(cut.get());
    join_split(cut.get());
    text_restore(*cut);
    free_buf(tl_spawn_text);
    const Buf rest{const_cast<uint8_t*>(text ? text->ptr : nullptr), text ? text->size : 0, 0};
    if (!rest.ptr || !text_join(*cut, rest, tl_spawn_text)) {
        g_text_ok.store(false);
        swlog("serialize: a spawned vehicle's text wasn't as expected; printed again, and in one go from now on");
        free_buf(tl_spawn_text);
        text_init(tl_spawn_text);
        text_print_seh(tl_spawn_text, doc, cut->flags, 0);
    } else {
        g_text_docs.fetch_add(1, std::memory_order_relaxed);
    }
    return reinterpret_cast<const save_files::Str*>(&tl_spawn_text);
}

bool spawn_split_seh(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    __try {
        tl_split_allowed = true;
        __try {
            run_writer(g_xml_orig, tl_xml, &Episode::xml, a, b, c, d, e, 0);
        } __finally {
            tl_split_allowed = false;
        }
        return true;
    } __except (GetExceptionCode() == kSplitFailure ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

// true: the vehicle is in the document.
bool spawn_write(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    const auto* h = reinterpret_cast<const Holder*>(a);
    if (!tl_addon_spawn || !g_spawn_split || !g_split_ok.load(std::memory_order_relaxed) || tl_xml || tl_split_allowed || !h || !h->flag || h->x != 0 ||
        !c || !b || !tl_splices.empty() || !save_files_packs())
        return false;
    if (!spawn_split_seh(a, b, c, d, e)) {
        split_forget();
        return false;
    }
    if (!tl_splices.empty()) {
        tl_written = e;
        memcpy(&tl_written_ctx, reinterpret_cast<const void*>(b), sizeof tl_written_ctx);
        if (text_splits() && h->doc) {
            auto cut = std::make_unique<TextCut>();
            if (text_cut(static_cast<P>(h->doc), 1, *cut)) { // (1: as the game prints it, all on one line)
                tl_spawn_cut = cut.release();
                tl_spawn_doc = h->doc;
                call_helpers(tl_spawn_cut, std::min(static_cast<int>(tl_spawn_cut->runs.size()), g_split_threads));
            }
        }
    }
    return true;
}

uint64_t __fastcall addon_spawn_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h, uint64_t i,
                                       uint64_t j, uint64_t k, uint64_t l)
{
    const bool prev = std::exchange(tl_build, true), addon = std::exchange(tl_addon_spawn, true);
    const bool files = save_files_spawn(true);
    const bool outer = tl_outer++ == 0;
    if (outer) tl_ep = Episode{};
    const double t0 = now_ms();
    const uint64_t r = g_addon_spawn_orig(a, b, c, d, e, f, g, h, i, j, k, l);
    if (outer) report("vehicle spawn (addon)", now_ms() - t0);
    tl_outer--;
    save_files_spawn(files);
    tl_build = prev;
    tl_addon_spawn = addon;
    if (!tl_splices.empty()) { // the packing never came: the document they were linked into is gone
        if (tl_spawn_cut) {
            tl_spawn_cut->next = static_cast<int>(tl_spawn_cut->runs.size());
            join_split(tl_spawn_cut);
            delete std::exchange(tl_spawn_cut, nullptr);
        }
        split_forget();
        tl_written = 0;
        g_spawn_split = false;
        swlog("serialize: a spawned vehicle's text wasn't packed as expected; such vehicles are written on one thread again");
    }
    free_buf(tl_native_text);
    free_buf(tl_spawn_text);
    return r;
}

constexpr uintptr_t kWriteStream = 0x1404b89d0;
// This much has to be left in a stream, or the game's own way decides what still fits. It has to be more than the longest
// single field (a script, a list of colours): one that doesn't fit is left out, and shorter ones after it still go in.
uint32_t g_stream_margin = 256u << 10;
uint32_t g_piece_bytes = 512; // room per component a piece starts with
Fn6 g_stream_orig = nullptr;
std::atomic<bool> g_stream_ok{true};
std::atomic<int> g_stream_check{4};
std::atomic<uint32_t> g_stream_split{0}, g_stream_same{0}, g_stream_unsettled{0}, g_stream_again{0};
thread_local bool tl_stream_split = false;

thread_local std::atomic<bool>* tl_open = nullptr; // SaveBatch::open, on the thread that writes the save's largest vehicle
bool g_save_order = false;

struct StreamPiece {
    alignas(16) uint8_t body[kFakeBody];
    alignas(8) uint8_t ctx[0x18];
    uint64_t version = 0;
    Holder h{};
    ByteStream s{};
    uint32_t count = 0, most = 0; // most: the room the real stream has left
    bool ok = false;
    StreamPiece() = default;
    StreamPiece(const StreamPiece&) = delete;
    ~StreamPiece()
    {
        if (h.buf) g_free(h.buf);
    }
    uint32_t written() const { return h.n - s.left; }
};
struct StreamGroup : Helped {
    std::vector<std::unique_ptr<StreamPiece>> pieces;
    std::atomic<int> next{1};
};

bool piece_room(StreamPiece& p, uint32_t room)
{
    if (p.h.buf) g_free(p.h.buf);
    p.h.buf = static_cast<uint8_t*>(g_amalloc(room, 0x10));
    if (!p.h.buf) return false;
    p.h.n = room;
    p.h.x = 1;
    p.h.flag = 1;
    p.s = ByteStream{&p.h, p.h.buf, room, 1};
    p.h.p10 = &p.s;
    return true;
}

bool piece_write_seh(StreamPiece& p)
{
    __try {
        return (g_stream_orig(reinterpret_cast<uint64_t>(p.body), reinterpret_cast<uint64_t>(p.ctx), reinterpret_cast<uint64_t>(&p.h), 0,
                              p.version, 0) & 0xff) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void stream_work(Helped* h)
{
    auto* g = static_cast<StreamGroup*>(h);
    for (;;) {
        const int k = g->next.fetch_add(1);
        if (k >= static_cast<int>(g->pieces.size())) return;
        StreamPiece& p = *g->pieces[k];
        void* heap = g_private_heap ? rp_serialize_heap_enter() : nullptr;
        const auto write = [&](uint32_t room) {
            return piece_room(p, room) && piece_write_seh(p) && p.s.left >= g_stream_margin && p.written() >= 4 &&
                   *reinterpret_cast<const uint32_t*>(p.h.buf) == p.count;
        };
        const auto room = static_cast<uint32_t>(std::min<uint64_t>(p.most, uint64_t(p.count) * g_piece_bytes + 2 * g_stream_margin));
        p.ok = write(room);
        if (!p.ok && p.h.buf && p.s.left < g_stream_margin && room < p.most) {
            g_stream_again.fetch_add(1, std::memory_order_relaxed);
            p.ok = write(p.most);
        }
        if (g_private_heap) rp_serialize_heap_leave(heap);
    }
}

uint64_t run_stream_primary(StreamGroup* g, uint64_t c, uint64_t d)
{
    uint64_t r;
    __try {
        r = g_stream_orig(reinterpret_cast<uint64_t>(g->pieces[0]->body), reinterpret_cast<uint64_t>(g->pieces[0]->ctx), c, d,
                          g->pieces[0]->version, 0);
        stream_work(g);
    } __finally {
        join_split(g); // the helpers read game data and this group: they end first, whatever happens
    }
    return r;
}

// The real stream continued with the other pieces; false: as if nothing had been written.
bool stream_join(ByteStream& s, uint8_t* at, uint32_t left, StreamGroup& g, uint32_t count)
{
    uint64_t more = 0;
    for (size_t k = 1; k < g.pieces.size(); k++) {
        if (!g.pieces[k]->ok) return false;
        more += g.pieces[k]->written() - 4;
    }
    if (s.left > left || s.at != at + (left - s.left) || left - s.left < 4 || s.left < more + g_stream_margin ||
        *reinterpret_cast<const uint32_t*>(at) != g.pieces[0]->count)
        return false;
    for (size_t k = 1; k < g.pieces.size(); k++) {
        const uint32_t n = g.pieces[k]->written() - 4;
        memcpy(s.at, g.pieces[k]->h.buf + 4, n);
        s.at += n;
        s.left -= n;
    }
    memcpy(at, &count, 4);
    return true;
}

// false: nothing was written (the stream is where it was).
bool write_pieces(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint32_t count, int n)
{
    const uint8_t* ring = reinterpret_cast<const uint8_t*>(a) + g_ring_off;
    auto* h = reinterpret_cast<Holder*>(c);
    auto* s = static_cast<ByteStream*>(h->p10);
    uint8_t* const at = s->at;
    const uint32_t left = s->left, cap = *reinterpret_cast<const uint32_t*>(ring + 8), first = *reinterpret_cast<const uint32_t*>(ring + 0xc);
    StreamGroup g;
    g.work = &stream_work;
    uint32_t from = 0;
    for (int k = 0; k < n; k++) {
        auto p = std::make_unique<StreamPiece>();
        p->count = count / n + (static_cast<uint32_t>(k) < count % n ? 1u : 0u);
        memset(p->body, 0, sizeof p->body);
        memcpy(p->body + g_ring_off, ring, 0x18);
        *reinterpret_cast<uint32_t*>(p->body + g_ring_off + 0xc) = (first + from) % cap;
        *reinterpret_cast<uint32_t*>(p->body + g_ring_off + 0x10) = p->count;
        from += p->count;
        memcpy(p->ctx, reinterpret_cast<const void*>(b), sizeof p->ctx);
        p->version = e;
        p->most = left;
        g.pieces.push_back(std::move(p));
    }
    call_helpers(&g, std::min(n - 1, g_save_order ? 2 * g_split_threads : g_split_threads)); // (the pool's threads too)
    if (tl_open) tl_open->store(true, std::memory_order_release);
    const uint64_t r = run_stream_primary(&g, c, d);
    if ((r & 0xff) && h->p10 == s && stream_join(*s, at, left, g, count)) return true;
    s->at = at;
    s->left = left;
    return false;
}

bool same_bytes(const StreamPiece& p, const uint8_t* at, uint32_t size) { return p.written() == size && memcmp(p.h.buf, at, size) == 0; }

// Writing a component can change what its next write gives (see parallel_save_states), so a body written in one go after the
// pieces may differ although nothing is wrong. Then the pieces are written once more: if they and the one go now agree, that
// was all.
bool pieces_right(uint64_t a, uint64_t b, uint64_t d, uint64_t e, uint32_t count, int n, const uint8_t* at, uint32_t size, uint32_t room)
{
    StreamPiece whole, again;
    if (!piece_room(whole, room)) return true;
    g_stream_orig(a, b, reinterpret_cast<uint64_t>(&whole.h), d, e, 0);
    if (same_bytes(whole, at, size)) {
        g_stream_same.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (piece_room(again, room) && write_pieces(a, b, reinterpret_cast<uint64_t>(&again.h), d, e, count, n) &&
        same_bytes(whole, again.h.buf, again.written())) {
        g_stream_unsettled.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    g_stream_ok.store(false);
    swlog("serialize: world save: a body written in %d pieces DIFFERS from one written in one go (%u vs %u bytes); one thread per "
          "vehicle again", n, size, whole.written());
    return false;
}

uint64_t stream_in_pieces(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint32_t count, int n)
{
    auto* s = static_cast<ByteStream*>(reinterpret_cast<Holder*>(c)->p10);
    uint8_t* const at = s->at;
    const uint32_t left = s->left;
    if (!write_pieces(a, b, c, d, e, count, n)) return g_stream_orig(a, b, c, d, e, f);
    g_stream_split.fetch_add(1, std::memory_order_relaxed);
    if (count <= g_save_check_parts && g_stream_check.load(std::memory_order_relaxed) > 0 && g_stream_check.fetch_sub(1) > 0 &&
        !pieces_right(a, b, d, e, count, n, at, left - s->left, left)) {
        s->at = at;
        s->left = left;
        return g_stream_orig(a, b, c, d, e, f);
    }
    return 1;
}

uint64_t __fastcall stream_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const auto* h = reinterpret_cast<const Holder*>(c);
    if (!tl_stream_split || !g_stream_ok.load(std::memory_order_relaxed) || !a || !b || !h || h->x != 1 || h->flag != 1 || h->doc || !h->p10)
        return g_stream_orig(a, b, c, d, e, f);
    const uint8_t* ring = reinterpret_cast<const uint8_t*>(a) + g_ring_off;
    const uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), count = *reinterpret_cast<const uint32_t*>(ring + 0x10);
    if (count < g_split_min || !cap || static_cast<const ByteStream*>(h->p10)->left < 2 * g_stream_margin) return g_stream_orig(a, b, c, d, e, f);
    const int n = static_cast<int>(std::min<uint32_t>(count / g_split_chunk, static_cast<uint32_t>(g_split_finer * (g_split_threads + 1))));
    if (n < 2) return g_stream_orig(a, b, c, d, e, f);
    return stream_in_pieces(a, b, c, d, e, f, count, n);
}

// The stream writer reads the component ring where the document writer does: three times first / capacity / data, and the
// count before the loop and at its end.
bool stream_loop_ring(uintptr_t fn, uintptr_t end, size_t ring)
{
    struct Read {
        uint8_t code[3];
        uint32_t offset;
        int times;
    };
    const Read reads[] = {{{0x41, 0x8B, 0x85}, 0xc, 3}, {{0x41, 0xF7, 0xB5}, 8, 3}, {{0x49, 0x8B, 0x85}, 0, 3}, {{0x45, 0x39, 0xBD}, 0x10, 1}};
    __try {
        for (const Read& r : reads) {
            int n = 0;
            for (uintptr_t p = fn; p + 7 <= end; p++) {
                uint32_t v;
                memcpy(&v, reinterpret_cast<const void*>(p + 3), 4);
                n += memcmp(reinterpret_cast<const void*>(p), r.code, 3) == 0 && v == ring + r.offset;
            }
            if (n != r.times) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}


struct SavePrep {
    uint64_t vehicle = 0;
    int state = 0;      // 0 to do, 1 ready, -1 failed, 2 handed over
    bool check = false; // the game's own write runs too and is compared
    Buf text{};
    Buf text2{}; // a checked one: written twice on the pool, as its state
    double ms = 0;
    int sstate = 0;
    bool scheck = false;
    Buf stext{};
    Buf stext2{}; // a checked one: written twice, see state_text_detour
    double sms = 0;
    uint32_t parts = 0; // components
    int bodies = 0;
    double body_ms = 0;  // its slowest body
    double tree_ms = 0;  // of sms: the state as a document, the rest prints it
    double end = 0;
};
struct SaveBatch {
    std::vector<SavePrep> preps;
    std::vector<int> order; // largest vehicle first
    alignas(8) uint8_t ctx[0x18]{};
    uint64_t name = 0;
    uint32_t x = 1;
    uint8_t flag = 1;
    std::atomic<int> next{0};
    int done = 0;      // guarded by g_split_lock
    std::atomic<bool> open{false}; // the largest vehicle's pieces are there to help with, or it is done
    size_t cursor = 0; // the game's loop position
    uint64_t sa2 = 0, sa3 = 0; // the state writer's W + ctx_b / W + ctx_a (0: no states prepared)
    size_t scursor = 0;
};

using StateText_t = void(__fastcall*)(uint64_t body, uint64_t a2, uint64_t a3, Buf* out);
StateText_t g_state_text_orig = nullptr;
int g_psave_states = 1;
std::atomic<bool> g_psave_states_ok{true};
std::atomic<int> g_psave_states_check{6};
uint64_t g_psave_states_count = 0, g_psave_states_used = 0, g_psave_states_ok_n = 0, g_psave_states_unsettled = 0;
uint32_t g_save_check_parts = 3000;

bool g_psave = true;
std::atomic<bool> g_psave_ok{true};
std::atomic<int> g_psave_check{6};
uint64_t g_psave_count = 0, g_psave_used = 0, g_psave_checks_ok = 0, g_psave_unsettled = 0;
thread_local int tl_save = 0; // 0 outside a save, 1 in one (no batch yet), 2 batch made, 3 one at a time this save
thread_local SaveBatch* tl_sbatch = nullptr;
thread_local SavePrep* tl_suse = nullptr;
thread_local SavePrep* tl_scheck = nullptr;
thread_local uint64_t tl_suse_holder = 0, tl_scheck_holder = 0;

uint32_t g_save_room = 0xf00000; // the game's own stream size
uint32_t g_vehicle_room = 2u << 20; // beside its components: bodies, logic links, the margin
int save_prep_one(SavePrep& p, const SaveBatch& b, Buf& scratch, Buf& text, bool all = false)
{
    // Room by the vehicle's size: with 13 threads the game's 15 MB for each would be 200 MB for a moment. The largest vehicles
    // come first, so a thread's buffer is hardly ever replaced.
    const auto need = static_cast<uint32_t>(all ? g_save_room : std::min<uint64_t>(g_save_room, uint64_t(p.parts) * g_piece_bytes + g_vehicle_room));
    if (scratch.ptr && scratch.size < need) free_buf(scratch);
    if (!scratch.ptr) {
        uint32_t size = need;
        uint8_t* buf = nullptr;
        while (!(buf = static_cast<uint8_t*>(g_amalloc(size, 0x10))) && size > 0x100000) size >>= 1;
        if (!buf) return -1;
        scratch = {buf, size, 0};
    }
    const Buf backing = scratch;
    Holder h{};
    h.buf = backing.ptr;
    h.n = backing.size;
    h.x = b.x;
    h.flag = b.flag;
    auto* s = static_cast<uint8_t*>(g_lay.fnew(0x18));
    *reinterpret_cast<Holder**>(s) = &h;
    *reinterpret_cast<uint8_t**>(s + 8) = backing.ptr;
    *reinterpret_cast<uint32_t*>(s + 0x10) = backing.size;
    s[0x14] = b.flag;
    h.p10 = s;
    alignas(8) uint8_t ctx[0x18];
    memcpy(ctx, b.ctx, sizeof ctx);
    scratch = {}; // while native code owns the stream, a fault must not make the backing reusable
    tl_stream_split = g_stream_orig != nullptr;
    run_writer(g_xml_orig, tl_xml, &Episode::xml, reinterpret_cast<uint64_t>(&h), reinterpret_cast<uint64_t>(ctx), 0, b.name,
               p.vehicle, 0);
    tl_stream_split = false;
    // A stream that ran full leaves fields out, as the game's own does, but only the game's size may decide that.
    const bool full = h.p10 == s && reinterpret_cast<const ByteStream*>(s)->left < g_stream_margin && backing.size < g_save_room;
    if (!full) g_text_orig(reinterpret_cast<uint64_t>(&h), reinterpret_cast<uint64_t>(&text));
    // The text step copies the bytes. The next vehicle can start a new stream over this buffer.
    if (h.doc) g_lay.reset(&h.doc, nullptr);
    if (h.p10) g_sized_delete(h.p10, 0x18);
    if (h.buf == backing.ptr && h.n == backing.size)
        scratch = backing;
    else if (h.n && h.buf)
        g_free(h.buf);
    return full && !all ? save_prep_one(p, b, scratch, text, true) : 1;
}

int save_prep_safe(SavePrep& p, const SaveBatch& b, Buf& scratch, Buf& text)
{
    __try {
        return save_prep_one(p, b, scratch, text);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        tl_stream_split = false;
        return -1; // its buffers leak
    }
}

int save_state_safe(SavePrep& p, const SaveBatch& b, Buf& text)
{
    Buf out{};
    out.ptr = static_cast<uint8_t*>(g_amalloc(0x20, 0x10));
    if (!out.ptr) return -1;
    out.ptr[0] = 0;
    out.pad = 0x20;
    __try {
        g_state_text_orig(p.vehicle, b.sa2, b.sa3, &out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1; // out may be half written: left (a leak beats a free of something unknown)
    }
    text = out;
    return 1;
}

struct SaveHelp : Helped {
    SaveBatch* batch = nullptr;
};
void save_help(Helped* h);

void save_worker(int, void* ctx)
{
    auto* b = static_cast<SaveBatch*>(ctx);
    Buf scratch{};
    for (;;) {
        if (g_save_order) { // the largest vehicles began first and are what the save waits for: their pieces come before another vehicle
            const double began = now_ms();
            while (b->next.load(std::memory_order_relaxed) && !b->open.load(std::memory_order_acquire) && now_ms() - began < 0.5) SwitchToThread();
            AcquireSRWLockExclusive(&g_split_lock);
            while (help_locked(&save_help)) {}
            ReleaseSRWLockExclusive(&g_split_lock);
        }
        int i = b->next.fetch_add(1);
        if (i >= static_cast<int>(b->order.size())) break;
        SavePrep& p = b->preps[b->order[i]];
        double t0 = now_ms();
        tl_weight = p.parts;
        tl_open = i ? nullptr : &b->open;
        tl_ep.bodies = 0, tl_ep.body_max = 0;
        p.state = save_prep_safe(p, *b, scratch, p.text);
        p.bodies = tl_ep.bodies, p.body_ms = tl_ep.body_max;
        if (p.state == 1 && p.check) p.check = save_prep_safe(p, *b, scratch, p.text2) == 1;
        p.ms = now_ms() - t0;
        if (b->sa2 && p.sstate == 0) {
            const double s0 = now_ms(), tree = tl_ep.state;
            p.sstate = save_state_safe(p, *b, p.stext);
            p.tree_ms = tl_ep.state - tree;
            if (p.sstate == 1 && p.scheck) p.scheck = save_state_safe(p, *b, p.stext2) == 1;
            p.sms = now_ms() - s0;
        }
        p.end = now_ms();
        tl_weight = 0;
        tl_open = nullptr;
        if (!i) b->open = true;
        AcquireSRWLockExclusive(&g_split_lock);
        const bool all = ++b->done == static_cast<int>(b->order.size());
        ReleaseSRWLockExclusive(&g_split_lock);
        if (all) WakeAllConditionVariable(&g_split_cv);
    }
    free_buf(scratch);
    if (!g_save_order) return;
    // None left to begin: this thread is the save's until the last is done.
    AcquireSRWLockExclusive(&g_split_lock);
    while (b->done < static_cast<int>(b->order.size()))
        if (!help_locked(&save_help)) SleepConditionVariableSRW(&g_split_cv, &g_split_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&g_split_lock);
}
void save_help(Helped* h) { save_worker(0, static_cast<SaveHelp*>(h)->batch); }


// How many components a vehicle has: the bodies' ring at its start, each body's component ring.
uint32_t vehicle_parts_safe(uint64_t vehicle)
{
    __try {
        const auto* v = reinterpret_cast<const uint8_t*>(vehicle);
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(v);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(v + 8), head = *reinterpret_cast<const uint32_t*>(v + 12),
                       count = *reinterpret_cast<const uint32_t*>(v + 16);
        if (!data || !cap || count > cap || !g_ring_off) return 0;
        uint64_t n = 0;
        for (uint32_t i = 0; i < count; i++)
            if (const uint8_t* body = data[(head + i) % cap]) n += *reinterpret_cast<const uint32_t*>(body + g_ring_off + 0x10);
        return static_cast<uint32_t>(std::min<uint64_t>(n, 0xffffffff));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void save_pick_checks(SaveBatch& b, std::atomic<int>& first, uint64_t& count, bool SavePrep::*check)
{
    bool due = first.load(std::memory_order_relaxed) > 0, any = false;
    for (const int i : b.order) {
        SavePrep& p = b.preps[i];
        const bool early = first.load(std::memory_order_relaxed) > 0;
        if (p.parts > g_save_check_parts || (!early && (any || p.parts > g_save_check_parts / 4))) continue;
        p.*check = early ? first.fetch_sub(1) > 0 : ++count % 32 == 0;
        any |= p.*check;
    }
    if (due && !any && !b.order.empty()) {
        first.fetch_sub(1);
        b.preps[b.order.back()].*check = true;
    }
}

// The vehicle ring's vehicles in loop order, if the call is the save's write of the ring's first one. 0 = not as expected.
int save_ring_safe(const uint8_t* holder, const uint8_t* ctx, uint64_t vehicle, uint64_t* out, int max, const char** why)
{
    __try {
        const Holder* h = reinterpret_cast<const Holder*>(holder);
        const uint64_t* c = reinterpret_cast<const uint64_t*>(ctx);
        if (h->x != 1 || h->doc || !h->p10) return *why = "writer not a stream", 0;
        if (c[0] != 0 || static_cast<uint32_t>(c[2]) != 5 || c[1] < g_lay.ctx_b) return *why = "context not as expected", 0;
        const uint8_t* w = reinterpret_cast<const uint8_t*>(c[1] - g_lay.ctx_b);
        const uint8_t* ring = w + g_lay.ring1;
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), head = *reinterpret_cast<const uint32_t*>(ring + 12),
                 count = *reinterpret_cast<const uint32_t*>(ring + 16);
        if (!data || !cap || !count || count > static_cast<uint32_t>(max)) return *why = "vehicle ring not as expected", 0;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* e = data[(head + i) % cap];
            out[i] = e ? *reinterpret_cast<const uint64_t*>(e + 8) : 0;
        }
        if (out[0] != vehicle) return *why = "the first write is not the ring's first vehicle", 0;
        return static_cast<int>(count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return *why = "unreadable", 0;
    }
}

void save_begin(uint64_t holder, uint64_t ctx, uint64_t name, uint64_t vehicle)
{
    tl_save = 3;
    static std::vector<uint64_t> vehicles(100000);
    const char* why = nullptr;
    int n = save_ring_safe(reinterpret_cast<const uint8_t*>(holder), reinterpret_cast<const uint8_t*>(ctx), vehicle, vehicles.data(),
                           static_cast<int>(vehicles.size()), &why);
    if (!n) {
        g_psave_ok.store(false);
        swlog("serialize: world save not as expected (%s); its vehicles one at a time again", why);
        return;
    }
    if (n < 2) return;
    double w0 = now_ms();
    while (physics_step_running() && now_ms() - w0 < 25) SwitchToThread();
    double waited = now_ms() - w0;
    if (physics_step_running()) {
        swlog("serialize: world save: %d vehicles one at a time (the physics step still ran after %.1f ms)", n, waited);
        return;
    }
    auto* b = new SaveBatch();
    memcpy(b->ctx, reinterpret_cast<const void*>(ctx), sizeof b->ctx);
    b->name = name;
    b->x = reinterpret_cast<const Holder*>(holder)->x;
    b->flag = reinterpret_cast<const Holder*>(holder)->flag;
    b->preps.resize(n);
    if (g_psave_states && g_state_text_orig && g_amalloc && g_psave_states_ok.load(std::memory_order_relaxed)) {
        const uint64_t w = *reinterpret_cast<const uint64_t*>(ctx + 8) - g_lay.ctx_b; // save_ring_safe checked ctx
        b->sa2 = w + g_lay.ctx_b;
        b->sa3 = w + g_lay.ctx_a;
    }
    for (int i = 0; i < n; i++) {
        SavePrep& p = b->preps[i];
        p.vehicle = vehicles[i];
        p.state = p.vehicle ? 0 : -1;
        p.sstate = p.vehicle && b->sa2 ? 0 : -1;
        if (!p.vehicle) continue;
        p.parts = vehicle_parts_safe(p.vehicle);
        b->order.push_back(i);
    }
    std::stable_sort(b->order.begin(), b->order.end(), [&](int x, int y) { return b->preps[x].parts > b->preps[y].parts; });
    save_pick_checks(*b, g_psave_check, g_psave_count, &SavePrep::check);
    if (b->sa2) save_pick_checks(*b, g_psave_states_check, g_psave_states_count, &SavePrep::scheck);
    const int pool = std::min(phys_pool_threads(), n), helpers = std::min(g_split_threads, n - pool), threads = pool + helpers;
    const uint32_t pieces = g_stream_split.load(), same = g_stream_same.load(), again = g_stream_again.load();
    double t0 = now_ms();
    SaveHelp help;
    help.work = &save_help;
    help.batch = b;
    call_helpers(&help, helpers);
    phys_pool_run(pool - 1, &save_worker, b);
    join_split(&help);
    double wall = now_ms() - t0, work = 0, slowest = 0;
    int failed = 0, checks = 0;
    const SavePrep* last = nullptr;
    for (const SavePrep& p : b->preps) {
        if (!last || p.end > last->end) last = &p;
        work += p.ms;
        slowest = std::max(slowest, p.ms);
        failed += p.vehicle && p.state < 0;
        checks += p.check;
    }
    swlog("serialize: world save: %d vehicles written in parallel: %.1f ms on up to %d threads (%.1f ms of work, slowest "
          "vehicle %.1f; waited %.1f ms for the physics step); %d failed, %d also written by the game to compare",
          n, wall, threads, work, slowest, waited, failed, checks);
    if (wall >= g_log_ms && last)
        swlog("serialize: world save: done last, after %.1f ms: a vehicle with %u components in %d bodies, written in %.1f ms (slowest body %.1f), its state in "
              "%.1f ms (%.1f of it before the text is printed)", last->end - t0, last->parts, last->bodies, last->ms, last->body_ms, last->sms, last->tree_ms);
    if (g_stream_split.load() != pieces)
        swlog("serialize: world save: %u big bodies written in pieces (%u pieces needed more room); %u compared with one written in one "
              "go, equal; %u not the same twice so far", g_stream_split.load() - pieces, g_stream_again.load() - again,
              g_stream_same.load() - same, g_stream_unsettled.load());
    if (failed) {
        g_psave_ok.store(false);
        swlog("serialize: writing a saved vehicle on a pool thread failed; world saves write their vehicles one at a time again");
    }
    if (b->sa2) {
        int sfailed = 0;
        double swork = 0;
        for (const SavePrep& p : b->preps) {
            sfailed += p.vehicle && p.sstate < 0;
            swork += p.sms;
        }
        swlog("serialize: world save: %d vehicle states written on the pool too (%.1f ms of work), %d failed", n, swork, sfailed);
        if (sfailed) {
            g_psave_states_ok.store(false);
            b->sa2 = 0; // none handed over
            swlog("serialize: writing a vehicle's state on a pool thread failed; world saves write states one at a time again");
        }
    }
    tl_sbatch = b;
    tl_save = 2;
}

// The game's loop asks for a vehicle's state text (update thread, inside a save).
void __fastcall state_text_detour(uint64_t body, uint64_t a2, uint64_t a3, Buf* out)
{
    SaveBatch* b = tl_save == 2 ? tl_sbatch : nullptr;
    if (b && b->sa2 && a2 == b->sa2 && a3 == b->sa3 && out && g_psave_states_ok.load(std::memory_order_relaxed)) {
        SavePrep* p = nullptr;
        for (size_t k = 0; k < b->preps.size() && !p; k++) {
            size_t i = (b->scursor + k) % b->preps.size();
            if (b->preps[i].vehicle == body && b->preps[i].sstate == 1) {
                p = &b->preps[i];
                b->scursor = i + 1;
            }
        }
        if (p) {
            p->sstate = 2;
            const auto equal = [](const Buf& x, const Buf& y) { return x.size == y.size && (!x.size || memcmp(x.ptr, y.ptr, x.size) == 0); };
            if (p->scheck && !equal(p->stext, p->stext2)) { // each write gives something else: nothing to compare
                if (++g_psave_states_unsettled <= 4)
                    swlog("serialize: world save: a vehicle's state isn't the same twice in a row (%u, %u bytes): not compared", p->stext.size,
                          p->stext2.size);
                p->scheck = false;
            }
            free_buf(p->stext2);
            if (p->scheck) {
                g_state_text_orig(body, a2, a3, out);
                const bool same = equal(*out, p->stext);
                if (same) {
                    if (++g_psave_states_ok_n <= 6 || g_psave_states_ok_n % 64 == 0)
                        swlog("serialize: vehicle state written on the pool matches the game's own (%u bytes; %llu checked, %llu used)",
                              out->size, static_cast<unsigned long long>(g_psave_states_ok_n),
                              static_cast<unsigned long long>(g_psave_states_used));
                } else {
                    g_psave_states_ok.store(false);
                    swlog("serialize: a vehicle state written on the pool DIFFERS from the game's own (%u vs %u bytes); world saves "
                          "write states one at a time again", p->stext.size, out->size);
                }
                free_buf(p->stext);
                return;
            }
            free_buf(*out);
            *out = p->stext;
            p->stext = Buf{};
            g_psave_states_used++;
            return;
        }
    }
    g_state_text_orig(body, a2, a3, out);
}

SavePrep* save_find(uint64_t vehicle)
{
    SaveBatch* b = tl_sbatch;
    if (!b) return nullptr;
    for (size_t k = 0; k < b->preps.size(); k++) {
        size_t i = (b->cursor + k) % b->preps.size();
        if (b->preps[i].vehicle == vehicle && b->preps[i].state != 2) {
            b->cursor = i + 1;
            return &b->preps[i];
        }
    }
    return nullptr;
}

// xml_detour, top-level calls inside a save: true = written already, skip the game's write.
bool save_xml(uint64_t a, uint64_t b, uint64_t d, uint64_t e)
{
    if (tl_save == 1) save_begin(a, b, d, e);
    if (tl_save != 2 || !g_psave_ok.load(std::memory_order_relaxed)) return false;
    SavePrep* p = save_find(e);
    if (!p || p->state != 1) return false;
    if (p->check && (p->text.size != p->text2.size || (p->text.size && memcmp(p->text.ptr, p->text2.ptr, p->text.size) != 0))) {
        if (++g_psave_unsettled <= 4)
            swlog("serialize: world save: a vehicle isn't written the same twice in a row (%u, %u bytes): not compared", p->text.size, p->text2.size);
        p->check = false;
    }
    free_buf(p->text2);
    if (p->check) {
        tl_scheck = p;
        tl_scheck_holder = a;
        return false;
    }
    tl_suse = p;
    tl_suse_holder = a;
    return true;
}

void save_end()
{
    SaveBatch* b = tl_sbatch;
    tl_sbatch = nullptr;
    tl_save = 0;
    tl_suse = tl_scheck = nullptr;
    if (!b) return;
    int left = 0;
    int sleft = 0;
    for (SavePrep& p : b->preps) {
        left += p.state == 1;
        sleft += p.sstate == 1 && b->sa2;
        free_buf(p.text);
        free_buf(p.text2);
        free_buf(p.stext);
        free_buf(p.stext2);
    }
    if (sleft) swlog("serialize: world save: %d prepared vehicle states were not asked for by the save's own loop", sleft);
    if (left) swlog("serialize: world save: %d prepared vehicles were not asked for by the save's own loop", left);
    delete b;
}

// Whether `bundle` is the one a pass begins with: the loop leaves its ring's head alone until all bundles were handled.
bool first_of_pass(const uint8_t* ring, const uint8_t* bundle)
{
    __try {
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), head = *reinterpret_cast<const uint32_t*>(ring + 12),
                       count = *reinterpret_cast<const uint32_t*>(ring + 16);
        return data && cap && count && bundle && data[head % cap] == bundle;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Vehicle requests spread over ticks (request_spread.h): a joining player's hundred don't stop the host for one long tick.
// [serialize] spread_requests=1, spread_ms=10 (what a tick's vehicle requests may take, about; on a host with long ticks up to a fifth of them).
bool g_spread_on = false, g_spread_ending = false; // ending: nothing is held back any more, what waits is still answered
request_spread::Spread g_spread;
request_spread::Pace g_spread_pace;
double g_spread_since = 0, g_spread_waited = 0; // when vehicle requests were last answered or none waited; how long ago that is
double g_spread_pass_ms = 0; // the vehicle requests of the running pass, so far, without waiting for the physics step (request_detour); nothing else the players ask for
uint64_t g_spread_passes = 0;
double g_spread_longest = 0;
double g_spread_log = 0;

// What a vehicle costs: by its components. Only a measure for the budget.
constexpr uint64_t kSizeUnknown = 8000; // until the first request has shown the world: rather a few vehicles too few
uint64_t vehicle_size_safe(uint32_t id)
{
    __try {
        const uint8_t* w = g_spread_world;
        if (!w || !g_lay.ring1 || !g_ring_off) return kSizeUnknown;
        const auto ring = [](const uint8_t* r, auto&& each) {
            const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(r);
            const uint32_t cap = *reinterpret_cast<const uint32_t*>(r + 8), head = *reinterpret_cast<const uint32_t*>(r + 12),
                           count = *reinterpret_cast<const uint32_t*>(r + 16);
            if (!data || !cap || count > cap || cap > 100000) return;
            for (uint32_t i = 0; i < count; i++)
                if (const uint8_t* e = data[(uint64_t(head) + i) % cap]; e && !each(e)) return;
        };
        const uint8_t* table = w + g_lay.ring1;
        if (*reinterpret_cast<const uint32_t*>(table + 16) > *reinterpret_cast<const uint32_t*>(table + 8)) return kSizeUnknown; // not a table
        const uint8_t* vehicle = nullptr;
        ring(table, [&](const uint8_t* e) {
            if (*reinterpret_cast<const uint32_t*>(e + 4) != id) return true;
            vehicle = *reinterpret_cast<const uint8_t* const*>(e + kEntryVehicle);
            return false;
        });
        uint64_t n = 0;
        if (vehicle)
            ring(vehicle, [&](const uint8_t* body) {
                n += *reinterpret_cast<const uint32_t*>(body + g_ring_off + 0x10);
                return true;
            });
        return vehicle ? request_spread::Pace::weight(n) : 0; // (none: the vehicle is gone, nothing is written)
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return kSizeUnknown;
    }
}
bool spread_pass(const uint8_t* bundles)
{
    const request_spread::Budget budget = g_spread_ending ? request_spread::Budget{UINT32_MAX, UINT64_MAX} : request_spread::Budget{64, g_spread_pace.budget(g_spread_waited)};
    return g_spread.pass(*reinterpret_cast<const request_spread::Ring*>(bundles), budget, &vehicle_size_safe,
                         [](size_t n) { return g_amalloc(n, 0x10); }, [](void* p) { g_free(p); });
}
int spread_pass_safe(const uint8_t* bundles)
{
    __try {
        return spread_pass(bundles) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
// At a pass's first bundle, before any of its requests is worked off. Update thread.
void spread_requests(const uint8_t* game)
{
    if (game != g_spread_game) g_spread.clear(), g_spread_game = game, g_spread_world = nullptr;
    if (g_spread.used) { // the pass before
        g_spread_pace.took(g_spread.used, g_spread_pass_ms);
        g_spread_longest = std::max(g_spread_longest, g_spread_pass_ms);
        g_spread_passes++;
    }
    g_spread_pass_ms = 0;
    const double t = now_ms();
    g_spread_waited = g_spread_since > 0 ? t - g_spread_since : 0;
    const int r = spread_pass_safe(game + g_req_ring);
    if (r <= 0) {
        if (!g_spread_ending)
            swlog("serialize: spread_requests: the players' requests don't look as expected (%s); answered all at once again, %zu waiting", r ? "a fault" : "a list",
                  g_spread.waiting());
        g_spread_ending = true; // a list: nothing was touched, and nobody asks a second time for what waits here
        if (r < 0) g_spread_on = false; // a fault: what is in which list isn't known any more
        return;
    }
    if (g_spread.used || !g_spread.waiting()) g_spread_since = t;
    if (g_spread_ending && !g_spread.waiting()) g_spread_on = false;
    if (t - g_spread_log < 30000) return;
    g_spread_log = t;
    if (g_spread.held_back) {
        swlog("serialize: spread_requests 30s: %llu vehicle requests held back for a later tick, %llu answered since, %zu waiting, %llu of players who left; "
              "%llu ticks with vehicle requests, the longest %.1f ms of them; %.2f ms for 1,000 components",
              static_cast<unsigned long long>(g_spread.held_back), static_cast<unsigned long long>(g_spread.put_back), g_spread.waiting(),
              static_cast<unsigned long long>(g_spread.lost), static_cast<unsigned long long>(g_spread_passes), g_spread_longest, g_spread_pace.each() * 1000);
        g_spread.held_back = g_spread.put_back = g_spread.lost = g_spread_passes = 0;
        g_spread_longest = 0;
    }
}

uint64_t __fastcall requests_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const uint8_t* prev = tl_bundle;
    tl_bundle = reinterpret_cast<const uint8_t*>(d);
    const uint8_t* prev_game = g_req_game;
    if (!prev) g_req_game = reinterpret_cast<const uint8_t*>(a);
    const bool first = !prev && a && g_req_ring && first_of_pass(g_req_game + g_req_ring, tl_bundle);
    g_pass_known |= first;
    if (first || (!prev && now_ms() - g_bundle_end > 2.0)) {
        g_pass++;
        g_check_taken = 0;
        share_clear();
        files_clear();
        states_clear();
        states_log();
        if (first && g_spread_on) spread_requests(g_req_game);
    }
    const bool half = share_on();
    if (half != g_share_half) {
        share_clear();
        states_clear();
    }
    g_share_half = half;
    const bool changes = half && d && bundle_changes_world(reinterpret_cast<const uint8_t*>(d));
    if (changes) {
        g_share_cl_changes += !g_share.empty();
        share_clear();
        states_clear(); // state_detour keeps nothing inside it either
    }
    const bool prev_changes = g_bundle_changes;
    g_bundle_changes = changes; // nothing kept or used inside it (review: [0x1b A, change A, 0x1b A])
    uint64_t r = g_requests_orig(a, b, c, d, e, f);
    g_bundle_changes = prev_changes;
    if (changes) share_clear();
    tl_bundle = prev;
    drop_batch();
    if (!prev) {
        log_asked();
        g_bundle_end = now_ms(); // after the logging: it isn't a gap between bundles
    }
    g_req_game = prev_game;
    return r;
}

uint64_t __fastcall text_detour(uint64_t holder, uint64_t out)
{
    if (SavePrep* p = tl_suse; p && holder == tl_suse_holder) { // a saved vehicle written on the pool: its text
        tl_suse = nullptr;
        Buf* o = reinterpret_cast<Buf*>(out);
        if (o->ptr) g_free(o->ptr);
        o->ptr = p->text.ptr;
        o->size = p->text.size;
        p->text = Buf{};
        p->state = 2;
        g_psave_used++;
        return 0;
    }
    if (SavePrep* p = tl_scheck; p && holder == tl_scheck_holder) { // the game's own write of a checked one
        tl_scheck = nullptr;
        uint64_t r = g_text_orig(holder, out);
        const Buf* o = reinterpret_cast<const Buf*>(out);
        bool same = o->size == p->text.size && (!o->size || memcmp(o->ptr, p->text.ptr, o->size) == 0);
        if (same) {
            ++g_psave_checks_ok;
            swlog("serialize: saved vehicle written in parallel matches the game's own (%u bytes; %llu checked, %llu used)", o->size,
                  static_cast<unsigned long long>(g_psave_checks_ok), static_cast<unsigned long long>(g_psave_used));
        } else {
            g_psave_ok.store(false);
            swlog("serialize: saved vehicle written in parallel DIFFERS from the game's own (%u vs %u bytes); world saves write "
                  "their vehicles one at a time again", p->text.size, o->size);
        }
        free_buf(p->text);
        p->state = 2;
        return r;
    }
    if (tl_use && tl_phase == 1) {
        tl_phase = 2;
        return 0;
    }
    return g_text_orig(holder, out);
}

uint64_t __fastcall pack_detour(uint64_t in, uint64_t out)
{
    if (Prep* p = tl_use; p && tl_phase == 2) {
        tl_phase = 3;
        Buf* o = reinterpret_cast<Buf*>(out);
        free_buf(*o);
        *o = p->packed;
        p->packed = Buf{};
        return 0;
    }
    if (Prep* p = tl_check; p && !tl_checked) {
        tl_checked = true;
        const Buf* i = reinterpret_cast<const Buf*>(in);
        bool same = i->size == p->text.size && (!i->size || memcmp(i->ptr, p->text.ptr, i->size) == 0);
        if (same && p->split) {
            ++g_checks_ok;
            swlog("serialize: vehicle with a body written in chunks matches the game's own (%u bytes; %llu checked)", i->size,
                  static_cast<unsigned long long>(g_checks_ok));
        } else if (same) {
            if (++g_checks_ok <= 8 || g_checks_ok % 64 == 0)
                swlog("serialize: vehicle written in parallel matches the game's own (%u bytes; %llu checked, %llu used)", i->size,
                      static_cast<unsigned long long>(g_checks_ok), static_cast<unsigned long long>(g_used));
        } else if (p->shared) {
            g_share_ok.store(false);
            share_clear();
            swlog("serialize: share_tick: a vehicle reply shared in a request pass DIFFERS from the game's own (%u vs %u "
                  "bytes); sharing off", p->text.size, i->size);
        } else {
            g_par_ok.store(false);
            share_clear(); // the same write may wait there for the next player
            if (p->split) g_split_ok.store(false);
            g_text_ok.store(false); // which of the two it was isn't known
            swlog("serialize: vehicle written in parallel%s DIFFERS from the game's own (%u vs %u bytes); vehicle requests one at "
                  "a time again",
                  p->split ? " (a body in chunks)" : "", p->text.size, i->size);
        }
    }
    return g_pack_orig(in, out);
}

constexpr uint16_t W = 0x100; // any byte
const uint16_t kLookups[] = {0x4C, 0x8B, 0x11, 0x45, 0x8B, 0x5E, 0x10, 0x45, 0x8B, 0xC4, 0x45, 0x8B, 0x8A, W,    W,    W,    W,
                             0x0F, 0x1F, 0x40, 0x00, 0x45, 0x3B, 0xC1, 0x74, 0x2D, 0x41, 0x8B, 0x82, W,    W,    W,    W,
                             0x41, 0x03, 0xC0, 0x33, 0xD2, 0x41, 0xF7, 0xB2, W,    W,    W,    W,    0x49, 0x8B, 0x82, W,
                             W,    W,    W,    0x48, 0x8B, 0x1C, 0xD0, 0x48, 0x89, 0x5D, 0x48, 0x44, 0x39, 0x5B, 0x04, 0x74,
                             0x0C, 0x41, 0xFF, 0xC0, 0xEB, 0xCE, 0x49, 0x8B, 0xDC, 0x48, 0x89, 0x5D, 0x48, 0x45, 0x8B, 0xC4,
                             0x45, 0x8B, 0x4A, W,    0x45, 0x3B, 0xC1, 0x74, 0x24, 0x41, 0x8B, 0x42, W,    0x41, 0x03, 0xC0,
                             0x33, 0xD2, 0x41, 0xF7, 0x72, W,    0x49, 0x8B, 0x42, W,    0x48, 0x8B, 0x04, 0xD0, 0x48, 0x89,
                             0x45, 0x50, 0x44, 0x39, 0x58, 0x04};
const uint16_t kWrite[] = {0x4C, 0x89, 0x65, 0x20, 0x44, 0x89, 0x65, 0x28, 0x4C, 0x89, 0x65, 0x30, 0x4C, 0x89, 0x65, 0x38, 0x44, 0x89,
                           0x65, 0x40, 0xC6, 0x45, 0x44, 0x01, 0xB9, 0xA0, 0x04, 0x00, 0x00, 0xE8, W,    W,    W,    W,    0x48, 0x89,
                           0x85, 0x90, 0x00, 0x00, 0x00, 0x0F, 0xB6, 0x55, 0x44, 0x48, 0x8B, 0xC8, 0xE8, W,    W,    W,    W,    0x90,
                           0x48, 0x8B, 0xD0, 0x48, 0x8D, 0x4D, 0x38, 0xE8, W,    W,    W,    W,    0x90, 0x48, 0x8B, 0x07, 0x48, 0x8D,
                           0x88, W,    W,    W,    W,    0x48, 0x05, W,    W,    W,    W,    0x48, 0x89, 0x45, 0x78, 0x48, 0x89, 0x8D,
                           0x80, 0x00, 0x00, 0x00, 0xC7, 0x85, 0x88, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x43, 0x08,
                           0x4D, 0x8B, 0xC4, 0x44, 0x39, 0x65, 0x40, 0x4C, 0x0F, 0x44, 0x45, 0x38, 0x48, 0x89, 0x44, 0x24, 0x20, 0x4C,
                           0x8D, 0x0D, W,    W,    W,    W,    0x48, 0x8D, 0x55, 0x78, 0x48, 0x8D, 0x4D, 0x20, 0xE8, W,    W,    W,
                           W,    0x4C, 0x89, 0x65, 0xF8, 0x44, 0x89, 0x65, 0x00, 0x48, 0x8D, 0x55, 0xF8, 0x48, 0x8D, 0x4D, 0x20, 0xE8,
                           W,    W,    W,    W,    0x4C, 0x89, 0x65, 0x98, 0x44, 0x89, 0x65, 0xA0, 0x48, 0x8D, 0x55, 0x98, 0x48, 0x8D,
                           0x4D, 0xF8, 0xE8, W,    W,    W,    W};

template <size_t N> const uint8_t* find_unique(const uint8_t* from, const uint8_t* end, const uint16_t (&pat)[N])
{
    const uint8_t* found = nullptr;
    for (const uint8_t* p = from; p + N <= end; p++) {
        size_t i = 0;
        while (i < N && (pat[i] == W || p[i] == pat[i])) i++;
        if (i < N) continue;
        if (found) return nullptr; // not unique
        found = p;
    }
    return found;
}

size_t requests_ring_in(const uint8_t* lo, const uint8_t* hi, uintptr_t handler)
{
    const uint16_t pat[] = {0x8B, 0x83, W,    W,    W,    W,    0x41, 0x03, 0xC6, 0x33, 0xD2, 0xF7, 0xB3, W,    W,    W,
                            W,    0x48, 0x8B, 0x83, W,    W,    W,    W,    0x4C, 0x89, 0x7C, 0x24, 0x20, 0x4C, 0x8B, 0x0C,
                            0xD0, 0x4C, 0x8B, 0xC7, 0x48, 0x8B, 0xD6, 0x48, 0x8B, 0xCB, 0xE8, W,    W,    W,    W,    0x41,
                            0xFF, 0xC6, 0x44, 0x3B, 0xB3, W,    W,    W,    W};
    if (!handler || !lo) return 0;
    __try {
        const uint8_t* at = find_unique(lo, hi, pat);
        if (!at) return 0;
        uint32_t head, cap, data, count;
        int32_t rel;
        memcpy(&head, at + 2, 4), memcpy(&cap, at + 13, 4), memcpy(&data, at + 20, 4), memcpy(&rel, at + 43, 4),
            memcpy(&count, at + 53, 4);
        if (reinterpret_cast<uintptr_t>(at + 47) + rel != handler) return 0;
        if (head != data + 0xc || cap != data + 8 || count != data + 0x10 || data < 0x1000) return 0;
        return data;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool text_section(const uint8_t*& lo, const uint8_t*& hi)
{
    __try {
        const uintptr_t base = game_base();
        if (!base) return false;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
            if (memcmp(sec[i].Name, ".text", 6) != 0) continue;
            lo = reinterpret_cast<const uint8_t*>(base + sec[i].VirtualAddress);
            hi = lo + sec[i].Misc.VirtualSize;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

size_t requests_ring(uintptr_t handler)
{
    const uint8_t *lo = nullptr, *hi = nullptr;
    return text_section(lo, hi) ? requests_ring_in(lo, hi, handler) : 0;
}

// share_states: the places in the game's code that show the objects it reads are laid out as above, each there exactly once.
bool state_code_in(const uint8_t* lo, const uint8_t* hi)
{
    // The byte stream being made: owner, position, bytes left, writing or not.
    const uint16_t stream[] = {0x44, 0x0F, 0xB6, 0x43, offsetof(Holder, flag), 0x48, 0x89, 0x18, 0x48, 0x8B, 0x0B, 0x48, 0x89,
                               0x48, offsetof(ByteStream, at), 0x8B, 0x4B, offsetof(Holder, n), 0x89, 0x48,
                               offsetof(ByteStream, left), 0x44, 0x88, 0x40, offsetof(ByteStream, writing)};
    // The whole function that makes the writer's context: two pointers, what to write, and nothing else (a player, say).
    const uint16_t context[] = {0x48, 0x89, 0x11, 0x4C, 0x89, 0x41, offsetof(WriteCtx, b), 0x41, 0x8B, 0x01, 0x89, 0x41,
                                offsetof(WriteCtx, five), 0x48, 0x8B, 0xC1, 0xC3};
    // A vehicle looked up by its id and used only when it has finished loading.
    const uint16_t loaded[] = {0x44, 0x39, 0x42, 0x04, 0x74, 0x05, 0x41, 0xFF, 0xC2, 0xEB, 0xD4, 0x83, 0x7A, kEntryState,
                               kEntryLoaded, 0x75, W, 0x48, 0x8B, 0x4A, kEntryVehicle, 0x48, 0x85, 0xC9, 0x74, W, 0x83, 0x79,
                               0x10, 0x00, 0x76, W, 0x80, 0x3A, 0x00};
    __try {
        return lo && find_unique(lo, hi, stream) && find_unique(lo, hi, context) && find_unique(lo, hi, loaded);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

size_t write_loop_ring(uintptr_t fn, uintptr_t end)
{
    const uint16_t read[] = {0x8B, 0x87, W, W, W, W, 0x41, 0x03, 0xC4, 0x33, 0xD2, 0xF7, 0xB7, W, W, W, W, 0x48, 0x8B, 0x87, W, W, W, W};
    const uint16_t count[] = {0x44, 0x3B, 0xA7, W, W, W, W};
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(fn);
        const auto* e = reinterpret_cast<const uint8_t*>(end);
        uint32_t data = 0;
        int reads = 0;
        for (const uint8_t* p = b; p + std::size(read) <= e; p++) {
            size_t i = 0;
            while (i < std::size(read) && (read[i] == W || p[i] == read[i])) i++;
            if (i < std::size(read)) continue;
            uint32_t head, cap, d;
            memcpy(&head, p + 2, 4), memcpy(&cap, p + 13, 4), memcpy(&d, p + 20, 4);
            if (head != d + 0xc || cap != d + 8 || (reads && d != data)) return 0;
            data = d;
            reads++;
        }
        const uint8_t* c = find_unique(b, e, count);
        uint32_t n = 0;
        if (c) memcpy(&n, c + 3, 4);
        if (!reads || !c || n != data + 0x10 || data < 0x100 || data + 0x18 > kFakeBody) return 0;
        return data;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

const uint8_t* find_maker(uintptr_t fn, uintptr_t end)
{
    const uint16_t steps[] = {0x8B, 0x97, W, W, W, W, 0x4C, 0x8B, 0x7D, W, 0x49, 0x8B, 0xCF, 0xE8, W, W, W, W, 0x4C, 0x8B, 0xF0, 0x48, 0x85, 0xC0, 0x74, W,
                              0x8B, 0x45, W, 0x41, 0x89, 0x46, 0x10, 0x41, 0x8B, 0x8F, W, W, W, W, 0x41, 0x89, 0x8E, 0x80, 0, 0, 0, 0x49, 0x8B, 0x0E,
                              0x4C, 0x8B, 0x51, 0x08, 0x48, 0x8B, 0xD7, 0x49, 0x8B, 0xCE, 0x41, 0xFF, 0xD2, 0x49, 0x8B, 0x0E, 0x4C, 0x8B, 0x91, 0x60, 0x02,
                              0, 0, 0x4C, 0x8B, 0xCB, 0x4C, 0x8B, 0x45, W, 0x48, 0x8B, 0x55, W, 0x49, 0x8B, 0xCE, 0x41, 0xFF, 0xD2, 0x49, 0x8B, 0x06, 0x49,
                              0x8B, 0xCE, 0xFF, 0x50, 0x18, 0x49, 0x8B, 0xCE, 0xE8, W, W, W, W, 0x4C, 0x8B, 0xC7, 0x49, 0x8B, 0xD6, 0x49, 0x8B, 0xCF, 0xE8};
    __try {
        const uint8_t* at = find_unique(reinterpret_cast<const uint8_t*>(fn), reinterpret_cast<const uint8_t*>(end), steps);
        return at ? save_files::call_target(at + 13) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool plain_classes(uintptr_t block, uintptr_t basic)
{
    if (!block || !basic) return false;
    const auto *a = reinterpret_cast<const uintptr_t*>(block), *b = reinterpret_cast<const uintptr_t*>(basic);
    __try {
        for (const int slot : {1, 3, 76, 80})
            if (!a[slot] || a[slot] != b[slot]) return false;
        const auto* empty = reinterpret_cast<const uint8_t*>(a[3]);
        return empty[0] == 0xC3 || (empty[0] == 0xC2 && !empty[1] && !empty[2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t compact_printer(const uint8_t* fn, const uint8_t* end, uintptr_t xml)
{
    // Check the writer's compact-output path and both calls before using its formatter.
    const uint16_t path[] = {0xe8, W, W, W, W, 0x8b, 0x45, 0xf8, 0x85, 0xc0, 0x75, 0x1a,
                             0x89, 0x74, 0x24, 0x20, 0x44, 0x8d, 0x4e, 0x01, 0x4c, 0x8b, 0x45, 0xf0,
                             0x48, 0x8b, 0xd7, 0x48, 0x8d, 0x4d, 0x18, 0xe8, W, W, W, W};
    if (!fn || !end || end <= fn || !xml) return 0;
    const auto* at = find_unique(fn, end, path);
    return at && bullet_rtti::rel32_target(reinterpret_cast<uintptr_t>(at)) == xml ? bullet_rtti::rel32_target(reinterpret_cast<uintptr_t>(at + 31)) : 0;
}


bool bind_request_printer(uintptr_t text, uintptr_t printer)
{
    if (!text || !printer || !bullet_rtti::function_start(text) ||
        bullet_rtti::function_end(text) != text + 0x173 ||
        !bullet_rtti::function_start(printer))
        return false;
    const auto* code = reinterpret_cast<const uint8_t*>(text);
    // Empty native string, followed by the document formatter with formatting enabled and depth zero.
    if (memcmp(code + 0x1b, "\x8b\x41\x20\x85\xc0\x0f\x85\xe4\0\0\0\x33\xdb"
                           "\x48\x89\x5c\x24\x30\x48\x89\x5c\x24\x38\x48\x8d\x4c\x24\x30\xe8", 29) ||
        memcmp(code + 0x3c, "\x90\x41\x8b\x46\x20\x85\xc0\x75\x1c\x89\x5c\x24\x20\x45\x33\xc9"
                           "\x4d\x8b\x46\x18\x48\x8d\x54\x24\x30\x48\x8d\x4c\x24\x50\xe8", 31) ||
        memcmp(code + 0xaa, "\x8b\x74\x24\x38\x8b\x47\x08\x3b\xc6", 9) ||
        bullet_rtti::rel32_target(text + 0x5a) != printer)
        return false;
    const auto init = bullet_rtti::rel32_target(text + 0x37);
    if (!init || !bullet_rtti::function_start(init)) return false;
    g_init_request_xml = reinterpret_cast<StringInit_t>(init);
    g_print_request_xml = reinterpret_cast<PrintXml_t>(printer);
    return true;
}

bool install_string_capacity()
{
    const auto fn = game_live_if_mapped(kStringCapacity);
    if (!fn || !bullet_rtti::function_start(fn) || bullet_rtti::function_end(fn) != fn + 0x67)
        return false;
    const auto* code = reinterpret_cast<const uint8_t*>(fn);
    if (memcmp(code, "\x48\x89\x5c\x24\x08\x57\x48\x83\xec\x20\xbb\x20\0\0\0\x48\x8b\xf9"
                     "\x3b\xd3\x76\x06\x03\xdb\x3b\xda\x72\xfa\x3b\x59\x0c\x74\x3b", 33) ||
        memcmp(code + 0x5c, "\x48\x8b\x5c\x24\x30\x48\x83\xc4\x20\x5f\xc3", 11))
        return false;
    return hook_game(kStringCapacity, reinterpret_cast<void*>(&string_capacity_detour),
                     reinterpret_cast<void**>(&g_orig_string_capacity));
}

uintptr_t spawn_inflate_target(const uint8_t* fn, const uint8_t* end)
{
    // The workbench upload uses the same zlib decoder as the vehicle load path. Find its call
    // from the input size and pointer adjustments for the game's four-byte length prefix.
    const uint16_t call[] = {0x41, 0x83, 0xe9, 0x04, 0x4d, 0x8b, 0x86, 0xa0, 0, 0, 0, 0x49, 0x83, 0xc0, 0x04,
                             0x48, 0x8d, 0x54, 0x24, 0x58, 0x48, 0x8b, 0xc8, 0xe8, W, W, W, W, 0x85, 0xc0, 0x74, W};
    if (!fn || !end || end <= fn) return 0;
    const auto* at = find_unique(fn, end, call);
    return at ? bullet_rtti::rel32_target(reinterpret_cast<uintptr_t>(at + 23)) : 0;
}

bool install_inflate()
{
    const auto spawn = game_live_if_mapped(kSpawnTick);
    if (!spawn) return false;
    const auto target = spawn_inflate_target(reinterpret_cast<const uint8_t*>(spawn),
                                              reinterpret_cast<const uint8_t*>(bullet_rtti::function_end(spawn)));
    const uint8_t prologue[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x7c, 0x24, 0x10, 0x55, 0x48,
                                0x8b, 0xec, 0x48, 0x81, 0xec, 0x80, 0, 0, 0, 0x33, 0xdb, 0x44, 0x89, 0x4d, 0xa8};
    if (!target || !bullet_rtti::function_start(target) ||
        memcmp(reinterpret_cast<const void*>(target), prologue, sizeof(prologue)) != 0)
        return false;
    return hook_address(target, reinterpret_cast<void*>(&inflate_detour), reinterpret_cast<void**>(&g_inflate_orig));
}

template <size_t N> int wild_values(const uint8_t* at, const uint16_t (&pat)[N], uintptr_t* out, int max)
{
    int k = 0;
    for (size_t i = 0; i < N && k < max;) {
        if (pat[i] != W) {
            i++;
            continue;
        }
        size_t n = 0;
        while (i + n < N && pat[i + n] == W) n++;
        if (n == 1) {
            out[k++] = at[i];
        } else {
            int32_t d;
            memcpy(&d, at + i, 4);
            bool rel = pat[i - 1] == 0xE8 || (i >= 3 && pat[i - 3] == 0x4C && pat[i - 2] == 0x8D && pat[i - 1] == 0x0D);
            out[k++] = rel ? reinterpret_cast<uintptr_t>(at + i + 4) + d : static_cast<uint32_t>(d);
        }
        i += n;
    }
    return k;
}

// fn = the live handler; xml / text / pack = where its three calls must go.
const char* parse_layout(const uint8_t* fn, uintptr_t xml, uintptr_t text, uintptr_t pack, Layout& lay)
{
    const uint8_t* a = find_unique(fn + 0x10, fn + 0x300, kLookups);
    const uint8_t* b = find_unique(fn + 0x10, fn + 0x300, kWrite);
    if (!a || !b) return "handler code not recognised";
    uintptr_t l[8], w[9];
    if (wild_values(a, kLookups, l, 8) != 8 || l[0] != l[3] + 16 || l[1] != l[3] + 12 || l[2] != l[3] + 8 || l[4] != l[7] + 16 ||
        l[5] != l[7] + 12 || l[6] != l[7] + 8)
        return "vehicle lookups not as expected";
    // write: new, document constructor, holder reset, ctx_b, ctx_a, name, XML, text, pack
    if (wild_values(b, kWrite, w, 9) != 9 || w[6] != xml || w[7] != text || w[8] != pack)
        return "the handler's XML / text / pack calls not as expected";
    lay.ring1 = l[3];
    lay.ring2 = l[7];
    lay.fnew = reinterpret_cast<New_t>(w[0]);
    lay.ctor = reinterpret_cast<DocCtor_t>(w[1]);
    lay.reset = reinterpret_cast<Reset_t>(w[2]);
    lay.ctx_b = w[3];
    lay.ctx_a = w[4];
    lay.name = reinterpret_cast<const void*>(w[5]);
    return nullptr;
}

const char* parse_server_layout(const uint8_t* fn, uintptr_t xml, uintptr_t text, uintptr_t pack, Layout& lay)
{
    const uint16_t ring1[]={0x45,0x8b,0x8a,W,W,W,W};
    const uint16_t ring1_tail[]={0x41,0x8b,0x82,W,W,W,W,0x41,0x03,0xc0,0x33,0xd2,0x41,0xf7,0xb2,W,W,W,W,0x49,0x8b,0x82,W,W,W,W};
    const uint16_t ring2[]={0x45,0x8b,0x4a,W,0x45,0x3b,0xc1,0x74,W,0x41,0x8b,0x42,W,0x41,0x03,0xc0,0x33,0xd2,0x41,0xf7,0x72,W,0x49,0x8b,0x42,W};
    const uint16_t make[]={0xb9,0xa0,0x04,0,0,0xe8,W,W,W,W,0x48,0x89,0x85,W,W,W,W,0x0f,0xb6,0x55,W,0x48,0x8b,0xc8,0xe8,W,W,W,W,0x90,0x48,0x8b,0xd0,0x48,0x8d,0x4d,W,0xe8,W,W,W,W,0x90};
    const uint16_t context[]={0x48,0x8d,0x88,W,W,W,W,0x48,0x05,W,W,W,W};
    const uint16_t write[]={0x4c,0x8d,0x0d,W,W,W,W,0x48,0x8d,0x55,W,0x48,0x8d,0x4d,W,0xe8,W,W,W,W};
    const uint8_t* end=fn+0x300;
    const auto* a=find_unique(fn+0x10,end,ring1);
    const auto* b=find_unique(fn+0x10,end,ring1_tail);
    const auto* c=find_unique(fn+0x10,end,ring2);
    const auto* d=find_unique(fn+0x10,end,make);
    const auto* e=find_unique(fn+0x10,end,context);
    const auto* f=find_unique(fn+0x10,end,write);
    if(!a||!b||!c||!d||!e||!f) return "server handler code not recognised";
    uintptr_t av[1],bv[3],cv[5],dv[6],ev[2],fv[4];
    if(wild_values(a,ring1,av,1)!=1||wild_values(b,ring1_tail,bv,3)!=3||wild_values(c,ring2,cv,5)!=5||
       wild_values(d,make,dv,6)!=6||wild_values(e,context,ev,2)!=2||wild_values(f,write,fv,4)!=4)
        return "server handler operands incomplete";
    if(av[0]!=bv[2]+16||bv[0]!=bv[2]+12||bv[1]!=bv[2]+8||
       cv[0]!=cv[4]+16||cv[2]!=cv[4]+12||cv[3]!=cv[4]+8||fv[3]!=xml||
       dv[2]!=fv[2]+0x24||dv[4]!=fv[2]+0x18||fv[1]!=0x78)
        return "server handler holder / rings differ";
    uintptr_t last= reinterpret_cast<uintptr_t>(f+sizeof(write)/sizeof(write[0]));
    for(uintptr_t target:{text,pack}) {
        uintptr_t found=0;
        for(uintptr_t p=last;p+5<=reinterpret_cast<uintptr_t>(end);p++) {
            if(*reinterpret_cast<const uint8_t*>(p)!=0xe8||bullet_rtti::rel32_target(p)!=target) continue;
            if(found) return "server writer calls not unique";
            found=p;
        }
        if(!found) return "server writer calls differ";
        last=found+5;
    }
    lay.ring1=bv[2];lay.ring2=cv[4];lay.ctx_a=ev[1];lay.ctx_b=ev[0];
    lay.fnew=reinterpret_cast<New_t>(dv[0]);lay.ctor=reinterpret_cast<DocCtor_t>(dv[3]);
    lay.reset=reinterpret_cast<Reset_t>(dv[5]);lay.name=reinterpret_cast<const void*>(fv[0]);
    return nullptr;
}

const char* read_layout()
{
    __try {
        return dedicated_server() ? parse_server_layout(game_ptr<const uint8_t*>(kVehicleRequest), game_live(kWriteXml), game_live(kDocText), game_live(kPack), g_lay) :
            parse_layout(game_ptr<const uint8_t*>(kVehicleRequest), game_live(kWriteXml), game_live(kDocText), game_live(kPack), g_lay);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "handler code unreadable";
    }
}

SizedDelete_t holder_delete(uintptr_t handler)
{
    const uintptr_t end=bullet_rtti::function_end(handler);
    uintptr_t found=0;
    unsigned count=0;
    for(uintptr_t at=handler;end&&(at=bullet_rtti::find_bytes(at,end,"48 85 C9 74 ?? BA 18 00 00 00 E8"));at++) {
        const uintptr_t target=bullet_rtti::rel32_target(at+10);
        if(!bullet_rtti::executable(target)||(found&&found!=target)) return nullptr;
        found=target;++count;
    }
    return count>=2?reinterpret_cast<SizedDelete_t>(found):nullptr;
}

// ---- episodes ----

void report(const char* what, double total)
{
    const Episode& e = tl_ep;
    if (total < g_log_ms) return;
    uint32_t slabs = 0;
    uint64_t blocks = 0;
    rp_serialize_pool_stats(&slabs, &blocks);
    swlog("serialize: %s %.1f ms = XML %.1f (%d bodies, slowest %.1f) + state %.1f + compress %.1f (%d x, %.1f MB -> %.2f MB, %s) + rest %.1f  [heap %s%s; pool %u slabs, %llu blocks live]",
          what, total, e.xml, e.bodies, e.body_max, e.state, e.compress, e.compresses, e.in / 1048576.0, e.out / 1048576.0,
          g_fast_compress && g_fast_ok.load() ? "libdeflate" : "game", total - e.xml - e.state - e.compress - e.verify,
          g_private_heap && rp_serialize_heap_ready() ? "private pool" : "shared", e.verify > 0 ? ", incl. compression self-check" : "",
          slabs, static_cast<unsigned long long>(blocks));
    if (e.built)
        swlog("serialize: ... of it %.1f ms for %d components built on up to %d threads; %u that aren't plain hull one at a time: %.1f ms of "
              "work, threads waited %.1f ms for each other", e.build, e.built, g_split_threads + 1, g_part_others.exchange(0),
              g_part_held.exchange(0) * g_tick_ms, g_part_waited.exchange(0) * g_tick_ms);
}

uint64_t run_episode(Fn6 orig, const char* what, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (tl_outer++ != 0) {
        uint64_t r = orig(a, b, c, d, e, f);
        tl_outer--;
        return r;
    }
    tl_ep = Episode{};
    double t0 = now_ms();
    uint64_t r = orig(a, b, c, d, e, f);
    report(what, now_ms() - t0);
    tl_outer--;
    return r;
}

uint64_t __fastcall xml_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (tl_use && tl_phase == 0) { // written on the pool already: the game's own call skips it
        tl_phase = 1;
        return 0;
    }
    if (tl_save && tl_xml == 0 && save_xml(a, b, d, e)) return 0; // a saved vehicle written on the pool already
    if (tl_addon_spawn && spawn_write(a, b, c, d, e)) return 0; // nobody looks at a result
    return run_writer(g_xml_orig, tl_xml, &Episode::xml, a, b, c, d, e, f);
}

// e = the request (the handler's 5th argument)
uint64_t __fastcall request_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const uint8_t* req = reinterpret_cast<const uint8_t*>(e);
    const double began = now_ms(), waited = g_step_wait_ms;
    Prep* p = nullptr;
    if (g_par && g_par_ok.load(std::memory_order_relaxed) && tl_bundle && tl_outer == 0 && a && req) {
        p = find_prep(req);
        if (!p) {
            prepare_batch(reinterpret_cast<const uint8_t*>(a), req);
            p = find_prep(req);
        }
        if (p && p->state == 1) {
            if (p->check) {
                tl_check = p;
            } else {
                tl_use = p;
                tl_phase = 0;
            }
        }
    }
    double t0 = now_ms();
    uint32_t vehicle = req ? request_vehicle_safe(req) : 0;
    const bool in_reply = tl_reply;
    tl_reply = tl_bundle != nullptr;
    uint64_t r = run_episode(g_request_orig,
                             tl_use ? "vehicle data for a player (request 0x1b, written in parallel)" : "vehicle data for a player (request 0x1b)",
                             a, b, c, d, e, f);
    tl_reply = in_reply;
    double ms = now_ms() - t0;
    if (p && tl_use == p) ms += p->ms; // written on the pool before this call
    tl_asked.push_back(Asked{vehicle, ms});
    if (!tl_bundle) log_asked(); // a request outside a bundle
    if (p) finish(p);
    if (tl_bundle) g_spread_pass_ms += now_ms() - began - (g_step_wait_ms - waited);
    return r;
}

uint64_t __fastcall spawn_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const bool prev = tl_workbench_spawn;
    tl_workbench_spawn = g_file_xml_orig != nullptr;
    const bool build = std::exchange(tl_build, true), files = save_files_spawn(true);
    const auto r = run_episode(g_spawn_orig, "vehicle spawn (workbench, FUN_140782110)", a, b, c, d, e, f);
    save_files_spawn(files);
    tl_build = build;
    tl_workbench_spawn = prev;
    return r;
}

uint64_t __fastcall save_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const bool batch = tl_outer == 0 && g_psave && g_psave_ok.load(std::memory_order_relaxed);
    if (batch) tl_save = 1;
    save_files_begin(a);
    save_arriving_begin(a);
    save_addons_begin(a);
    uint64_t r = run_episode(g_save_orig, batch ? "world save (vehicles in parallel)" : "world save", a, b, c, d, e, f);
    save_addons_end();
    save_arriving_end();
    save_files_end(a);
    if (batch) save_end();
    return r;
}

uintptr_t live_printer()
{
    const uintptr_t writer = game_live_if_mapped(kVehicleFileXml), end = writer ? bullet_rtti::function_end(writer) : 0;
    const uintptr_t printer = end ? compact_printer(reinterpret_cast<const uint8_t*>(writer), reinterpret_cast<const uint8_t*>(end), game_live_if_mapped(kWriteXml)) : 0;
    return printer && bullet_rtti::function_start(printer) ? printer : 0;
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_private_heap = GetPrivateProfileIntW(L"serialize", L"private_heap", 1, ini) != 0;
    g_fast_compress = GetPrivateProfileIntW(L"serialize", L"fast_compress", 1, ini) != 0;
    g_level = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"serialize", L"level", 6, ini)), 1, 12);
    g_verify_left = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"verify_calls", 64, ini));
    g_log_ms = GetPrivateProfileIntW(L"serialize", L"log_ms", 20, ini);
    g_par = GetPrivateProfileIntW(L"serialize", L"parallel_requests", 1, ini) != 0;
    g_share_mode = static_cast<int>(GetPrivateProfileIntW(L"host", L"share_tick", GetPrivateProfileIntW(L"serialize", L"share_tick", 1, ini), ini));
    g_share_period_s = GetPrivateProfileIntW(L"serialize", L"share_tick_period_s", 60, ini);
    g_share_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"share_check", 8, ini));
    g_share_check_every = GetPrivateProfileIntW(L"serialize", L"share_check_every", 256, ini);
    g_prefetch = GetPrivateProfileIntW(L"serialize", L"share_prefetch", 1, ini) != 0;
    g_psave_states = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"parallel_save_states", fast_saves(ini), ini));
    g_psave_states_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"save_states_check", 6, ini));
    {
        wchar_t kinds[128] = L"";
        if (GetPrivateProfileStringW(L"serialize", L"share_read_only_kinds", L"", kinds, 128, ini) && kinds[0]) {
            g_share_read_only = Kinds{0}; // "none": every other kind clears
            for (wchar_t* t = kinds; *t;) {
                wchar_t* end = nullptr;
                const unsigned long k = wcstoul(t, &end, 16);
                if (end == t) break;
                if (k != kVehicleData) g_share_read_only.add(k);
                t = *end ? end + 1 : end;
            }
        }
    }
    g_check_left = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"parallel_check", 8, ini));
    g_check_every = GetPrivateProfileIntW(L"serialize", L"parallel_check_every", 0, ini);
    g_check_parts = GetPrivateProfileIntW(L"serialize", L"check_parts", 3000, ini);
    g_split = GetPrivateProfileIntW(L"serialize", L"split_components", 1, ini) != 0;
    g_split_min = std::max(2u, static_cast<uint32_t>(GetPrivateProfileIntW(L"serialize", L"split_min", 600, ini)));
    g_split_finer = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"serialize", L"split_finer", 3, ini)), 1, 8);
    g_split_chunk = std::max(1u, static_cast<uint32_t>(GetPrivateProfileIntW(L"serialize", L"split_chunk", 200, ini)));
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_tick_ms = 1000.0 / static_cast<double>(f.QuadPart);

    // Each wrapper stands alone (a writer's private heap, the compressor, an episode's timing). On a dedicated server one
    // whose function the server data doesn't map yet is left off (logged and counted: "not ported yet"), the rest run.
    const bool server = dedicated_server();
    auto hook = [&](uintptr_t a, void* detour, void** orig) {
        if (server && !game_live_if_mapped(a)) {
            game_live(a); // logs and counts the miss; left off
            return true;
        }
        return hook_game(a, detour, orig);
    };
    bool ok = hook(kWriteXml, reinterpret_cast<void*>(&xml_detour), reinterpret_cast<void**>(&g_xml_orig)) &&
              hook_game_wrap(kWriteState, reinterpret_cast<void*>(&state_detour), reinterpret_cast<void**>(&g_state_orig)) &&
              hook(kVehicleRequest, reinterpret_cast<void*>(&request_detour), reinterpret_cast<void**>(&g_request_orig)) &&
              hook(kWorldSave, reinterpret_cast<void*>(&save_detour), reinterpret_cast<void**>(&g_save_orig)) &&
              hook(kSpawnTick, reinterpret_cast<void*>(&spawn_detour), reinterpret_cast<void**>(&g_spawn_orig)) &&
              hook(kCompress, reinterpret_cast<void*>(&compress_detour), reinterpret_cast<void**>(&g_compress_orig)) &&
              hook(kWriteBody, reinterpret_cast<void*>(&body_detour), reinterpret_cast<void**>(&g_body_orig));
    if (!ok) return false;
    if (GetPrivateProfileIntW(L"serialize", L"fast_inflate", 1, ini) != 0) {
        swlog("serialize: vehicle decompression %s", install_inflate() ? "uses libdeflate for complete streams" :
                                                                       "uses the game's decoder (fast path unavailable)");
    }
    swlog("serialize: private heap %s, compression %s (level %d, first %d checked), logging calls >= %.0f ms",
          g_private_heap ? "on" : "off", g_fast_compress ? "libdeflate" : "game (miniz)", g_level, g_verify_left.load(), g_log_ms);
    if (!g_par) {
        swlog("serialize: vehicle requests in parallel off in settings.ini");
        return true;
    }
    if (server && (!g_request_orig || !game_live_if_mapped(kRequests) || !game_live_if_mapped(kDocText) || !game_live_if_mapped(kPack) ||
                   !game_live_if_mapped(kAlignedFree))) {
        g_par = false;
        swlog("serialize: vehicle requests in parallel not ported to dedicated servers yet");
        return true;
    }
    g_sized_delete = server ? holder_delete(game_live(kVehicleRequest)) : game_ptr<SizedDelete_t>(kSizedDelete);
    g_free = game_ptr<Free_t>(kAlignedFree);
    const char* why = g_sized_delete ? read_layout() : "document holder deallocator not recognised";
    const bool direct_text = !why && bind_request_printer(game_live_if_mapped(kDocText), game_live_if_mapped(kPrintXml));
    if (!why && !(hook_game(kRequests, reinterpret_cast<void*>(&requests_detour), reinterpret_cast<void**>(&g_requests_orig)) &&
                  hook_game(kDocText, reinterpret_cast<void*>(&text_detour), reinterpret_cast<void**>(&g_text_orig)) &&
                  hook_game(kPack, reinterpret_cast<void*>(&pack_detour), reinterpret_cast<void**>(&g_pack_orig))))
        why = "hooks failed";
    g_par = !why;
    if (g_par) {
        const bool capacity = install_string_capacity();
        swlog("serialize: vehicle reply text %s; string capacity fast path %s",
              direct_text ? "uses the formatter's own buffer" : "uses the native text wrapper",
              capacity ? "on" : "not available on this build");
    }
    g_amalloc = game_live_if_mapped(kAlignedMalloc) ? game_ptr<AlignedMalloc_t>(kAlignedMalloc) : nullptr;
    if (g_par && g_amalloc && GetPrivateProfileIntW(L"serialize", L"share_files", 1, ini) != 0) {
        g_files_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"files_check", 8, ini));
        g_kept_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"spawn_files_check", 8, ini));
        g_files_on = game_live_if_mapped(kReadFile) &&
                     hook_game(kReadFile, reinterpret_cast<void*>(&read_file_detour), reinterpret_cast<void**>(&g_read_orig));
        swlog("serialize: share_files: %s", g_files_on ? "a vehicle's files are read and packed once per request pass" :
                                                         "the game's file read wasn't found on this build; read for every reply");
    }
    if (g_files_on) new_files_reader();
    if (g_par && g_share_mode) g_req_ring = requests_ring(game_live_if_mapped(kRequests));
    if (g_par && g_req_ring && g_amalloc && GetPrivateProfileIntW(L"serialize", L"spread_requests", 1, ini) != 0) {
        g_spread_pace = request_spread::Pace(std::clamp(GetPrivateProfileIntW(L"serialize", L"spread_ms", 10, ini), 1u, 1000u));
        g_spread_on = true;
    }
    swlog("serialize: spread_requests: %s", g_spread_on ? "a player's many vehicle requests are answered over several ticks" : "all vehicle requests of a tick are answered in it");
    if (g_par && g_share_mode && g_prefetch) {
        swlog("serialize: share_tick: %s", g_req_ring ? "a pass's vehicles are written at once on the pool (the host tick loop's bundle ring found)" :
                                                        "the host tick loop's bundle ring wasn't recognised: each bundle writes its own (prefetch off)");
    }
    if (g_par && g_share_mode && GetPrivateProfileIntW(L"serialize", L"share_states", 1, ini) != 0) {
        g_states_check = std::max(0, static_cast<int>(GetPrivateProfileIntW(L"serialize", L"states_check", 8, ini)));
        const uint8_t *lo = nullptr, *hi = nullptr;
        g_states_on = g_req_ring && text_section(lo, hi) && state_code_in(lo, hi);
        swlog("serialize: share_states: %s", g_states_on ? "a vehicle's state is written for all players of a request pass together" :
                                                           "the game's code for vehicle states wasn't recognised; written for every reply");
    }
    g_psave = !why && g_amalloc && GetPrivateProfileIntW(L"serialize", L"parallel_save", fast_saves(ini), ini) != 0;
    if (g_psave && g_psave_states) {
        const bool mapped = game_live_if_mapped(kVehicleStateText) != 0;
        const bool hooked = mapped && hook_game(kVehicleStateText, reinterpret_cast<void*>(&state_text_detour),
                                                reinterpret_cast<void**>(&g_state_text_orig));
        if (!hooked) g_state_text_orig = nullptr;
        swlog("serialize: world saves %s", hooked ? "also write their vehicles' states on the pool (first ones checked)" :
                                           mapped ? "write states one at a time (hook failed)" : "write states one at a time (state writer not found on this build)");
    }
    g_psave_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"save_check", 6, ini));
    g_save_check_parts = GetPrivateProfileIntW(L"serialize", L"save_check_parts", 3000, ini);
    swlog("serialize: world saves %s", g_psave ? "write their vehicles on the physics pool at once (first ones checked against the game's own)" :
                                                 why ? "write their vehicles one at a time (needs the parallel request hooks)" :
                                                 !g_amalloc ? "write their vehicles one at a time (allocator not found)" : "write their vehicles one at a time (off in settings.ini)");
    if (!why && g_split) {
        int want = std::clamp(usable_processors() / 2 - 1, 0, 7);
        const uintptr_t fn = game_live(kWriteComponents), fn_end = fn ? bullet_rtti::function_end(fn) : 0;
        g_ring_off = fn_end > fn ? write_loop_ring(fn, fn_end) : 0;
        bool loop_ok = g_ring_off != 0;
        if (!loop_ok || !hook_game(kWriteComponents, reinterpret_cast<void*>(&comp_detour), reinterpret_cast<void**>(&g_comp_orig))) want = -1;
        for (int i = 0; i < want; i++) {
            HANDLE t = CreateThread(nullptr, 1 << 20, split_thread, nullptr, 0, nullptr);
            if (!t) break;
            SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL);
            CloseHandle(t);
            g_split_threads++;
        }
        g_split = g_split_threads > 0;
        if (g_split) swml()->on_loop(swml_self(), &split_log, nullptr, nullptr, nullptr);
        swlog("serialize: a big body's components in chunks %s (%d threads; from %u components, at least %u per chunk)",
              g_split ? "on" : "off (no hook or threads)", g_split_threads, g_split_min, g_split_chunk);
    }
    if (!why && !hook_game(kAddonSpawn, reinterpret_cast<void*>(&addon_spawn_detour), reinterpret_cast<void**>(&g_addon_spawn_orig))) g_addon_spawn_orig = nullptr;
    if (!why && g_split && GetPrivateProfileIntW(L"serialize", L"parallel_build", 1, ini) != 0) {
        const uintptr_t fn = game_live(kWriteComponents), end = fn ? bullet_rtti::function_end(fn) : 0;
        g_unknown_off = end > fn ? unknown_list(fn, end) : 0;
        const uint8_t* maker = end > fn ? find_maker(fn, end) : nullptr;
        g_plain_tables[0] = native_find_vtable("c_scene_vehicle_component_block");
        g_plain_tables[1] = native_find_vtable("c_scene_vehicle_component_basic");
        const bool known = g_unknown_off && maker && plain_classes(g_plain_tables[0], g_plain_tables[1]);
        if (!known && fn) game_code_missing("how the components of a vehicle being built are made");
        g_build_later = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"serialize", L"build_later", 2, ini)), 0, 8);
        g_build = known && hook_address(reinterpret_cast<uintptr_t>(maker), reinterpret_cast<void*>(&make_detour), reinterpret_cast<void**>(&g_make_orig)) &&
                  hook_game(kAttachPart, reinterpret_cast<void*>(&attach_detour), reinterpret_cast<void**>(&g_attach_orig));
        swlog("serialize: a spawned vehicle's hull is built %s", g_build ? "on several threads, its other components one at a time beside it" : "on the game thread");
    }
    g_file_text = game_live_if_mapped(kVehicleFileXml) ? game_ptr<VehicleFileXml_t>(kVehicleFileXml) : nullptr;
    g_spawn_check_bytes = std::min(GetPrivateProfileIntW(L"serialize", L"spawn_check_kb", 300, ini), 1u << 20) * 1024;
    g_spawn_split = !why && g_split && g_addon_spawn_orig && g_file_text && GetPrivateProfileIntW(L"serialize", L"spawn_split", 1, ini) != 0;
    swlog("serialize: a vehicle an addon spawns is written back %s", g_spawn_split ? "on several threads (first six compared)" : "on the game thread");
    if (g_psave && g_split && GetPrivateProfileIntW(L"serialize", L"save_split", fast_saves(ini), ini) != 0) {
        g_stream_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"save_split_check", 4, ini));
        const uintptr_t fn = game_live(kWriteStream), end = fn ? bullet_rtti::function_end(fn) : 0;
        const bool known = end > fn && stream_loop_ring(fn, end, g_ring_off);
        if (!known || !hook_game(kWriteStream, reinterpret_cast<void*>(&stream_detour), reinterpret_cast<void**>(&g_stream_orig))) {
            g_stream_orig = nullptr;
            if (fn && !known) game_code_missing("the component loop of a save's stream");
        }
        swlog("serialize: world saves write a big body's components %s", g_stream_orig ? "in pieces (first ones compared)" : "in one go");
        g_save_order = g_stream_orig && GetPrivateProfileIntW(L"serialize", L"save_order", fast_saves(ini), ini) != 0;
        swlog("serialize: world saves: %s", g_save_order ? "every thread helps with the largest vehicles first" : "each thread writes its own vehicle to the end");
    }
    if (!why && g_split && GetPrivateProfileIntW(L"serialize", L"split_text", 1, ini) != 0) {
        g_text_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"split_text_check", 4, ini));
        g_text_print = reinterpret_cast<PrintXml_t>(live_printer());
        g_text_split = g_amalloc && g_text_print;
    }
    swlog("serialize: a big vehicle's text is printed %s", g_text_split ? "in pieces (first ones compared)" : "in one go");
    if (!why && g_spawn_orig && g_split &&
        GetPrivateProfileIntW(L"serialize", L"parallel_workbench_xml", 1, ini) != 0) {
        const auto printer = live_printer();
        if (printer && hook_game(kVehicleFileXml, reinterpret_cast<void*>(&file_xml_detour), reinterpret_cast<void**>(&g_file_xml_orig))) {
            g_print_xml = reinterpret_cast<PrintXml_t>(printer);
            swlog("serialize: workbench vehicle XML uses parallel component writes (first six split outputs checked)");
        } else {
            g_file_xml_orig = nullptr;
            swlog("serialize: workbench vehicle XML uses the game's writer (compact writer not available)");
        }
    }
    if (why) swlog("serialize: vehicle requests in parallel off (%s)", why);
    else
        swlog("serialize: vehicle requests in parallel on (a player's run of vehicle requests written on up to %d threads at "
              "once; rings W+%#zx / W+%#zx, context W+%#zx / W+%#zx; first %d checked against the game's own; "
              "periodic check interval %u, 0 disables)",
              phys_pool_threads(), g_lay.ring1, g_lay.ring2, g_lay.ctx_a, g_lay.ctx_b, g_check_left.load(), g_check_every);
    return true;
}

HookRegistrar reg{{"vehicle / world serialization (private heap, libdeflate, parallel requests, timing)", true, &install}};

} // namespace

struct HelperJob : Helped {
    void (*run)(void*) = nullptr;
    void* arg = nullptr;
};
void* helper_job(void (*run)(void*), void* arg, uint32_t weight)
{
    auto* j = g_split_threads > 0 ? new (std::nothrow) HelperJob() : nullptr;
    if (!j) return nullptr;
    j->work = [](Helped* h) {
        void* heap = g_private_heap ? rp_serialize_heap_enter() : nullptr;
        static_cast<HelperJob*>(h)->run(static_cast<HelperJob*>(h)->arg); // (catches what goes wrong in it itself)
        if (g_private_heap) rp_serialize_heap_leave(heap);
    };
    j->run = run, j->arg = arg, j->weight = weight;
    call_helpers(j, 1);
    return j;
}
void helper_job_end(void* job)
{
    if (!job) return;
    join_split(static_cast<HelperJob*>(job));
    delete static_cast<HelperJob*>(job);
}

bool stored_vehicles_known()
{
    AcquireSRWLockShared(&g_stored_lock);
    const bool known = g_stored_files != nullptr;
    ReleaseSRWLockShared(&g_stored_lock);
    return known;
}
bool file_reads_quiet()
{
    static const int64_t gap = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart * 4 / 1000;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return g_reads_now.load() == 0 && t.QuadPart - g_read_last.load() > gap;
}

// vehicle_jobs.cpp, once the vehicle is loaded (state_ahead.h).
bool read_state_file_ahead(const void* files, uint32_t vehicle)
{
    if (!g_read_orig || !files) return false;
    char folder[sizeof g_stored_folder];
    AcquireSRWLockShared(&g_stored_lock);
    const bool known = files == g_stored_files;
    memcpy(folder, g_stored_folder, sizeof folder);
    ReleaseSRWLockShared(&g_stored_lock);
    const std::string file = known ? state_ahead::state_file(folder, vehicle) : std::string();
    if (file.empty()) return false;
    const Buf path{reinterpret_cast<uint8_t*>(const_cast<char*>(file.c_str())), static_cast<uint32_t>(file.size()), static_cast<uint32_t>(file.size() + 1)};
    Buf out{};
    const bool read = read_ahead_safe(const_cast<void*>(files), path, out);
    if (out.ptr) g_free(out.ptr);
    return read;
}

// save_files.cpp, a vehicle about to be packed: its text is printed, so the pieces of its document can go. Returns the text to
// pack.
const save_files::Str* spawn_text(const save_files::Str* text)
{
    if (!tl_written || tl_splices.empty()) return text;
    const uint64_t vehicle = std::exchange(tl_written, 0);
    text = spawn_join(text);
    split_release();
    // A comparison writes the vehicle a second time: for a 9.6 MB one that was a quarter of a second in the spawn's own tick.
    if (!text || text->size > g_spawn_check_bytes || tl_written_ctx.five != 1) return text;
    if (++g_spawn_split_checks > 6 && g_spawn_split_checks % 64 != 0) return text;
    free_buf(tl_native_text);
    const bool addon = std::exchange(tl_addon_spawn, false); // it writes through the same hook: in one go now
    g_file_text(vehicle, reinterpret_cast<uint64_t>(tl_written_ctx.b), reinterpret_cast<uint64_t>(tl_written_ctx.a), &tl_native_text);
    tl_addon_spawn = addon;
    const bool same = tl_native_text.size == text->size && (!text->size || memcmp(tl_native_text.ptr, text->ptr, text->size) == 0);
    if (same) {
        swlog("serialize: a spawned vehicle written back on several threads matches the game's own (%u bytes; comparison at write %u)", text->size,
              g_spawn_split_checks);
        return text;
    }
    g_spawn_split = false;
    swlog("serialize: a spawned vehicle written back on several threads DIFFERS from the game's own (%u vs %u bytes); the game's is used, and one "
          "thread from now on", text->size, tl_native_text.size);
    return reinterpret_cast<const save_files::Str*>(&tl_native_text);
}

// vehicle_mt.cpp (unlocked Lua): the string capacity detour and what it calls on; false = not hooked. It reads only the
// buffer it is given, so any thread may run it.
bool string_capacity_hook(uintptr_t* detour, uintptr_t* next)
{
    if (!g_orig_string_capacity) return false;
    *detour = reinterpret_cast<uintptr_t>(&string_capacity_detour);
    *next = reinterpret_cast<uintptr_t>(g_orig_string_capacity);
    return true;
}

uint32_t vehicle_part_count(const void* v) { return vehicle_parts_safe(reinterpret_cast<uint64_t>(v)); }
