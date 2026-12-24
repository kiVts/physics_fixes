
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "world.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace {

constexpr uintptr_t kIsHost = 0x140ceb6ff;
constexpr size_t kSceneBodyBt = 0xb8, kBodyLinVel = 0x390, kObjOrigin = 0x70;
constexpr double kReportMps = 8.0, kStandingMps = 12.0, kSeatedMps = 50.0;

bool g_on = false;
const volatile uint8_t* g_is_host = nullptr;
size_t g_capsule_off = 0, g_seat_off = 0, g_attach_off = 0;
const void* g_last_ch = nullptr;
const void* g_last_bt = nullptr;
double g_last_v[3] = {};
bool g_have_last = false;
// window
uint64_t g_ticks = 0, g_over8 = 0, g_hurt = 0, g_lines = 0;
double g_max_hit = 0, g_max_speed = 0;
ULONGLONG g_win_at = 0;

struct Sample {
    bool ok;
    const void* bt;
    double v[3], p[3];
    bool seated;
};

Sample read(const void* ch)
{
    Sample s{};
    __try {
        const uint8_t* c = static_cast<const uint8_t*>(ch);
        const uint8_t* scene = *reinterpret_cast<const uint8_t* const*>(c + g_capsule_off);
        const uint8_t* bt = scene ? *reinterpret_cast<const uint8_t* const*>(scene + kSceneBodyBt) : nullptr;
        if (!bt) return s;
        const double* v = reinterpret_cast<const double*>(bt + kBodyLinVel);
        const double* p = reinterpret_cast<const double*>(bt + kObjOrigin);
        for (int k = 0; k < 3; k++) s.v[k] = v[k], s.p[k] = p[k];
        s.seated = *reinterpret_cast<const void* const*>(c + g_seat_off) != nullptr ||
                   (g_attach_off && *reinterpret_cast<const void* const*>(c + g_attach_off) != nullptr);
        s.bt = bt;
        s.ok = std::isfinite(s.v[0]) && std::isfinite(s.v[1]) && std::isfinite(s.v[2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s.ok = false;
    }
    return s;
}

bool install()
{
    g_on = GetPrivateProfileIntW(L"diagnostics", L"rider_watch", 0, settings_ini()) != 0;
    if (!g_on) return true;
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    g_capsule_off = game_field("character", 0x478);
    g_seat_off = game_field("character", 0x2100);
    g_attach_off = game_field("character", 0x2168);
    if (!g_is_host || !g_capsule_off || !g_seat_off) {
        g_on = false;
        swlog("rider watch: game data not found on this build; off");
        return true;
    }
    swlog("rider watch: on (this PC's character: one-tick velocity jumps over %.0f m/s are logged; the game hurts from %.0f "
          "standing, %.0f seated)", kReportMps, kStandingMps, kSeatedMps);
    return true;
}

HookRegistrar reg{{"rider watch", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

void rider_watch_after_step()
{
    if (!g_on || *g_is_host) return;
    double pos[3];
    const void* ch = nullptr;
    if (!local_player_pos(pos, &ch) || !ch) {
        g_have_last = false;
        return;
    }
    const Sample s = read(ch);
    if (!s.ok) {
        g_have_last = false;
        return;
    }
    g_ticks++;
    const double speed = std::sqrt(s.v[0] * s.v[0] + s.v[1] * s.v[1] + s.v[2] * s.v[2]);
    g_max_speed = std::max(g_max_speed, speed);
    if (g_have_last && ch == g_last_ch && s.bt == g_last_bt) {
        const double dvy = std::fabs(s.v[1] - g_last_v[1]);
        const double dx = s.v[0] - g_last_v[0], dz = s.v[2] - g_last_v[2];
        const double dh_vec = std::sqrt(dx * dx + dz * dz);
        const double h0 = std::sqrt(g_last_v[0] * g_last_v[0] + g_last_v[2] * g_last_v[2]);
        const double h1 = std::sqrt(s.v[0] * s.v[0] + s.v[2] * s.v[2]);
        const double hit = std::max(dvy, dh_vec / 2.0);
        const double hit_speed = std::max(dvy, std::fabs(h1 - h0) / 2.0);
        g_max_hit = std::max(g_max_hit, hit);
        if (hit > kReportMps) {
            g_over8++;
            const bool hurts = hit_speed > (s.seated ? kSeatedMps : kStandingMps);
            if (hurts) g_hurt++;
            if (g_lines++ < 20)
                swlog("rider watch: hit %.1f m/s (vertical %.1f, horizontal change %.1f, horizontal speed %.1f -> %.1f)%s, %s, at "
                      "(%.0f %.0f %.0f), velocity (%.1f %.1f %.1f) -> (%.1f %.1f %.1f)",
                      hit, dvy, dh_vec, h0, h1, hurts ? " WOULD HURT" : "", s.seated ? "seated" : "standing", s.p[0], s.p[1], s.p[2],
                      g_last_v[0], g_last_v[1], g_last_v[2], s.v[0], s.v[1], s.v[2]);
        }
    }
    g_last_ch = ch, g_last_bt = s.bt, g_have_last = true;
    for (int k = 0; k < 3; k++) g_last_v[k] = s.v[k];
    const ULONGLONG now = GetTickCount64();
    if (!g_win_at) g_win_at = now;
    if (now - g_win_at >= 5000) {
        if (g_ticks)
            swlog("rider watch 5s: %llu ticks, top speed %.1f m/s, biggest one-tick jump %.1f m/s, %llu over %.0f, %llu that would hurt",
                  static_cast<unsigned long long>(g_ticks), g_max_speed, g_max_hit, static_cast<unsigned long long>(g_over8), kReportMps,
                  static_cast<unsigned long long>(g_hurt));
        g_ticks = g_over8 = g_hurt = g_lines = 0;
        g_max_hit = g_max_speed = 0;
        g_win_at = now;
    }
}
