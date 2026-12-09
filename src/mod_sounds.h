#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace mod_sounds {

// ---------------------------------------------------------------------------------------------------------------------
// WAV (RIFF/WAVE, PCM 8 or 16-bit, 1 or 2 channels) -> 16-bit interleaved samples. Anything else fails closed.

struct Pcm {
    std::vector<int16_t> samples; // frames * channels, interleaved
    int channels = 0;
    int rate = 0;
    int frames = 0;
};

enum class Wav { ok, not_wav, malformed, unsupported, empty, too_long };

inline const char* wav_text(Wav w)
{
    switch (w) {
    case Wav::ok: return "ok";
    case Wav::not_wav: return "not a RIFF/WAVE file";
    case Wav::malformed: return "malformed WAV file";
    case Wav::unsupported: return "WAV format other than PCM 8/16-bit mono/stereo";
    case Wav::empty: return "WAV file without samples";
    case Wav::too_long: return "WAV file too long";
    }
    return "?";
}

inline uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }

inline bool is_riff_wave(const uint8_t* p, size_t n)
{
    return p && n >= 12 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "WAVE", 4) == 0;
}

inline constexpr int kMinRate = 1000, kMaxRate = 384000;
// The game resamples to 44100 Hz into a buffer of frames * 8 bytes sized by a 32-bit count: keep both well inside.
inline constexpr double kMaxOutFrames = double(1 << 27);

