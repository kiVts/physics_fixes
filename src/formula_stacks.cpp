#include "formula_stacks.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <new>

namespace {
using namespace formula_stacks;

constexpr uintptr_t kAlignedMalloc = 0x1409b2d6c;
constexpr int kLoadSlot = 7;
using HandOut_t = Object*(__fastcall*)();
using AlignedMalloc_t = void*(__cdecl*)(size_t size, size_t align);
AlignedMalloc_t g_alloc = nullptr;

struct Node {
    Object object{};
    Node* next = nullptr;
};
struct Kind {
    const char* block; // a function block of this kind
    HandOut_t orig = nullptr;
    uintptr_t evaluator = 0;
    const Object* first = nullptr; // the game's own, as it was made; nobody uses it any more
    Node* free = nullptr;          // of threads that have ended
};
Kind g_kinds[2] = {{"c_microprocessor_component_function"}, {"c_microprocessor_component_function_bool_4_inputs"}};
SRWLOCK g_lock = SRWLOCK_INIT;

struct Mine {
    Node* node[2] = {};
    ~Mine()
    {
        AcquireSRWLockExclusive(&g_lock);
        for (int k = 0; k < 2; ++k)
            if (node[k]) node[k]->next = g_kinds[k].free, g_kinds[k].free = node[k], node[k] = nullptr;
        ReleaseSRWLockExclusive(&g_lock);
    }
};
thread_local Mine tl_mine;

Node* get(int k)
{
    AcquireSRWLockExclusive(&g_lock);
    Node* n = g_kinds[k].free;
    if (n) g_kinds[k].free = n->next;
    ReleaseSRWLockExclusive(&g_lock);
    if (n) return n;
    n = new (std::nothrow) Node;
    if (n && copy(*g_kinds[k].first, n->object, g_alloc)) return n;
    return nullptr; // no memory: what was got stays behind
}
template <int K> Object* __fastcall hand_out()
{
    Node*& mine = tl_mine.node[K];
    if (!mine) mine = get(K);
    return mine ? &mine->object : g_kinds[K].orig();
}
constexpr HandOut_t kOurs[2] = {&hand_out<0>, &hand_out<1>};

bool function_starts(uint64_t a)
{
    uintptr_t begin = 0, end = 0;
    return native_function_bounds(uintptr_t(a), &begin, &end) && begin == a;
}
bool find_kind(const Kind& kind, Found& found)
{
    __try {
        const auto* slots = reinterpret_cast<const uintptr_t*>(native_find_vtable(kind.block));
        uintptr_t begin = 0, end = 0;
        if (!slots || !native_function_bounds(slots[kLoadSlot], &begin, &end) || begin != slots[kLoadSlot]) return false;
        if (!find(reinterpret_cast<const uint8_t*>(begin), std::min<size_t>(end - begin, 0x600), begin, function_starts, found)) return false;
        uintptr_t from = 0, to = 0;
        return native_function_bounds(uintptr_t(found.hand_out), &from, &to) && hands_out(reinterpret_cast<const uint8_t*>(from), to - from);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool start()
{
    if (!GetPrivateProfileIntW(L"vehicle_logic", L"formula_stacks", 1, settings_ini())) {
        swlog("formula stacks: one for the whole game (off in settings.ini)");
        return false;
    }
    Found found[2];
    g_alloc = game_live_if_mapped(kAlignedMalloc) ? game_ptr<AlignedMalloc_t>(kAlignedMalloc) : nullptr;
    if (!g_alloc || !find_kind(g_kinds[0], found[0]) || !find_kind(g_kinds[1], found[1])) {
        game_code_missing("the formula evaluators' stack");
        swlog("formula stacks: one for the whole game (its code isn't the one known)");
        return false;
    }
    for (int k = 0; k < 2; ++k) {
        g_kinds[k].evaluator = uintptr_t(found[k].evaluator);
        g_kinds[k].first = reinterpret_cast<HandOut_t>(uintptr_t(found[k].hand_out))();
        if (!is_new(*g_kinds[k].first)) {
            swlog("formula stacks: one for the whole game (it looks different from what was expected)");
            return false;
        }
    }
    for (int k = 0; k < 2; ++k)
        if (!hook_address(uintptr_t(found[k].hand_out), reinterpret_cast<void*>(kOurs[k]), reinterpret_cast<void**>(&g_kinds[k].orig))) return false;
    swlog("formula stacks: every thread has its own (numbers and booleans)");
    return true;
}

bool install()
{
    formula_stacks_on();
    return true;
}
HookRegistrar reg{{"formula stacks", /*needs_known_build=*/false, &install}};

} // namespace

bool formula_stacks_on()
{
    static const bool on = start(); // (mods start on one thread)
    return on;
}
bool formula_evaluator(uintptr_t function) { return function && (function == g_kinds[0].evaluator || function == g_kinds[1].evaluator); }
