// Part icon guard: finding the vehicle editor's icon pass and its draws in the game's code, and what the detours decide.
// No hooking here (icon_guard.cpp), so the tests can run it on archived EXEs and on models of the pass.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace icon_guard {

constexpr int kMaxDraws = 2;

enum Kind { kNone = 0, kDraw9 = 1, kDraw5 = 2 }; // how many arguments the draw takes (check_hook_args)

constexpr uint8_t kPrologue9[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89,
                                  0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B, 0x41, 0x30,
                                  0x41, 0x8B, 0xF9, 0x4C, 0x8B, 0x4C, 0x24, 0x70, 0x48, 0x8B, 0xF2};
constexpr uint8_t kPrologue5[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89,
                                  0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x41, 0x30,
                                  0x41, 0x8B, 0xF9, 0x4C, 0x8B, 0x4C, 0x24, 0x60, 0x48, 0x8B, 0xF2};
constexpr uint8_t kBindVertex[] = {0x8B, 0x56, 0x60, 0xB9, 0x92, 0x88, 0x00, 0x00, 0xFF, 0x15};
constexpr uint8_t kBindIndex[] = {0x8B, 0x56, 0x64, 0xB9, 0x93, 0x88, 0x00, 0x00, 0xFF, 0x15};
constexpr uint8_t kNinthArg[] = {0x0F, 0xB6, 0x94, 0x24, 0x90, 0x00, 0x00, 0x00};
constexpr size_t kMaxDrawSize = 0x400;

constexpr const char* kPassPattern = "80 B9 ? ? ? ? 00 0F 85 ? ? ? ? B9 05 04 00 00 FF 15";
constexpr uint8_t kPassBytes[] = {0x80, 0xB9, 0, 0, 0, 0, 0x00, 0x0F, 0x85, 0, 0, 0, 0, 0xB9, 0x05, 0x04, 0x00, 0x00, 0xFF, 0x15};
constexpr bool kPassMask[] = {1, 1, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1};
constexpr size_t kPassCheckMax = 0x200; // how far into the pass that check may be

inline uint32_t rd32(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

inline bool contains(const uint8_t* f, size_t n, const uint8_t* what, size_t m)
{
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(f + i, what, m) == 0) return true;
    return false;
}

inline bool rsp_operand(const uint8_t* f, size_t n, uint32_t disp)
{
    for (size_t i = 0; i + 3 <= n; i++) {
        if (f[i + 1] != 0x24) continue;
        if (disp < 0x80 && (f[i] & 0xC7) == 0x44 && f[i + 2] == disp) return true;
        if (i + 6 <= n && (f[i] & 0xC7) == 0x84 && rd32(f + i + 2) == disp) return true;
    }
    return false;
}

inline bool pass_check_at(const uint8_t* p)
{
    for (size_t i = 0; i < sizeof kPassBytes; i++)
        if (kPassMask[i] && p[i] != kPassBytes[i]) return false;
    return true;
}

// What a function's code says it is: one of the two draws, or neither.
inline Kind classify_draw(const uint8_t* f, size_t n)
{
    if (!f || n > kMaxDrawSize || !contains(f, n, kBindVertex, sizeof kBindVertex) ||
        !contains(f, n, kBindIndex, sizeof kBindIndex))
        return kNone;
    if (n >= sizeof kPrologue9 && !memcmp(f, kPrologue9, sizeof kPrologue9) &&
        contains(f, n, kNinthArg, sizeof kNinthArg) && !rsp_operand(f, n, 0x98)) // no 10th argument
        return kDraw9;
    if (n >= sizeof kPrologue5 && !memcmp(f, kPrologue5, sizeof kPrologue5) &&
        !rsp_operand(f, n, 0x68)) // no 6th argument
        return kDraw5;
    return kNone;
}

// A direct call's target: its code and extent; false when it isn't a function start of the game.
struct Target {
    const uint8_t* code = nullptr;
    size_t size = 0;
};
using TargetFn = bool (*)(uintptr_t address, Target* out, void* ctx);

struct Draw {
    uintptr_t fn = 0;
    Kind kind = kNone;
    int sites = 0;
};

struct Found {
    uint32_t flag = 0;         // editor state: the pass's "icons drawn" byte
    uintptr_t set_site = 0;    // its `mov byte [reg + flag], 1`
    Draw draws[kMaxDraws];
    int ndraws = 0;
    int unguarded = 0;
    int checked = 0;           // draw calls with the game's own null test before them
    const char* why = nullptr; // when scan() fails
};

