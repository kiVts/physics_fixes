#include "bullet_rtti.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "text_index.h"

#include <atomic>

namespace {
using namespace text_index;

constexpr uintptr_t kSearch = 0x14020ac40;  // (string out, key) -> out
constexpr uintptr_t kFill = 0x140204680;    // (definitions): every row anew
constexpr uintptr_t kReserve = 0x14017cbb0; // (string, bytes)

using Search_t = Str*(__fastcall*)(Str* out, const Str* key);
using Fill_t = void(__fastcall*)(void* definitions);
using Reserve_t = void(__fastcall*)(Str* s, uint32_t bytes);
using Texts_t = const uint8_t*(__fastcall*)();
Search_t g_search = nullptr;
Fill_t g_fill = nullptr;
Reserve_t g_reserve = nullptr;
Texts_t g_texts = nullptr;
uint32_t g_table = 0;
Index g_index;
std::atomic<bool> g_on{false};
std::atomic<uint32_t> g_uses{0};
uint32_t g_check = 64;

const Entry* find_safe(const Str* key)
{
    __try {
        return g_index.find(*reinterpret_cast<const Table*>(g_texts() + g_table), key->ptr, key->size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_on = false; // (its lock may still be held: nobody asks it again)
        return nullptr;
    }
}

Str* __fastcall search_detour(Str* out, const Str* key)
{
    if (!g_on.load(std::memory_order_relaxed) || !out || !key || !key->ptr) return g_search(out, key);
    const Entry* e = find_safe(key);
    const Str* s = !e ? nullptr : e->translated.size ? &e->translated : &e->text;
    if (!s || !s->ptr) return g_search(out, key);
    const uint32_t use = g_uses.fetch_add(1, std::memory_order_relaxed);
    if (use < g_check || use % 4096 == 0) {
        const Str want = *s;
        g_search(out, key);
        if (out->size != want.size || memcmp(out->ptr, want.ptr, want.size) != 0) {
            g_on = false;
            swlog("texts: the index gives another text than the game's search for one key; the game searches again");
        }
        return out;
    }
    *out = Str{};
    out->size = s->size; // as the game does it: the length, then room for it
    g_reserve(out, s->size + 1);
    memcpy(const_cast<char*>(out->ptr), s->ptr, size_t(s->size) + 1);
    return out;
}

void __fastcall fill_detour(void* definitions)
{
    g_index.forget();
    g_fill(definitions);
    g_index.forget();
}

bool install()
{
    const wchar_t* ini = settings_ini();
    if (!GetPrivateProfileIntW(L"ui", L"text_index", 1, ini)) {
        swlog("texts: found by the game's own search (off in settings.ini)");
        return true;
    }
    g_check = GetPrivateProfileIntW(L"ui", L"text_index_check", 64, ini);
    const uintptr_t fn = game_live(kSearch), end = fn ? bullet_rtti::function_end(fn) : 0;
    const Place p = end > fn ? read_search(reinterpret_cast<const uint8_t*>(fn), end - fn) : Place{};
    g_reserve = game_ptr<Reserve_t>(kReserve);
    if (!p.table || !g_reserve || !game_live(kFill)) {
        game_code_missing("the search for translated texts");
        return true;
    }
    g_texts = reinterpret_cast<Texts_t>(reinterpret_cast<uintptr_t>(p.texts));
    g_table = p.table;
    // the one that tells about new rows first
    g_on = hook_game(kFill, reinterpret_cast<void*>(&fill_detour), reinterpret_cast<void**>(&g_fill)) &&
           hook_game(kSearch, reinterpret_cast<void*>(&search_detour), reinterpret_cast<void**>(&g_search));
    swlog("texts: %s", g_on ? "found by an index (the workbench's parts list is sorted by name without a freeze)" : "found by the game's own search (not hooked)");
    return true;
}
HookRegistrar reg{{"texts found by an index", true, &install, HookSide::client}};

} // namespace
