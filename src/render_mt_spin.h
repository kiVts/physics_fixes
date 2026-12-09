#pragma once

namespace render_mt {

struct SpinPolicy {
    static constexpr int kMissesBeforeSleep = 3;
    int misses = 0; // wakes in a row that brought no loop

    bool spin() const { return misses < kMissesBeforeSleep; }
    void no_loop()
    {
        if (misses < kMissesBeforeSleep) ++misses;
    }
    void loop() { misses = 0; }
};

} // namespace render_mt
