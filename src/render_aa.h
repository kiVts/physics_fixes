// Anti-aliasing choice shared by the render parts and the game's Antialiasing Mode list.
//
// The game keeps its own mode (0 None, 1 FXAA, 2 TAA; graphics_config.xml antialiasing_mode). The choices Physics
// Fixes adds run in the game's FXAA slot, so the game's mode stays FXAA (1) while one of them is chosen, and the game
// is never handed or saves a value it doesn't know: removing the mod leaves FXAA. The choice itself is [render]
// antialiasing (game, smaa, msaa4, msaa8).
#pragma once

#include <atomic>
#include <cwchar>

namespace aa {

// Values the list items carry; they follow the game's three items (the list's index is the value).
enum Mode : int { kGame = 0, kSmaa = 3, kMsaa4 = 4, kMsaa8 = 5 };

inline std::atomic<int>& mode_ref()
{
    static std::atomic<int> m{kGame};
    return m;
}
inline int mode() { return mode_ref().load(std::memory_order_relaxed); }
inline void set_mode(int m) { mode_ref().store(m, std::memory_order_relaxed); }

// What the render parts can draw: set by their install() (SMAA needs the FXAA slot, MSAA its own part too).
inline std::atomic<bool>& smaa_ready_ref()
{
    static std::atomic<bool> b{false};
    return b;
}
inline std::atomic<bool>& msaa_ready_ref()
{
    static std::atomic<bool> b{false};
    return b;
}

inline bool valid(int m) { return m == kGame || m == kSmaa || m == kMsaa4 || m == kMsaa8; }
inline bool smaa_post(int m) { return m == kSmaa || m == kMsaa4 || m == kMsaa8; } // SMAA in the FXAA slot
inline int msaa_samples(int m) { return m == kMsaa4 ? 4 : m == kMsaa8 ? 8 : 0; }

inline int parse(const wchar_t* s)
{
    if (!s) return kGame;
    if (_wcsicmp(s, L"smaa") == 0) return kSmaa;
    if (_wcsicmp(s, L"msaa4") == 0) return kMsaa4;
    if (_wcsicmp(s, L"msaa8") == 0) return kMsaa8;
    return kGame;
}
inline const wchar_t* setting_name(int m)
{
    switch (m) {
    case kSmaa: return L"smaa";
    case kMsaa4: return L"msaa4";
    case kMsaa8: return L"msaa8";
    default: return L"game";
    }
}
inline const char* label(int m) // the list item's text
{
    switch (m) {
    case kSmaa: return "SMAA";
    case kMsaa4: return "MSAA x4";
    case kMsaa8: return "MSAA x8";
    default: return "";
    }
}

} // namespace aa
