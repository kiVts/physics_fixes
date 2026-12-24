#pragma once
// SMAA 1x (render_smaa.cpp): the reference implementation (third_party/smaa, MIT) run in place of the game's FXAA
// draw, on the same tonemapped image, into the framebuffer and viewport the game bound for it. Render thread only.
#include <windows.h>
#include <cstdint>
#include <vector>

namespace smaa {

enum class Quality { high = 0, ultra = 1 }; // SMAA_PRESET_HIGH / SMAA_PRESET_ULTRA

using GetProc = PROC(WINAPI*)(LPCSTR);

// Draws SMAA of `input` (a 2D texture of w x h, the image the game's FXAA would read) into the bound draw framebuffer
// with the current viewport, and puts back every GL state it touched. False: nothing was drawn (not available, or it
// failed now: it stays off and failure() says why); the caller then draws the game's FXAA.
bool run(GetProc get_proc, unsigned input, int w, int h, Quality quality);

const char* failure();

struct Timing {
    uint32_t frames = 0;
    double total_ms = 0, worst_ms = 0;
};
Timing take_timing(int channel);
// GL errors the game had left set when SMAA ran (taken before its own calls), since the last call.
uint32_t take_game_errors(unsigned* last);
bool time_game_fxaa(GetProc get_proc, bool begin);

// Debug captures (render thread; [render] aa_capture): draws go to an offscreen w x h RGBA8 target while it is bound.
// capture_begin binds it (and the viewport), capture_read reads it, capture_end puts the caller's framebuffers and
// viewport back. Pixels are RGBA8, bottom row first (as GL and BMP store them).
bool capture_begin(GetProc get_proc, int w, int h);
bool capture_read(std::vector<uint8_t>& rgba);
void capture_end();
bool read_texture(GetProc get_proc, unsigned texture, int w, int h, std::vector<uint8_t>& rgba);
bool write_bmp(const wchar_t* path, const std::vector<uint8_t>& rgba, int w, int h);

} // namespace smaa
