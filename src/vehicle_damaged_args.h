#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "vehicle_damaged_shapes.h"

namespace vehicle_damaged {

struct alignas(8) Arg {
    uint32_t tag;
    uint8_t pad0[0x84];
    double number;
    uint8_t pad1[8];
    uint64_t integer;
    uint8_t pad2[0x18];
};
static_assert(sizeof(Arg) == 0xb8, "argument element size");
static_assert(offsetof(Arg, number) == 0x88 && offsetof(Arg, integer) == 0x98, "argument element fields");

struct ArgRing {
    Arg* data;
    uint32_t cap, first, count;
};
static_assert(offsetof(ArgRing, cap) == 8 && offsetof(ArgRing, first) == 0xc && offsetof(ArgRing, count) == 0x10, "ring");

constexpr uint32_t kTagNumber = 0, kTagInteger = 4;
constexpr int kArgs = 6;

inline void build(Arg (&a)[kArgs], uint32_t vehicle, const int32_t* pos, int32_t damage, uint32_t body)
{
    memset(a, 0, sizeof a);
    a[0].tag = kTagInteger;
    a[0].integer = vehicle;
    a[1].tag = kTagNumber;
    a[1].number = static_cast<double>(damage);
    for (int i = 0; i < 3; i++) {
        a[2 + i].tag = kTagNumber;
        a[2 + i].number = static_cast<double>(pos[i]);
    }
    a[5].tag = kTagInteger;
    a[5].integer = body;
}

constexpr size_t kLen = 450;
constexpr const char* kPattern =
    "48 89 5c 24 10 48 89 74 24 18 48 89 7c 24 20 55 41 56 41 57 48 8b ec 48 83 ec 60 0f 29 74 24 50 "
    "66 41 0f 6e f1 49 8b f0 4c 8b f1 45 33 ff 4c 89 7d d0 4c 89 7d d8 44 89 7d e0 8b da 48 8d 4d d0 "
    "e8 ?? ?? ?? ?? c7 00 04 00 00 00 48 89 98 98 00 00 00 f3 0f e6 f6 48 8d 4d d0 e8 ?? ?? ?? ?? 44 "
    "89 38 f2 0f 11 b0 88 00 00 00 66 0f 6e 36 f3 0f e6 f6 48 8d 4d d0 e8 ?? ?? ?? ?? 44 89 38 f2 0f "
    "11 b0 88 00 00 00 66 0f 6e 76 04 f3 0f e6 f6 48 8d 4d d0 e8 ?? ?? ?? ?? 44 89 38 f2 0f 11 b0 88 "
    "00 00 00 66 0f 6e 76 08 f3 0f e6 f6 48 8d 4d d0 e8 ?? ?? ?? ?? 44 89 38 f2 0f 11 b0 88 00 00 00 "
    "8b 5d 40 48 8d 4d d0 e8 ?? ?? ?? ?? c7 00 04 00 00 00 48 89 98 98 00 00 00 e8 ?? ?? ?? ?? 41 89 "
    "86 ?? ?? ?? ?? 4c 89 7d c0 4c 89 7d c8 c7 45 c8 10 00 00 00 41 8d 57 11 48 8d 4d c0 e8 ?? ?? ?? "
    "?? 44 8b 45 c8 49 ff c0 48 8d 15 ?? ?? ?? ?? 48 8b 5d c0 48 8b cb e8 ?? ?? ?? ?? 90 4c 8d 45 d0 "
    "48 8d 55 c0 49 8b ce e8 ?? ?? ?? ?? 0f b6 f8 48 85 db 74 0c 48 8b cb e8 ?? ?? ?? ?? 4c 89 7d c8 "
    "e8 ?? ?? ?? ?? 48 8d 45 c0 48 89 45 20 4c 89 7d c0 48 c7 45 c8 10 00 00 00 ba 11 00 00 00 48 8d "
    "4d c0 e8 ?? ?? ?? ?? 44 8b 45 c8 49 ff c0 48 8d 15 ?? ?? ?? ?? 48 8b 4d c0 e8 ?? ?? ?? ?? 90 48 "
    "8b 4d c0 48 85 c9 74 05 e8 ?? ?? ?? ?? 40 84 ff 75 08 41 c7 46 ?? 05 00 00 00 48 8d 4d d0 e8 ?? "
    "?? ?? ?? 4c 8d 5c 24 60 49 8b 5b 28 49 8b 73 30 49 8b 7b 38 0f 28 74 24 50 49 8b e3 41 5f 41 5e "
    "5d c3";
// Offsets in the function: the first clock call, the Lua call, the name's lea (48 8d 15 disp32), the stores of the
// script's clock field (mov [r14+disp32], eax) and error state (mov dword [r14+disp8], 5).
constexpr size_t kClockCall = 0xd9, kLuaCall = 0x127, kNameLea = 0x108, kClockStore = 0xde, kStateStore = 0x192;

inline bool match(const uint8_t* p, const char* pattern = kPattern, size_t len = kLen)
{
    const char* s = pattern;
    for (size_t i = 0; i < len; i++) {
        while (*s == ' ') s++;
        if (!s[0] || !s[1]) return false;
        if (s[0] != '?') {
            char hex[3] = {s[0], s[1], 0};
            if (static_cast<uint8_t>(strtoul(hex, nullptr, 16)) != p[i]) return false;
        }
        s += 2;
    }
    while (*s == ' ') s++;
    return *s == 0;
}

// Target of the E8 rel32 call at p + off (p's own address = at).
inline uintptr_t call_target(const uint8_t* p, uintptr_t at, size_t off)
{
    int32_t rel;
    memcpy(&rel, p + off + 1, 4);
    return at + off + 5 + static_cast<intptr_t>(rel);
}

// Target of the rip-relative lea at p + off (7 bytes).
inline uintptr_t lea_target(const uint8_t* p, uintptr_t at, size_t off)
{
    int32_t rel;
    memcpy(&rel, p + off + 3, 4);
    return at + off + 7 + static_cast<intptr_t>(rel);
}

struct Fields {
    uint32_t clock = 0;
    uint8_t state = 0;
};
inline Fields fields(const uint8_t* p)
{
    Fields f;
    memcpy(&f.clock, p + kClockStore + 3, 4);
    f.state = p[kStateStore + 3];
    return f;
}

struct LuaFns {
    uintptr_t(__fastcall* new_string)(uintptr_t L, const char* s);         // luaS_new
    const uint8_t*(__fastcall* get_string)(uintptr_t table, uintptr_t ts); // luaH_getstr
    bool string_cache = false; // luaS_new's code checked: answer its cache hits without calling it
};
enum class Global { function, none, ask };
constexpr size_t kScriptLua = 8, kLuaTop = 0x10, kLuaGlobal = 0x18, kGlobalRegistry = 0x40, kTableArraySize = 0xc,
                 kTableArray = 0x10, kTableMeta = 0x28, kValueType = 8;
constexpr uint32_t kTypeTable = 0x45, kTypeFunction = 6;

template <typename T> inline T load(uintptr_t a)
{
    T v;
    memcpy(&v, reinterpret_cast<const void*>(a), sizeof v);
    return v;
}

constexpr size_t kStringCache = 0x1e8, kStringData = 0x18;
constexpr uint32_t kStringCacheSets = 53;
inline uintptr_t string_cache_hit(uintptr_t G, const char* s)
{
    const uintptr_t set = G + kStringCache + size_t(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(s)) % kStringCacheSets) * 16;
    for (int j = 0; j < 2; j++) {
        const uintptr_t p = load<uintptr_t>(set + size_t(j) * 8);
        if (strcmp(s, reinterpret_cast<const char*>(p + kStringData)) == 0) return p;
    }
    return 0;
}

