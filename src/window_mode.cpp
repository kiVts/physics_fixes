// "Fullscreen / Windowed" in the game's Settings > Controls, F11 by default: switches between the game's two window modes,
// in gameplay and in menus (SDK input_anywhere.hpp and window_mode.hpp). Rebinds there like the game's own controls; the key
// is kept in this mod's settings ([input] physics_fixes.fullscreen). The game's own F11, Export Model in the vehicle editor,
// moves to F10 while this one is on F11 (export_key.h).

#include "export_key.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "input_anywhere.hpp"
#include "resolve.h"
#include "window_mode.hpp"

#include <windows.h>

namespace {

swml4::input::AnywhereKey g_key;

constexpr char kCopyKeys[] = "4C 8D B9 B0 00 00 00 E8 ? ? ? ? 48 8B D0 49 8B CF";
constexpr size_t kViewControls = 0xd0, kControlsKeys = 0xb0; // settings view -> its Controls page -> that copy
using LiveKeys_t = uint8_t* (*)();
using Changed_t = uint64_t(__fastcall*)(uint8_t* view, void* settings);
LiveKeys_t g_live_keys = nullptr;
Changed_t g_changed = nullptr;
bool g_export_logged = false;

export_key::Result move_export(uint8_t* view) // null: the live keys
{
    __try {
        if (!view) return export_key::move(g_live_keys());
        auto* page = *reinterpret_cast<uint8_t**>(view + kViewControls);
        return page ? export_key::move(page + kControlsKeys) : export_key::Result::unknown;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return export_key::Result::unknown;
    }
}
bool f11_is_ours() { return g_key.binding() == "F11"; }
void check_export()
{
    if (!g_live_keys || !f11_is_ours()) return;
    const auto r = move_export(nullptr);
    if (r == export_key::Result::kept || g_export_logged) return;
    g_export_logged = true;
    swlog("fullscreen key: the game's Export Model %s", r == export_key::Result::moved ? "moved from F11 to F10" :
          r == export_key::Result::taken ? "stays on F11 too (F10 is in use)" : "stays on F11 too (its key table differs)");
}
// The settings view asks every frame for unsaved edits: a page that copied the keys before they changed follows, so it
// neither shows F11 nor puts it back.
uint64_t __fastcall changed_detour(uint8_t* view, void* settings)
{
    static const uint8_t* done = nullptr;
    if (view && view != done && f11_is_ours() && move_export(nullptr) == export_key::Result::kept) {
        done = view;
        move_export(view);
    }
    return g_changed(view, settings);
}
void install_export()
{
    const uintptr_t at = native_find_pattern(kCopyKeys);
    if (!at) {
        swlog("fullscreen key: the game's Export Model stays on F11 too (its key table wasn't found)");
        return;
    }
    int32_t to = 0;
    memcpy(&to, reinterpret_cast<const void*>(at + 8), 4);
    g_live_keys = reinterpret_cast<LiveKeys_t>(at + 12 + to);
    if (!hook_game(0x1406fade0, reinterpret_cast<void*>(&changed_detour), reinterpret_cast<void**>(&g_changed))) {
        g_live_keys = nullptr;
        return;
    }
    check_export();
}

void on_present(void* hdc, void*)
{
    static ULONGLONG checked = 0; // the saved keys may load after install
    if (const ULONGLONG now = GetTickCount64(); now - checked > 1000) checked = now, check_export();
    const HWND hwnd = hdc ? WindowFromDC(static_cast<HDC>(hdc)) : nullptr;
    if (!hwnd || !g_key.pressed(hwnd)) return;
    bool full = false;
    const auto r = swml_window::toggle_fullscreen(hwnd, &full);
    RECT size{};
    GetClientRect(hwnd, &size);
    if (r == SWML_OK) swlog("fullscreen key: %s, %ld x %ld", full ? "fullscreen" : "windowed", size.right, size.bottom);
    else swlog("fullscreen key: not switched (%d) %s", int(r), swml_window::unavailable_reason());
}

bool install()
{
    if (!swml_window::available()) {
        swlog("fullscreen key: %s; off", swml_window::unavailable_reason());
        return false;
    }
    const auto r = g_key.add("physics_fixes.fullscreen", "Fullscreen / Windowed", "action_photo_mode", VK_F11);
    if (r != SWML_OK) {
        swlog("fullscreen key: no control in the game's Controls (%d)%s; off", int(r), r == SWML_UNAVAILABLE ? ", update SWML" : "");
        return false;
    }
    swml()->on_present(swml_self(), &on_present, nullptr);
    install_export();
    swlog("fullscreen key: on (%s; Settings > Controls, \"Fullscreen / Windowed\")", g_key.binding().c_str());
    return true;
}

HookRegistrar reg{{"fullscreen key", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
