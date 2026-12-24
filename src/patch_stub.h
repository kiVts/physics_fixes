#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace patch_stub {

inline int nibble(char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

// "48 8B ?? 05" -> bytes, -1 = any.
inline std::vector<int> parse(const char* hex)
{
    std::vector<int> out;
    for (const char* p = hex; *p;) {
        if (*p == ' ') {
            ++p;
            continue;
        }
        out.push_back(p[0] == '?' ? -1 : nibble(p[0]) << 4 | nibble(p[1]));
        p += 2;
    }
    return out;
}

inline bool matches(const uint8_t* p, const std::vector<int>& pat)
{
    for (size_t k = 0; k < pat.size(); ++k)
        if (pat[k] >= 0 && p[k] != pat[k]) return false;
    return true;
}

// The one place in [lo, hi) the pattern matches, or nullptr (none or several).
inline const uint8_t* find_unique(const uint8_t* lo, const uint8_t* hi, const std::vector<int>& pat)
{
    const uint8_t* found = nullptr;
    for (const uint8_t* p = lo; p + pat.size() <= hi; ++p) {
        if (!matches(p, pat)) continue;
        if (found) return nullptr;
        found = p;
    }
    return found;
}

// Target of a rel32 call / jump / jcc of `len` bytes at insn.
inline const uint8_t* rel_target(const uint8_t* insn, size_t len)
{
    int32_t r;
    memcpy(&r, insn + len - 4, 4);
    return insn + len + r;
}

struct Emit {
    uint8_t* base;
    size_t n = 0;
    bool range = true;
    void hex(const char* h)
    {
        for (int v : parse(h)) base[n++] = uint8_t(v);
    }
    void imm64(const void* p)
    {
        const uint64_t v = reinterpret_cast<uint64_t>(p);
        memcpy(base + n, &v, 8);
        n += 8;
    }
    void rel32(const uint8_t* target)
    {
        const intptr_t d = reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(base + n + 4);
        range = range && d == int32_t(d);
        const int32_t r = int32_t(d);
        memcpy(base + n, &r, 4);
        n += 4;
    }
    void align() { n = (n + 15) & ~size_t(15); }
};

inline void stub(Emit& e, const char* args, const void* fn)
{
    e.hex("55 48 89 E5");
    e.hex("50 51 52 41 50 41 51 41 52 41 53");
    e.hex("48 83 E4 F0 48 81 EC 90 00 00 00");
    e.hex("F3 0F 7F 44 24 20 F3 0F 7F 4C 24 30 F3 0F 7F 54 24 40");
    e.hex("F3 0F 7F 5C 24 50 F3 0F 7F 64 24 60 F3 0F 7F 6C 24 70");
    e.hex(args);
    e.hex("48 B8");
    e.imm64(fn);
    e.hex("FF D0 48 89 45 F8");
    e.hex("F3 0F 6F 44 24 20 F3 0F 6F 4C 24 30 F3 0F 6F 54 24 40");
    e.hex("F3 0F 6F 5C 24 50 F3 0F 6F 64 24 60 F3 0F 6F 6C 24 70");
    e.hex("48 8D 65 C8");
    e.hex("41 5B 41 5A 41 59 41 58 5A 59 58 5D C3");
}

inline bool write_call(uint8_t* site, size_t size, const uint8_t* to)
{
    const intptr_t d = reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(site + 5);
    if (d != int32_t(d) || size < 7 || size > 16) return false;
    uint8_t code[16];
    memset(code, 0x90, sizeof code);
    code[0] = 0xE8;
    const int32_t r = int32_t(d);
    memcpy(code + 1, &r, 4);
    code[5] = 0xFF, code[6] = 0xE0;
    DWORD old = 0;
    if (!VirtualProtect(site, size, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(site, code, size);
    DWORD ignored;
    VirtualProtect(site, size, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), site, size);
    return true;
}

// A page within +-2 GB of target (read+write until finish()).
inline uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    for (uintptr_t d = si.dwAllocationGranularity; d < 0x70000000; d += si.dwAllocationGranularity) {
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(uintptr_t(si.dwAllocationGranularity) - 1);
            if (auto* m = static_cast<uint8_t*>(
                    VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
                return m;
        }
    }
    return nullptr;
}

constexpr size_t kUnwindAt = 0xf00, kFunctionsAt = 0xf10, kMaxFunctions = 8;
struct Range {
    size_t begin, end;
};
inline bool finish(uint8_t* mem, size_t used, std::initializer_list<Range> stubs)
{
    if (used > kUnwindAt || stubs.size() > kMaxFunctions) return false;
    const uint8_t unwind[8] = {0x01, 4, 2, 0x05, 0x04, 0x03, 0x01, 0x50};
    memcpy(mem + kUnwindAt, unwind, sizeof unwind);
    auto* fns = reinterpret_cast<RUNTIME_FUNCTION*>(mem + kFunctionsAt);
    DWORD n = 0;
    for (const Range& r : stubs) fns[n++] = {DWORD(r.begin), DWORD(r.end), DWORD(kUnwindAt)};
    DWORD old = 0;
    if (!VirtualProtect(mem, 0x1000, PAGE_EXECUTE_READ, &old) ||
        !RtlAddFunctionTable(fns, n, reinterpret_cast<DWORD64>(mem)))
        return false;
    FlushInstructionCache(GetCurrentProcess(), mem, used);
    return true;
}

} // namespace patch_stub