inline bool unguarded_feed(const uint8_t* body, size_t call)
{
    static constexpr uint8_t kFeed[] = {0x48, 0x8B, 0x50, 0x08, 0x49, 0x8D, 0x8E};
    return call >= 11 && !memcmp(body + call - 11, kFeed, sizeof kFeed);
}

inline bool checked_feed(const uint8_t* body, size_t call)
{
    static constexpr uint8_t kLoadTest[] = {0x48, 0x8B, 0x50, 0x08, 0x48, 0x85, 0xD2};
    const size_t from = call >= 32 ? call - 32 : 0;
    return contains(body + from, call - from, kLoadTest, sizeof kLoadTest);
}

inline bool fail(Found& out, const char* why)
{
    out.why = why;
    return false;
}

inline bool scan(const uint8_t* body, size_t n, uintptr_t at, size_t check, TargetFn target, void* ctx, Found& out)
{
    out = Found{};
    if (check > kPassCheckMax || check < 3 || check + sizeof kPassBytes > n || !pass_check_at(body + check))
        return fail(out, "the entry check isn't at the pass's start");
    if (body[check - 3] != 0x4C || body[check - 2] != 0x8B || body[check - 1] != 0xF1)
        return fail(out, "the pass doesn't keep its first argument in r14");
    const uint32_t flag = rd32(body + check + 2);
    if (flag < 0x100 || flag > 0x10000) return fail(out, "the flag offset is out of range");
    out.flag = flag;
    int sets = 0;
    bool r14 = false;
    for (size_t i = 1; i + 7 <= n; i++) {
        if (body[i] == 0xC6 && body[i + 1] >= 0x80 && body[i + 1] <= 0x87 && body[i + 1] != 0x84 &&
            rd32(body + i + 2) == flag && body[i + 6] == 1) {
            out.set_site = at + i - 1;
            r14 = body[i - 1] == 0x41 && body[i + 1] == 0x86;
            sets++;
        }
    }
    if (sets != 1) return fail(out, "the pass doesn't set its flag exactly once");
    if (!r14) return fail(out, "the pass sets its flag through another register");
    for (size_t i = 0; i + 5 <= n; i++) {
        if (body[i] != 0xE8) continue;
        const uintptr_t t = at + i + 5 + uintptr_t(intptr_t(int32_t(rd32(body + i + 1))));
        Target tc;
        if (!target(t, &tc, ctx)) continue;
        const Kind k = classify_draw(tc.code, tc.size);
        if (k == kNone) continue;
        if (unguarded_feed(body, i)) out.unguarded++;
        else if (checked_feed(body, i)) out.checked++;
        else return fail(out, "a draw call in the pass is fed differently");
        int d = 0;
        while (d < out.ndraws && out.draws[d].fn != t) d++;
        if (d == out.ndraws) {
            if (out.ndraws == kMaxDraws) return fail(out, "the pass calls more draws than known");
            out.draws[out.ndraws++] = Draw{t, k, 0};
        }
        out.draws[d].sites++;
    }
    if (!out.ndraws) return fail(out, "no draw call found in the pass");
    return true;
}

// --- what the detours decide -----------------------------------------------------------------------------------

constexpr int kMaxRetries = 20;
constexpr uint64_t kRetryMs = 1000;
constexpr uint64_t kQuietMs = 2000;
// Where the list can't be found in the pass's code: the delay doubles with each retry, up to this.
constexpr uint64_t kMaxBackoffMs = 16000;

