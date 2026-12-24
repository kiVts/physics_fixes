#pragma once
// The game's random numbers (rand(), and with it math.random of every script) are a sequence for each thread, and a new thread's
// starts at 1. The game draws all of a tick's numbers on one thread. With the vehicles' logic on several, each of ours went through the same
// sequence from the same start: twelve vehicles asking for a random number each in the same tick got a few different ones between them.
// So every thread gets a start of its own.
#include <cstdint>

namespace thread_random {

inline uint32_t seed(uint32_t worker, uint64_t now)
{
    uint64_t x = now + (uint64_t(worker) + 1) * 0x9e3779b97f4a7c15ull; // (splitmix64: neighbours come out far apart)
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return uint32_t((x ^ (x >> 31)) >> 16);
}

} // namespace thread_random
