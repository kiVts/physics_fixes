#pragma once
#include <cstdint>
#include <cstring>
#include <string>

namespace state_ahead {

// Length of the folder in "<folder>/vehicles/<number>.xml.bin" (or another file of a stored vehicle), with the last slash; 0: another path.
inline size_t folder_length(const char* path, size_t n)
{
    static constexpr char kVehicles[] = "/vehicles/";
    constexpr size_t k = sizeof kVehicles - 1;
    for (size_t i = 0; i + k < n; ++i) {
        if (memcmp(path + i, kVehicles, k) != 0) continue;
        size_t d = i + k;
        while (d < n && path[d] >= '0' && path[d] <= '9') ++d;
        const bool number = d > i + k, more = d < n && (path[d] == '.' || path[d] == '_');
        return i && number && more ? i + k : 0;
    }
    return 0;
}

inline std::string state_file(const std::string& folder, uint32_t id)
{
    return folder.empty() || !id ? std::string() : folder + std::to_string(id) + "_state.xml";
}

} // namespace state_ahead

// serialize.cpp: any thread. `files`: the file system the load works with; nothing is read when the game's last read of a stored
// vehicle went through another one. True: read.
bool read_state_file_ahead(const void* files, uint32_t vehicle);
// Nobody reads a file through the game's reader now, nor did in the last few milliseconds: a read ahead gets in nobody's way. (The game reads
// the stored vehicles one after another in one tick; reads in between made that tick 70-120 ms longer.)
bool file_reads_quiet();
bool stored_vehicles_known(); // the game has read a stored vehicle (a client in somebody else's world never does)