inline Wav parse_wav(const uint8_t* p, size_t n, Pcm* out)
{
    if (!is_riff_wave(p, n)) return Wav::not_wav;
    size_t at = 12;
    const uint8_t* fmt = nullptr;
    uint32_t fmt_size = 0;
    const uint8_t* data = nullptr;
    size_t data_size = 0;
    while (!data && at + 8 <= n) {
        const uint8_t* id = p + at;
        const uint32_t size = rd32(p + at + 4);
        const size_t body = at + 8, left = n - body;
        if (memcmp(id, "data", 4) == 0) {
            data = p + body;
            data_size = size <= left ? size : left; // writers that never fixed up the size (or a cut file): what is there
            break;
        }
        if (size > left) return Wav::malformed;
        if (memcmp(id, "fmt ", 4) == 0) {
            if (fmt) return Wav::malformed;
            fmt = p + body;
            fmt_size = size;
        }
        at = body + size + (size & 1); // chunks are padded to even sizes
    }
    if (!fmt || !data) return Wav::malformed;
    if (fmt_size < 16) return Wav::malformed;
    const uint16_t tag = rd16(fmt), channels = rd16(fmt + 2), block = rd16(fmt + 12), bits = rd16(fmt + 14);
    const uint32_t rate = rd32(fmt + 4);
    if (tag == 0xFFFE) { // WAVE_FORMAT_EXTENSIBLE: PCM only (KSDATAFORMAT_SUBTYPE_PCM)
        static const uint8_t kPcm[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
        if (fmt_size < 40 || rd16(fmt + 16) < 22) return Wav::malformed;
        if (memcmp(fmt + 24, kPcm, 16) != 0) return Wav::unsupported;
    } else if (tag != 1) {
        return Wav::unsupported;
    }
    if (channels < 1 || channels > 2 || (bits != 8 && bits != 16)) return Wav::unsupported;
    if (block != channels * (bits / 8)) return Wav::malformed;
    if (rate < uint32_t(kMinRate) || rate > uint32_t(kMaxRate)) return Wav::unsupported;
    const size_t frames = data_size / block;
    if (!frames) return Wav::empty;
    if (double(frames) * 44100.0 / double(rate) >= kMaxOutFrames || frames >= size_t(1 << 30) / channels) return Wav::too_long;
    out->channels = channels;
    out->rate = int(rate);
    out->frames = int(frames);
    out->samples.resize(frames * channels);
    int16_t* s = out->samples.data();
    if (bits == 16) {
        for (size_t i = 0; i < frames * channels; i++) s[i] = int16_t(rd16(data + 2 * i));
    } else {
        for (size_t i = 0; i < frames * channels; i++) s[i] = int16_t((int(data[i]) - 128) * 256);
    }
    return Wav::ok;
}


inline int out_frames(int frames, int rate, double base_rate)
{
    if (rate == 44100) return frames; // cmp r8d, 0xac44: no resampling
    const double step = double(uint32_t(rate)) / base_rate;
    const int n = int(double(frames) / step); // cvttsd2si
    return n < 1 ? 1 : n;
}

inline void convert(const int16_t* s, int frames, int channels, int rate, double base_rate, float scale, float* out, int n)
{
    const double step = double(uint32_t(rate)) / base_rate;
    const int last = frames - 1, last_channel = channels - 1;
    for (int i = 0; i < n; i++) {
        const double pos = double(i) * step;
        const int t = int(pos);
        const int i0 = t < last ? t : last;
        const int i1 = i0 + 1 < last ? i0 + 1 : last;
        const float frac = float(pos - double(i0));
        const int b0 = i0 * channels, b1 = i1 * channels;
        for (int ch = 0; ch < 2; ch++) {
            const int c = ch < last_channel ? ch : last_channel;
            const float s0 = float(s[b0 + c]) * scale;
            const float s1 = float(s[b1 + c]) * scale;
            float d = s1 - s0;
            d = d * frac;
            out[2 * i + ch] = d + s0;
        }
    }
}

inline constexpr size_t kReqOut = 0x00, kReqChannels = 0x10, kReqFrames = 0x14;

// ---------------------------------------------------------------------------------------------------------------------
// Names: "x.wav" -> the game makes "x.wav.ogg". The descriptor's file name variants are a ring of strings
// {char*, u32 length, u32 capacity} (16 bytes); the name function reads variant (head + index) % capacity.

struct NameLayout {
    uint8_t head = 0, capacity = 0, base = 0; // descriptor offsets of the ring's first index, capacity and array
};

struct GameString {
    char* data;
    uint32_t length;
    uint32_t capacity;
};

// The variant the game's name function will read for (descriptor, index); false when the ring is empty.
inline bool variant_of(const uint8_t* desc, uint32_t index, const NameLayout& l, const char** text, uint32_t* length)
{
    uint32_t head, cap;
    memcpy(&head, desc + l.head, 4);
    memcpy(&cap, desc + l.capacity, 4);
    if (!cap) return false;
    const uint8_t* ring;
    memcpy(&ring, desc + l.base, 8);
    if (!ring) return false;
    const auto* e = reinterpret_cast<const GameString*>(ring + size_t((head + index) % cap) * 16);
    *text = e->data;
    *length = e->length;
    return e->data != nullptr;
}

inline bool ends_with_wav(const char* s, uint32_t n)
{
    if (n < 4 || s[n - 4] != '.') return false;
    auto lower = [](char c) { return char(c >= 'A' && c <= 'Z' ? c + 32 : c); };
    return lower(s[n - 3]) == 'w' && lower(s[n - 2]) == 'a' && lower(s[n - 1]) == 'v';
}

// After the game's name function: when it made variant + ".ogg" from a variant ending in ".wav" (no number in
// between), give the name back its own extension. The string only gets shorter (its buffer stays the game's).
inline bool keep_wav_name(GameString* out, const char* variant, uint32_t variant_length)
{
    if (!out->data || !variant || !ends_with_wav(variant, variant_length)) return false;
    if (out->length != variant_length + 4 || memcmp(out->data + variant_length, ".ogg", 4) != 0) return false;
    if (memcmp(out->data, variant, variant_length) != 0) return false;
    out->length = variant_length;
    out->data[variant_length] = 0;
    return true;
}


struct Range {
    const uint8_t* begin = nullptr;
    size_t size = 0;
};

inline Range function_of(uintptr_t code)
{
    DWORD64 base = 0;
    const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(code, &base, nullptr);
    if (!f || base + f->BeginAddress != code) return {};
    return {reinterpret_cast<const uint8_t*>(code), size_t(f->EndAddress - f->BeginAddress)};
}

struct Section {
    uintptr_t lo = 0, hi = 0;
};

inline Section section(uintptr_t image, const char* name)
{
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++) {
        if (strncmp(reinterpret_cast<const char*>(s->Name), name, 8) == 0)
            return {image + s->VirtualAddress, image + s->VirtualAddress + s->Misc.VirtualSize};
    }
    return {};
}

// Addresses of the NUL-terminated string `s` standing on its own (a NUL before it) in [sec.lo, sec.hi).
inline std::vector<uintptr_t> strings_in(Section sec, const char* s)
{
    std::vector<uintptr_t> out;
    const size_t n = strlen(s) + 1;
    for (uintptr_t p = sec.lo + 1; p + n <= sec.hi; p++) {
        if (*reinterpret_cast<const char*>(p) == s[0] && *reinterpret_cast<const char*>(p - 1) == 0 &&
            memcmp(reinterpret_cast<const void*>(p), s, n) == 0)
            out.push_back(p);
    }
    return out;
}

// Where a disp32 that ends its instruction points (rip-relative lea / mov / movzx without an immediate).
inline uintptr_t rip_target(const uint8_t* disp)
{
    int32_t d;
    memcpy(&d, disp, 4);
    return reinterpret_cast<uintptr_t>(disp + 4) + intptr_t(d);
}

