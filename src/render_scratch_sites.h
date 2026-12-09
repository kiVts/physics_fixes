#pragma once
#include <cstdint>
#include <cstring>

namespace render_scratch_sites {

inline uintptr_t call_target(uintptr_t site)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(site);
    if (p[0] != 0xE8) return 0;
    int32_t rel;
    memcpy(&rel, p + 1, 4);
    return site + 5 + rel;
}

// "mov edx, SIZE; lea rcx, [rsp + d8]; call helper" ending at the call
inline bool site_ok(uintptr_t site, uintptr_t helper)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(site);
    return call_target(site) == helper && p[-10] == 0xBA && p[-5] == 0x48 && p[-4] == 0x8D && p[-3] == 0x4C && p[-2] == 0x24;
}
inline uint32_t site_size(uintptr_t site)
{
    uint32_t size;
    memcpy(&size, reinterpret_cast<const uint8_t*>(site) - 9, 4);
    return size;
}

inline bool helper_ok(uintptr_t helper, uintptr_t amalloc, uintptr_t afree, uintptr_t image_lo, uintptr_t image_hi)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(helper);
    bool cmp = false;
    for (int i = 0; i + 3 <= 0x20; i++)
        if (p[i] == 0x39 && p[i + 1] == 0x51 && p[i + 2] == 0x08) cmp = true; // cmp [rcx+8], edx
    if (!cmp) return false;
    int calls = 0;
    bool freed = false, allocated = false, ended = false;
    for (int i = 0; i + 1 < 0x90; i++) {
        if (p[i] == 0xC3 && p[i + 1] == 0xCC) { // ret; int3: the end
            ended = true;
            break;
        }
        if (p[i] != 0xE8 || i + 5 > 0x90) continue;
        const uintptr_t t = call_target(helper + i);
        if (t < image_lo || t >= image_hi) continue;
        if (t == afree && !freed && !allocated) freed = true;
        else if (t == amalloc && freed && !allocated) allocated = true;
        else if (!allocated || ++calls > 1) return false;
    }
    return ended && freed && allocated;
}

inline bool find(uintptr_t first, uintptr_t amalloc, uintptr_t afree, uintptr_t image_lo, uintptr_t image_hi, uintptr_t out[2])
{
    const uintptr_t helper = call_target(first);
    if (!helper || helper == amalloc || !helper_ok(helper, amalloc, afree, image_lo, image_hi)) return false;
    if (!site_ok(first, helper) || site_size(first) != 0x4800) return false;
    for (uintptr_t a = first + 5; a < first + 0x1000; a++)
        if (*reinterpret_cast<const uint8_t*>(a) == 0xE8 && site_ok(a, helper) && site_size(a) == 0xc000) {
            out[0] = first;
            out[1] = a;
            return true;
        }
    return false;
}

} // namespace render_scratch_sites
