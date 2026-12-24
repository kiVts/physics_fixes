#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "standalone_fast_spawn.h"

#include <cstdint>
#include <cstring>

namespace {

struct Name {
    const unsigned char* bytes;
    uint32_t size;
    uint32_t capacity;
};

struct Names {
    const Name* names;
    uint32_t capacity;
    uint32_t head;
    uint32_t count;
};

using Mark_t = void (*)(void*, const uint8_t*, uint8_t*);
Mark_t g_orig = nullptr;

unsigned char lower_ascii(unsigned char byte)
{
    return byte >= 'A' && byte <= 'Z' ? static_cast<unsigned char>(byte + ('a' - 'A')) : byte;
}

bool same_name(const Name& a, const Name& b)
{
    if (a.size != b.size) return false;
    for (uint32_t i = 0; i < a.size; ++i)
        if (lower_ascii(a.bytes[i]) != lower_ascii(b.bytes[i])) return false;
    return true;
}

void mark_component(void* catalog, const uint8_t* list, uint8_t* component)
{
    if (!list || !component) {
        g_orig(catalog, list, component);
        return;
    }
    const auto& names = *reinterpret_cast<const Names*>(list + 0xf0);
    if (!names.count) {
        component[0x270] = 0;
        return;
    }
    const auto& key = *reinterpret_cast<const Name*>(component + 0x288);
    if (!names.names || names.count > names.capacity || names.head >= names.capacity || !key.bytes) {
        g_orig(catalog, list, component);
        return;
    }

    uint32_t index = names.head;
    for (uint32_t i = 0; i < names.count; ++i) {
        const Name& candidate = names.names[index];
        if (!candidate.bytes) {
            g_orig(catalog, list, component);
            return;
        }
        if (same_name(candidate, key)) {
            component[0x270] = 1;
            return;
        }
        if (++index == names.capacity) index = 0;
    }
    component[0x270] = 0;
}

bool install()
{
    if (standalone_fast_spawn("component name matching")) return true;
    const uintptr_t fn = native_find_pattern(
        "48 89 5C 24 20 4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 "
        "55 56 57 41 54 41 55 41 56 41 57 48 83 EC 50 49 8B F0 4C 8B C2 45 33 F6 "
        "41 8B FE 44 89 74 24 20 45 8B FE 8B 82 00 01 00 00 89 84 24 90 00 00 00");
    uintptr_t begin = 0, end = 0;
    if (!fn || !native_function_bounds(fn, &begin, &end) || begin != fn || end - fn != 0x1f6) return true;
    const auto* code = reinterpret_cast<const uint8_t*>(fn);
    if (memcmp(code + 0x4d,
               "\x41\x8b\x80\xfc\0\0\0\x41\x03\xc7\x33\xd2\x41\xf7\xb0\xf8\0\0\0"
               "\x8b\xda\x48\xc1\xe3\x04\x49\x03\x98\xf0\0\0\0", 32) ||
        memcmp(code + 0xe6, "\x8b\x96\x90\x02\0\0", 6) ||
        memcmp(code + 0x108, "\x48\x8b\x96\x88\x02\0\0", 7) ||
        memcmp(code + 0x1ce, "\xc6\x80\x70\x02\0\0\x01\xeb\x07\xc6\x86\x70\x02\0\0\0", 16))
        return true;
    if (!hook_address(fn, reinterpret_cast<void*>(&mark_component), reinterpret_cast<void**>(&g_orig))) return false;
    swlog("component filter: matching component names without temporary strings");
    return true;
}

HookRegistrar reg{{"component name matching", true, &install, HookSide::client}};

} // namespace