inline bool is_one_of(uintptr_t t, const std::vector<uintptr_t>& targets)
{
    for (uintptr_t x : targets)
        if (t == x) return true;
    return false;
}

// rip-relative operands (modrm mod 00, rm 101, disp32 last in the instruction) in the function [p, p + n) that point at
// one of `targets`; returns how many.
inline int rip_refs(const uint8_t* p, size_t n, const std::vector<uintptr_t>& targets)
{
    int count = 0;
    for (size_t i = 1; i + 4 <= n; i++) {
        if ((p[i - 1] & 0xC7) == 0x05 && is_one_of(rip_target(p + i), targets)) count++;
    }
    return count;
}

// Direct call targets in [p, p + n) that are function starts inside the image, in order.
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

// Pattern with "??" wildcards ("8B 41 ?? 41 03"): offsets of every match in [p, p + n).
inline std::vector<size_t> matches(const uint8_t* p, size_t n, const char* pattern)
{
    std::vector<int> pat;
    for (const char* c = pattern; *c;) {
        if (*c == ' ') {
            c++;
            continue;
        }
        if (c[0] == '?') {
            pat.push_back(-1);
            c += c[1] == '?' ? 2 : 1;
            continue;
        }
        auto hex = [](char h) { return h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10; };
        pat.push_back(hex(c[0]) * 16 + hex(c[1]));
        c += 2;
    }
    std::vector<size_t> out;
    for (size_t i = 0; i + pat.size() <= n; i++) {
        size_t k = 0;
        while (k < pat.size() && (pat[k] < 0 || p[i + k] == pat[k])) k++;
        if (k == pat.size()) out.push_back(i);
    }
    return out;
}

inline uintptr_t rel32_target(const uint8_t* at) // at = the rel32 field, the instruction ends right after it
{
    int32_t rel;
    memcpy(&rel, at, 4);
    return reinterpret_cast<uintptr_t>(at + 4) + intptr_t(rel);
}

