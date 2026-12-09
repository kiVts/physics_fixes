
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "seat_pin_record.h"
#include "world.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

uintptr_t zone12_client_entry(); // heat_cache.cpp

namespace {

constexpr uintptr_t kJointMaker = 0x1401a6290, kIsHost = 0x140ceb6ff;
constexpr size_t kSeatJoint = 0x158, kSceneXform = 0x18;
seat_pin_record::Layout g_rec; // the joint record's fields (read from kJointMaker's code)

using Sync_t = void(__fastcall*)(void*);
Sync_t g_orig = nullptr;
const volatile uint8_t* g_is_host = nullptr;
size_t g_seat_off = 0, g_capsule_off = 0;

LARGE_INTEGER g_freq{};
double now_s()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / double(g_freq.QuadPart);
}

// stats (update thread)
uint64_t g_placed = 0, g_skipped = 0;
double g_sum_m = 0, g_max_m = 0, g_win = 0;
bool g_mismatch_logged = false;

// 4x4 row-vector matrices, translation at 12..14
void mul(const double a[16], const double b[16], double out[16])
{
    double r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) r[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j] + a[4 * i + 3] * b[12 + j];
    memcpy(out, r, sizeof r);
}

// inverse of a rigid row-vector matrix
void inv_rigid(const double m[16], double out[16])
{
    double r[16] = {};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r[4 * i + j] = m[4 * j + i];
    for (int j = 0; j < 3; j++) r[12 + j] = -(m[12] * r[j] + m[13] * r[4 + j] + m[14] * r[8 + j]);
    r[15] = 1;
    memcpy(out, r, sizeof r);
}

bool finite16(const double m[16])
{
    for (int i = 0; i < 16; i++)
        if (!std::isfinite(m[i])) return false;
    return true;
}

// 0 placed, 1 not seated / nothing to do, 2 the record isn't this character's seat joint
int place(const uint8_t* ch, double& moved)
{
    __try {
        const uint8_t* seat = *reinterpret_cast<const uint8_t* const*>(ch + g_seat_off);
        if (!seat) return 1;
        const uint8_t* rec = *reinterpret_cast<const uint8_t* const*>(seat + kSeatJoint);
        if (!rec) return 1;
        const uint8_t* a = *reinterpret_cast<const uint8_t* const*>(rec + g_rec.a);
        uint8_t* b = *reinterpret_cast<uint8_t* const*>(rec + g_rec.b);
        uint8_t* capsule = *reinterpret_cast<uint8_t* const*>(ch + g_capsule_off);
        if (!a || !b || b != capsule) return 2;
        double wa[16], fa[16], fb[16], ifb[16], t[16], wb[16];
        memcpy(wa, a + kSceneXform, sizeof wa);
        memcpy(fa, rec + g_rec.frame_a, sizeof fa);
        memcpy(fb, rec + g_rec.frame_b, sizeof fb);
        if (!finite16(wa) || !finite16(fa) || !finite16(fb) || std::fabs(fb[15] - 1.0) > 1e-6 || std::fabs(fa[15] - 1.0) > 1e-6)
            return 2;
        inv_rigid(fb, ifb);
        mul(ifb, fa, t);
        mul(t, wa, wb);
        if (!finite16(wb)) return 2;
        double* dst = reinterpret_cast<double*>(b + kSceneXform);
        double dx = wb[12] - dst[12], dy = wb[13] - dst[13], dz = wb[14] - dst[14];
        moved = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (moved > 50.0) return 2; // not the joint we think it is
        memcpy(dst, wb, sizeof wb);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 2;
    }
}

void __fastcall sync_detour(void* scene)
{
    g_orig(scene);
    if (*g_is_host) return;
    double pos[3];
    const void* ch = nullptr;
    if (!local_player_pos(pos, &ch) || !ch) return;
    double moved = 0;
    int r = place(static_cast<const uint8_t*>(ch), moved);
    if (r == 0) {
        g_placed++;
        g_sum_m += moved;
        g_max_m = std::max(g_max_m, moved);
    } else if (r == 2) {
        g_skipped++;
        if (!g_mismatch_logged) {
            g_mismatch_logged = true;
            swlog("seat pin: this seat's joint isn't between the seat and the character's first capsule as expected; left as "
                  "the game has it");
        }
    }
    double t = now_s();
    if (g_win == 0) g_win = t;
    if (t - g_win >= 10.0) {
        if (g_placed || g_skipped)
            swlog("seat pin 10s: seated character placed on its seat %llu times (moved avg %.2f m, max %.2f m), %llu left alone",
                  static_cast<unsigned long long>(g_placed), g_placed ? g_sum_m / g_placed : 0.0, g_max_m,
                  static_cast<unsigned long long>(g_skipped));
        g_placed = g_skipped = 0;
        g_sum_m = g_max_m = 0;
        g_win = t;
    }
}

bool install()
{
    if (!GetPrivateProfileIntW(L"physics", L"seat_pin", 1, settings_ini())) {
        swlog("seat pin: off in settings");
        return true;
    }
    QueryPerformanceFrequency(&g_freq);
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    g_seat_off = game_field("character", 0x2100);
    g_capsule_off = game_field("character", 0x478);
    if (!g_is_host || !g_seat_off || !g_capsule_off) {
        swlog("seat pin: game data not found on this build; off");
        return true;
    }
    const auto* maker = reinterpret_cast<const uint8_t*>(game_live(kJointMaker));
    if (!maker) return false;
    bool layout = false;
    __try {
        layout = seat_pin_record::read_layout(maker, 0x100, &g_rec);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        layout = false;
    }
    if (!layout) {
        game_code_missing("seat pin: the seat joint record's layout (its maker's stores changed)");
        return false;
    }
    const uintptr_t sync = zone12_client_entry();
    if (!sync) {
        game_code_missing("seat pin: zone 0x12's entry (scene transform copies)");
        return false;
    }
    if (!hook_address(sync, reinterpret_cast<void*>(&sync_detour), reinterpret_cast<void**>(&g_orig))) return false;
    swlog("seat pin: on (a multiplayer client draws and aims from this PC's seated character where its seat is, not where the "
          "joint lagging a driven vehicle left it; \"seat pin 10s\" lines)");
    return true;
}

HookRegistrar reg{{"seat pin", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace
