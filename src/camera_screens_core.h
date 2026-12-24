// Camera screens (render_camera_screens.cpp): which frames draw what a vehicle's camera sees.
//
// The game hands the render thread one camera's picture to draw with each game tick, the camera that has waited longest,
// and draws it again in every frame until the next tick: the whole scene twice, two or three times for one tick at
// 165 frames a second. Once for each tick is enough; the picture stays on the screen meanwhile.
#pragma once
#include <cstdint>

namespace camera_screens {

class Once {
public:
    // A frame draws the player's view from `main` and the camera's from `camera` (the tick's packets); `handed_over`
    // counts the packets the render thread has taken. True: draw it.
    bool draw(const void* main, const void* camera, uint64_t handed_over, uint64_t now_ms)
    {
        // (the count tells ticks apart: a freed packet's memory comes back for a later one. Without a new packet, as in
        // a paused game, the picture is still drawn again after this long)
        if (main == main_ && camera == camera_ && handed_over == handed_over_ && now_ms - drawn_ms_ < kLongestMs) return false;
        main_ = main, camera_ = camera, handed_over_ = handed_over, drawn_ms_ = now_ms;
        return true;
    }

private:
    static constexpr uint64_t kLongestMs = 40;
    const void* main_ = nullptr;
    const void* camera_ = nullptr;
    uint64_t handed_over_ = 0;
    uint64_t drawn_ms_ = 0;
};

} // namespace camera_screens