inline constexpr uint8_t kDecoder[] = {
    0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x68, 0x10, 0x48, 0x89, 0x70, 0x18, 0x57,
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x50, 0x0f, 0x29, 0x70, 0xc8,
    0x4c, 0x8b, 0xf1, 0x45, 0x33, 0xe4, 0x4c, 0x89, 0x60, 0xa8, 0x4c, 0x89, 0x60, 0xb0, 0x44, 0x89,
    0x60, 0xb8, 0x48, 0x8d, 0x48, 0xa8, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x5c, 0x24, 0x20,
    0x48, 0x85, 0xdb, 0x0f, 0x84, 0xac, 0x01, 0x00, 0x00, 0x44, 0x8b, 0x6c, 0x24, 0x2c, 0x41, 0x8d,
    0x45, 0xff, 0x83, 0xf8, 0x01, 0x0f, 0x87, 0x9a, 0x01, 0x00, 0x00, 0x44, 0x8b, 0x44, 0x24, 0x30,
    0x45, 0x85, 0xc0, 0x0f, 0x84, 0x8c, 0x01, 0x00, 0x00, 0x8b, 0x44, 0x24, 0x28, 0xd1, 0xe8, 0x99,
    0x41, 0xf7, 0xfd, 0x44, 0x8b, 0xf8, 0x85, 0xc0, 0x0f, 0x8e, 0x77, 0x01, 0x00, 0x00, 0x0f, 0x57,
    0xf6, 0xf2, 0x49, 0x0f, 0x2a, 0xf0, 0xf2, 0x0f, 0x5e, 0x35, 0x00, 0x00, 0x00, 0x00, 0x41, 0xc7,
    0x46, 0x10, 0x02, 0x00, 0x00, 0x00, 0x41, 0x81, 0xf8, 0x44, 0xac, 0x00, 0x00, 0x75, 0x04, 0x8b,
    0xd0, 0xeb, 0x1b, 0x66, 0x41, 0x0f, 0x6e, 0xc7, 0xf3, 0x0f, 0xe6, 0xc0, 0xf2, 0x0f, 0x5e, 0xc6,
    0xf2, 0x0f, 0x2c, 0xd0, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x3b, 0xd0, 0x0f, 0x4c, 0xd0, 0x41, 0x89,
    0x56, 0x14, 0x8d, 0x14, 0xd5, 0x00, 0x00, 0x00, 0x00, 0x49, 0x8b, 0xce, 0xe8, 0x00, 0x00, 0x00,
    0x00, 0x49, 0x8b, 0x3e, 0x45, 0x8b, 0xd4, 0x45, 0x39, 0x66, 0x14, 0x0f, 0x8e, 0x0f, 0x01, 0x00,
    0x00, 0x41, 0xff, 0xcf, 0x41, 0x8d, 0x6d, 0xff, 0xf3, 0x0f, 0x10, 0x15, 0x00, 0x00, 0x00, 0x00,
    0x66, 0x41, 0x0f, 0x6e, 0xca, 0xf3, 0x0f, 0xe6, 0xc9, 0xf2, 0x0f, 0x59, 0xce, 0xf2, 0x0f, 0x2c,
    0xc1, 0x45, 0x8b, 0xc7, 0x41, 0x3b, 0xc7, 0x44, 0x0f, 0x4c, 0xc0, 0x41, 0x8d, 0x40, 0x01, 0x45,
    0x8b, 0xcf, 0x41, 0x3b, 0xc7, 0x44, 0x0f, 0x4c, 0xc8, 0x66, 0x41, 0x0f, 0x6e, 0xc0, 0xf3, 0x0f,
    0xe6, 0xc0, 0xf2, 0x0f, 0x5c, 0xc8, 0x66, 0x0f, 0x5a, 0xd9, 0x45, 0x8b, 0xdc, 0x45, 0x0f, 0xaf,
    0xc5, 0x45, 0x0f, 0xaf, 0xcd, 0x48, 0x8b, 0xf7, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x8b, 0xd5, 0x44, 0x3b, 0xdd, 0x41, 0x0f, 0x4c, 0xd3, 0x41, 0x8d, 0x04, 0x10, 0x48, 0x63, 0xc8,
    0x0f, 0xbf, 0x04, 0x4b, 0x66, 0x0f, 0x6e, 0xc8, 0x0f, 0x5b, 0xc9, 0xf3, 0x0f, 0x59, 0xca, 0x41,
    0x8d, 0x04, 0x11, 0x48, 0x63, 0xc8, 0x0f, 0xbf, 0x04, 0x4b, 0x66, 0x0f, 0x6e, 0xc0, 0x0f, 0x5b,
    0xc0, 0xf3, 0x0f, 0x59, 0xc2, 0xf3, 0x0f, 0x5c, 0xc1, 0xf3, 0x0f, 0x59, 0xc3, 0xf3, 0x0f, 0x58,
    0xc1, 0xf3, 0x0f, 0x11, 0x06, 0x41, 0x8d, 0x43, 0x01, 0x8b, 0xd5, 0x3b, 0xc5, 0x0f, 0x4c, 0xd0,
    0x41, 0x8d, 0x04, 0x10, 0x48, 0x63, 0xc8, 0x0f, 0xbf, 0x04, 0x4b, 0x66, 0x0f, 0x6e, 0xc8, 0x0f,
    0x5b, 0xc9, 0xf3, 0x0f, 0x59, 0xca, 0x41, 0x8d, 0x04, 0x11, 0x48, 0x63, 0xc8, 0x0f, 0xbf, 0x04,
    0x4b, 0x66, 0x0f, 0x6e, 0xc0, 0x0f, 0x5b, 0xc0, 0xf3, 0x0f, 0x59, 0xc2, 0xf3, 0x0f, 0x5c, 0xc1,
    0xf3, 0x0f, 0x59, 0xc3, 0xf3, 0x0f, 0x58, 0xc1, 0xf3, 0x0f, 0x11, 0x46, 0x04, 0x41, 0x83, 0xc3,
    0x02, 0x48, 0x83, 0xc6, 0x08, 0x41, 0x83, 0xfb, 0x02, 0x0f, 0x8c, 0x61, 0xff, 0xff, 0xff, 0x41,
    0xff, 0xc2, 0x48, 0x83, 0xc7, 0x08, 0x45, 0x3b, 0x56, 0x14, 0x0f, 0x8c, 0x00, 0xff, 0xff, 0xff,
    0x40, 0xb7, 0x01, 0xeb, 0x03, 0x40, 0x32, 0xff, 0x48, 0x85, 0xdb, 0x74, 0x12, 0x48, 0x8b, 0xcb,
    0xe8, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x89, 0x64, 0x24, 0x20, 0x44, 0x89, 0x64, 0x24, 0x28, 0x40,
    0x0f, 0xb6, 0xc7, 0x4c, 0x8d, 0x5c, 0x24, 0x50, 0x49, 0x8b, 0x5b, 0x30, 0x49, 0x8b, 0x6b, 0x38,
    0x49, 0x8b, 0x73, 0x40, 0x0f, 0x28, 0x74, 0x24, 0x40, 0x49, 0x8b, 0xe3, 0x41, 0x5f, 0x41, 0x5e,
    0x41, 0x5d, 0x41, 0x5c, 0x5f, 0xc3,
};
// Masked rel32 / disp32 fields of kDecoder (4 bytes each).
inline constexpr size_t kDecoderVorbis = 0x37, kDecoderRate = 0x8a, kDecoderAlloc = 0xcd, kDecoderScale = 0xec,
                        kDecoderFree = 0x201;

