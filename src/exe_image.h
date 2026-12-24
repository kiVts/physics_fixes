#pragma once
// The game's EXE file as it is on disk, laid out as the loader maps it (without relocations). For comparing code with an
// audited build where the code in memory already carries hooks and patches, this mod's own among them.
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace exe_image {

inline bool lay_out(const std::vector<uint8_t>& disk, std::vector<uint8_t>& mem)
{
    if (disk.size() < 4096) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(disk.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || size_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > disk.size())
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(disk.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) return false;
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    if (reinterpret_cast<const uint8_t*>(sec + nt->FileHeader.NumberOfSections) > disk.data() + disk.size()) return false;
    mem.assign(nt->OptionalHeader.SizeOfImage, 0);
    std::memcpy(mem.data(), disk.data(), std::min<size_t>({nt->OptionalHeader.SizeOfHeaders, disk.size(), mem.size()}));
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = sec[i];
        if (s.PointerToRawData + size_t(s.SizeOfRawData) > disk.size() || s.VirtualAddress >= mem.size()) return false;
        std::memcpy(mem.data() + s.VirtualAddress, disk.data() + s.PointerToRawData,
                    std::min<size_t>(s.SizeOfRawData, mem.size() - s.VirtualAddress));
    }
    return true;
}

inline bool load(const std::wstring& path, std::vector<uint8_t>& mem)
{
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) return false;
    return lay_out(std::vector<uint8_t>{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}, mem);
}

// The file a loaded module came from.
inline bool load_module(HMODULE module, std::vector<uint8_t>& mem)
{
    wchar_t path[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(module, path, DWORD(std::size(path)));
    return n && n < std::size(path) && load(path, mem);
}

} // namespace exe_image
