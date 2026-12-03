#pragma once
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace bullet_rtti {

inline bool executable(uintptr_t a)
{
    MEMORY_BASIC_INFORMATION mi{};
    if (!a || !VirtualQuery(reinterpret_cast<const void*>(a), &mi, sizeof mi) || mi.State != MEM_COMMIT) return false;
    return (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

inline uintptr_t slot_of(const char* rtti_class, int slot)
{
    const uintptr_t vt = native_find_vtable(rtti_class);
    if (!vt || slot < 0) return 0;
    uintptr_t f = 0;
    __try {
        f = *reinterpret_cast<const uintptr_t*>(vt + 8 * static_cast<size_t>(slot));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return executable(f) ? f : 0;
}

} // namespace bullet_rtti

inline uintptr_t bullet_virtual(uintptr_t ghidra_address, const char* rtti_class, int slot)
{
    const uintptr_t by_slot = bullet_rtti::slot_of(rtti_class, slot);
    if (dedicated_server()) {
        if (by_slot) return by_slot;
        swlog("bullet: %s slot %d isn't in this server's RTTI", rtti_class, slot);
        game_live(ghidra_address); // logs and counts the miss
        return 0;
    }
    const uintptr_t live = game_live(ghidra_address);
    if (live && by_slot && live != by_slot)
        swlog("bullet: %s slot %d is %p here, the port data says %p (%llx); the port data is used", rtti_class, slot,
              reinterpret_cast<void*>(by_slot), reinterpret_cast<void*>(live), static_cast<unsigned long long>(ghidra_address));
    return live;
}

inline bool hook_bullet(uintptr_t ghidra_address, const char* rtti_class, int slot, void* detour, void** original)
{
    if (!dedicated_server()) {
        bullet_virtual(ghidra_address, rtti_class, slot); // cross-check only
        return hook_game(ghidra_address, detour, original);
    }
    const uintptr_t f = bullet_virtual(ghidra_address, rtti_class, slot);
    return f && hook_address(f, detour, original);
}

struct BulletFn {
    uintptr_t address;
    const char* rtti_class;
    int slot;
};

// Every function found, before a part places its first hook (a part that hooked some and then failed would leave those
// hooks running without the rest). The first missing one is logged and counted as a miss.
inline bool bullet_all_found(std::initializer_list<BulletFn> fns)
{
    for (const BulletFn& f : fns) {
        const bool found = dedicated_server() ? bullet_rtti::slot_of(f.rtti_class, f.slot) != 0 : game_live_if_mapped(f.address) != 0;
        if (!found) {
            bullet_virtual(f.address, f.rtti_class, f.slot); // logs and counts the miss
            return false;
        }
    }
    return true;
}

namespace bullet_rtti {

// The rip-relative target of the instruction at p whose disp32 starts at p + at and which ends at p + len.
inline uintptr_t rip_target(const uint8_t* p, int at, int len)
{
    return reinterpret_cast<uintptr_t>(p) + len + *reinterpret_cast<const int32_t*>(p + at);
}

inline bool writable(uintptr_t a)
{
    MEMORY_BASIC_INFORMATION mi{};
    if (!a || !VirtualQuery(reinterpret_cast<const void*>(a), &mi, sizeof mi) || mi.State != MEM_COMMIT) return false;
    return (mi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)) != 0;
}

// "inc dword [rip+counter]; ... jmp qword [rip+var]" (48 FF 25): btAlignedFree's call through sAlignedFreeFunc.
inline uintptr_t free_jump(const uint8_t* p, int max)
{
    for (int i = 0; i + 7 <= max; i++) {
        if (p[i] == 0xCC && p[i + 1] == 0xCC) break; // end of the function
        if (p[i] == 0x48 && p[i + 1] == 0xFF && p[i + 2] == 0x25) {
            const uintptr_t var = rip_target(p + i, 3, 7);
            if (writable(var) && executable(*reinterpret_cast<const uintptr_t*>(var))) return var;
        }
    }
    return 0;
}

} // namespace bullet_rtti

inline void* bullet_aligned_free_var()
{
    const auto* f = reinterpret_cast<const uint8_t*>(bullet_rtti::slot_of("btCollisionDispatcher", 14));
    if (!f) return nullptr;
    __try {
        if (uintptr_t v = bullet_rtti::free_jump(f, 0x80)) return reinterpret_cast<void*>(v);
        for (int i = 0; i + 5 <= 0x80; i++) {
            if (f[i] == 0xCC && f[i + 1] == 0xCC) break;
            if (f[i] != 0xE9) continue;
            const auto* t = reinterpret_cast<const uint8_t*>(bullet_rtti::rip_target(f + i, 1, 5));
            // btAlignedFreeInternal: test rcx,rcx; je +N; inc dword [rip+counter]; jmp [rip+var]
            if (!bullet_rtti::executable(reinterpret_cast<uintptr_t>(t)) || t[0] != 0x48 || t[1] != 0x85 || t[2] != 0xC9 ||
                t[3] != 0x74 || t[5] != 0xFF || t[6] != 0x05)
                continue;
            if (uintptr_t v = bullet_rtti::free_jump(t + 11, 7)) return reinterpret_cast<void*>(v);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

inline uintptr_t bullet_vtable(uintptr_t ghidra_address, const char* rtti_class)
{
    const uintptr_t by_rtti = native_find_vtable(rtti_class);
    if (dedicated_server()) {
        if (by_rtti) return by_rtti;
        swlog("bullet: %s has no RTTI vtable on this server", rtti_class);
        game_live(ghidra_address); // logs and counts the miss
        return 0;
    }
    const uintptr_t live = game_live(ghidra_address);
    if (live && by_rtti && live != by_rtti)
        swlog("bullet: %s's vtable is %p here, the port data says %p (%llx); the port data is used", rtti_class,
              reinterpret_cast<void*>(by_rtti), reinterpret_cast<void*>(live), static_cast<unsigned long long>(ghidra_address));
    return live;
}

namespace bullet_rtti {

inline bool text_range(uintptr_t* begin, uintptr_t* end)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
            if (!memcmp(s->Name, ".text", 6)) {
                *begin = base + s->VirtualAddress;
                *end = *begin + s->Misc.VirtualSize;
                return true;
            }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

inline bool in_text(uintptr_t a)
{
    static uintptr_t b = 0, e = 0;
    if (!e && !text_range(&b, &e)) return false;
    return a >= b && a < e;
}

// The primary .pdata entry of the code at a (chained fragments followed back), or nullptr (leaf code).
inline PRUNTIME_FUNCTION primary_entry(uintptr_t a, DWORD64* image)
{
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(a, image, nullptr);
    for (int depth = 0; rf && depth < 16; depth++) {
        const auto* uw = reinterpret_cast<const uint8_t*>(*image + (rf->UnwindData & ~1u));
        if (!((uw[0] >> 3) & UNW_FLAG_CHAININFO)) return rf;
        rf = reinterpret_cast<PRUNTIME_FUNCTION>(const_cast<uint8_t*>(uw) + 4 + ((uw[2] + 1u) & ~1u) * 2);
    }
    return nullptr;
}

// A function starts at a: a primary .pdata entry begins there, or (leaf code without unwind data) a is 16-aligned after
// int3 padding.
inline bool function_start(uintptr_t a)
{
    if (!in_text(a) || !in_text(a - 1)) return false;
    DWORD64 image = 0;
    if (RtlLookupFunctionEntry(a, &image, nullptr)) {
        PRUNTIME_FUNCTION p = primary_entry(a, &image);
        return p && image + p->BeginAddress == a;
    }
    return (a & 15) == 0 && *reinterpret_cast<const uint8_t*>(a - 1) == 0xCC;
}

// The start of the function holding a, or 0 for leaf code.
inline uintptr_t function_of(uintptr_t a)
{
    DWORD64 image = 0;
    PRUNTIME_FUNCTION p = in_text(a) && RtlLookupFunctionEntry(a, &image, nullptr) ? primary_entry(a, &image) : nullptr;
    return p ? static_cast<uintptr_t>(image + p->BeginAddress) : 0;
}

// End of the function starting at f: its .pdata entry, followed by the fragments laid out right after it that chain back
// to it; leaf code ends at its int3 padding (at most 0x1000 bytes).
inline uintptr_t function_end(uintptr_t f)
{
    if (!in_text(f)) return 0;
    DWORD64 image = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(f, &image, nullptr);
    if (!rf) {
        const auto* p = reinterpret_cast<const uint8_t*>(f);
        for (int i = 0; i < 0x1000 && in_text(f + i + 1); i++)
            if (p[i] == 0xCC && p[i + 1] == 0xCC) return f + i;
        return 0;
    }
    uintptr_t end = static_cast<uintptr_t>(image + rf->EndAddress);
    for (int i = 0; i < 64; i++) {
        PRUNTIME_FUNCTION n = RtlLookupFunctionEntry(end, &image, nullptr);
        if (!n || image + n->BeginAddress != end || function_of(end) != f) break;
        end = static_cast<uintptr_t>(image + n->EndAddress);
    }
    return end;
}

inline uintptr_t rel32_target(uintptr_t at) { return at + 5 + *reinterpret_cast<const int32_t*>(at + 1); }

// The first direct call (E8 rel32) in [from, to) whose target is a function start, or 0; *site = where it is. An E8 byte
// inside another instruction can't pass for one: its "target" would also have to be a function start.
inline uintptr_t next_call(uintptr_t from, uintptr_t to, uintptr_t* site = nullptr)
{
    __try {
        for (uintptr_t p = from; p + 5 <= to; p++) {
            if (*reinterpret_cast<const uint8_t*>(p) != 0xE8) continue;
            const uintptr_t t = rel32_target(p);
            if (function_start(t)) {
                if (site) *site = p;
                return t;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

// The first match of `pattern` ("48 8B ?? 60": hex bytes, ?? = any) in [from, to), or 0.
inline uintptr_t find_bytes(uintptr_t from, uintptr_t to, const char* pattern)
{
    uint8_t b[32];
    bool any[32];
    int n = 0;
    auto hex = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    for (const char* s = pattern; *s && n < 32;) {
        if (*s == ' ') {
            s++;
        } else if (*s == '?') {
            any[n] = true, b[n++] = 0;
            s += s[1] == '?' ? 2 : 1;
        } else {
            any[n] = false, b[n++] = static_cast<uint8_t>(hex(s[0]) * 16 + hex(s[1]));
            s += 2;
        }
    }
    __try {
        for (uintptr_t p = from; p + n <= to; p++) {
            const auto* q = reinterpret_cast<const uint8_t*>(p);
            int k = 0;
            while (k < n && (any[k] || q[k] == b[k])) k++;
            if (k == n) return p;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

// Follows "jmp rel32" thunks (MSVC's jump stubs in vtables).
inline uintptr_t through_jumps(uintptr_t f)
{
    for (int i = 0; i < 4 && in_text(f) && *reinterpret_cast<const uint8_t*>(f) == 0xE9; i++) f = rel32_target(f);
    return f;
}

// "jmp qword [rip+var]" (48 FF 25 or FF 25) in [p, p + max) to a writable variable holding code: the variable, or 0.
inline uintptr_t jump_var(const uint8_t* p, int max)
{
    for (int i = 0; i + 6 <= max; i++) {
        if (p[i] == 0xCC && p[i + 1] == 0xCC) break;
        const int at = p[i] == 0x48 && p[i + 1] == 0xFF && p[i + 2] == 0x25 ? i + 1 : p[i] == 0xFF && p[i + 1] == 0x25 ? i : -1;
        if (at < 0) continue;
        const uintptr_t var = rip_target(p + at, 2, 6);
        if (writable(var) && executable(*reinterpret_cast<const uintptr_t*>(var))) return var;
    }
    return 0;
}

// Does the code in [from, to) call or jump (E8 / E9 rel32) to f?
inline bool reaches(uintptr_t from, uintptr_t to, uintptr_t f)
{
    __try {
        for (uintptr_t p = from; p + 5 <= to; p++) {
            const uint8_t op = *reinterpret_cast<const uint8_t*>(p);
            if ((op == 0xE8 || op == 0xE9) && rel32_target(p) == f) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

inline uintptr_t class_constructor(const char* rtti_class)
{
    const uintptr_t vt = native_find_vtable(rtti_class);
    uintptr_t tb = 0, te = 0;
    if (!vt || !text_range(&tb, &te)) return 0;
    const uintptr_t dtor = through_jumps(*reinterpret_cast<const uintptr_t*>(vt));
    const uintptr_t dtor_end = function_start(dtor) ? function_end(dtor) : 0;
    if (!dtor_end) return 0;
    uintptr_t found = 0;
    __try {
        for (uintptr_t p = tb + 1; p + 6 <= te; p++) {
            const auto* q = reinterpret_cast<const uint8_t*>(p);
            if (q[0] != 0x8D || (q[1] & 0xC7) != 0x05 || (q[-1] != 0x48 && q[-1] != 0x4C)) continue;
            if (rip_target(q, 2, 6) != vt) continue;
            const uintptr_t lea = p - 1;
            uintptr_t f = function_of(lea);
            if (!f && function_start(lea)) f = lea; // leaf constructor: the lea is its first instruction
            if (!f) return 0;
            if (f == dtor || reaches(dtor, dtor_end, f)) continue;
            if (found && found != f) return 0;
            found = f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return found;
}

} // namespace bullet_rtti

inline void* bullet_aligned_alloc_var()
{
    const auto* f = reinterpret_cast<const uint8_t*>(bullet_rtti::slot_of("btCollisionDispatcher", 13));
    if (!f) return nullptr;
    __try {
        if (uintptr_t v = bullet_rtti::jump_var(f, 0x40)) return reinterpret_cast<void*>(v);
        for (int i = 0; i + 5 <= 0x40; i++) {
            if (f[i] == 0xCC && f[i + 1] == 0xCC) break;
            if (f[i] != 0xE9) continue;
            const auto* t = reinterpret_cast<const uint8_t*>(bullet_rtti::rel32_target(reinterpret_cast<uintptr_t>(f + i)));
            // btAlignedAllocInternal: inc dword [rip+counter]; jmp [rip+var]
            if (!bullet_rtti::executable(reinterpret_cast<uintptr_t>(t)) || t[0] != 0xFF || t[1] != 0x05) continue;
            if (uintptr_t v = bullet_rtti::jump_var(t + 6, 7)) return reinterpret_cast<void*>(v);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

struct BulletProfileScope {
    uintptr_t* enter; // void (*)(const char* name)
    uintptr_t* leave; // void (*)()
    const char* name;
};
inline bool bullet_profile_scope_of(uintptr_t f, BulletProfileScope* out)
{
    using namespace bullet_rtti;
    const uintptr_t end = function_start(f) ? function_end(f) : 0;
    if (!end) return false;
    __try {
        const uintptr_t at = find_bytes(f, end, "48 8D 15 ?? ?? ?? ?? 48 8D 4C 24 ?? E8");
        if (!at) return false;
        const uint8_t n = *reinterpret_cast<const uint8_t*>(at + 11);
        const uintptr_t ctor = rel32_target(at + 12);
        const auto* c = reinterpret_cast<const uint8_t*>(ctor);
        const int o = c[0] == 0x40 ? 1 : 0;
        if (!function_start(ctor) || memcmp(c + o, "\x53\x48\x83\xEC\x20\x48\x8B\xD9\x48\x8B\xCA\xFF\x15", 13) != 0) return false;
        const uintptr_t enter = rip_target(c + o + 11, 2, 6);
        uintptr_t leave = 0;
        const uint8_t lea[5] = {0x48, 0x8D, 0x4C, 0x24, n};
        for (uintptr_t p = at + 17; p + 10 <= end; p++) {
            if (memcmp(reinterpret_cast<const void*>(p), lea, 5) != 0 || *reinterpret_cast<const uint8_t*>(p + 5) != 0xE8) continue;
            const uintptr_t t = rel32_target(p + 5);
            // sub rsp, 0x28; call [rip+leave]
            if (t != ctor && function_start(t) && !memcmp(reinterpret_cast<const void*>(t), "\x48\x83\xEC\x28\xFF\x15", 6))
                leave = rip_target(reinterpret_cast<const uint8_t*>(t) + 4, 2, 6);
        }
        if (!leave || enter == leave || !writable(enter) || !writable(leave) || !executable(*reinterpret_cast<const uintptr_t*>(enter)) ||
            !executable(*reinterpret_cast<const uintptr_t*>(leave)))
            return false;
        *out = BulletProfileScope{reinterpret_cast<uintptr_t*>(enter), reinterpret_cast<uintptr_t*>(leave),
                                  reinterpret_cast<const char*>(rip_target(reinterpret_cast<const uint8_t*>(at), 3, 7))};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool bullet_profile_zone_vars(BulletProfileScope* out)
{
    const uintptr_t solve = bullet_rtti::slot_of("btDiscreteDynamicsWorld", 37);
    return solve && bullet_profile_scope_of(solve, out);
}

inline uintptr_t bullet_update_single_aabb()
{
    using namespace bullet_rtti;
    const uintptr_t f = slot_of("btCollisionWorld", 1);
    const uintptr_t end = f ? function_end(f) : 0;
    const uintptr_t test = end ? find_bytes(f, end, "80 ?? 88 00 00 00 00") : 0;
    return test ? next_call(test, end) : 0;
}

inline uintptr_t bullet_collide_tt()
{
    using namespace bullet_rtti;
    const uintptr_t f = slot_of("btDbvtBroadphase", 3);
    const uintptr_t end = f ? function_end(f) : 0;
    uintptr_t at = end ? find_bytes(f, end, "4C 8B 47 60") : 0, site = 0;
    const uintptr_t first = at ? next_call(at, std::min(at + 0x18, end), &site) : 0;
    at = first ? find_bytes(site + 5, end, "4C 8B 47 60") : 0;
    const uintptr_t second = at ? next_call(at, std::min(at + 0x18, end)) : 0;
    return first && first == second ? first : 0;
}

inline uintptr_t bullet_refresh_contact_points()
{
    using namespace bullet_rtti;
    const uintptr_t f = slot_of("btBoxBoxCollisionAlgorithm", 1);
    const uintptr_t end = f ? function_end(f) : 0;
    const uintptr_t at = end ? find_bytes(f, end, "49 83 C0 10 48 8B D0 E8") : 0;
    const uintptr_t t = at ? rel32_target(at + 7) : 0;
    return t && function_start(t) ? t : 0;
}

inline uintptr_t bullet_ray_stack_load(int* reg = nullptr)
{
    using namespace bullet_rtti;
    const uintptr_t f = slot_of("btDbvtBroadphase", 5);
    if (!f) return 0;
    __try {
        for (uintptr_t p = f; p + 7 <= f + 0x40; p++) {
            const auto* q = reinterpret_cast<const uint8_t*>(p);
            if (q[0] != 0x48 || q[1] != 0x8B || (q[2] & 0xC7) != 0x81 || q[3] != 0xF8 || q[4] || q[5] || q[6]) continue;
            if (reg) *reg = (q[2] >> 3) & 7;
            return p;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

inline bool bullet_island_functions(uintptr_t* build, uintptr_t* process, uintptr_t* flush)
{
    using namespace bullet_rtti;
    const uintptr_t f = slot_of("btDiscreteDynamicsWorld", 37);
    const uintptr_t end = f ? function_end(f) : 0;
    if (!end) return false;
    __try {
        uintptr_t at = 0;
        for (uintptr_t p = f; (p = find_bytes(p, end, "8B ?? 88 01 00 00 E8")) != 0; p++) {
            const uint8_t rex = *reinterpret_cast<const uint8_t*>(p - 1), modrm = *reinterpret_cast<const uint8_t*>(p + 1);
            if ((rex == 0x48 || rex == 0x49) && (modrm & 0xF8) == 0x88) {
                at = p;
                break;
            }
        }
        const uintptr_t fl = at ? rel32_target(at + 6) : 0;
        if (!fl || !function_start(fl)) return false;
        uintptr_t last = 0, before = 0, site = 0;
        for (uintptr_t p = f, t; (t = next_call(p, at, &site)) != 0; p = site + 1) before = last, last = t;
        if (!last) return false;
        const uintptr_t lend = function_end(last);
        uintptr_t inner_site = 0;
        const uintptr_t inner = lend ? next_call(last, std::min(last + 0x30, lend), &inner_site) : 0;
        // a wrapper ends in its tail jump: "jmp rel32" as its last instruction
        const uintptr_t jump = inner && lend >= 5 && *reinterpret_cast<const uint8_t*>(lend - 5) == 0xE9 ? lend - 5 : 0;
        if (jump && function_start(rel32_target(jump))) { // buildAndProcessIslands
            *build = inner, *process = rel32_target(jump);
        } else {
            if (!before) return false;
            *build = before, *process = last;
        }
        *flush = fl;
        return *build != *process;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool bullet_game_allocators(uintptr_t* alloc, uintptr_t* free_fn)
{
    using namespace bullet_rtti;
    const auto var = reinterpret_cast<uintptr_t>(bullet_aligned_alloc_var());
    uintptr_t tb = 0, te = 0;
    if (!var || !text_range(&tb, &te)) return false;
    __try {
        uintptr_t setter = 0;
        for (uintptr_t p = tb; (p = find_bytes(p, te, "48 89 05")) != 0; p++) {
            if (rip_target(reinterpret_cast<const uint8_t*>(p), 3, 7) != var) continue;
            uintptr_t f = p;
            while (f > p - 0x40 && !function_start(f)) f--; // a leaf: back to its start
            if (!function_start(f) || (setter && setter != f)) return false;
            setter = f;
        }
        if (!setter) return false;
        uintptr_t a = 0, b = 0;
        for (uintptr_t p = tb; p + 5 <= te; p++) {
            if (*reinterpret_cast<const uint8_t*>(p) != 0xE8 || rel32_target(p) != setter) continue;
            uintptr_t ca = 0, cb = 0;
            for (uintptr_t q = p - 0x20; q < p; q++) {
                const auto* x = reinterpret_cast<const uint8_t*>(q);
                if (x[0] == 0x48 && x[1] == 0x8D && x[2] == 0x0D) ca = rip_target(x, 3, 7);      // lea rcx, [rip+alloc]
                else if (x[0] == 0x48 && x[1] == 0x8D && x[2] == 0x15) cb = rip_target(x, 3, 7);
            }
            if (!function_start(ca) || !function_start(cb) || (a && (a != ca || b != cb))) return false;
            a = ca, b = cb;
        }
        if (!a) return false;
        *alloc = a, *free_fn = b;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool bullet_compound_walk(uintptr_t* walk, uintptr_t* process)
{
    using namespace bullet_rtti;
    const uintptr_t f = slot_of("btCompoundCompoundCollisionAlgorithm", 1);
    const uintptr_t end = f ? function_end(f) : 0;
    const uintptr_t at = end ? find_bytes(f, end, "F2 0F 11 ?? 24 20") : 0;
    const uintptr_t w = at ? next_call(at, std::min(at + 0x40, end)) : 0;
    const uintptr_t wend = w ? function_end(w) : 0;
    const uintptr_t leaves = wend ? find_bytes(w, wend, "4D 8B C4 49 8B D7") : 0;
    const uintptr_t p = leaves ? next_call(leaves, std::min(leaves + 0x10, wend)) : 0;
    if (!p) return false;
    *walk = w, *process = p;
    return true;
}

inline uintptr_t bullet_compound_add_child()
{
    using namespace bullet_rtti;
    uintptr_t tb = 0, te = 0, found = 0;
    if (!text_range(&tb, &te)) return 0;
    for (uintptr_t p = tb; (p = find_bytes(p, te, "FF 81 88 00 00 00")) != 0; p++) {
        const uintptr_t f = function_of(p);
        if (!f || p - f >= 0x80 || !find_bytes(p + 6, p + 0x60, "FF 50 58")) continue;
        if (found && found != f) return 0;
        found = f;
    }
    return found;
}

inline uintptr_t bullet_convex_hull_support()
{
    using namespace bullet_rtti;
    auto most_called = [](uintptr_t f, int* count) -> uintptr_t {
        const uintptr_t end = function_end(f);
        uintptr_t targets[256];
        int counts[256] = {}, n = 0;
        for (uintptr_t p = f, site = 0, t; end && n < 256 && (t = next_call(p, end, &site)) != 0; p = site + 1) {
            int k = 0;
            while (k < n && targets[k] != t) k++;
            if (k == n) targets[n++] = t;
            counts[k]++;
        }
        int best = -1, second = 0;
        for (int k = 0; k < n; k++) {
            if (best < 0 || counts[k] > counts[best]) {
                if (best >= 0) second = counts[best];
                best = k;
            } else if (counts[k] > second) {
                second = counts[k];
            }
        }
        if (best < 0 || counts[best] == second) return 0; // no single most-called function
        *count = counts[best];
        return targets[best];
    };
    const uintptr_t gjk = through_jumps(slot_of("btGjkPairDetector", 1));
    int n = 0;
    const uintptr_t nonvirtual = gjk && function_start(gjk) ? most_called(gjk, &n) : 0;
    const uintptr_t support = nonvirtual && n >= 4 ? most_called(nonvirtual, &n) : 0;
    return support && n == 2 ? support : 0;
}

struct BulletStepFns {
    uintptr_t apply_damping, integrate_transform, integrate_internal, predictive_internal;
};
inline bool bullet_step_functions(BulletStepFns* out)
{
    using namespace bullet_rtti;
    auto after = [](uintptr_t f, const char* pattern, uintptr_t* site) -> uintptr_t {
        const uintptr_t end = f ? function_end(f) : 0;
        const uintptr_t at = end ? find_bytes(f, end, pattern) : 0;
        return at ? next_call(at, std::min(at + 0x18, end), site) : 0;
    };
    const uintptr_t predict = slot_of("btDiscreteDynamicsWorld", 34);
    const uintptr_t pend = predict ? function_end(predict) : 0;
    uintptr_t site = 0;
    const uintptr_t damping = after(predict, "F6 ?? A0 01 00 00 03", &site);
    uintptr_t xform = damping ? next_call(site + 5, std::min(site + 0x40, pend)) : 0;
    if (xform) {
        const uintptr_t xend = function_end(xform);
        const uintptr_t lin = xend && xend - xform < 0x40 ? find_bytes(xform, xend, "48 8D 91 90 03 00 00") : 0;
        if (lin) xform = next_call(lin, xend); // the wrapper: its one call
    }
    const uintptr_t integrate = after(slot_of("btDiscreteDynamicsWorld", 35), "8B ?? D0 01 00 00", nullptr);
    const uintptr_t predictive = after(slot_of("btDiscreteDynamicsWorld", 40), "8B ?? D0 01 00 00", nullptr);
    if (!damping || !xform || !integrate || !predictive) return false;
    *out = BulletStepFns{damping, xform, integrate, predictive};
    return true;
}

inline uintptr_t bullet_dbvt_collide()
{
    using namespace bullet_rtti;
    const uintptr_t f = slot_of("btDbvtBroadphase", 7);
    const uintptr_t end = f ? function_end(f) : 0;
    return end ? next_call(f, end) : 0;
}
