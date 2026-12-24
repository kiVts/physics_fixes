#pragma once
// Types of the generated contracts (lua_gate_contract_<build>.h), one per audited build. A contract is picked by
// content, not by the game's build number: the first whose code units and data pins all hold on the running game.
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace lua_gate {
struct Anchor { uint8_t len; uint8_t bytes[64]; uint32_t rva; }; // rva: its audited place (the data pins are absolute)
// read-only bytes the build's proof compared (FNV-1a of `size` raw bytes at rva), and relocated pointers among them
// (the rva they point to)
struct DataPin { uint32_t rva, size; uint64_t hash; };
struct PointerPin { uint32_t rva, target; };
struct Unit { uint8_t anchor; int32_t delta; uint32_t size; uint64_t hash; };
struct Named { const char* name; uint16_t unit; uint8_t allowed; };
struct LockedName { const char* name; uint8_t anchor; int32_t delta; };
struct Contract {
    uint32_t build;
    const Anchor* anchors;
    size_t num_anchors;
    const Unit* units;
    size_t num_units;
    const Named* named;
    size_t num_named;
    const LockedName* locked;
    size_t num_locked;
    uint16_t precall_unit, timeout_hook_unit, alloc_unit, caller_unit, http_tail_unit;
    uint32_t precall_site_offset;
    uint16_t clock_unit; // the game's ms clock: the SWML core hooks it (update-loop fix)
    uint16_t timer_unit; // the game's other clock: the SDK's flight-pass timer detour (native_draw.h) may sit on it
    const DataPin* data_pins;
    size_t num_data_pins;
    const PointerPin* pointer_pins;
    size_t num_pointer_pins;
};
inline constexpr uint8_t kSiteBytes[6] = {0x48, 0x8b, 0xcb, 0x41, 0xff, 0xd6};
}
