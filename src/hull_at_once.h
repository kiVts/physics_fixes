#pragma once
// Hull tasks: hand them to the pool, or run them right where they are made? (hull_tasks.cpp has the why.) Decided by what both cost
// here and now, in processor cycles: a task, and handing one over (what the update thread pays for it). Pure, for hull_at_once_test.
#include <cstdint>

namespace hull_at_once {

struct Choice {
    static constexpr uint64_t kEnough = 200; // a window with fewer says nothing
    bool at_once = false;
    int dear = 0; // windows in a row in which the tasks were clearly dearer
    double task = 0, handing = 0;

    // One window (about a second): cycles and number of the tasks run, and of those handed over.
    void window(uint64_t task_cycles, uint64_t tasks, uint64_t handing_cycles, uint64_t handed)
    {
        if (handed >= kEnough) handing = double(handing_cycles) / double(handed);
        if (tasks < kEnough) return;
        task = double(task_cycles) / double(tasks);
        // The two bounds are apart so that it doesn't go back and forth. Back to the pool only after three windows in a row: on a full
        // processor a task is now and then interrupted for 10 ms, and one of those makes a whole second's average look dear.
        dear = task > 1.5 * handing ? dear + 1 : 0;
        if (!at_once && task < 0.8 * handing) at_once = true; // (never before the pool has run: handing is 0)
        else if (at_once && dear >= 3) at_once = false;
    }
};

} // namespace hull_at_once
