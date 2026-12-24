
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "render_aa.h"
#include "sdk.h"
#include "sdk_v3.hpp"

#include <windows.h>
#include <cstdint>
#include <cstring>

namespace {

constexpr uintptr_t kFillGraphicsTab = 0x1406ef9d0; // (tab, ui context, resolutions, resolution index, settings)
constexpr uintptr_t kShowGraphicsTab = 0x1406ef2c0; // (tab, settings, ui context)
constexpr uintptr_t kApplyGraphicsTab = 0x1406f0ad0; // (tab, application, ui context, settings)
constexpr uintptr_t kResetGraphicsTab = 0x1406f0fa0; // (tab, application, ui context, settings)
constexpr uintptr_t kSettingsChanged = 0x1406fade0; // (settings view, settings) -> unsaved changes
constexpr uintptr_t kListAddItem = 0x1408ce330; // (list, ui context, value, label)

constexpr size_t kTabAaList = 0x88, kElementList = 0x78, kTabPendingMode = 0x144;
constexpr size_t kValues = 0xa0, kValuesCap = 0xa8, kValuesHead = 0xac, kCount = 0xb0, kCallback = 0xd8, kCallbackCtx = 0xe0;
constexpr size_t kViewShown = 0x5c, kViewTab = 0x60, kViewGraphics = 0xc0;

constexpr uint8_t kGameCallback[] = {0x48, 0x8b, 0x82, 0x88, 0x00, 0x00, 0x00, 0x4c, 0x8b, 0xca, 0x33, 0xd2, 0x4c, 0x8b,
                                     0x40, 0x78, 0x41, 0x8b, 0x80, 0xac, 0x00, 0x00, 0x00, 0x41, 0x03, 0x80, 0xd0, 0x00,
                                     0x00, 0x00, 0x41, 0xf7, 0xb0, 0xa8, 0x00, 0x00, 0x00, 0x49, 0x8b, 0x80, 0xa0, 0x00,
                                     0x00, 0x00, 0x8b, 0x0c, 0x90, 0x41, 0x89, 0x89, 0x44, 0x01, 0x00, 0x00, 0xc3};

using Fill_t = void(__fastcall*)(void*, void*, void*, uint32_t, void*);
using Show_t = void(__fastcall*)(void*, void*, void*);
using Apply_t = void(__fastcall*)(void*, void*, void*, void*);
using Changed_t = uint64_t(__fastcall*)(void*, void*);
using AddItem_t = void(__fastcall*)(void*, void*, uint32_t, const void*);
using Callback_t = void(__fastcall*)(void*, void*);

Fill_t o_fill = nullptr;
Show_t o_show = nullptr;
Apply_t o_apply = nullptr, o_reset = nullptr;
Changed_t o_changed = nullptr;
AddItem_t p_add_item = nullptr;
Callback_t g_game_callback = nullptr; // the game's, from the list (identical in every list it was checked in)

// The game's string as its list takes it: text, length, capacity (copied by the list).
struct GameString {
    const char* text;
    uint32_t length, capacity;
};

// Per settings tab (the menu and the game each build a settings view): its pending choice and how many items we added.
struct Tab {
    void* tab;
    int pending, items;
};
Tab g_tabs[4]{};
int g_next_tab = 0;
bool g_saved_warned = false;

Tab* find(void* tab)
{
    for (auto& t : g_tabs)
        if (tab && t.tab == tab) return &t;
    return nullptr;
}

uint8_t* aa_list(void* tab)
{
    auto* element = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(tab) + kTabAaList);
    return element ? *reinterpret_cast<uint8_t**>(element + kElementList) : nullptr;
}
uint32_t& pending_mode(void* tab) { return *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(tab) + kTabPendingMode); }

uint32_t list_value(const uint8_t* list, uint32_t i)
{
    const auto* data = *reinterpret_cast<const uint32_t* const*>(list + kValues);
    const uint32_t cap = *reinterpret_cast<const uint32_t*>(list + kValuesCap), head = *reinterpret_cast<const uint32_t*>(list + kValuesHead);
    return cap ? data[(head + i) % cap] : ~0u;
}

void save(int mode)
{
    const swml_result r = swml3::setting(L"render", L"antialiasing", aa::setting_name(mode));
    if (r != SWML_OK && !g_saved_warned) {
        g_saved_warned = true;
        swlog("antialiasing list: the choice is used but not saved (the loader can't write settings, %d)", int(r));
    }
}

void __fastcall callback_detour(void* ui, void* tab)
{
    g_game_callback(ui, tab);
    Tab* t = find(tab);
    if (!t) return;
    const uint32_t v = pending_mode(tab);
    if (v >= uint32_t(aa::kSmaa) && v < uint32_t(aa::kSmaa + t->items)) {
        t->pending = int(v);
        pending_mode(tab) = 1; // the game's mode: FXAA, whose slot our choices use
    } else {
        t->pending = aa::kGame;
    }
}

// Tabs already looked at (extended or left as they are): the list is extended once per tab.
void* g_tried[8]{};
int g_next_tried = 0;
bool tried(void* tab)
{
    for (void* t : g_tried)
        if (t == tab) return true;
    g_tried[g_next_tried] = tab;
    g_next_tried = (g_next_tried + 1) % 8;
    return false;
}

