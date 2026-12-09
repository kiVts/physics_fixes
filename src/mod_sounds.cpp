
#include "mod_sounds.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <intrin.h>
#include <atomic>
#include <cstdio>
#include <new>
#include <string>

using namespace mod_sounds;

namespace {

using Name_t = GameString*(__fastcall*)(uint8_t* desc, GameString* out, uint32_t index, int32_t number);
using Decode_t = bool(__fastcall*)(uint8_t* request, const uint8_t* buffer);
using Alloc_t = void(__fastcall*)(uint8_t* buffer, uint32_t bytes);
using Read_t = bool(__fastcall*)(void* files, uint8_t mode, GameString* path, void* out);
using Path_t = void*(__fastcall*)(uint8_t mode, GameString* path, GameString* out);
using Register_t = void*(__fastcall*)(uint8_t* manager, void* out, const uint8_t* data, GameString* name);
using Teardown_t = void(__fastcall*)(uint8_t* manager);

Name_t o_name = nullptr;
Decode_t o_decode = nullptr;
Read_t o_read = nullptr;
Path_t o_path = nullptr;
Register_t o_register = nullptr;
Teardown_t o_teardown = nullptr;
bool g_log_on = false, g_embedded_on = false;
EmbeddedStore g_embedded(size_t(256) << 20);
Alloc_t g_alloc = nullptr;
NameLayout g_layout;
double g_base_rate = 44100.0;
float g_scale = 1.0f / 32768.0f;
uintptr_t g_read_return = 0;

std::atomic<uint32_t> g_names_kept{0}, g_decoded{0}, g_wav_decoded{0}, g_undecodable{0};
std::atomic<uint32_t> g_read{0}, g_from_mods{0}, g_missing{0};
std::atomic<uint32_t> g_embedded_registered{0}, g_embedded_served{0}, g_embedded_over{0};
std::atomic<uint64_t> g_changed_at{0}; // GetTickCount64 of the last count change; 0: nothing new since the last line

// problems since the last line (loader thread writes, main thread reads)
SRWLOCK g_lock = SRWLOCK_INIT;
std::string g_problems;
int g_problem_count = 0;

void note_change() { g_changed_at.store(GetTickCount64() | 1, std::memory_order_relaxed); }

void note_problem(const char* what, const char* path)
{
    AcquireSRWLockExclusive(&g_lock);
    try { // called from the game's audio threads: nothing may throw into its code
        if (g_problem_count < 6) {
            if (!g_problems.empty()) g_problems += "; ";
            g_problems += path && *path ? path : "(in memory)";
            g_problems += ": ";
            g_problems += what;
        }
    } catch (...) {
    }
    g_problem_count++;
    ReleaseSRWLockExclusive(&g_lock);
}

// the loader thread's current file (set by the file read hook, used by the decoder hook right after it)
thread_local const void* t_buffer = nullptr; // the loader's buffer of the file last read on this thread
thread_local char t_path[200];
thread_local char t_found[260];
thread_local bool t_reading = false; // inside the loader's file read: the path lookup's answer is its file

void copy_string(char* dst, size_t cap, const GameString* s)
{
    dst[0] = 0;
    if (!s || !s->data) return;
    const size_t n = s->length < cap - 1 ? s->length : cap - 1;
    memcpy(dst, s->data, n);
    dst[n] = 0;
}

// --- WAV --------------------------------------------------------------------------------------------------------------

GameString* __fastcall name_detour(uint8_t* desc, GameString* out, uint32_t index, int32_t number)
{
    const char* variant = nullptr;
    uint32_t length = 0;
    const bool have = number < 0 && variant_of(desc, index, g_layout, &variant, &length) && ends_with_wav(variant, length);
    GameString* r = o_name(desc, out, index, number);
    if (have && keep_wav_name(out, variant, length)) g_names_kept.fetch_add(1, std::memory_order_relaxed);
    return r;
}

bool decode_wav(uint8_t* request, const uint8_t* buffer, const uint8_t* data, uint32_t size)
{
    Pcm pcm;
    const Wav w = parse_wav(data, size, &pcm);
    if (w != Wav::ok) {
        g_undecodable.fetch_add(1, std::memory_order_relaxed);
        note_problem(wav_text(w), t_buffer == buffer ? t_path : nullptr);
        note_change();
        return false;
    }
    const int n = out_frames(pcm.frames, pcm.rate, g_base_rate);
    *reinterpret_cast<uint32_t*>(request + kReqChannels) = 2;
    *reinterpret_cast<int32_t*>(request + kReqFrames) = n;
    g_alloc(request + kReqOut, uint32_t(n) * 8);
    float* out = *reinterpret_cast<float**>(request + kReqOut);
    const uint32_t got = *reinterpret_cast<const uint32_t*>(request + kReqOut + 8);
    if (!out || got < uint32_t(n) * 8) return false;
    convert(pcm.samples.data(), pcm.frames, pcm.channels, pcm.rate, g_base_rate, g_scale, out, n);
    g_wav_decoded.fetch_add(1, std::memory_order_relaxed);
    note_change();
    return true;
}

bool __fastcall decode_detour(uint8_t* request, const uint8_t* buffer)
{
    if (o_decode(request, buffer)) {
        g_decoded.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const uint8_t* data;
    uint32_t size;
    memcpy(&data, buffer, 8);
    memcpy(&size, buffer + 8, 4);
    if (is_riff_wave(data, size)) {
        try {
            return decode_wav(request, buffer, data, size);
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    g_undecodable.fetch_add(1, std::memory_order_relaxed);
    note_problem("not a sound file the game reads (Ogg Vorbis, mono/stereo) or a PCM WAV file", t_buffer == buffer ? t_path : nullptr);
    note_change();
    return false;
}

// --- load log ---------------------------------------------------------------------------------------------------------

void* __fastcall path_detour(uint8_t mode, GameString* path, GameString* out)
{
    void* r = o_path(mode, path, out);
    if (t_reading) copy_string(t_found, sizeof t_found, out);
    return r;
}

bool __fastcall read_detour(void* files, uint8_t mode, GameString* path, void* out)
{
    if (_ReturnAddress() != reinterpret_cast<void*>(g_read_return)) return o_read(files, mode, path, out);
    copy_string(t_path, sizeof t_path, path);
    t_found[0] = 0;
    t_buffer = out;
    t_reading = true;
    bool embedded = false;
    // the game's read frees `path` before it returns: the fallback looks up the name copied before the read
    bool failed = read_with_embedded(
        g_embedded, g_embedded_on, mode, path, static_cast<uint8_t*>(out), g_alloc,
        [&] {
            const bool f = o_read(files, mode, path, out);
            t_reading = false;
            return f;
        },
        &embedded);
    t_reading = false;
    if (failed && g_embedded_on && mode == 5) {
        if (g_embedded.bytes()) {
            // a sound no file or component copy answers: name a few kept ones next to it (the first few times), so a
            // log shows at once whether the component's names are spelled another way
            static std::atomic<int> told{0};
            if (told.fetch_add(1) < 3) {
                try {
                    swlog("mod sounds: %s isn't a file or a kept component sound (kept, for example: %s)", t_path,
                          g_embedded.sample_keys(4).c_str());
                } catch (...) {
                }
            }
        }
    }
    if (embedded) g_embedded_served.fetch_add(1, std::memory_order_relaxed);
    if (g_log_on) {
        if (failed) {
            g_missing.fetch_add(1, std::memory_order_relaxed);
            note_problem("not found in the mod folders, rom/ or a component's own sounds", t_path);
        } else {
            g_read.fetch_add(1, std::memory_order_relaxed);
            if (!embedded && t_found[0] && strncmp(t_found, "rom/", 4) != 0) g_from_mods.fetch_add(1, std::memory_order_relaxed);
        }
    }
    note_change();
    return failed;
}

// --- embedded layers --------------------------------------------------------------------------------------------------

void* __fastcall register_detour(uint8_t* manager, void* out, const uint8_t* data, GameString* name)
{
    // the game frees the name string; its data entry {u8*, u32 size} belongs to the definition
    std::string key;
    const uint8_t* bytes = nullptr;
    uint32_t size = 0;
    if (name && name->data && data) {
        try {
            key.assign(name->data, name->length);
        } catch (...) {
        }
        memcpy(&bytes, data, 8);
        memcpy(&size, data + 8, 4);
    }
    void* r = o_register(manager, out, data, name);
    if (!key.empty() && bytes && size) {
        try {
            const EmbeddedStore::Add a = g_embedded.add(manager, key.data(), key.size(), bytes, size);
            if (a == EmbeddedStore::Add::added) g_embedded_registered.fetch_add(1, std::memory_order_relaxed);
            if (a == EmbeddedStore::Add::over_budget && g_embedded_over.fetch_add(1) == 0)
                swlog("mod sounds: component sounds over 256 MB, the rest of them are not kept for layers");
        } catch (...) {
        }
    }
    return r;
}

void __fastcall teardown_detour(uint8_t* manager)
{
    o_teardown(manager);
    g_embedded.drop(manager);
}

void on_frame(double, void*)
{
    const uint64_t changed = g_changed_at.load(std::memory_order_relaxed);
    if (!changed || GetTickCount64() - changed < 5000) return;
    g_changed_at.store(0, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_lock);
    std::string problems;
    problems.swap(g_problems);
    const int count = g_problem_count;
    g_problem_count = 0;
    ReleaseSRWLockExclusive(&g_lock);
    swlog("mod sounds (since start): %u sound files read (%u from mod folders, %u from components' own sounds), %u not found, "
          "%u Ogg decoded, %u WAV decoded (%u .wav names kept), %u unreadable; %u component sounds kept (%zu KB)%s%s%s",
          g_read.load(), g_from_mods.load(), g_embedded_served.load(), g_missing.load(), g_decoded.load(), g_wav_decoded.load(),
          g_names_kept.load(), g_undecodable.load(), g_embedded_registered.load(), g_embedded.bytes() >> 10,
          count ? "; new problems: " : "", problems.c_str(), count > 6 ? "; ..." : "");
}

// --- install ----------------------------------------------------------------------------------------------------------

size_t image_size()
{
    const uintptr_t base = game_base();
    if (!base) return 0;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

// HookYield::hooked: on; stepped_aside: off (logged); failed: fault
HookYield hook(const char* what, uintptr_t target, void* detour, void** original)
{
    if (!game_code_unpatched(target, 16)) {
        swlog("mod sounds: %s off, something else already changed that game code", what);
        return HookYield::stepped_aside;
    }
    const HookYield y = hook_address_yielding(target, detour, original);
    if (y == HookYield::stepped_aside) swlog("mod sounds: %s off, another mod already changes that game code", what);
    return y;
}

bool install()
{
    const bool wav = GetPrivateProfileIntW(L"sounds", L"wav", 1, settings_ini()) != 0;
    const bool load_log = GetPrivateProfileIntW(L"sounds", L"load_log", 1, settings_ini()) != 0;
    const bool embedded = GetPrivateProfileIntW(L"sounds", L"embedded_layers", 1, settings_ini()) != 0;
    if (!wav && !load_log && !embedded) {
        swlog("mod sounds: off in settings.ini");
        return true;
    }
    const Sites s = find(game_base(), image_size(), native_find_vtable("event_add_descriptor@mm_audio"));
    if (!s.engine) {
        if (game_build() < kGameBuild_1_15_28) {
            swlog("mod sounds: not needed on this build (its OpenAL audio reads WAV files itself)");
            return true;
        }
        game_code_missing("sound file loader (thread audio_file_loader)");
        return false;
    }
    if (s.missing) {
        game_code_missing(s.missing);
        return false;
    }
    if (wav) {
        const bool names = !s.game_keeps_wav_names, decode = !s.game_reads_wav;
        if (!names && !decode) {
            swlog("mod sounds: WAV not needed on this build (the game reads WAV files itself)");
        } else if (decode && !s.decoder_known) {
            game_code_missing("sound file decoder (changed since 1.15.28: the WAV output copies its arithmetic)");
            return false;
        } else {
            g_layout = s.layout;
            g_alloc = reinterpret_cast<Alloc_t>(s.alloc);
            g_base_rate = s.base_rate;
            g_scale = s.scale;
            bool ok = true;
            if (names) {
                const HookYield y = hook("WAV file names", s.name_fn, &name_detour, reinterpret_cast<void**>(&o_name));
                if (y == HookYield::failed) return false;
                ok = y == HookYield::hooked;
            }
            if (ok && decode) {
                const HookYield y = hook("WAV decoding", s.decoder, &decode_detour, reinterpret_cast<void**>(&o_decode));
                if (y != HookYield::hooked) {
                    if (names) unhook_address(s.name_fn); // both or neither
                    if (y == HookYield::failed) return false;
                    ok = false;
                }
            }
            if (ok)
                swlog("mod sounds: WAV on (%s%s%s): sound files named .wav play again, PCM 8/16-bit mono/stereo, "
                      "resampled to 44100 Hz like the game's Ogg files; it steps aside if another mod changes the same code",
                      names ? "names" : "", names && decode ? ", " : "", decode ? "decoding" : "");
        }
    }
    EmbeddedSites e;
    if (embedded) {
        e = find_embedded(game_base(), image_size(), native_find_vtable("event_remove_descriptor@mm_audio"));
        if (e.missing || !s.alloc || !s.read_resizes_with_alloc) {
            game_code_missing(e.missing ? e.missing : "sound file read (its output buffer resize)");
            return false;
        }
        g_alloc = reinterpret_cast<Alloc_t>(s.alloc);
        const HookYield t = hook("component sounds as layers (teardown)", e.teardown_fn, &teardown_detour,
                                 reinterpret_cast<void**>(&o_teardown));
        if (t == HookYield::failed) return false;
        if (t == HookYield::hooked) {
            const HookYield r = hook("component sounds as layers", e.register_fn, &register_detour, reinterpret_cast<void**>(&o_register));
            if (r != HookYield::hooked) {
                unhook_address(e.teardown_fn); // both or neither
                if (r == HookYield::failed) return false;
            } else {
                g_embedded_on = true;
            }
        }
    }
    if (load_log || g_embedded_on) {
        g_read_return = s.file_read_return;
        const HookYield y = hook("sound file reads", s.file_read, &read_detour, reinterpret_cast<void**>(&o_read));
        if (y == HookYield::failed) return false;
        if (y != HookYield::hooked) {
            if (g_embedded_on) { // the copies would serve nothing
                unhook_address(e.register_fn);
                unhook_address(e.teardown_fn);
                g_embedded_on = false;
            }
        } else {
            if (load_log) {
                const HookYield p = hook("sound load log (file origin)", s.path_fn, &path_detour, reinterpret_cast<void**>(&o_path));
                if (p == HookYield::failed) return false;
                g_log_on = true; // without the path lookup (stepped aside) files from mod folders aren't told apart
                swlog("mod sounds: load log on (a line after each burst of sound file loading)");
            }
            if (g_embedded_on)
                swlog("mod sounds: component sounds as layers on: a layer whose file only exists inside its component "
                      "definition plays that sound again (the first copy of a name per session, at most 256 MB); it steps "
                      "aside if another mod changes the same code");
        }
    }
    if (o_decode || o_read) swml()->on_frame(swml_self(), &on_frame, nullptr);
    return true;
}

// Servers have no audio.
HookRegistrar reg{{"mod sound files (WAV, load log)", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
