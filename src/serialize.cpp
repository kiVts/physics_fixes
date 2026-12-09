
#include "game.h"
#include "hooks.h"
#include "bullet_rtti.h"
#include "log.h"
#include "sdk.h"

#include "libdeflate.h"
#include "phys_pool.h"
#include "world.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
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
constexpr uintptr_t kSpawnTick = 0x140782110;   // host, every tick: workbench spawns (writes each new vehicle's XML to disk)
constexpr uintptr_t kVehicleFileXml = 0x1404c1050;
constexpr uintptr_t kPrintXml = 0x1409382f0;
constexpr uintptr_t kStringCapacity = 0x14017cbb0;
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

uint64_t __fastcall state_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    return run_writer(g_state_orig, tl_state, &Episode::state, a, b, c, d, e, f);
}

int __fastcall compress_detour(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t src_len)
{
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
std::atomic<bool> g_split_ok{true};
std::atomic<int> g_split_verify{6}; // the first requests with a split body are always compared with the game's own
std::atomic<uint64_t> g_split_count{0}, g_split_comps{0}, g_split_us{0};
thread_local bool tl_split_allowed = false;
thread_local bool tl_workbench_spawn = false;
constexpr DWORD kSplitFailure = 0xE0535701;
unsigned g_spawn_xml_checks = 0;
bool g_spawn_xml_ok = true;

using P = uint8_t*;
P& node(P n, size_t off) { return *reinterpret_cast<P*>(n + off); }

struct Chunk {
    alignas(16) uint8_t body[kFakeBody];
    Holder h{};
    alignas(8) uint8_t ctx[0x18];
    uint64_t version = 0;
    P comps = nullptr; // the <components> element it made
    bool ok = false;
};
struct Group {
    std::vector<Chunk> chunks;
    std::atomic<int> next{1};
    int refs = 0; // queued and running helpers, guarded by g_split_lock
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
std::vector<Group*> g_split_queue;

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

void group_work(Group* g)
{
    for (;;) {
        int k = g->next.fetch_add(1);
        if (k >= static_cast<int>(g->chunks.size())) return;
        chunk_run(g->chunks[k]);
    }
}

DWORD WINAPI split_thread(void*)
{
    for (;;) {
        AcquireSRWLockExclusive(&g_split_lock);
        while (g_split_queue.empty()) SleepConditionVariableSRW(&g_split_cv, &g_split_lock, INFINITE, 0);
        Group* g = g_split_queue.back();
        g_split_queue.pop_back();
        ReleaseSRWLockExclusive(&g_split_lock);
        group_work(g);
        AcquireSRWLockExclusive(&g_split_lock);
        if (--g->refs == 0) WakeAllConditionVariable(&g_split_done);
        ReleaseSRWLockExclusive(&g_split_lock);
    }
}

void join_split(Group* group)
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

void delete_doc(Holder& h)
{
    if (h.doc) g_lay.reset(&h.doc, nullptr);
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

uint64_t __fastcall comp_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const uint8_t* body = reinterpret_cast<const uint8_t*>(a);
    const Holder* h = reinterpret_cast<const Holder*>(c);
    if (!tl_split_allowed || !g_split_ok.load(std::memory_order_relaxed) || !body || !h || !h->flag || h->x != 0 || !d || !b)
        return g_comp_orig(a, b, c, d, e, f);
    const uint8_t* ring = body + g_ring_off;
    uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), first = *reinterpret_cast<const uint32_t*>(ring + 0xc),
             count = *reinterpret_cast<const uint32_t*>(ring + 0x10);
    if (count < g_split_min || !cap) return g_comp_orig(a, b, c, d, e, f);
    int n = static_cast<int>(std::min<uint32_t>(count / g_split_chunk, static_cast<uint32_t>(g_split_threads + 1)));
    if (n < 2) return g_comp_orig(a, b, c, d, e, f);
    double t0 = now_ms();

    auto* g = new Group();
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
    int helpers = std::min(n - 1, g_split_threads);
    AcquireSRWLockExclusive(&g_split_lock);
    g->refs = helpers;
    for (int i = 0; i < helpers; i++) g_split_queue.push_back(g);
    ReleaseSRWLockExclusive(&g_split_lock);
    WakeAllConditionVariable(&g_split_cv);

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
        g_print_xml(&result, &out, h.doc, 1, 0);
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
    if (split && (++g_spawn_xml_checks <= 6 || g_spawn_xml_checks % 64 == 0)) {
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
    if (p.split && !p.check && g_split_verify.load(std::memory_order_relaxed) > 0 && g_split_verify.fetch_sub(1) > 0) p.check = true;
    g_lay.reset(&h.doc, nullptr);
    if (h.p10) g_sized_delete(h.p10, 0x18);
    if (h.n && h.buf) g_free(h.buf);
    const double pack_start = now_ms();
    p.cleanup_ms = pack_start - cleanup_start;
    // Verification compares XML and sends the native reply. Only prepare a compressed
    // buffer when the request can actually use it.
    if (!p.check) {
        g_pack_orig(reinterpret_cast<uint64_t>(&p.text), reinterpret_cast<uint64_t>(&p.packed));
        free_buf(p.text);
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
    if (n == 1) {
        // One request alone: nothing to overlap, but written here (this thread, at the game's own moment, no pool, so no
        // wait for the physics step) a big body's components still go to the split threads.
        if (!g_split || !g_split_ok.load(std::memory_order_relaxed)) return;
        auto* b = new Batch();
        b->world = *reinterpret_cast<const uint8_t* const*>(w38);
        b->preps.resize(1);
        Prep& p = b->preps[0];
        p.req = reqs[0];
        p.id = ids[0];
        p.check = check_request();
        prep_worker(0, b);
        report_preparation(p);
        if (p.state < 0) {
            g_par_ok.store(false);
            swlog("serialize: writing a vehicle request ahead failed; vehicle requests one at a time again");
        }
        tl_batch = b;
        return;
    }
    // Bodies still moving and the pool in use while a step runs: wait for it (it's the same step the next simulate
    // waits for at zone 0x11).
    double w0 = now_ms();
    while (physics_step_running() && now_ms() - w0 < 25) SwitchToThread();
    double waited = now_ms() - w0;
    if (physics_step_running()) {
        swlog("serialize: %d vehicle requests one at a time (the physics step still ran after %.1f ms)", n, waited);
        return;
    }
    auto* b = new Batch();
    b->world = *reinterpret_cast<const uint8_t* const*>(w38);
    b->preps.resize(n);
    for (int i = 0; i < n; i++) {
        Prep& p = b->preps[i];
        p.req = reqs[i];
        p.id = ids[i];
        p.check = check_request();
    }
    int threads = std::min(phys_pool_threads(), n);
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
    }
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

using AlignedMalloc_t = void*(__cdecl*)(size_t size, size_t align);
constexpr uintptr_t kAlignedMalloc = 0x1409b2d6c;
AlignedMalloc_t g_amalloc = nullptr;

struct SavePrep {
    uint64_t vehicle = 0;
    int state = 0;      // 0 to do, 1 ready, -1 failed, 2 handed over
    bool check = false; // the game's own write runs too and is compared
    Buf text{};
    double ms = 0;
};
struct SaveBatch {
    std::vector<SavePrep> preps;
    alignas(8) uint8_t ctx[0x18]{};
    uint64_t name = 0;
    uint32_t x = 1;
    uint8_t flag = 1;
    std::atomic<int> next{0};
    size_t cursor = 0; // the game's loop position
};

bool g_psave = true;
std::atomic<bool> g_psave_ok{true};
std::atomic<int> g_psave_check{6};
uint64_t g_psave_count = 0, g_psave_used = 0, g_psave_checks_ok = 0;
thread_local int tl_save = 0; // 0 outside a save, 1 in one (no batch yet), 2 batch made, 3 one at a time this save
thread_local SaveBatch* tl_sbatch = nullptr;
thread_local SavePrep* tl_suse = nullptr;
thread_local SavePrep* tl_scheck = nullptr;
thread_local uint64_t tl_suse_holder = 0, tl_scheck_holder = 0;

int save_prep_one(SavePrep& p, const SaveBatch& b, Buf& scratch)
{
    if (!scratch.ptr) {
        uint32_t size = 0xf00000;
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
    run_writer(g_xml_orig, tl_xml, &Episode::xml, reinterpret_cast<uint64_t>(&h), reinterpret_cast<uint64_t>(ctx), 0, b.name,
               p.vehicle, 0);
    g_text_orig(reinterpret_cast<uint64_t>(&h), reinterpret_cast<uint64_t>(&p.text));
    // The text step copies the bytes. The next vehicle can start a new stream over this buffer.
    if (h.doc) g_lay.reset(&h.doc, nullptr);
    if (h.p10) g_sized_delete(h.p10, 0x18);
    if (h.buf == backing.ptr && h.n == backing.size)
        scratch = backing;
    else if (h.n && h.buf)
        g_free(h.buf);
    return 1;
}

int save_prep_safe(SavePrep& p, const SaveBatch& b, Buf& scratch)
{
    __try {
        return save_prep_one(p, b, scratch);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1; // its buffers leak
    }
}

void save_worker(int, void* ctx)
{
    auto* b = static_cast<SaveBatch*>(ctx);
    Buf scratch{};
    for (;;) {
        int i = b->next.fetch_add(1);
        if (i >= static_cast<int>(b->preps.size())) break;
        SavePrep& p = b->preps[i];
        double t0 = now_ms();
        p.state = save_prep_safe(p, *b, scratch);
        p.ms = now_ms() - t0;
    }
    free_buf(scratch);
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
    for (int i = 0; i < n; i++) {
        SavePrep& p = b->preps[i];
        p.vehicle = vehicles[i];
        p.state = p.vehicle ? 0 : -1;
        if (!p.vehicle) continue;
        p.check = g_psave_check.load(std::memory_order_relaxed) > 0 ? g_psave_check.fetch_sub(1) > 0 : ++g_psave_count % 32 == 0;
    }
    int threads = std::min(phys_pool_threads(), n);
    double t0 = now_ms();
    phys_pool_run(threads - 1, &save_worker, b);
    double wall = now_ms() - t0, work = 0, slowest = 0;
    int failed = 0, checks = 0;
    for (const SavePrep& p : b->preps) {
        work += p.ms;
        slowest = std::max(slowest, p.ms);
        failed += p.vehicle && p.state < 0;
        checks += p.check;
    }
    swlog("serialize: world save: %d vehicles written in parallel: %.1f ms on up to %d threads (%.1f ms of work, slowest "
          "vehicle %.1f; waited %.1f ms for the physics step); %d failed, %d also written by the game to compare",
          n, wall, threads, work, slowest, waited, failed, checks);
    if (failed) {
        g_psave_ok.store(false);
        swlog("serialize: writing a saved vehicle on a pool thread failed; world saves write their vehicles one at a time again");
    }
    tl_sbatch = b;
    tl_save = 2;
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
    if (tl_save != 2) return false;
    SavePrep* p = save_find(e);
    if (!p || p->state != 1) return false;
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
    for (SavePrep& p : b->preps) {
        left += p.state == 1;
        free_buf(p.text);
    }
    if (left) swlog("serialize: world save: %d prepared vehicles were not asked for by the save's own loop", left);
    delete b;
}

uint64_t __fastcall requests_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const uint8_t* prev = tl_bundle;
    tl_bundle = reinterpret_cast<const uint8_t*>(d);
    uint64_t r = g_requests_orig(a, b, c, d, e, f);
    tl_bundle = prev;
    drop_batch();
    if (!prev) log_asked();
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
        } else {
            g_par_ok.store(false);
            if (p->split) g_split_ok.store(false);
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

bool has_spawn_printer(const uint8_t* fn, const uint8_t* end, uintptr_t xml, uintptr_t printer)
{
    // Check the writer's compact-output path and both calls before using its formatter.
    const uint16_t path[] = {0xe8, W, W, W, W, 0x8b, 0x45, 0xf8, 0x85, 0xc0, 0x75, 0x1a,
                             0x89, 0x74, 0x24, 0x20, 0x44, 0x8d, 0x4e, 0x01, 0x4c, 0x8b, 0x45, 0xf0,
                             0x48, 0x8b, 0xd7, 0x48, 0x8d, 0x4d, 0x18, 0xe8, W, W, W, W};
    if (!fn || !end || end <= fn || !xml || !printer) return false;
    const auto* at = find_unique(fn, end, path);
    return at && bullet_rtti::rel32_target(reinterpret_cast<uintptr_t>(at)) == xml &&
           bullet_rtti::rel32_target(reinterpret_cast<uintptr_t>(at + 31)) == printer;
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

// The pattern's wildcard runs in order: a 1-byte run as an unsigned displacement, a 4-byte run as a displacement, or,
// after E8 / lea r9,[rip+x], the address it points at.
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
    // lookups: count, head, cap, data of ring 1 (disp32), then of ring 2 (disp8)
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
    return run_writer(g_xml_orig, tl_xml, &Episode::xml, a, b, c, d, e, f);
}

// e = the request (the handler's 5th argument)
uint64_t __fastcall request_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const uint8_t* req = reinterpret_cast<const uint8_t*>(e);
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
    uint64_t r = run_episode(g_request_orig,
                             tl_use ? "vehicle data for a player (request 0x1b, written in parallel)" : "vehicle data for a player (request 0x1b)",
                             a, b, c, d, e, f);
    double ms = now_ms() - t0;
    if (p && tl_use == p) ms += p->ms; // written on the pool before this call
    tl_asked.push_back(Asked{vehicle, ms});
    if (!tl_bundle) log_asked(); // a request outside a bundle
    if (p) finish(p);
    return r;
}

uint64_t __fastcall spawn_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const bool prev = tl_workbench_spawn;
    tl_workbench_spawn = g_file_xml_orig != nullptr;
    const auto r = run_episode(g_spawn_orig, "vehicle spawn (workbench, FUN_140782110)", a, b, c, d, e, f);
    tl_workbench_spawn = prev;
    return r;
}

uint64_t __fastcall save_detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const bool batch = tl_outer == 0 && g_psave && g_psave_ok.load(std::memory_order_relaxed);
    if (batch) tl_save = 1;
    uint64_t r = run_episode(g_save_orig, batch ? "world save (vehicles in parallel)" : "world save", a, b, c, d, e, f);
    if (batch) save_end();
    return r;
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
    g_check_left = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"parallel_check", 8, ini));
    g_check_every = GetPrivateProfileIntW(L"serialize", L"parallel_check_every", 0, ini);
    g_split = GetPrivateProfileIntW(L"serialize", L"split_components", 1, ini) != 0;
    g_split_min = std::max(2u, static_cast<uint32_t>(GetPrivateProfileIntW(L"serialize", L"split_min", 600, ini)));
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
    g_psave = !why && g_amalloc && GetPrivateProfileIntW(L"serialize", L"parallel_save", 1, ini) != 0;
    g_psave_check = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"save_check", 6, ini));
    swlog("serialize: world saves %s", g_psave ? "write their vehicles on the physics pool at once (first ones checked against the game's own)" :
                                                 why ? "write their vehicles one at a time (needs the parallel request hooks)" :
                                                 !g_amalloc ? "write their vehicles one at a time (allocator not found)" : "write their vehicles one at a time (off in settings.ini)");
    if (!why && g_split) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        int want = std::clamp(static_cast<int>(si.dwNumberOfProcessors) / 2 - 1, 0, 7);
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
    if (!why && server && g_spawn_orig && g_split &&
        GetPrivateProfileIntW(L"serialize", L"parallel_workbench_xml", 1, ini) != 0) {
        const auto writer = game_live_if_mapped(kVehicleFileXml);
        const auto printer = game_live_if_mapped(kPrintXml);
        const auto end = writer ? bullet_rtti::function_end(writer) : 0;
        if (has_spawn_printer(reinterpret_cast<const uint8_t*>(writer), reinterpret_cast<const uint8_t*>(end),
                              game_live_if_mapped(kWriteXml), printer) &&
            hook_game(kVehicleFileXml, reinterpret_cast<void*>(&file_xml_detour), reinterpret_cast<void**>(&g_file_xml_orig))) {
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

// vehicle_mt.cpp (unlocked Lua): the string capacity detour and what it calls on; false = not hooked. It reads only the
// buffer it is given, so any thread may run it.
bool string_capacity_hook(uintptr_t* detour, uintptr_t* next)
{
    if (!g_orig_string_capacity) return false;
    *detour = reinterpret_cast<uintptr_t>(&string_capacity_detour);
    *next = reinterpret_cast<uintptr_t>(g_orig_string_capacity);
    return true;
}
