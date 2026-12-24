// The game's key table, as much of it as moving one default takes: Export Model (vehicle editor) is on F11 by default, the
// same key as Fullscreen / Windowed, so one press would do both. It moves to F10 together with its default: the game saves
// only keys that differ from their default, so nothing is written to the player's save and the default is what marks a table
// as done (a player who then picks F11 for it keeps that).
#pragma once
#include <cstdint>
#include <cstring>

namespace export_key {

constexpr uint32_t kStride = 0x58, kMaxEntries = 0x400, kFewest = 0x80;
constexpr size_t kName = 0x00, kNameLength = 0x08, kId = 0x10, kKey = 0x28, kDefaultKey = 0x2c;
constexpr int32_t kF10 = 57, kF11 = 58; // the game's key codes

enum class Result {
    moved,
    kept,   // not on its default any more: the player's own choice, or moved before
    taken,  // F10 does something else
    unknown // not the known table
};

template <class T> T get(const uint8_t* at)
{
    T v;
    std::memcpy(&v, at, sizeof v);
    return v;
}

// `table`: the live keys or a Controls page's copy of them. Entries are numbered from 0; the first that isn't ends the table.
inline Result move(uint8_t* table)
{
    static constexpr char kExport[] = "action_editor_export_model";
    if (!table) return Result::unknown;
    uint8_t* found = nullptr;
    bool f10_used = false;
    uint32_t n = 0;
    for (; n < kMaxEntries; ++n) {
        uint8_t* e = table + n * kStride;
        const auto* name = get<const char*>(e + kName);
        const uint32_t length = get<uint32_t>(e + kNameLength);
        if (get<int32_t>(e + kId) != int32_t(n) || !name || !length || length > 64) break;
        if (length == sizeof kExport - 1 && !std::memcmp(name, kExport, length)) found = e;
        else if (get<int32_t>(e + kKey) == kF10) f10_used = true;
    }
    if (!found || n < kFewest) return Result::unknown;
    if (get<int32_t>(found + kDefaultKey) != kF11 || get<int32_t>(found + kKey) != kF11) return Result::kept;
    if (f10_used) return Result::taken;
    std::memcpy(found + kKey, &kF10, 4);
    std::memcpy(found + kDefaultKey, &kF10, 4);
    return Result::moved;
}

} // namespace export_key