inline bool decoder_is_known(const uint8_t* p, size_t n)
{
    if (n != sizeof kDecoder) return false;
    for (size_t i = 0; i < n; i++) {
        const bool masked = (i >= kDecoderVorbis && i < kDecoderVorbis + 4) || (i >= kDecoderRate && i < kDecoderRate + 4) ||
                            (i >= kDecoderAlloc && i < kDecoderAlloc + 4) || (i >= kDecoderScale && i < kDecoderScale + 4) ||
                            (i >= kDecoderFree && i < kDecoderFree + 4);
        if (!masked && p[i] != kDecoder[i]) return false;
    }
    return true;
}

// "RIFF" anywhere in the decoder or the functions it calls (a compare against 'RIFF' or the string): the game reads WAV
// files itself, the decoding here is not needed.
inline bool reads_riff(const uint8_t* p, size_t n, uintptr_t image, size_t image_size)
{
    if (!matches(p, n, "52 49 46 46").empty()) return true;
    for (uintptr_t t : calls_in(p, n, image, image_size)) {
        const Range r = function_of(t);
        if (r.begin && !matches(r.begin, r.size, "52 49 46 46").empty()) return true;
    }
    return false;
}

// Primary functions in .text with a rip-relative reference (lea / mov, disp32 last) to one of `targets`.
inline std::vector<uintptr_t> functions_referencing(Section text, const std::vector<uintptr_t>& targets)
{
    std::vector<uintptr_t> out;
    for (uintptr_t p = text.lo + 1; p + 4 <= text.hi; p++) {
        if ((*reinterpret_cast<const uint8_t*>(p - 1) & 0xC7) != 0x05) continue;
        if (!is_one_of(rip_target(reinterpret_cast<const uint8_t*>(p)), targets)) continue;
        DWORD64 base = 0;
        const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(p, &base, nullptr);
        if (!f) continue;
        const uintptr_t fn = uintptr_t(base) + f->BeginAddress;
        if (!is_one_of(fn, out)) out.push_back(fn);
    }
    return out;
}

// Primary functions in .text with a direct call to `target`.
inline std::vector<uintptr_t> functions_calling(Section text, uintptr_t target)
{
    std::vector<uintptr_t> out;
    for (uintptr_t p = text.lo; p + 5 <= text.hi; p++) {
        if (*reinterpret_cast<const uint8_t*>(p) != 0xE8 || rel32_target(reinterpret_cast<const uint8_t*>(p + 1)) != target) continue;
        DWORD64 base = 0;
        const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(p, &base, nullptr);
        if (!f) continue;
        const uintptr_t fn = uintptr_t(base) + f->BeginAddress;
        if (!is_one_of(fn, out)) out.push_back(fn);
    }
    return out;
}

struct Sites {
    bool engine = false;      // mm_audio's file loader is there (1.15.28 and later)
    const char* missing = nullptr;
    // name function: (descriptor, out string*, variant index, number or -1) -> out
    uintptr_t name_fn = 0;
    NameLayout layout;
    bool game_keeps_wav_names = false; // the name function knows ".wav" itself
    // loader thread
    uintptr_t loader = 0;
    uintptr_t decoder = 0;    // (request, buffer {u8*, u32 size}) -> bool
    bool decoder_known = false;
    bool game_reads_wav = false;
    uintptr_t alloc = 0;      // (buffer {ptr, u32 size}*, u32 bytes): the game's resize of the request's output
    double base_rate = 0;
    float scale = 0;
    uintptr_t file_read = 0;  // (file system, u8 mode, path string*, out buffer*) -> true on failure
    uintptr_t file_read_return = 0; // the loader's call returns here
    uintptr_t path_fn = 0;    // (u8 mode, path string*, out string*): where the file layer looks the file up
    bool read_resizes_with_alloc = false; // the file read sizes its output buffer with `alloc` too
};

// Embedded component sounds (find_embedded): a component definition's own audio, registered per sound manager.
struct EmbeddedSites {
    const char* missing = nullptr;
    uintptr_t register_fn = 0; // (manager, out, data {u8*, u32 size}*, name string*): name -> in-memory record
    uintptr_t teardown_fn = 0; // (manager): the manager's sounds leave the audio engine (state exit)
};

