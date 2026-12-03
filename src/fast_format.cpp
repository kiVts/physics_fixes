
#include "fast_format_core.h"
#include "format_route.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

constexpr uintptr_t kSprintf = 0x1400923c0; // int sprintf(char* buf, const char* fmt, ...)

using Sprintf3_t = int(__fastcall*)(char* buf, const char* fmt, uint64_t arg); // exactly one variadic argument
Sprintf3_t g_orig = nullptr;
uint8_t* g_stub = nullptr;

std::atomic<bool> g_ok{true};
std::atomic<int> g_check_f{512}, g_check_lld{512};
std::atomic<uint64_t> g_fast_f{0}, g_fast_lld{0}, g_fallback{0}, g_checked{0}, g_count{0};

bool check_due(std::atomic<int>& left)
{
    if (left.load(std::memory_order_relaxed) > 0 && left.fetch_sub(1, std::memory_order_relaxed) > 0) return true;
    return (g_count.fetch_add(1, std::memory_order_relaxed) & 63) == 0;
}

void mismatch(const char* fmt, const char* game, const char* ours)
{
    if (g_ok.exchange(false)) swlog("fast format: \"%s\" gave \"%s\", the game's sprintf \"%s\"; fast path off", fmt, ours, game);
}

int __fastcall fast_f(char* buf, const char* fmt, uint64_t bits)
{
    if (!g_ok.load(std::memory_order_relaxed)) return g_orig(buf, fmt, bits);
    double v;
    memcpy(&v, &bits, sizeof v); // a variadic double also travels in the integer register
    int n = fast_format::format_f(buf, v);
    if (n < 0) {
        g_fallback.fetch_add(1, std::memory_order_relaxed);
        return g_orig(buf, fmt, bits);
    }
    g_fast_f.fetch_add(1, std::memory_order_relaxed);
    if (check_due(g_check_f)) {
        char game[384];
        int m = g_orig(game, fmt, bits);
        g_checked.fetch_add(1, std::memory_order_relaxed);
        if (m != n || strcmp(game, buf) != 0) {
            mismatch(fmt, game, buf);
            return g_orig(buf, fmt, bits);
        }
    }
    return n;
}

int __fastcall fast_lld(char* buf, const char* fmt, uint64_t arg)
{
    if (!g_ok.load(std::memory_order_relaxed)) return g_orig(buf, fmt, arg);
    int n = fast_format::format_lld(buf, static_cast<int64_t>(arg));
    if (n < 0) {
        g_fallback.fetch_add(1, std::memory_order_relaxed);
        return g_orig(buf, fmt, arg);
    }
    g_fast_lld.fetch_add(1, std::memory_order_relaxed);
    if (check_due(g_check_lld)) {
        char game[64];
        int m = g_orig(game, fmt, arg);
        g_checked.fetch_add(1, std::memory_order_relaxed);
        if (m != n || strcmp(game, buf) != 0) {
            mismatch(fmt, game, buf);
            return g_orig(buf, fmt, arg);
        }
    }
    return n;
}

void log_window(void*)
{
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    if (!last) last = now;
    if (now - last < 60000) return;
    last = now;
    uint64_t f = g_fast_f.exchange(0), l = g_fast_lld.exchange(0), fb = g_fallback.exchange(0), c = g_checked.exchange(0);
    if (f || l || fb)
        swlog("fast format 60s: %llu \"%%f\" and %llu \"%%lld\" without the CRT, %llu left to the game's sprintf, %llu "
              "compared with it (all equal)%s",
              (unsigned long long)f, (unsigned long long)l, (unsigned long long)fb, (unsigned long long)c,
              g_ok.load() ? "" : "; FAST PATH OFF after a difference");
}

bool install()
{
    const wchar_t* ini = settings_ini();
    if (!GetPrivateProfileIntW(L"serialize", L"fast_format", 1, ini)) {
        swlog("fast format: off in settings");
        return true;
    }
    int checks = static_cast<int>(GetPrivateProfileIntW(L"serialize", L"check_calls", 512, ini));
    g_check_f.store(checks);
    g_check_lld.store(checks);
    g_stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_stub) return false;
    format_route::make(g_stub, reinterpret_cast<void*>(&fast_f), reinterpret_cast<void*>(&fast_lld), nullptr);
    if (!hook_game(kSprintf, g_stub, reinterpret_cast<void**>(&g_orig)) || !g_orig) {
        VirtualFree(g_stub, 0, MEM_RELEASE);
        g_stub = nullptr;
        return false;
    }
    format_route::set_original(g_stub, reinterpret_cast<void*>(g_orig)); // before the hook goes live (after every install)
    DWORD old;
    VirtualProtect(g_stub, 4096, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), g_stub, format_route::kSize);
    swml()->on_loop(swml_self(), &log_window, nullptr, nullptr, nullptr);
    swlog("fast format: the game's sprintf \"%%f\" / \"%%lld\" through std::to_chars, first %d of each checked (\"fast format 60s\")", checks);
    return true;
}

HookRegistrar reg{{"fast_format", /*needs_known_build=*/true, &install}};

} // namespace

// vehicle_mt.cpp (unlocked Lua): the routing stub and what it calls on for other formats; false = not hooked. The stub
// reads only the format text, the fast paths only their arguments and this file's atomics, so any thread may run them.
bool fast_format_hook(uintptr_t* detour, uintptr_t* next)
{
    if (!g_stub || !g_orig) return false;
    *detour = reinterpret_cast<uintptr_t>(g_stub);
    *next = reinterpret_cast<uintptr_t>(g_orig);
    return true;
}
