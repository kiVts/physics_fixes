#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace mc_skip {

enum Kind : uint8_t {
    kPlain,    // its outputs follow its inputs (arithmetic, logic, compare, constants, properties, read / write)
    kHealing,  // state that settles again within its period (pulse, delta, timers, capacitor, blinker, PIDs)
    kLatching, // state that stays wrong once a change is missed (memory, latches, flip-flops, up/down, toggles, rto)
    kKeep,     // never skipped: Lua, video / audio, groups
    kUnknown,  // not in this list: never skipped (a new block class in a game update)
};

inline Kind kind_of(const std::string& n)
{
    static const char* const plain[] = {
        "abs", "add", "and", "clamp", "composite_binary_to_number", "composite_read_bool", "composite_read_f32",
        "composite_switchbox", "composite_write_bool", "composite_write_bool_large", "composite_write_f32",
        "composite_write_f32_large", "constant_bool", "constant_number", "divide", "equal", "function", "function_1_input",
        "function_8_inputs", "function_bool_4_inputs", "function_bool_8_inputs", "greater_than", "less_than", "modulo",
        "multiply", "nand", "nor", "not", "number_to_composite_binary", "numerical_junction", "numerical_switchbox", "or",
        "property_number", "property_output_bool", "property_output_number", "property_selector", "property_slider",
        "property_text", "property_toggle", "subtract", "threshold", "xor", "bridge_bool_input", "bridge_bool_output",
        "bridge_f32_input", "bridge_f32_output", "bridge_composite_input", "bridge_composite_output"};
    static const char* const healing[] = {"pulse", "delta", "ton", "tof", "rtf", "capacitor", "blinker", "pid_controller",
                                          "advanced_pid"};
    static const char* const latching[] = {"memory", "sr_latch", "jk_flip_flop", "push_to_toggle", "up_down", "rto"};
    static const char* const keep[] = {"lua_script", "group", "audio_switchbox", "video_switchbox", "bridge_audio_input",
                                       "bridge_audio_output", "bridge_video_input", "bridge_video_output"};
    for (const char* k : plain)
        if (n == k) return kPlain;
    for (const char* k : healing)
        if (n == k) return kHealing;
    for (const char* k : latching)
        if (n == k) return kLatching;
    for (const char* k : keep)
        if (n == k) return kKeep;
    return kUnknown;
}

// Whether an MC whose blocks have these kinds may skip at all (before looking at its outputs).
inline bool kinds_allow(const std::vector<Kind>& kinds, bool latching_ok)
{
    for (Kind k : kinds)
        if (k == kKeep || k == kUnknown || (k == kLatching && !latching_ok)) return false;
    return true;
}

// One of the MC's output slots: its index in the vehicle's output ring (-1 = not in it), feed kind, read by a part
// this PC still runs.
struct Out {
    int32_t index;
    int8_t kind;
    bool live;
};

// fed(index) -> the kind of the host's value for that ring index this tick, or -1. Every read output must be fed (an
// unread one needs nothing); an output missing from the ring keeps the MC running (its value couldn't come).
template <class Fed>
bool outputs_fed(const std::vector<Out>& outs, Fed fed)
{
    for (const Out& o : outs) {
        if (o.index < 0) return false;
        if (o.live && fed(uint16_t(o.index)) != o.kind) return false;
    }
    return true;
}

} // namespace mc_skip
