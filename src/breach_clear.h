#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace breach_clear {

// The game's ring of pointers to groups.
struct Ring {
    void** data;
    uint32_t capacity, first, count, unused;
};
static_assert(sizeof(Ring) == 0x18);

struct Fns {
    void(__fastcall* destroy)(void* group); // the group's own lists
    void(__fastcall* free)(void* group, size_t size);
    void(__fastcall* clear)(void* ring);    // the game's clear; here only for a ring without groups: its array
    uint32_t size;                          // of a group
};

// The two calls for one group inside the clear's loop, and the group's size; the loop reads the ring as it is known here. Exactly one, or nothing.
struct Calls {
    size_t destroy = 0, free = 0; // where the calls are; 0: not found
    uint32_t size = 0;
};
inline Calls find_calls(const uint8_t* code, size_t n)
{
    Calls out;
    size_t loops = 0, found = 0, head = 0;
    for (size_t i = 0; i + 17 <= n; i++) {
        const uint8_t* p = code + i;
        if (p[0] == 0x8b && (p[1] & 0xc0) == 0x40 && p[2] == 0x0c && p[3] == 0x03 && (p[4] & 0xf8) == 0xc0 && p[5] == 0x33 && p[6] == 0xd2 &&
            p[7] == 0xf7 && (p[8] & 0xf8) == 0x70 && p[9] == 0x08 && p[10] == 0x48 && p[11] == 0x8b && p[13] == 0x48 && p[14] == 0x8b)
            loops++, head = i;
    }
    for (size_t i = 0; i + 29 <= n; i++) {
        const uint8_t* p = code + i;
        if (p[0] != 0x48 || p[1] != 0x8b || (p[2] & 0xf8) != 0xc8 || p[3] != 0xe8 || p[8] != 0xba || p[13] != 0x48 || p[14] != 0x8b || p[15] != p[2] ||
            p[16] != 0xe8 || p[21] != 0xff || (p[22] & 0xf8) != 0xc0 || p[23] != 0x3b || (p[24] & 0xc0) != 0x40 || p[25] != 0x10 || p[26] != 0x72)
            continue;
        found++;
        out.destroy = i + 3, out.free = i + 16;
        std::memcpy(&out.size, p + 9, 4);
    }
    if (loops != 1 || found != 1 || out.destroy < head || out.destroy > head + 64 || out.size < 0x10 || out.size > 0x1000) return {};
    return out;
}

class Later {
public:
    static constexpr uint32_t kLeast = 64; // fewer: at once, the game's way

    explicit Later(uint32_t slice_us = 500, uint32_t pause_ms = 1) : slice_us_(slice_us), pause_ms_(pause_ms) {}
    std::atomic<uint64_t> rings{0}, groups{0};
    std::atomic<uint64_t> waiting{0}; // groups not freed yet

    // False: nothing was touched, the caller clears it the game's way.
    bool take(void* at, const Fns& f)
    {
        auto* r = static_cast<Ring*>(at);
        if (!r || !r->data || r->count < kLeast || r->count > r->capacity || !f.destroy || !f.free || !f.clear) return false;
        std::lock_guard lock(m_);
        if (!started_) {
            try {
                std::thread([this] { run(); }).detach();
            } catch (...) {
                return false;
            }
            started_ = true;
        }
        jobs_.push_back({*r, f});
        waiting.fetch_add(r->count, std::memory_order_relaxed);
        r->data = nullptr; // as the game's clear leaves it
        r->capacity = r->first = r->count = 0;
        wake_.notify_one();
        return true;
    }

private:
    struct Job {
        Ring ring;
        Fns f;
    };

    void run()
    {
        for (;;) {
            Job j;
            {
                std::unique_lock lock(m_);
                wake_.wait(lock, [this] { return !jobs_.empty(); });
                j = jobs_.front();
                jobs_.pop_front();
            }
            using clock = std::chrono::steady_clock;
            auto began = clock::now();
            for (uint32_t i = 0; i < j.ring.count; i++) {
                if (void* g = j.ring.data[(j.ring.first + i) % j.ring.capacity]) j.f.destroy(g), j.f.free(g, j.f.size);
                waiting.fetch_sub(1, std::memory_order_relaxed);
                if (clock::now() - began < std::chrono::microseconds(slice_us_)) continue;
                std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms_));
                began = clock::now();
            }
            groups.fetch_add(j.ring.count, std::memory_order_relaxed);
            j.ring.first = j.ring.count = 0;
            j.f.clear(&j.ring);
            rings.fetch_add(1, std::memory_order_release);
        }
    }

    const uint32_t slice_us_, pause_ms_;
    std::mutex m_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    bool started_ = false;
};

} // namespace breach_clear