inline Sites find(uintptr_t image, size_t image_size, uintptr_t add_descriptor_vtable)
{
    Sites s;
    const Section text = section(image, ".text"), rdata = section(image, ".rdata");
    if (!text.lo || !rdata.lo) {
        s.missing = "game image sections";
        return s;
    }
    // the loader thread: the one function naming its thread "audio_file_loader"
    const std::vector<uintptr_t> name = strings_in(rdata, "audio_file_loader");
    if (name.empty()) return s; // not this audio engine
    s.engine = true;
    const std::vector<uintptr_t> loaders = functions_referencing(text, name);
    if (loaders.size() > 1) {
        s.missing = "sound file loader (thread name referenced twice)";
        return s;
    }
    s.loader = loaders.empty() ? 0 : loaders[0];
    const Range loader = function_of(s.loader);
    if (!loader.begin) {
        s.missing = "sound file loader thread";
        return s;
    }
    const std::vector<size_t> site = matches(loader.begin, loader.size, "E8 ?? ?? ?? ?? 84 C0 75 ?? 48 8D 55 ?? 49 8B CE E8 ?? ?? ?? ??");
    if (site.size() != 1) {
        s.missing = "sound file loader (its file read and decode)";
        return s;
    }
    s.file_read = rel32_target(loader.begin + site[0] + 1);
    s.file_read_return = reinterpret_cast<uintptr_t>(loader.begin + site[0] + 5);
    s.decoder = rel32_target(loader.begin + site[0] + 17);
    const Range dec = function_of(s.decoder);
    const Range read = function_of(s.file_read);
    if (!dec.begin || !read.begin) {
        s.missing = "sound file decoder / file read";
        return s;
    }
    s.game_reads_wav = reads_riff(dec.begin, dec.size, image, image_size);
    s.decoder_known = decoder_is_known(dec.begin, dec.size);
    if (s.decoder_known) {
        s.alloc = rel32_target(dec.begin + kDecoderAlloc);
        memcpy(&s.base_rate, reinterpret_cast<const void*>(rel32_target(dec.begin + kDecoderRate)), 8);
        memcpy(&s.scale, reinterpret_cast<const void*>(rel32_target(dec.begin + kDecoderScale)), 4);
        if (s.base_rate != 44100.0 || s.scale != 1.0f / 32768.0f || !function_of(s.alloc).begin) s.decoder_known = false;
    }
    if (matches(read.begin, read.size, "4D 8B E1").empty() || matches(read.begin, read.size, "49 8B F0").empty() ||
        matches(read.begin, read.size, "83 7E 08 00").empty()) {
        s.missing = "sound file read (its path argument)";
        return s;
    }
    for (size_t at : matches(read.begin, read.size, "49 8B CC E8 ?? ?? ?? ??")) // mov rcx, r12 (the out buffer); call
        if (s.alloc && rel32_target(read.begin + at + 4) == s.alloc) s.read_resizes_with_alloc = true;
    for (size_t at : matches(read.begin, read.size, "41 0F B6 CF E8 ?? ?? ?? ??")) {
        const uintptr_t t = rel32_target(read.begin + at + 5);
        if (s.path_fn && s.path_fn != t) {
            s.missing = "file path lookup (two different ones)";
            return s;
        }
        s.path_fn = t;
    }
    if (!function_of(s.path_fn).begin) {
        s.missing = "file path lookup";
        return s;
    }
    if (!add_descriptor_vtable) {
        s.missing = "sound descriptor event (RTTI event_add_descriptor@mm_audio)";
        return s;
    }
    const uintptr_t handler = reinterpret_cast<const uintptr_t*>(add_descriptor_vtable)[1];
    const Range h = function_of(handler);
    const std::vector<uintptr_t> ogg = strings_in(rdata, ".ogg"), wav = strings_in(rdata, ".wav");
    if (!h.begin || ogg.empty()) {
        s.missing = "sound descriptor event handler";
        return s;
    }
    for (uintptr_t t : calls_in(h.begin, h.size, image, image_size)) {
        const Range c = function_of(t);
        if (!c.begin || rip_refs(c.begin, c.size, ogg) == 0) continue;
        if (s.name_fn && s.name_fn != t) {
            s.missing = "sound file name function (two candidates)";
            s.name_fn = 0;
            return s;
        }
        s.name_fn = t;
    }
    const Range nf = function_of(s.name_fn);
    if (!nf.begin) {
        s.missing = "sound file name function";
        return s;
    }
    if (!wav.empty() && rip_refs(nf.begin, nf.size, wav) > 0) {
        s.game_keeps_wav_names = true;
        return s;
    }
    const std::vector<size_t> v = matches(nf.begin, nf.size, "8B 41 ?? 41 03 C0 33 D2 F7 71 ?? 8B DA 48 C1 E3 04 48 03 59 ??");
    const std::vector<size_t> app = matches(nf.begin, nf.size,
        "8B 56 08 48 03 16 8B 05 ?? ?? ?? ?? 89 02 0F B6 05 ?? ?? ?? ?? 88 42 04 83 46 08 04");
    if (v.size() != 1 || app.size() != 1 || matches(nf.begin, nf.size, "48 8B F2").empty() ||
        matches(nf.begin, nf.size, "48 8B C6").empty()) {
        s.missing = "sound file name function (its variant read or .ogg append)";
        return s;
    }
    const uint8_t* after = nf.begin + v[0] + 21;
    const size_t window = nf.size - (v[0] + 21) < 0x30 ? nf.size - (v[0] + 21) : 0x30;
    if (matches(after, window, "8B 53 08").empty() || matches(after, window, "48 8B 13").empty() ||
        !is_one_of(rip_target(nf.begin + app[0] + 8), ogg)) {
        s.missing = "sound file name function (its variant string)";
        return s;
    }
    s.layout.head = nf.begin[v[0] + 2];
    s.layout.capacity = nf.begin[v[0] + 10];
    s.layout.base = nf.begin[v[0] + 20];
    return s;
}