// *L_out / *globals_out: the state and _G's TValue when the answer isn't "ask".
inline Global global_kind(uintptr_t script, const char* name, const LuaFns& fn, uintptr_t* L_out = nullptr,
                          uintptr_t* globals_out = nullptr)
{
    const uintptr_t L = load<uintptr_t>(script + kScriptLua);
    if (!L) return Global::ask;
    const uintptr_t G = load<uintptr_t>(L + kLuaGlobal);
    const uintptr_t registry = load<uintptr_t>(G + kGlobalRegistry);
    if (load<uint32_t>(registry + kTableArraySize) <= 1) return Global::ask;
    const uintptr_t globals = load<uintptr_t>(registry + kTableArray) + 0x10; // registry[2]
    uintptr_t ts = fn.string_cache ? string_cache_hit(G, name) : 0;
    if (!ts) ts = fn.new_string(L, name);
    if (load<uint32_t>(globals + kValueType) != kTypeTable) return Global::ask;
    const uintptr_t table = load<uintptr_t>(globals);
    const uintptr_t slot = reinterpret_cast<uintptr_t>(fn.get_string(table, ts));
    const uint32_t type = load<uint32_t>(slot + kValueType);
    if (L_out) *L_out = L;
    if (globals_out) *globals_out = globals;
    if (type == 0) return load<uintptr_t>(table + kTableMeta) ? Global::ask : Global::none;
    return (type & 0xf) == kTypeFunction ? Global::function : Global::none;
}

