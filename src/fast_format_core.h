#pragma once
// sprintf "%f" and "%lld" without the CRT's printf machinery (fast_format.cpp). std::to_chars with chars_format::fixed
// and precision 6 is specified to give exactly what printf("%.6f") gives in the "C" locale (C++17 [charconv.to.chars]);
// for integers it is exactly "%lld". Values the fast path leaves alone return -1 (the caller uses the game's sprintf):
// non-finite values and magnitudes of 1e15 and up (long digit strings; the game's buffers are sized by its own use).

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