inline EmbeddedSites find_embedded(uintptr_t image, size_t image_size, uintptr_t remove_descriptor_vtable)
{
    (void)image_size;
    EmbeddedSites e;
    const Section text = section(image, ".text"), rdata = section(image, ".rdata");
    const std::vector<uintptr_t> ogg = strings_in(rdata, ".ogg");
    for (uintptr_t fn : functions_referencing(text, ogg)) {
        const Range r = function_of(fn);
        if (!r.begin || matches(r.begin, r.size, "0F B6 04 0A 48 FF C1 ?? 3A 44 ?? FF 0F 85 ?? ?? ?? ?? 48 83 F9 05").empty()) continue;
        const std::vector<size_t> call = matches(r.begin, r.size, "4C 8D 4C 24 ?? 48 8D 54 24 ?? 49 8B CE E8 ?? ?? ?? ??");
        if (call.size() != 1) continue;
        const uintptr_t t = rel32_target(r.begin + call[0] + 14);
        if (e.register_fn && e.register_fn != t) {
            e.missing = "embedded sound registration (two candidates)";
            return e;
        }
        e.register_fn = t;
    }
    const Range reg = function_of(e.register_fn);
    if (!reg.begin || matches(reg.begin, reg.size, "49 8B F9 49 8B E8 48 8B F2 4C 8B E9").empty() ||
        matches(reg.begin, reg.size, "8B 55 08").empty() || matches(reg.begin, reg.size, "48 8B 55 00").empty()) {
        e.missing = "embedded sound registration";
        return e;
    }
    if (!remove_descriptor_vtable) {
        e.missing = "sound descriptor removal (RTTI event_remove_descriptor@mm_audio)";
        return e;
    }
    const std::vector<uintptr_t> remove = functions_referencing(text, {remove_descriptor_vtable});
    if (remove.size() != 1) {
        e.missing = "sound descriptor removal";
        return e;
    }
    for (uintptr_t fn : functions_calling(text, remove[0])) {
        const Range r = function_of(fn);
        if (!r.begin || matches(r.begin, r.size, "80 79 20 00 74 ?? 48 8B 49 ?? E8").empty() ||
            matches(r.begin, r.size, "48 8B F1").empty())
            continue;
        if (e.teardown_fn && e.teardown_fn != fn) {
            e.missing = "sound manager teardown (two candidates)";
            return e;
        }
        e.teardown_fn = fn;
    }
    if (!e.teardown_fn) e.missing = "sound manager teardown";
    return e;
}

// Copies of embedded sounds by name, per sound manager (the game keeps the first registration of a name in a manager;
// so does this). Registration and teardown come from the main thread, lookups from the loader thread.
class EmbeddedStore {
public:
    explicit EmbeddedStore(size_t limit) : limit_(limit) {}
    enum class Add { added, kept_first, over_budget, empty };

    // The key a registered name is found by: the name as the definition's layers ask for it. The game registers only
    // entries of type ".ogg" (the type is a separate field of the entry); an entry name without an extension is keyed
    // with ".ogg" added, as its sfx_layer would ask for "<name>.ogg".
    static std::string key_of(const char* name, size_t name_length)
    {
        std::string key(name, name_length);
        while (!key.empty() && key.back() == '\0') key.pop_back();
        const size_t dot = key.find_last_of('.'), slash = key.find_last_of("/\\");
        const bool has_extension = dot != std::string::npos && (slash == std::string::npos || dot > slash);
        if (!has_extension && !key.empty()) key += ".ogg";
        return key;
    }

