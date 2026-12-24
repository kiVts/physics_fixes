#pragma once
// Contract of the onTick name borrow ([vehicle_logic] lua_borrow_tick_name). One row per audited game build: the
// caller's 42-byte window, the "onTick" literal and the hashed code the patch depends on. A row is used on any build
// where it holds (the literal and every hashed function the same bytes at the same place), whatever the build number
// says, so an update that leaves this code alone keeps the borrow; one that changes any of it keeps the original
// allocation. On another build than its own, a row also needs everything its functions reach unchanged
// (gate_closures.h). New rows are only added for masked-identical code.
#include "gate_closures.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lua_tick {
inline constexpr size_t window_size = 42;
struct Binding { size_t rva, size; uint64_t hash; };
struct Build {
    uint32_t build;
    size_t callback_rva, window_offset, literal_rva;
    Binding bindings[7]; // caller, name allocator, and the lookup / ownership code it reaches
};
inline constexpr Build builds[] = {
    {0x6ae31989, 0x38ba70, 0xfe, 0xb62074, {
        {0x38ba70, 481, 0x66015eb93d5854cdull},
        {0x17ca10, 103, 0x975bba9132d7e1a2ull},
        {0x98120, 153, 0xd33c228245fc39e7ull},
        {0xb5640, 197, 0xee356b8f996f7eeeull},
        {0xb5580, 54, 0xcb676831ae056fabull},
        {0xb53f0, 388, 0x2a30dca6d4e28eb0ull},
        {0x1e6070, 696, 0x13c7620701538449ull}}},
    {0x6afb81d6, 0x38ba70, 0xfe, 0xb62ff4, {
        {0x38ba70, 481, 0x54061793597ca6e8ull},
        {0x17ca10, 103, 0xa684635cb1150223ull},
        {0x98120, 153, 0xd33c228245fc39e7ull},
        {0xb5640, 197, 0xee356b8f996f7eeeull},
        {0xb5580, 54, 0xcb676831ae056fabull},
        {0xb53f0, 388, 0x636e08bbf274b750ull},
        {0x1e6070, 696, 0x03cf3950b5fc15f9ull}}},
    {0x6afb8253, 0x29c9e0, 0xfe, 0x93c010, {
        {0x29c9e0, 481, 0xd9e7dd5d8d4d9958ull},
        {0xcf850, 103, 0x66c8736cd6f88855ull},
        {0x8cdc0, 153, 0xd33c228245fc39e7ull},
        {0xaa2e0, 197, 0xee356b8f996f7eeeull},
        {0xaa220, 54, 0xcb676831ae056fabull},
        {0xaa090, 388, 0x079b79545dfcc051ull},
        {0x11f860, 696, 0x05078aa9c723b699ull}}},
    {0x6b0b0b98, 0x38ba70, 0xfe, 0xb62ff4, {
        {0x38ba70, 481, 0x54061793597ca6e8ull},
        {0x17ca10, 103, 0xa684635cb1150223ull},
        {0x98120, 153, 0xd33c228245fc39e7ull},
        {0xb5640, 197, 0xee356b8f996f7eeeull},
        {0xb5580, 54, 0xcb676831ae056fabull},
        {0xb53f0, 388, 0x636e08bbf274b750ull},
        {0x1e6070, 696, 0x03cf3950b5fc15f9ull}}},
    {0x6b0b0094, 0x29d5d0, 0xfe, 0x93cc30, {
        {0x29d5d0, 481, 0x8bb60cc8e04baf5bull},
        {0xcf850, 103, 0x828478e2f5b671eeull},
        {0x8cdc0, 153, 0xeb4fca0229a49c07ull},
        {0xaa2e0, 197, 0xee356b8f996f7eeeull},
        {0xaa220, 54, 0xcb676831ae056fabull},
        {0xaa090, 388, 0x3f895bd24cf0c238ull},
        {0x11f880, 696, 0x7cfcc838be06b64full}}},
    {0x6b17ced0, 0x3ec950, 0xfe, 0xc389c4, {
        {0x3ec950, 481, 0x63b5b7e538563aecull},
        {0x184cc0, 128, 0x1413f89083098595ull},
        {0x9e630, 153, 0xd33c228245fc39e7ull},
        {0xbbb50, 197, 0xee356b8f996f7eeeull},
        {0xbba90, 54, 0xcb676831ae056fabull},
        {0xbb900, 388, 0xb9c55b0f4f4acda8ull},
        {0x244280, 696, 0xbfd6c515133a8199ull}}},
    {0x6b1d3ac3, 0x3ed940, 0xfe, 0xc399c4, {
        {0x3ed940, 481, 0xe51422ff50b85fa4ull},
        {0x184cc0, 128, 0xba58de90994fbf4dull},
        {0x9e630, 153, 0xd33c228245fc39e7ull},
        {0xbbb50, 197, 0xee356b8f996f7eeeull},
        {0xbba90, 54, 0xcb676831ae056fabull},
        {0xbb900, 388, 0x30a5631b65504ef9ull},
        {0x244cc0, 696, 0xe4d350db90875970ull}}},
    {0x6b21ad68, 0x3ef390, 0xfe, 0xc3bd84, {
        {0x3ef390, 481, 0xda772d68a58b1b9cull},
        {0x184cc0, 128, 0xa3cb850cd4571867ull},
        {0x9e630, 153, 0xd33c228245fc39e7ull},
        {0xbbb50, 197, 0xee356b8f996f7eeeull},
        {0xbba90, 54, 0xcb676831ae056fabull},
        {0xbb900, 388, 0x23aa9e215d8196d0ull},
        {0x2466a0, 696, 0x765e630dd78fdce3ull}}},
    // new build rows go above this line
};
inline uint64_t hash(const uint8_t* bytes, size_t size) {
    uint64_t value = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) value = (value ^ bytes[i]) * 1099511628211ull;
    return value;
}
// the row's literal and every binding hash hold on this image (and the window lies inside the hashed caller)
inline bool row_holds(const Build& b, const uint8_t* image, size_t image_size) {
    if (!image || b.literal_rva > image_size || 7 > image_size - b.literal_rva ||
        std::memcmp(image + b.literal_rva, "onTick", 7)) return false;
    if (b.callback_rva + b.window_offset + window_size > b.bindings[0].rva + b.bindings[0].size ||
        b.bindings[0].rva != b.callback_rva) return false;
    for (const auto& binding : b.bindings) {
        if (binding.rva > image_size || binding.size > image_size - binding.rva ||
            hash(image + binding.rva, binding.size) != binding.hash) return false;
    }
    return true;
}
// the first audited row that holds on this image (running: the game's build number; a row of another build also needs
// its closure), else nullptr (reads the image: callers guard faults)
inline const Build* verified(const uint8_t* image, size_t image_size, uint32_t running) {
    for (const Build& b : builds) // the build's own row first
        if (b.build == running && row_holds(b, image, image_size)) return &b;
    for (const Build& b : builds)
        if (row_holds(b, image, image_size) &&
            (b.build == running || gate_closure::first_changed("lua_tick", b.build, image, image_size) == 0))
            return &b;
    return nullptr;
}
inline std::array<uint8_t, window_size> replacement(const Build& b) {
    std::array<uint8_t, window_size> bytes;
    bytes.fill(0x90);
    const uint8_t instructions[] = {0x48, 0x8d, 0x05, 0, 0, 0, 0, 0x48, 0x89, 0x44, 0x24, 0x20, 0x31, 0xff};
    std::memcpy(bytes.data(), instructions, sizeof instructions);
    const int32_t displacement = int32_t(b.literal_rva - (b.callback_rva + b.window_offset + 7));
    std::memcpy(bytes.data() + 3, &displacement, sizeof displacement);
    return bytes;
}
void install();
// where install() wrote the window and the bytes it wrote (false: not installed); lua_gate::recheck allows them
bool installed_window(uintptr_t* at, const uint8_t** bytes, size_t* size);
}
