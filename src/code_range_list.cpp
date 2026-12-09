// swml_code_ranges export for every block of generated code in physics_fixes (code_range_list.h).
#include "code_range_list.h"

#include <atomic>
#include <cstdint>
#include <mutex>

namespace {
constexpr uint32_t kMax = 8;
SwmlCodeRange g_ranges[kMax];
std::atomic<uint32_t> g_count{0};
std::mutex g_mu;
} // namespace

bool publish_code_range(const SwmlCodeRange& range)
{
    std::lock_guard<std::mutex> lock(g_mu);
    uint32_t n = g_count.load(std::memory_order_relaxed);
    if (n >= kMax) return false;
    g_ranges[n] = range;
    g_count.store(n + 1, std::memory_order_release); // readers see the entry before the count that includes it
    return true;
}

extern "C" __declspec(dllexport) const SwmlCodeRange* __cdecl swml_code_ranges(uint32_t* count)
{
    uint32_t n = g_count.load(std::memory_order_acquire);
    if (count) *count = n;
    return n ? g_ranges : nullptr;
}