    Add add(const void* owner, const char* name, size_t name_length, const uint8_t* data, size_t size)
    {
        if (!name || !name_length || !data || !size || size > 0x7FFFFFFF) return Add::empty;
        std::string key = key_of(name, name_length);
        if (key.empty()) return Add::empty;
        auto copy = std::make_shared<const std::vector<uint8_t>>(data, data + size);
        AcquireSRWLockExclusive(&lock_);
        Add r = Add::added;
        std::vector<Copy>& list = by_name_[key];
        for (const Copy& c : list)
            if (c.owner == owner) r = Add::kept_first;
        if (r == Add::added && bytes_ + size > limit_) r = Add::over_budget;
        if (r == Add::added) {
            list.push_back(Copy{owner, ++sequence_, std::move(copy)});
            bytes_ += size;
        }
        if (list.empty()) by_name_.erase(key);
        ReleaseSRWLockExclusive(&lock_);
        return r;
    }

    // Everything this manager registered; returns how many copies went.
    size_t drop(const void* owner)
    {
        size_t n = 0;
        AcquireSRWLockExclusive(&lock_);
        for (auto it = by_name_.begin(); it != by_name_.end();) {
            std::vector<Copy>& list = it->second;
            for (size_t i = list.size(); i-- > 0;) {
                if (list[i].owner != owner) continue;
                bytes_ -= list[i].data->size();
                list.erase(list.begin() + i);
                n++;
            }
            it = list.empty() ? by_name_.erase(it) : std::next(it);
        }
        ReleaseSRWLockExclusive(&lock_);
        return n;
    }

    // The newest live copy of `name`, or null.
    std::shared_ptr<const std::vector<uint8_t>> find(const char* name, size_t name_length)
    {
        std::shared_ptr<const std::vector<uint8_t>> r;
        if (!name) return r;
        std::string key(name, name_length);
        while (!key.empty() && key.back() == '\0') key.pop_back();
        AcquireSRWLockShared(&lock_);
        auto it = by_name_.find(key);
        if (it != by_name_.end()) {
            uint64_t best = 0;
            for (const Copy& c : it->second)
                if (c.sequence > best) best = c.sequence, r = c.data;
        }
        ReleaseSRWLockShared(&lock_);
        return r;
    }

    // Up to n of the kept keys, for a log line when a layer's name isn't among them.
    std::string sample_keys(size_t n)
    {
        std::string out;
        AcquireSRWLockShared(&lock_);
        for (const auto& [key, list] : by_name_) {
            if (!n--) break;
            if (!out.empty()) out += ", ";
            out += key;
        }
        ReleaseSRWLockShared(&lock_);
        return out;
    }

    size_t bytes()
    {
        AcquireSRWLockShared(&lock_);
        const size_t b = bytes_;
        ReleaseSRWLockShared(&lock_);
        return b;
    }

private:
    struct Copy {
        const void* owner;
        uint64_t sequence;
        std::shared_ptr<const std::vector<uint8_t>> data;
    };
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::unordered_map<std::string, std::vector<Copy>> by_name_;
    size_t bytes_ = 0, limit_;
    uint64_t sequence_ = 0;
};

// After the loader's file read failed for `path`: its embedded copy into the read's output buffer {u8*, u32 size}, sized
// by the game's own resize like the read does. True when served.
using Resize = void(__fastcall*)(uint8_t* buffer, uint32_t bytes);
inline bool serve_embedded(EmbeddedStore& store, const char* name, size_t name_length, uint8_t* out, Resize resize)
{
    if (!name || !name_length || !out) return false;
    const std::shared_ptr<const std::vector<uint8_t>> copy = store.find(name, name_length);
    if (!copy || copy->empty()) return false;
    const uint32_t n = uint32_t(copy->size());
    resize(out, n);
    uint8_t* p;
    uint32_t got;
    memcpy(&p, out, 8);
    memcpy(&got, out + 8, 4);
    if (!p || got != n) return false;
    memcpy(p, copy->data(), n);
    return true;
}

// The loader's file read with the embedded fallback: `read` is the game's read (true on failure). The game's read owns
// the path string it is given and frees it before returning (its length is zeroed, its text pointer left dangling), so
// the name a failed read asked for is copied before the read. Returns the read's result (true: failed); *served says
// whether the embedded copy answered.
template <class Read>
bool read_with_embedded(EmbeddedStore& store, bool fallback_on, uint8_t mode, const GameString* path, uint8_t* out,
                        Resize resize, Read&& read, bool* served = nullptr)
{
    if (served) *served = false;
    std::string requested;
    if (fallback_on && mode == 5 && path && path->data && path->length) {
        try {
            requested.assign(path->data, path->length);
        } catch (...) {
            requested.clear();
        }
    }
    bool failed = read();
    if (failed && !requested.empty()) {
        bool ok = false;
        try {
            ok = serve_embedded(store, requested.data(), requested.size(), out, resize);
        } catch (...) {
            ok = false;
        }
        if (ok) {
            failed = false;
            if (served) *served = true;
        }
    }
    return failed;
}

} // namespace mod_sounds