struct ListAt {
    bool found = false;
    uint8_t world = 0;  // editor state: the world pointer
    uint32_t count = 0; // world: the list's count
};
inline ListAt find_list(const uint8_t* f, size_t n)
{
    ListAt out;
    for (size_t i = 0; i + 4 <= n; i++) {
        const uint8_t rex = f[i];
        if ((rex & 0xF8) != 0x48 || f[i + 1] != 0x8B) continue; // mov r64, r/m64 with REX.W
        const uint8_t m = f[i + 2];
        if ((m & 0xC0) != 0x40 || (m & 7) == 4) continue;
        const uint8_t disp8 = f[i + 3];
        if (!disp8 || disp8 >= 0x80) continue;
        const int dst = ((rex >> 2) & 1) << 3 | ((m >> 3) & 7);
        size_t j = i + 4;
        uint8_t r2 = 0;
        if (j < n && (f[j] & 0xF0) == 0x40) r2 = f[j++];
        if (r2 & 8) continue; // a 32-bit compare
        if (j + 6 > n) break;
        const uint8_t op = f[j], m2 = f[j + 1];
        if ((m2 & 0xC0) != 0x80 || (m2 & 7) == 4) continue;
        const int base = (r2 & 1) << 3 | (m2 & 7);
        if (base != dst) continue;
        const bool cmp_reg = op == 0x39;
        const bool cmp_zero = op == 0x83 && ((m2 >> 3) & 7) == 7 && j + 7 <= n && f[j + 6] == 0;
        if (!cmp_reg && !cmp_zero) continue;
        const uint32_t disp = rd32(f + j + 2);
        if (disp < 0x80000 || disp >= 0x200000) continue;
        out.found = true, out.world = disp8, out.count = disp;
        return out;
    }
    return out;
}

struct State {
    // the pass running now (the main thread; the draws read it)
    int in_pass = 0;
    uint32_t missed = 0;
    // a pass asked for again
    bool pending = false;
    uintptr_t pending_state = 0;
    uint64_t rearm_at = 0;
    int retries = 0; // since the last pass that drew everything
    // the definition list's header as last seen (note_list) and since when it holds; list_known = it can be read
    bool list_known = false;
    uint64_t list_sig = 0, list_since = 0;
    uint64_t postponed = 0; // redraws held back while the list changed
    // counters
    uint64_t skipped_in_pass = 0, skipped_outside = 0, passes = 0, passes_missed = 0, rearms = 0, gave_up = 0;
};

// A draw of geometry `mesh`: true = run the game's draw.
inline bool draw_allowed(State& s, uintptr_t mesh)
{
    if (mesh) return true;
    if (s.in_pass) {
        s.missed++;
        s.skipped_in_pass++;
    } else {
        s.skipped_outside++;
    }
    return false;
}

// The definition list's header read this frame (its data, capacity and count hashed by the caller); known = false when
// it couldn't be read. A change restarts the quiet time before_pass waits for.
inline void note_list(State& s, bool known, uint64_t sig, uint64_t now)
{
    if (!known) {
        s.list_known = false;
        return;
    }
    if (!s.list_known || sig != s.list_sig) s.list_since = now;
    s.list_known = true;
    s.list_sig = sig;
}

// Before the game's pass: clears the editor's flag again when a retry is due for this editor state.
inline bool before_pass(State& s, uintptr_t editor, uint8_t* flag, uint64_t now)
{
    s.in_pass++;
    s.missed = 0;
    if (!s.pending) return false;
    if (editor != s.pending_state) { // another editor state: entering it clears its own flag
        s.pending = false;
        s.retries = 0;
        return false;
    }
    if (now < s.rearm_at) return false;
    if (s.list_known && now - s.list_since < kQuietMs) { // a load is still adding definitions: not yet
        s.rearm_at = s.list_since + kQuietMs;
        s.postponed++;
        return false;
    }
    s.pending = false;
    if (*flag == 0) return false; // the game asked for a pass itself
    *flag = 0;
    s.rearms++;
    return true;
}

enum class After { idle, clean, retry, give_up };

// After the game's pass; `ran` = the flag was clear before it (the pass drew the icons).
inline After after_pass(State& s, uintptr_t editor, bool ran, uint64_t now)
{
    s.in_pass--;
    if (!ran) return After::idle;
    s.passes++;
    if (!s.missed) { // drew everything (a pass the game asked for itself included): nothing left to redo
        s.retries = 0;
        s.pending = false;
        return After::clean;
    }
    s.passes_missed++;
    if (s.retries >= kMaxRetries) {
        s.gave_up++;
        s.retries = 0;
        return After::give_up;
    }
    s.retries++;
    s.pending = true;
    s.pending_state = editor;
    // the list unknown: back off (1, 2, 4, 8, 16 s); known: before_pass also waits for it to be quiet
    const uint64_t backoff = kRetryMs << (s.retries - 1 < 4 ? s.retries - 1 : 4);
    s.rearm_at = now + (s.list_known ? kRetryMs : (backoff < kMaxBackoffMs ? backoff : kMaxBackoffMs));
    return After::retry;
}

} // namespace icon_guard
