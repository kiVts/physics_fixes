#pragma once
#include <cmath>
#include <cstdint>

namespace sound_progress {

// --- music end ---------------------------------------------------------------------------------------------------

struct Track {
    const void* instance = nullptr;
    const void* descriptor = nullptr;
    int last_tile = -1;    // tile index in the stream's ring last seen playing (-1: none yet)
    double last_pos = 0;   // its position in that tile (frames)
    uint32_t passes = 0;   // music updates seen
    bool done = false;     // the stream reached its end
    bool timed = false;    // 1.15.32: first_ms holds the game clock when the track was first seen
    uint32_t first_ms = 0;
};

// Observation of a stream: tile = index of the playing tile in the descriptor's ring (-1 when not known or not started),
// pos = position in it, tiles = tiles in the ring, frames = frames of the playing tile (0 while it loads),
// near_end = frames before the last tile's end that count as the end (the stop fades over one mixer block).
inline bool observe(Track& t, int tile, double pos, int tiles, int frames, int near_end)
{
    if (t.done) return true;
    t.passes++;
    if (tile < 0 || tiles <= 0 || tile >= tiles || !std::isfinite(pos)) return false;
    // At a tile change the mixer stores the new tile a few instructions before it sets the position back to 0: a read
    // in between pairs the new tile with the old tile's end. A position at or past the tile's end is never kept.
    if (frames > 0 && pos >= double(frames)) return false;
    if (t.last_tile >= 0 && (tile < t.last_tile || (tile == t.last_tile && pos + 0.5 < t.last_pos))) t.done = true; // wrapped
    if (tile == tiles - 1 && frames > 0 && pos >= double(frames - near_end)) t.done = true;
    t.last_tile = tile;
    t.last_pos = pos;
    return t.done;
}

// The track's update count before the game's own update adds one and stops the track when float(count) > duration x 60:
// held below that until the stream is done, then past it. A track without a duration is left alone. passes = updates
// seen: a track held for twice its length plus 10 s (its data never loaded, or muted all along) ends after all.
inline uint32_t count_before_update(uint32_t count, float duration_s, bool done, uint32_t passes = 0)
{
    if (!(duration_s > 0.0f)) return count;
    if (!done && double(passes) > 2.0 * double(duration_s) * 60.0 + 600.0) done = true;
    if (done) return count > 0x7fff0000u ? count : 0x7fff0000u;
    const float limit = std::floor(duration_s * 60.0f);
    if (!(limit >= 1.0f)) return count;
    const uint32_t hold = limit >= 4.0e9f ? 0xfffffff0u : uint32_t(limit) - 1u;
    return count < hold ? count : hold;
}

inline uint32_t start_before_update(uint32_t start, uint32_t now, float duration_s, bool done, uint32_t first,
                                    uint32_t margin = 100)
{
    if (!(duration_s > 0.0f) || !(duration_s < 4.0e6f)) return start;
    const double limit = std::floor(double(duration_s) * 1000.0);
    if (!done && double(uint32_t(now - first)) > 2.0 * limit + 10000.0) done = true;
    if (done) return uint32_t(now - uint32_t(limit) - 1000u);
    if (!(limit > double(margin))) return start;
    const uint32_t hold = uint32_t(limit) - margin;
    return uint32_t(now - start) > hold ? uint32_t(now - hold) : start;
}

// --- one-shots through silence --------------------------------------------------------------------------------------

// After the mixer said "finished" for a one-shot: true when it really is (stopped, never started, or at its end), false
// when it only fell silent: then pos moves on by one block (block_frames output frames at the sound's pitch).
// state: 0 not started, 1 playing, 2 stopping. frames: the sound's frames (0 while its data loads).
inline bool really_finished(int state, int frames, double& pos, int block_frames, float pitch)
{
    if (state != 1) return true;
    if (!std::isfinite(pos) || pos < 0) return true;
    if (frames <= 0) return true; // its data isn't loaded: nothing to keep a place in (the game's end)
    if (pos >= double(frames)) return true;
    if (block_frames <= 0 || block_frames > (1 << 20)) return true;
    float p = std::isfinite(pitch) ? pitch : 1.0f;
    p = p < 0.01f ? 0.01f : (p > 4.0f ? 4.0f : p);
    pos += double(block_frames) * double(p);
    return pos >= double(frames);
}

} // namespace sound_progress