constexpr size_t kLuaCallAux = 0x97, kAuxNewString = 0x18, kAuxFinishGet = 0x54, kAuxGetString = 0x79;

inline bool resolve_lookup(uintptr_t lua, LuaFns* fns, uintptr_t* aux_out)
{
    const auto* lp = reinterpret_cast<const uint8_t*>(lua);
    if (lp[kLuaCallAux] != 0xE8 || !code_shape::match(lp, code_shape::kLuacallShapes)) return false;
    const uintptr_t aux = call_target(lp, lua, kLuaCallAux);
    const auto* ap = reinterpret_cast<const uint8_t*>(aux);
    if (!code_shape::match(ap, code_shape::kAuxgetstrShapes) ||
        !code_shape::match(reinterpret_cast<const uint8_t*>(call_target(ap, aux, kAuxFinishGet)), code_shape::kFinishgetShapes))
        return false;
    fns->new_string = reinterpret_cast<decltype(fns->new_string)>(call_target(ap, aux, kAuxNewString));
    fns->get_string = reinterpret_cast<decltype(fns->get_string)>(call_target(ap, aux, kAuxGetString));
    fns->string_cache = code_shape::match(reinterpret_cast<const uint8_t*>(fns->new_string), code_shape::kLuasnewShapes) != nullptr;
    *aux_out = aux;
    return true;
}

constexpr size_t kOpsOwner = 0x10, kScripts = 0x188, kScriptCap = 0x190, kScriptFirst = 0x194, kScriptCount = 0x198,
                 kScriptObject = 0x18;
template <typename Decide, typename Call, typename Skip>
inline void for_each_script(uintptr_t ops, int32_t damage, Decide&& decide, Call&& call, Skip&& skip)
{
    if (damage == 0) return;
    const uintptr_t owner = load<uintptr_t>(ops + kOpsOwner);
    const uint32_t count = load<uint32_t>(owner + kScriptCount);
    for (uint32_t i = 0; i != count; i++) {
        const uint32_t idx = static_cast<uint32_t>(load<uint32_t>(owner + kScriptFirst) + i) % load<uint32_t>(owner + kScriptCap);
        const uintptr_t script = load<uintptr_t>(load<uintptr_t>(owner + kScripts) + size_t(idx) * 8) + kScriptObject;
        if (decide(script)) call(script);
        else skip(script);
    }
}

} // namespace vehicle_damaged
