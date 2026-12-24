#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "native_text_field_signatures.h"

namespace editbox_font {

struct Range {
    const uint8_t* begin;
    size_t size;
};

// The function starting at `code` as its unwind data describes it (its primary entry).
inline Range function_of(uintptr_t code)
{
    DWORD64 base = 0;
    const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(code, &base, nullptr);
    if (!f || base + f->BeginAddress != code) return {nullptr, 0};
    return {reinterpret_cast<const uint8_t*>(code), size_t(f->EndAddress - f->BeginAddress)};
}

// Direct call targets in [p, p + n) that are function starts inside [image, image + image_size), in order.
inline std::vector<uintptr_t> calls_in(const uint8_t* p, size_t n, uintptr_t image, size_t image_size)
{
    std::vector<uintptr_t> out;
    for (size_t i = 0; i + 5 <= n; i++) {
        if (p[i] != 0xE8) continue;
        int32_t rel;
        memcpy(&rel, p + i + 1, 4);
        const uintptr_t t = reinterpret_cast<uintptr_t>(p + i + 5) + intptr_t(rel);
        if (t >= image && t < image + image_size && function_of(t).begin) out.push_back(t);
    }
    return out;
}

inline long find_once(const uint8_t* p, size_t n, const uint8_t* prefix, size_t np, const uint8_t* suffix, size_t ns,
                      int32_t* disp)
{
    long at = -1;
    for (size_t i = 0; i + np + 4 + ns <= n; i++) {
        if (memcmp(p + i, prefix, np) != 0 || memcmp(p + i + np + 4, suffix, ns) != 0) continue;
        if (at >= 0) return -1;
        at = long(i);
        memcpy(disp, p + i + np, 4);
    }
    return at;
}

inline constexpr uint8_t kUpdateLoad[] = {0x4C, 0x8B, 0xAE};
inline constexpr uint8_t kUpdateUse[] = {0x45, 0x8B, 0x7D, 0x18};
inline constexpr uint8_t kHelperLoad[] = {0x4C, 0x8B, 0xB1};
inline constexpr uint8_t kHelperUse[] = {0x41, 0x8B, 0x7E, 0x18};
inline constexpr size_t kHelperWindow = 0x60;

// The update among the calls of the function at `fn`: the one call target loading the font as kUpdateLoad/kUpdateUse
// exactly once. 0 when there is none, or two different ones.
inline uintptr_t update_called_by(uintptr_t fn, uintptr_t image, size_t image_size, int32_t* font)
{
    const Range r = function_of(fn);
    if (!r.begin) return 0;
    uintptr_t found = 0;
    for (uintptr_t t : calls_in(r.begin, r.size, image, image_size)) {
        const Range c = function_of(t);
        int32_t d = 0;
        if (!c.begin || find_once(c.begin, c.size, kUpdateLoad, sizeof kUpdateLoad, kUpdateUse, sizeof kUpdateUse, &d) < 0)
            continue;
        if (found && found != t) return 0;
        found = t;
        *font = d;
    }
    return found;
}

struct Sites {
    uintptr_t update = 0, helper = 0;
    int32_t font = 0;
    const char* missing = nullptr; // what wasn't found, when update is 0 but the init measures text
    bool measures = false;         // the text box init calls functions (1.15.28 and later); before, it called none
    bool game_checks = false;      // the game's own update tests the font for null after loading it: nothing to guard
};

inline constexpr uint8_t kUpdateTest[] = {0x4D, 0x85, 0xED};

// `pattern` ("4C 8B ?? ..", the SDK's text-field contract format) at p, every byte inside the image.
inline bool pattern_at(uintptr_t p, const char* pattern, uintptr_t image, size_t image_size)
{
    const size_t n = (strlen(pattern) + 1) / 3;
    if (p < image || p + n > image + image_size) return false;
    auto hex = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    for (size_t i = 0; i < n; i++) {
        const char* x = pattern + 3 * i;
        if (x[0] != '?' && reinterpret_cast<const uint8_t*>(p)[i] != ((hex(x[0]) << 4) | hex(x[1]))) return false;
    }
    return true;
}

inline bool game_checks_font_1532(uintptr_t update, uintptr_t image, size_t image_size)
{
    const char *update_full = nullptr, *helper_full = nullptr;
    for (const auto& sig : kNativeTextFieldSignatures1532) {
        if (!strcmp(sig.name, "visible_update")) update_full = sig.full;
        if (!strcmp(sig.name, "span_width")) helper_full = sig.full;
    }
    unsigned call = 0;
    for (const auto& c : kNativeTextFieldCalls1532)
        if (!call && !strcmp(c.caller, "visible_update") && !strcmp(c.callee, "span_width")) call = c.offset;
    if (!update_full || !helper_full || !call || !pattern_at(update, update_full, image, image_size)) return false;
    const auto* site = reinterpret_cast<const uint8_t*>(update + call);
    if (site[0] != 0xE8) return false;
    int32_t rel;
    memcpy(&rel, site + 1, 4);
    return pattern_at(update + call + 5 + intptr_t(rel), helper_full, image, image_size);
}

inline Sites find(uintptr_t vtable, uintptr_t image, size_t image_size)
{
    Sites s;
    const auto* slots = reinterpret_cast<const uintptr_t*>(vtable);
    const Range init = function_of(slots[1]);
    if (!init.begin) {
        s.measures = true;
        s.missing = "text box init (no unwind data at its vtable slot)";
        return s;
    }
    if (calls_in(init.begin, init.size, image, image_size).empty()) return s; // the pre-1.15.28 init: nothing to guard
    s.measures = true;
    int32_t font = 0, font3 = 0;
    const uintptr_t update = update_called_by(slots[1], image, image_size, &font);
    if (!update) {
        // the game fixed it itself: one of the init's calls loads the font and tests it before any use
        for (uintptr_t t : calls_in(init.begin, init.size, image, image_size)) {
            if (game_checks_font_1532(t, image, image_size)) {
                s.game_checks = true;
                return s;
            }
            const Range c = function_of(t);
            int32_t d = 0;
            if (c.begin && find_once(c.begin, c.size, kUpdateLoad, sizeof kUpdateLoad, kUpdateTest, sizeof kUpdateTest, &d) >= 0) {
                s.game_checks = true;
                return s;
            }
        }
        s.missing = "text box visible-range update (the text box init's calls don't match it)";
        return s;
    }
    if (update_called_by(slots[3], image, image_size, &font3) != update || font3 != font || font <= 0 || font > 0x1000) {
        s.missing = "text box visible-range update (text box update / font offset disagree)";
        return s;
    }
    const Range u = function_of(update);
    const std::vector<uintptr_t> calls = calls_in(u.begin, u.size, image, image_size);
    int32_t hfont = 0;
    const uintptr_t helper = calls.empty() ? 0 : calls.front();
    if (!helper || find_once(reinterpret_cast<const uint8_t*>(helper), kHelperWindow, kHelperLoad, sizeof kHelperLoad,
                             kHelperUse, sizeof kHelperUse, &hfont) < 0 || hfont != font) {
        s.missing = "text box span width helper";
        return s;
    }
    s.update = update;
    s.helper = helper;
    s.font = font;
    return s;
}

inline constexpr size_t kStubSize = 32, kSlotAt = 24;

inline void write_stub(uint8_t* p, int32_t font, bool float_result)
{
    uint8_t* e = p;
    auto put = [&](std::initializer_list<uint8_t> b) {
        for (uint8_t x : b) *e++ = x;
    };
    put({0x48, 0x8B, 0x81});
    memcpy(e, &font, 4);
    e += 4;
    put({0x48, 0x85, 0xC0});
    put({0x74, 0x06});                         // jz none (past the 6-byte jmp)
    put({0xFF, 0x25, 0x06, 0x00, 0x00, 0x00});
    if (float_result) put({0x0F, 0x57, 0xC0});
    put({0xC3});                               // ret
    while (e < p + kSlotAt) *e++ = 0xCC;
    memset(p + kSlotAt, 0, 8);
}

} // namespace editbox_font
