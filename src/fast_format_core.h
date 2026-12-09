#pragma once

#include <charconv>
#include <cmath>
#include <cstdint>

namespace fast_format {

constexpr int kMaxF = 32; // longest fast "%f" text: sign + 15 digits + '.' + 6 + zero

// Writes the text and its terminating zero into buf; returns the length (sprintf's return), or -1 to fall back.
inline int format_f(char* buf, double v)
{
    if (!std::isfinite(v) || std::fabs(v) >= 1e15) return -1;
    auto r = std::to_chars(buf, buf + kMaxF - 1, v, std::chars_format::fixed, 6);
    if (r.ec != std::errc()) return -1;
    *r.ptr = 0;
    return static_cast<int>(r.ptr - buf);
}

inline int format_lld(char* buf, int64_t v)
{
    auto r = std::to_chars(buf, buf + 24, v);
    if (r.ec != std::errc()) return -1;
    *r.ptr = 0;
    return static_cast<int>(r.ptr - buf);
}

} // namespace fast_format
