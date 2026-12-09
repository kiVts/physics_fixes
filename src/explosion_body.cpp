
#include "damage_settings.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace explosion_body {

constexpr const char* kDrainPattern =
    "8B 4F 4C 3B 48 10 0F 83 ?? ?? ?? ?? 8B 40 0C 03 C1 33 D2 41 F7 70 08 49 8B 00 48 8B 04 D0 80 B8 ?? ?? ?? ?? 00 "
    "0F 85 ?? ?? ?? ?? 48 8B 80 ?? ?? ?? ?? 48 85 C0 0F 84 ?? ?? ?? ?? F3 0F 10 67 58 0F 5A E4 F3 0F 10 ?? 54 0F 5A ?? "
    "F3 0F 10 ?? 50";
constexpr size_t kSiteOffset = 23, kFlagDispOffset = 32;
constexpr uint8_t kSiteBytes[] = {0x49, 0x8B, 0x00, 0x48, 0x8B, 0x04, 0xD0};
constexpr uint32_t kRecordId = 0x4c;
// The native vehicle loop stores argument 14 then argument 13 for the component tick.
constexpr const char* kLoopPattern = "8B 83 ?? ?? ?? ?? 89 44 24 68 8B 83 ?? ?? ?? ?? 89 44 24 60";
constexpr size_t kLoopIdDispOffset = 2;
constexpr uint32_t kMaxBodyOffset = 0x4000;

uint32_t g_id_offset = 0; // body: id written into the event
alignas(16) uint8_t g_stand_in[kMaxBodyOffset + 16] = {}; // body with only the skip flag set

std::atomic<uint64_t> g_kept{0}, g_moved{0}, g_world_point{0}, g_vanilla{0};

// Players without SWML may be in this session: then keep the game's placement. Asked at most every 250 ms.
bool vanilla_session()
{
    static std::atomic<uint64_t> asked_at{0};
    static std::atomic<bool> vanilla{true};
    const uint64_t now = GetTickCount64();
    const uint64_t last = asked_at.load(std::memory_order_relaxed);
    if (!last || now - last >= 250) {
        const int64_t rules = session_rules();
        const bool v = rules < 0 || (rules & SWML_SESSION_VANILLA_PLAYERS);
        if (!last || v != vanilla.load(std::memory_order_relaxed))
            swlog("explosion body: %s", v ? (rules < 0 ? "off: this SWML can't tell whether players without SWML may join; the game's placement is kept"
                                                     : "off while players without SWML may be in this session (allow_vanilla_clients); the game's placement is kept")
                                          : "on (no players without SWML in this session)");
        vanilla.store(v, std::memory_order_relaxed);
        asked_at.store(now ? now : 1, std::memory_order_relaxed);
    }
    return vanilla.load(std::memory_order_relaxed);
}

uintptr_t body_with_id(uintptr_t ring, uint32_t id, uint32_t id_offset)
{
    const auto* data = *reinterpret_cast<uintptr_t* const*>(ring);
    const uint32_t capacity = *reinterpret_cast<const uint32_t*>(ring + 8);
    const uint32_t head = *reinterpret_cast<const uint32_t*>(ring + 0xc);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(ring + 0x10);
    if (!data || !capacity || count > capacity) return 0;
    for (uint32_t i = 0; i < count; i++) {
        const uintptr_t body = data[(head + i) % capacity];
        if (body && *reinterpret_cast<const uint32_t*>(body + id_offset) == id) return body;
    }
    return 0;
}

uintptr_t choose(uintptr_t found, uintptr_t ring, uint32_t id, uint32_t id_offset, uintptr_t stand_in)
{
    if (found && *reinterpret_cast<const uint32_t*>(found + id_offset) == id) return found;
    const uintptr_t body = body_with_id(ring, id, id_offset);
    return body ? body : stand_in;
}

void drain_handler(swml4::patch::Registers& r)
{
    if (vanilla_session()) {
        g_vanilla.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint32_t id = *reinterpret_cast<const uint32_t*>(r.rdi + kRecordId);
    const uintptr_t chosen = choose(r.rax, r.r8, id, g_id_offset, reinterpret_cast<uintptr_t>(g_stand_in));
    if (chosen == r.rax) {
        g_kept.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool world = chosen == reinterpret_cast<uintptr_t>(g_stand_in);
    const uint64_t n = (world ? g_world_point : g_moved).fetch_add(1, std::memory_order_relaxed);
    if (n < 3)
        swlog("explosion body: an explosion on body id %u was placed on another body; %s", id,
              world ? "no body has that id, kept the explosion's world point" : "placed on the body with that id");
    r.rax = chosen;
}

bool install()
{
    if (!damage_explosion_fix_on()) {
        swlog("explosion body: off ([damage] explosion_fix=0: the game's own placement)");
        return true;
    }
    const uintptr_t drain = native_find_pattern(kDrainPattern);
    const uintptr_t loop = native_find_pattern(kLoopPattern);
    if (!drain) {
        swlog("explosion body: this game build doesn't relocate explosions onto a vehicle body; nothing to fix");
        return true;
    }
    uint32_t flag = 0, id = 0;
    memcpy(&flag, reinterpret_cast<const void*>(drain + kFlagDispOffset), 4);
    if (loop) memcpy(&id, reinterpret_cast<const void*>(loop + kLoopIdDispOffset), 4);
    if (!loop || id < 0x100 || id >= kMaxBodyOffset || flag >= kMaxBodyOffset) {
        game_code_missing("the vehicle body id the explosion events carry (explosion body)");
        return false;
    }
    g_id_offset = id;
    g_stand_in[flag] = 1;
    if (!swml4::patch::mid_hook(reinterpret_cast<uint8_t*>(drain + kSiteOffset), kSiteBytes, sizeof kSiteBytes, &drain_handler)) {
        game_code_missing("the explosion drain's body lookup (explosion body)");
        return false;
    }
    swlog("explosion body: explosions on vehicles are placed on the body whose id they carry (body +0x%x)", id);
    return true;
}

HookRegistrar reg{{"explosion body", /*needs_known_build=*/false, &install}};

} // namespace explosion_body
