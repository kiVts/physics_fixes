// Pure helpers of map_thread.cpp (the full-screen map keeps the update thread), separate from the hooks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace map_thread {

// Calls (E8 rel32) in code[0, size) whose target is `target`; code_va is code[0]'s address. *site gets the last one's
// address. A plain byte search: every E8 whose displacement lands on the target counts, so a false match
// can only add to the count (and the part then stays off), never hide a real call.
inline int calls_to(const uint8_t* code, size_t size, uintptr_t code_va, uintptr_t target, uintptr_t* site)
{
    int n = 0;
    for (size_t i = 0; i + 5 <= size; ++i) {
        if (code[i] != 0xE8) continue;
        int32_t rel;
        std::memcpy(&rel, code + i + 1, 4);
        if (code_va + i + 5 + intptr_t(rel) != target) continue;
        ++n;
        if (site) *site = code_va + i;
    }
    return n;
}

// Mode: 0 off, 1 on, 2 on and off in turns of period_s (starting with on). Whether the game's stop
// of the update thread is skipped: only the per-frame update's own call (its return address is the one call site
// found at install), only in a role the settings cover (role_off: single player / hosting with
// update_thread_host=0), only while the mode says so. The per-frame update asks every frame while the map is open;
// open_kept = this opening was kept already (the previous ask was kept, under a second ago): an opening keeps its mode
// to the end, so a change of turn never stops the thread in the middle of one.
inline bool keep_thread(uintptr_t ret, uintptr_t site_ret, bool role_off, int mode, uint64_t ms_since_start, int period_s,
                        bool open_kept = false)
{
    if (!site_ret || ret != site_ret || role_off) return false;
    if (mode == 1) return true;
    if (mode != 2 || period_s <= 0) return false;
    if (open_kept) return true;
    return (ms_since_start / (uint64_t(period_s) * 1000)) % 2 == 0;
}

// The role gate: single player / hosting only with update_thread_host; clients always.
inline bool role_off(bool host, bool host_too) { return host && !host_too; }

inline long sleep_site(const uint8_t* code, size_t size, uintptr_t code_va, uintptr_t* iat_slot)
{
    long found = -1;
    for (size_t i = 0; i + 11 <= size; ++i) {
        if (code[i] != 0xB9 || code[i + 1] != 10 || code[i + 2] || code[i + 3] || code[i + 4]) continue;
        if (code[i + 5] != 0xFF || code[i + 6] != 0x15) continue;
        if (found >= 0) return -1;
        found = long(i);
        int32_t rel;
        std::memcpy(&rel, code + i + 7, 4);
        if (iat_slot) *iat_slot = code_va + i + 11 + intptr_t(rel);
    }
    return found;
}

// Whether a map frame skips the game's 10 ms sleep: only while the update thread is kept for the open map (the last
// kept ask under 250 ms ago: the per-frame update asks every frame while the map is open, so a closed map, a frame of
// the game's own mode or a screen without frames sleeps as the game does).
inline bool skip_sleep(bool enabled, uint64_t now_ms, uint64_t last_kept_ms)
{
    return enabled && last_kept_ms && now_ms >= last_kept_ms && now_ms - last_kept_ms < 250;
}

// The map's UI belongs to the main thread. Work on it that comes up in the world's tick on another thread while the map
// is open waits here until the main thread takes it. The same work asked for several times before that is done once; of
// two popup results the last one counts, as when both ran in order.
class UiWork {
public:
    struct Taken {
        uint64_t refresh_map = 0; // 0: nothing
        uint64_t popup_map = 0;   // 0: nothing
        int popup_result = 0;
        bool any() const { return refresh_map || popup_map; }
    };
    void refresh(uint64_t map)
    {
        std::lock_guard<std::mutex> lock(m_);
        w_.refresh_map = map;
    }
    void popup(uint64_t map, int result)
    {
        std::lock_guard<std::mutex> lock(m_);
        w_.popup_map = map;
        w_.popup_result = result;
    }
    Taken take()
    {
        std::lock_guard<std::mutex> lock(m_);
        const Taken t = w_;
        w_ = Taken{};
        return t;
    }

private:
    std::mutex m_;
    Taken w_;
};

// Whether a call to the map's UI comes from another thread than the main one, once the part is fully installed and the
// main thread is known (it presents frames long before there is a world). Such a call waits for the main thread only
// while the map is open (map_open): that is when it rebuilds the map's menu. With the map closed it runs where it is, as
// in the game.
inline bool defer_ui(bool active, uint32_t thread, uint32_t main_thread)
{
    return active && main_thread && thread != main_thread;
}

inline long open_flag_offset(const uint8_t* code, size_t size)
{
    long found = -1;
    for (size_t i = 0; i + 4 <= size; ++i) {
        if (code[i] != 0x80) continue;
        long off = -1;
        if (code[i + 1] == 0xB9 && i + 7 <= size && code[i + 6] == 0) {
            int32_t d;
            std::memcpy(&d, code + i + 2, 4);
            off = d;
        } else if (code[i + 1] == 0x79 && code[i + 3] == 0) {
            off = int8_t(code[i + 2]);
        } else {
            continue;
        }
        if (off < 0 || found >= 0) return -1;
        found = off;
    }
    return found;
}

// The map is open (its menu is shown and a settings refresh rebuilds it): the byte the refresh tests is 0.
inline bool map_open(const volatile uint8_t* map, long open_flag)
{
    return map && open_flag >= 0 && map[open_flag] == 0;
}

} // namespace map_thread
