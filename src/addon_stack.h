#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace addon_stack {

struct Value { uint64_t v; uint32_t type, pad; };
struct Call { Value *func, *top; }; // the start of Lua's record of a call
struct Lua {
    uint8_t before[0x10];
    Value* top;
    void* global;
    Call* call;
    const void* old_pc;
    Value *last, *stack; // last: the five slots after it are kept for errors
    uint8_t between[0x78];
    int32_t size; // slots
};
static_assert(sizeof(Value) == 0x10 && offsetof(Lua, top) == 0x10 && offsetof(Lua, call) == 0x20 && offsetof(Lua, last) == 0x30);
static_assert(offsetof(Lua, stack) == 0x38 && offsetof(Lua, size) == 0xb8);

constexpr int kKept = 5;  // slots after `last`
constexpr int kLevel = 3; // slots an entry takes when it is written: key, value, the key once more (and a table's value once more, right below its own entries)
constexpr int kAsk = 8;   // more than either function takes for one table (4 and 3)

inline bool sane(const Lua& l) { return l.stack && l.top >= l.stack && l.size > kKept && l.top <= l.stack + l.size && l.last == l.stack + (l.size - kKept); }

using Walk = uint64_t(__fastcall*)(void* script, Lua* lua, void* node, int32_t* depth);
using Read = uint64_t(__fastcall*)(void* script, Lua* lua, void* node);
using Check = int(__fastcall*)(Lua* lua, int slots);                                    // lua_checkstack

// Calls f with room for one table on the stack; what the script may use of its stack is afterwards what it was. false: no room (no memory, or a
// million slots), f wasn't called.
template <class F> bool with_room(Check check, Lua* lua, F&& f)
{
    Call* const call = lua->call;
    const ptrdiff_t limit = call->top - lua->stack;
    if (!(check(lua, kAsk) & 0xff)) return false;
    f();
    if (lua->call == call) call->top = lua->stack + limit;
    return true;
}

struct Seen { // by the game's thread that saves; read for the log
    std::atomic<uint64_t> tables{0}, past{0}, refused{0};
    int32_t deepest = 0, size = 0, over = 0; // of the last addon: slots it took, slots its stack had, how many of them were past its end
};

// One table: the game's own function with room for what it puts on the stack.
inline uint64_t walk(Walk orig, Check check, void* script, Lua* lua, void* node, int32_t* depth, Seen& seen)
{
    if (!sane(*lua)) return orig(script, lua, node, depth);
    if (*depth == 0) seen.deepest = seen.over = 0, seen.size = lua->size;
    const int32_t need = static_cast<int32_t>(lua->top - lua->stack) + kLevel;
    if (need > seen.deepest) seen.deepest = need;
    if (need > seen.size) seen.past.fetch_add(1, std::memory_order_relaxed), seen.over = seen.deepest - seen.size;
    seen.tables.fetch_add(1, std::memory_order_relaxed);
    uint64_t r = 0;
    if (!with_room(check, lua, [&] { r = orig(script, lua, node, depth); })) seen.refused.fetch_add(1, std::memory_order_relaxed); // this table is written as an empty one
    return r;
}
// One table read back. Its caller takes a value off the stack afterwards, so without room it is left to the game.
inline uint64_t read(Read orig, Check check, void* script, Lua* lua, void* node)
{
    uint64_t r = 0;
    if (!sane(*lua) || !with_room(check, lua, [&] { r = orig(script, lua, node); })) return orig(script, lua, node);
    return r;
}

} // namespace addon_stack
