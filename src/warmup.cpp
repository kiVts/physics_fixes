
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "standalone_fast_spawn.h"
#if __has_include("status_line.h")
#include "status_line.h"
#else
static bool status_line(const char*, uint32_t = 0) { return false; } // an SDK without the status line: nothing is shown
#define SWML_STATUS_RGB(r, g, b) 0u
#endif

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_threads = 6;
std::vector<std::wstring> g_files;
std::atomic<size_t> g_next{0};
std::atomic<uint64_t> g_bytes{0};
uint64_t g_listed = 0;             // bytes of the files listed (set before the readers start)
bool g_status = true;              // [load] warmup_status
std::atomic<int> g_shown_pct{-1}; // last percentage put on the status line
std::atomic<int> g_done_threads{0}, g_failed{0};
ULONGLONG g_start = 0;

void show(int pct)
{
    if (!g_status) return;
    char text[32];
    snprintf(text, sizeof text, "PREWARMING %d%%", pct);
    status_line(text, SWML_STATUS_RGB(0xf2, 0xc8, 0x1a));
}

// Readers: after a file, shows the new percentage once per step (at most 100 calls in all).
void progress()
{
    if (!g_status || !g_listed) return;
    const int pct = int(std::min<uint64_t>(99, g_bytes.load(std::memory_order_relaxed) * 100 / g_listed));
    int was = g_shown_pct.load(std::memory_order_relaxed);
    while (pct > was)
        if (g_shown_pct.compare_exchange_weak(was, pct)) {
            show(pct);
            break;
        }
}

void list(const std::wstring& dir, std::vector<std::wstring>& out, int depth, uint64_t& bytes)
{
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth < 12 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) list(dir + L"\\" + n, out, depth + 1, bytes);
        } else {
            out.push_back(dir + L"\\" + n);
            bytes += (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

// Low CPU and disk priority. Wine has no background mode (the call fails): idle priority there instead, or these
// threads would read at normal priority while the first world loads.
void background()
{
    if (!SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN))
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
}

void reader()
{
    background();
    std::vector<char> buf(1 << 20);
    for (size_t i; (i = g_next.fetch_add(1)) < g_files.size();) {
        HANDLE h = CreateFileW(g_files[i].c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            g_failed++;
            continue;
        }
        DWORD got;
        while (ReadFile(h, buf.data(), DWORD(buf.size()), &got, nullptr) && got) g_bytes += got;
        CloseHandle(h);
        progress();
    }
    if (g_done_threads.fetch_add(1) + 1 != g_threads) return;
    const double seconds = (GetTickCount64() - g_start) / 1000.0;
    swlog("warm-up: %zu files, %.0f MB read in %.1f s on %d threads (%d couldn't be opened)", g_files.size(),
              g_bytes / 1048576.0, seconds, g_threads, int(g_failed));
    if (!g_status) return;
    // Done. With the files already in Windows' cache it takes ~2 s, before the game's first frame: the result stays
    // 20 s so it is seen, then the segment goes.
    char text[48];
    snprintf(text, sizeof text, "PREWARMED %.1f GB IN %.1f S", g_bytes / 1073741824.0, seconds);
    status_line(text, SWML_STATUS_RGB(0x40, 0xd0, 0x40));
    Sleep(20000);
    status_line(nullptr);
}

void start()
{
    background();
    g_start = GetTickCount64();
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe, n);
    dir.resize(dir.find_last_of(L'\\'));
    std::wstring rom = dir + L"\\rom";
    // What a load opens first, first: definitions, meshes, audio, tiles, then the rest of rom\, then the workshop items.
    if (g_status) status_line("PREWARMING...", SWML_STATUS_RGB(0xf2, 0xc8, 0x1a)); // listing ~14,000 files takes a moment
    uint64_t first_bytes = 0, all_rom = 0, workshop = 0;
    for (const wchar_t* sub : {L"\\data\\definitions", L"\\meshes", L"\\audio", L"\\data\\tiles"})
        list(rom + sub, g_files, 0, first_bytes);
    std::vector<std::wstring> rest;
    list(rom, rest, 0, all_rom); // all of rom\ (the folders above included: their files are skipped below, counted once)
    std::sort(g_files.begin(), g_files.end());
    for (auto& f : rest)
        if (!std::binary_search(g_files.begin(), g_files.end(), f)) g_files.push_back(f);
    std::wstring lower = dir;
    for (auto& c : lower) c = towlower(c);
    size_t common = lower.rfind(L"\\steamapps\\common\\");
    if (common != std::wstring::npos)
        list(dir.substr(0, common) + L"\\steamapps\\workshop\\content\\573090", g_files, 0, workshop);
    g_listed = all_rom + workshop;
    for (int i = 0; i < g_threads; i++) std::thread(reader).detach();
}

bool install()
{
    if (standalone_fast_spawn("start-up file warm-up")) return true;
    g_threads = std::clamp(int(GetPrivateProfileIntW(L"load", L"warmup_threads", 6, settings_ini())), 0, 32);
    g_status = GetPrivateProfileIntW(L"load", L"warmup_status", 1, settings_ini()) != 0;
    if (!g_threads) {
        swlog("warm-up: off in settings.ini");
        return true;
    }
    std::thread(start).detach();
    swlog("warm-up: reading rom\\ and the workshop folder in the background on %d threads", g_threads);
    return true;
}

HookRegistrar reg{{"start-up file warm-up", /*needs_known_build=*/false, &install}};

} // namespace
