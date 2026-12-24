// Reconstructed MSAA (render_msaa.cpp): the game's G-buffer pass drawn into a multisampled copy, lighting as before,
// and geometry edges rebuilt from the samples in the game's FXAA slot.
#pragma once

#include <windows.h>
#include <cstdint>

namespace msaa {

using GetProc = PROC(WINAPI*)(LPCSTR);

// The game's image in its FXAA slot (tonemapped), rebuilt at geometry edges from this frame's multisampled G-buffer:
// a texture of the same size (owned here, valid until the next call), or 0 (no multisampled G-buffer in this frame,
// another size, or off). Render thread, inside the game's FXAA draw; GL state is left as it was.
unsigned rebuild(GetProc get, unsigned input, int w, int h);

// Why the part switched itself off (nullptr while it works or hasn't run).
const char* failure();

// GPU time of the G-buffer pass (from its bind to the copy back, multisampled or not, for comparison) and of the
// edge rebuild, since the last call.
struct Timing {
    uint32_t frames;
    double gbuffer_ms, gbuffer_worst_ms;
    uint32_t rebuilds;
    double rebuild_ms;
    int samples;
};
Timing take_timing();

} // namespace msaa