// Adds our items to a tab's list (on the thread that builds and shows the settings), once per tab.
void extend(void* tab, void* ui)
{
    if (tried(tab)) return;
    __try {
        uint8_t* list = aa_list(tab);
        const int items = aa::msaa_ready_ref().load() ? 3 : aa::smaa_ready_ref().load() ? 1 : 0;
        if (!list || !items) {
            swlog("antialiasing list: left as it is (%s)", !list ? "no list in the graphics tab" : "SMAA isn't available");
            return;
        }
        if (*reinterpret_cast<uint32_t*>(list + kCount) != 3 || list_value(list, 0) != 0 || list_value(list, 1) != 1 ||
            list_value(list, 2) != 2) {
            swlog("antialiasing list: not the game's three items, left as it is");
            return;
        }
        auto* cb = *reinterpret_cast<uint8_t**>(list + kCallback);
        if (*reinterpret_cast<void**>(list + kCallbackCtx) != tab || !cb ||
            (cb != reinterpret_cast<uint8_t*>(&callback_detour) && memcmp(cb, kGameCallback, sizeof kGameCallback) != 0)) {
            swlog("antialiasing list: its change callback isn't the checked code, left as it is");
            return;
        }
        if (cb != reinterpret_cast<uint8_t*>(&callback_detour)) g_game_callback = reinterpret_cast<Callback_t>(cb);
        for (int i = 0; i < items; ++i) {
            const char* text = aa::label(aa::kSmaa + i);
            const GameString s{text, uint32_t(strlen(text)), uint32_t(strlen(text) + 1)};
            p_add_item(list, ui, uint32_t(aa::kSmaa + i), &s);
        }
        if (*reinterpret_cast<uint32_t*>(list + kCount) != uint32_t(3 + items)) {
            swlog("antialiasing list: items weren't added as expected");
            return;
        }
        *reinterpret_cast<void**>(list + kCallback) = reinterpret_cast<void*>(&callback_detour);
        Tab* t = find(tab);
        if (!t) {
            t = &g_tabs[g_next_tab];
            g_next_tab = (g_next_tab + 1) % 4;
        }
        const int m = aa::mode();
        *t = Tab{tab, m < aa::kSmaa + items ? m : aa::kGame, items};
        static bool logged = false;
        if (!logged) {
            logged = true;
            swlog("antialiasing list: %s added after the game's None, FXAA and TAA", items == 3 ? "SMAA, MSAA x4 and MSAA x8" : "SMAA");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        swlog("antialiasing list: fault while adding items");
    }
}

void __fastcall fill_detour(void* tab, void* ui, void* resolutions, uint32_t resolution, void* settings)
{
    o_fill(tab, ui, resolutions, resolution, settings);
    extend(tab, ui);
}

void __fastcall show_detour(void* tab, void* settings, void* ui)
{
    // A tab built before this part was installed (a slow start) gets the items when it is first shown.
    if (!find(tab)) extend(tab, ui);
    Tab* t = find(tab);
    if (t && t->pending != aa::kGame && pending_mode(tab) == 1) {
        pending_mode(tab) = uint32_t(t->pending); // the game selects the item whose index is the pending mode
        o_show(tab, settings, ui);
        pending_mode(tab) = 1;
        return;
    }
    o_show(tab, settings, ui);
}

void __fastcall apply_detour(void* tab, void* app, void* ui, void* settings)
{
    o_apply(tab, app, ui, settings);
    Tab* t = find(tab);
    if (!t) return;
    const int m = pending_mode(tab) == 1 ? t->pending : aa::kGame;
    t->pending = m;
    if (m != aa::mode()) {
        aa::set_mode(m);
        save(m);
        swlog("antialiasing: %s", m == aa::kGame ? "the game's mode" : aa::label(m));
    }
}

void __fastcall reset_detour(void* tab, void* app, void* ui, void* settings)
{
    o_reset(tab, app, ui, settings);
    if (Tab* t = find(tab)) t->pending = aa::kGame;
    if (aa::mode() != aa::kGame) {
        aa::set_mode(aa::kGame);
        save(aa::kGame);
        swlog("antialiasing: the game's mode (graphics settings reset)");
    }
}

uint64_t __fastcall changed_detour(void* view, void* settings)
{
    const uint64_t r = o_changed(view, settings);
    if (uint8_t(r)) return r;
    const auto* v = static_cast<const uint8_t*>(view);
    if (!v[kViewShown] || *reinterpret_cast<const int*>(v + kViewTab) != 0) return r;
    const Tab* t = find(*reinterpret_cast<void* const*>(v + kViewGraphics));
    return t && t->pending != aa::mode() ? 1 : r;
}

bool install()
{
    p_add_item = game_ptr<AddItem_t>(kListAddItem);
    if (!p_add_item) return false;
    // The list is filled last: without the other hooks nothing is added (each of them does nothing for a tab whose
    // list wasn't extended).
    if (!hook_game(kShowGraphicsTab, reinterpret_cast<void*>(&show_detour), reinterpret_cast<void**>(&o_show)) ||
        !hook_game(kApplyGraphicsTab, reinterpret_cast<void*>(&apply_detour), reinterpret_cast<void**>(&o_apply)) ||
        !hook_game(kResetGraphicsTab, reinterpret_cast<void*>(&reset_detour), reinterpret_cast<void**>(&o_reset)) ||
        !hook_game(kSettingsChanged, reinterpret_cast<void*>(&changed_detour), reinterpret_cast<void**>(&o_changed)) ||
        !hook_game(kFillGraphicsTab, reinterpret_cast<void*>(&fill_detour), reinterpret_cast<void**>(&o_fill)))
        return false;
    swlog("antialiasing list: on (the extra choices are added when the graphics settings are built)");
    return true;
}

HookRegistrar reg{{"antialiasing list", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
