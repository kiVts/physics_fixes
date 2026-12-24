
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "state_lookup.h"

#include <windows.h>
#include <atomic>

namespace {
using state_lookup::Node;

constexpr uintptr_t kComponentState = 0x14090d6b0; // (xml, context, the body's element, name, component)
constexpr size_t kBinary = 0x20, kWriting = 0x24;  // of the xml: another format, being written

using ComponentState = uint64_t(__fastcall*)(const uint8_t* xml, void* context, const Node* parent, const char* name, void* component);
ComponentState o_state = nullptr;

std::atomic<bool> g_on{false};
uint32_t g_check_every = 0;
std::atomic<uint64_t> g_answers{0}, g_checked{0};
std::atomic<uint32_t> g_said{0};
thread_local state_lookup::Reading tl_reading;

uint64_t __fastcall state_detour(const uint8_t* xml, void* context, const Node* parent, const char* name, void* component)
{
    if (!g_on.load(std::memory_order_relaxed) || *reinterpret_cast<const int32_t*>(xml + kBinary) != 0 || xml[kWriting] != 0 || !name || !parent)
        return o_state(xml, context, parent, name, component);
    const Node* child = nullptr;
    if (!tl_reading.find(xml, parent, name, child)) return o_state(xml, context, parent, name, component);
    if (g_check_every && g_answers.fetch_add(1, std::memory_order_relaxed) % g_check_every == 0) {
        const Node* game = state_lookup::search(parent, name);
        if (game != child) {
            g_on.store(false);
            swlog("stored states: %s DIFFERS from the game's own search: off for this session", name);
            return o_state(xml, context, parent, name, component);
        }
        g_checked.fetch_add(1, std::memory_order_relaxed);
    }
    if (tl_reading.asked() == 1 && tl_reading.states() >= 1000 && g_said.fetch_add(1, std::memory_order_relaxed) < 50)
        swlog("stored states: a body with %zu of them, each found without a search (%llu answers compared so far, all equal)", tl_reading.states(),
              static_cast<unsigned long long>(g_checked.load(std::memory_order_relaxed)));
    Node stand_in{};
    stand_in.first_child = child;
    return o_state(xml, context, &stand_in, name, component);
}

bool install()
{
    if (!GetPrivateProfileIntW(L"load", L"state_lookup", 1, settings_ini())) {
        swlog("stored states: off in settings.ini ([load] state_lookup=1 finds a component's state without searching the whole body)");
        return true;
    }
    g_check_every = GetPrivateProfileIntW(L"load", L"state_lookup_check", 1024, settings_ini());
    if (!hook_game(kComponentState, reinterpret_cast<void*>(&state_detour), reinterpret_cast<void**>(&o_state))) return false;
    g_on.store(true);
    swlog("stored states: a component's state is found without searching its whole body (every %uth answer compared with the game's search)", g_check_every);
    return true;
}

HookRegistrar reg{{"stored states", /*needs_known_build=*/true, &install, HookSide::both}};

} // namespace
