
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "music_exit.h"
#include "sdk.h"
#include "sound_progress.h"

#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

// --- 1. output limiter -------------------------------------------------------------------------------------------

constexpr char kDeviceConfig[] =
    "48 C7 85 ?? ?? 00 00 05 00 00 00 C7 85 ?? ?? 00 00 44 AC 00 00 C7 85 ?? ?? 00 00 14 00 00 00 48 8D 05 ?? ?? ?? "
    "?? 48 89 85 ?? ?? 00 00 4D 8D 85 ?? ?? ?? ??";
constexpr size_t kCallbackLea = 31, kDeviceLea = 45;
// The callback's own entry (checked against the config's target).
constexpr char kCallbackEntry[] =
    "48 8B C4 48 89 58 08 44 89 48 20 55 56 57 41 54 41 55 41 56 41 57 48 8D 68 A1 48 81 EC D0 00 00 00 0F 29 70 B8 "
    "0F 29 78 A8 45 8B E1 4C 8B FA";
constexpr char kChannelStore[] = "41 89 8D ?? ?? ?? ?? 83 F9 04";

using DataCallback_t = void(__fastcall*)(void*, float*, const void*, uint32_t);
DataCallback_t o_callback = nullptr;
uint32_t g_channels_from_device = 0; // channel count offset relative to the device
float g_gain = 1.0f;                 // limiter gain, device thread only
float g_release = 0.0f;
constexpr float kKnee = 0.7f, kCeiling = 0.891f; // -1 dBFS

float soft(float peak)
{
    if (peak <= kKnee) return peak;
    const float room = kCeiling - kKnee;
    return kKnee + room * std::tanh((peak - kKnee) / room);
}

void limit(float* out, uint32_t frames, uint32_t ch)
{
    float g = g_gain;
    for (uint32_t f = 0; f < frames; ++f) {
        float* s = out + size_t(f) * ch;
        float peak = 0;
        for (uint32_t c = 0; c < ch; ++c) {
            if (!std::isfinite(s[c])) s[c] = 0;
            const float a = std::fabs(s[c]);
            if (a > peak) peak = a;
        }
        const float target = peak > kKnee ? soft(peak) / peak : 1.0f;
        if (target < g) g = target;                       // instant attack
        else g += (target - g) * g_release;               // ~100 ms release
        for (uint32_t c = 0; c < ch; ++c) {
            float v = s[c] * g;
            s[c] = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
        }
    }
    g_gain = g;
}

void __fastcall callback_detour(void* device, float* out, const void* in, uint32_t frames)
{
    o_callback(device, out, in, frames);
    if (!out || !frames) return;
    uint32_t ch = 0;
    __try {
        ch = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(device) + g_channels_from_device);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (ch < 1 || ch > 8) return;
    limit(out, frames, ch);
}

bool install_limiter()
{
    const uintptr_t config = native_find_pattern(kDeviceConfig);
    const uintptr_t channels = native_find_pattern(kChannelStore);
    if (!config || !channels) {
        swlog("sound fixes: output limiter off, the engine's output setup was not found");
        return true;
    }
    const uintptr_t lea = config + kCallbackLea;
    const uintptr_t callback = lea + 7 + *reinterpret_cast<const int32_t*>(lea + 3);
    const uint32_t device = *reinterpret_cast<const uint32_t*>(config + kDeviceLea + 3);
    const uint32_t store = *reinterpret_cast<const uint32_t*>(channels + 3);
    if (native_find_pattern(kCallbackEntry) != callback || store <= device || store - device > 0x10000) {
        swlog("sound fixes: output limiter off, the output callback or the channel count changed");
        return true;
    }
    g_channels_from_device = store - device;
    g_release = 1.0f - std::exp(-1.0f / (0.1f * 44100.0f));
    if (!game_code_unpatched(callback, 16)) {
        swlog("sound fixes: output limiter off, something else already changed the output callback");
        return true;
    }
    const HookYield y = hook_address_yielding(callback, reinterpret_cast<void*>(&callback_detour), reinterpret_cast<void**>(&o_callback));
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) {
        swlog("sound fixes: output limiter off, another mod already changes the output callback");
        return true;
    }
    swlog("sound fixes: output limiter on (soft knee from -3 dB, ceiling -1 dBFS, channel count at device +0x%x)",
          g_channels_from_device);
    return true;
}

// --- 2. copies of one one-shot -----------------------------------------------------------------------------------

constexpr char kPlaySlot[] = "4C 8B 41 08 41 8B 40 20 2B 82 ?? ?? ?? ?? 48 8D 0C 80 48 8B 82 ?? ?? ?? ?? 48 8D 14 C8 "
                             "48 8B 44 C8 20 49 89 40 10";
constexpr char kFactoryFields[] = "C7 43 20 04 00 00 00 48 89 73 28";
constexpr uint8_t kStopBytes[] = {0xC7, 0x41, 0x78, 0x02, 0x00, 0x00, 0x00, 0xC3};
constexpr size_t kInstFinished = 0x0C, kInstNext = 0x18, kInstGroup = 0x20, kInstDesc = 0x28, kInstState = 0x78;
constexpr size_t kGroupStride = 0x28, kGroupHead = 0x18;
constexpr int kStopSlot = 4;

using PlaySlot_t = void(__fastcall*)(void*, void*);
PlaySlot_t o_play = nullptr;
uintptr_t g_play_once_vtable = 0;
uint32_t g_sys_first = 0, g_sys_groups = 0;
int g_cap = 4;
volatile LONG g_stopped = 0;

void __fastcall play_detour(void* event, void* sys)
{
    __try {
        auto* inst = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(event) + 8);
        if (inst && *reinterpret_cast<uintptr_t*>(inst) == g_play_once_vtable) {
            const auto* s = static_cast<const uint8_t*>(sys);
            const uint32_t index = *reinterpret_cast<const uint32_t*>(inst + kInstGroup) - *reinterpret_cast<const uint32_t*>(s + g_sys_first);
            const uint8_t* groups = *reinterpret_cast<uint8_t* const*>(s + g_sys_groups);
            if (groups && index < 64) {
                const void* desc = *reinterpret_cast<void* const*>(inst + kInstDesc);
                uint8_t* same[64];
                int n = 0;
                for (uint8_t* i = *reinterpret_cast<uint8_t* const*>(groups + size_t(index) * kGroupStride + kGroupHead);
                     i && n < 64; i = *reinterpret_cast<uint8_t**>(i + kInstNext)) {
                    if (*reinterpret_cast<uintptr_t*>(i) != g_play_once_vtable) continue;
                    if (*reinterpret_cast<void**>(i + kInstDesc) != desc || i[kInstFinished]) continue;
                    const int state = *reinterpret_cast<int*>(i + kInstState);
                    if (state == 0 || state == 1) same[n++] = i;
                }
                for (int k = 0; k + g_cap <= n; ++k) { // oldest first: leaves g_cap - 1 plus the new one
                    using Stop_t = void(__fastcall*)(void*);
                    reinterpret_cast<Stop_t>((*reinterpret_cast<void***>(same[k]))[kStopSlot])(same[k]);
                    InterlockedIncrement(&g_stopped);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    o_play(event, sys);
}

bool install_cap()
{
    g_cap = int(GetPrivateProfileIntW(L"sound", L"one_shot_cap", 4, settings_ini()));
    if (g_cap <= 0) {
        swlog("sound fixes: one-shot cap off in settings.ini");
        return true;
    }
    const uintptr_t event_vt = native_find_vtable("event_play_instance_3d@mm_audio");
    g_play_once_vtable = native_find_vtable("instance_play_once@mm_audio_effect_3d");
    const uintptr_t play = native_find_pattern(kPlaySlot);
    if (!event_vt || !g_play_once_vtable || !play || reinterpret_cast<const uintptr_t*>(event_vt)[1] != play ||
        !native_find_pattern(kFactoryFields) ||
        std::memcmp(reinterpret_cast<const void*>(reinterpret_cast<const uintptr_t*>(g_play_once_vtable)[kStopSlot]),
                    kStopBytes, sizeof kStopBytes) != 0) {
        swlog("sound fixes: one-shot cap off, the engine's sound start or stop code changed");
        return true;
    }
    g_sys_first = *reinterpret_cast<const uint32_t*>(play + 10);
    g_sys_groups = *reinterpret_cast<const uint32_t*>(play + 21);
    if (!game_code_unpatched(play, 16)) {
        swlog("sound fixes: one-shot cap off, something else already changed the sound start");
        return true;
    }
    const HookYield y = hook_address_yielding(play, reinterpret_cast<void*>(&play_detour), reinterpret_cast<void**>(&o_play));
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) {
        swlog("sound fixes: one-shot cap off, another mod already changes the sound start");
        return true;
    }
    swlog("sound fixes: one-shot cap on (at most %d copies of one play-once sound at a time; older ones fade out)", g_cap);
    return true;
}

// --- 3. music end ------------------------------------------------------------------------------------------------

constexpr char kMusicUpdate[] =
    "48 8B C4 48 89 68 18 48 89 78 20 41 56 48 83 EC 60 45 33 F6 48 8B E9 41 8B FE 44 39 71 60 0F 86 ?? ?? ?? ?? 48 "
    "89 58 08 48 89 70 10 0F 29 70 E8 0F 57 F6 0F 29 78 D8 F3 0F 10 3D ?? ?? ?? ?? 44 0F 29 40 C8 F3 44 0F 10 05 ?? "
    "?? ?? ?? 44 0F 29 48 B8 F3 44 0F 10 0D ?? ?? ?? ?? 0F 1F 44 00 00 8B 45 5C 33 D2 03 C7 F7 75 58 8B DA 48 C1 E3 "
    "05 48 03 5D 50 F3 0F 10 53 08 F3 0F 10 4B 10 F3 0F 10 5B 0C 0F 28 C1 FF 43 18 F3 0F 5C DA 41 0F 57 C1 F3 0F 5F "
    "D8 F3 0F 5D D9 F3 0F 58 DA F3 0F 5F DE F3 0F 5D DF 0F 2E DA F3 0F 11 5B 08 7A 02 74 18 4C 39 33 74 13 F3 0F 5F "
    "DE 48 8B CB F3 0F 5D DF 0F 28 CB E8 ?? ?? ?? ?? 44 38 73 1D 74 32 0F 2F 73 08 72 2C 48 8B 03 48 85 C0 0F 84 ?? "
    "?? ?? ?? 48 8B CB E8 ?? ?? ?? ?? 48 8B 03 48 85 C0 0F 84 ?? ?? ?? ?? F0 FF 48 08 48 8B 03 8B 40 08 EB 5B 44 38 "
    "73 1C 75 1F F3 0F 10 4B 14 0F 2F CE 76 15 8B 43 18 0F 57 C0 F3 41 0F 59 C8 F3 48 0F 2A C0 0F 2F C1 77 14 48 8B "
    "03 48 85 C0 74 0C 0F B6 40 0C 84 C0 75 04 FF C7 EB 46";
constexpr char kStreamMix[] =
    "48 89 5C 24 20 55 41 56 41 57 48 83 EC 50 0F 29 74 24 40 4D 8B F0 F3 0F 10 35 ?? ?? ?? ?? 48 8B EA 48 89 74 24 "
    "78 48 8B D9 45 33 FF 0F 1F 40 00 44 8B 4B 38 41 8B C9 45 85 C9 0F 84 ?? ?? ?? ?? 83 E9 01 74 05 83 F9 01 75 E6 "
    "4C 39 7B 48 75 46 FF 43 58 4C 8B 43 28 8B 4B 58 41 3B 88 88 00 00 00 7C 07 44 89 7B 58 41 8B CF 41 8B 80 84 00 "
    "00 00 33 D2 03 C1 41 F7 B0 80 00 00 00 49 8B 40 78 48 8B 0C D0 48 89 4B 48 48 85 C9 74 09 E8 ?? ?? ?? ?? 44 8B "
    "4B 38 41 83 F9 02 75 04 44 89 7B 30 0F 2F 73 5C 76 13 F3 0F 10 43 30 F3 0F 59 45 00 0F 2F F0 0F 87 ?? ?? ?? ?? "
    "48 89 BC 24 80 00 00 00 44 89 7C 24 70 48 8B 4B 40 44 39 79 54 7E 39 F3 0F 10 5B 30 48 8D 41 38 F3 0F 10 43 34 "
    "4C 8D 43 5C F3 0F 59 5D 00 48 8D 54 24 70 4C 89 74 24 30 48 8D 4B 50 48 89 44 24 28 F3 0F 11 44 24 20 E8 ?? ?? "
    "?? ?? 48 8B 4B 40 8B 41 54 85 C0 0F 8E ?? ?? ?? ?? F2 0F 10 43 50 66 0F 6E C8";
constexpr char kOnce2d[] =
    "48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 50 0F 29 74 24 40 49 8B E8 F3 0F 10 35 ?? ?? ?? ?? 48 8B F2 48 89 5C "
    "24 68 48 8B F9 66 0F 1F 44 00 00 44 8B 4F 38 41 8B C9 45 85 C9 0F 84 ?? ?? ?? ?? 83 E9 01 74 05 83 F9 01 75 E6 "
    "33 C0 41 83 F9 02 75 03 89 47 30 0F 2F 77 50 4C 8D 47 50 76 12 F3 0F 10 47 30 F3 0F 59 06 0F 2F F0 0F 87 ?? ?? "
    "?? ?? 89 44 24 60 48 8B 47 40 83 78 54 00 7E 34 F3 0F 10 5F 30 48 8D 4F 48 F3 0F 10 47 34 48 8D 54 24 60 F3 0F "
    "59 1E 48 83 C0 38 48 89 6C 24 30 48 89 44 24 28 F3 0F 11 44 24 20 E8 ?? ?? ?? ?? 48 8B 47 40 8B 48 54 85 C9 7E "
    "17 F2 0F 10 47 48 66 0F 6E C9 F3 0F E6 C9";
constexpr char kOnce3d[] =
    "40 55 56 57 41 54 41 56 41 57 48 81 EC 88 00 00 00 0F 29 74 24 70 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 68 "
    "41 8B 71 18 4D 8B F9 F3 0F 10 35 ?? ?? ?? ?? 49 8B E8 4C 8B F2 48 89 9C 24 80 00 00 00 48 8B F9 45 33 E4 0F 1F "
    "84 00 00 00 00 00 8B 57 78 8B CA 85 D2 0F 84 ?? ?? ?? ?? 83 E9 01 74 05 83 F9 01 75 E9 83 FA 02 75 04 44 89 67 "
    "30 48 8D 44 24 40 44 89 64 24 40 48 8D 57 38 48 89 44 24 20 44 8B CE 4C 8D 87 B0 00 00 00 49 8B CE E8 ?? ?? ?? "
    "?? 84 C0 0F 84 ?? ?? ?? ?? F3 0F 10 4F 30 4C 8D 8F B0 00 00 00 44 8B C6 48 8D 8F B0 00 00 00 E8 ?? ?? ?? ?? 8B "
    "D6 48 8D 8F 90 00 00 00 E8 ?? ?? ?? ?? 0F 2F F0 76 1C 8B D6 48 8D 8F B0 00 00 00 E8 ?? ?? ?? ?? F3 0F 59 45 00 "
    "0F 2F F0 0F 87 ?? ?? ?? ?? F3 0F 10 4D 00 4C 8D 4C 24 48 44 8B C6 48 8D 8F B0 00 00 00 E8 ?? ?? ?? ?? 48 8B 87 "
    "80 00 00 00 44 89 64 24 44 44 39 60 54 7E 49 F3 0F 10 47 34 48 8D 8F 88 00 00 00 48 63 54 24 40 4C 8D 4C 24 48 "
    "48 C1 E2 05 4C 8D 87 90 00 00 00 49 03 D7 48 83 C0 38 48 89 54 24 30 48 8D 54 24 44 48 89 44 24 28 F3 0F 11 44 "
    "24 20 E8 ?? ?? ?? ?? 48 8B 87 80 00 00 00 8B 48 54 85 C9 7E 1A F2 0F 10 87 88 00 00 00 66 0F 6E C9";
constexpr char kMusicUpdate1532[] =
    "48 8B C4 48 89 68 18 48 89 78 20 41 56 48 83 EC 60 45 33 F6 48 8B E9 41 8B FE 44 39 71 60 0F 86 ?? ?? ?? ?? 48 "
    "89 58 08 48 89 70 10 0F 29 70 E8 0F 57 F6 0F 29 78 D8 F3 0F 10 3D ?? ?? ?? ?? 44 0F 29 40 C8 F3 44 0F 10 05 ?? "
    "?? ?? ?? 44 0F 29 48 B8 F3 44 0F 10 0D ?? ?? ?? ?? 0F 1F 44 00 00 8B 45 5C 33 D2 03 C7 F7 75 58 8B DA 48 C1 E3 "
    "05 48 03 5D 50 F3 0F 10 53 08 F3 0F 10 4B 10 F3 0F 10 5B 0C 0F 28 C1 F3 0F 5C DA 41 0F 57 C1 F3 0F 5F D8 F3 0F "
    "5D D9 F3 0F 58 DA F3 0F 5F DE F3 0F 5D DF 0F 2E DA F3 0F 11 5B 08 7A 02 74 18 4C 39 33 74 13 F3 0F 5F DE 48 8B "
    "CB F3 0F 5D DF 0F 28 CB E8 ?? ?? ?? ?? 44 38 73 1D 74 32 0F 2F 73 08 72 2C 48 8B 03 48 85 C0 0F 84 ?? ?? ?? ?? "
    "48 8B CB E8 ?? ?? ?? ?? 48 8B 03 48 85 C0 0F 84 ?? ?? ?? ?? F0 FF 48 08 48 8B 03 8B 40 08 EB 65 44 38 73 1C 75 "
    "29 F3 0F 10 43 14 0F 2F C6 76 1F E8 ?? ?? ?? ?? 2B 43 18 0F 57 C9 F3 0F 10 43 14 F3 41 0F 59 C0 F3 48 0F 2A C8 "
    "0F 2F C8 77 14 48 8B 03 48 85 C0 74 0C 0F B6 40 0C 84 C0 75 04 FF C7 EB 46";
constexpr char kStreamMix1532[] =
    "48 89 5C 24 20 55 41 56 41 57 48 83 EC 50 0F 29 74 24 40 4D 8B F0 F3 0F 10 35 ?? ?? ?? ?? 48 8B EA 48 89 74 24 "
    "78 48 8B D9 45 33 FF 0F 1F 40 00 44 8B 43 38 41 8B C8 45 85 C0 0F 84 ?? ?? ?? ?? 83 E9 01 74 05 83 F9 01 75 E6 "
    "4C 39 7B 48 75 49 FF 43 58 4C 8B 4B 28 8B 4B 58 41 3B 89 90 00 00 00 7C 07 44 89 7B 58 41 8B CF 41 8B 81 8C 00 "
    "00 00 33 D2 03 C1 41 F7 B1 88 00 00 00 49 8B 81 80 00 00 00 48 8B 0C D0 48 89 4B 48 48 85 C9 74 09 E8 ?? ?? ?? "
    "?? 44 8B 43 38 41 83 F8 02 75 04 44 89 7B 30 0F 2F 73 5C 76 13 F3 0F 10 43 30 F3 0F 59 45 00 0F 2F F0 0F 87 ?? "
    "?? ?? ?? 48 89 BC 24 80 00 00 00 44 89 7C 24 70 0F 1F 80 00 00 00 00 48 8B 4B 40 44 39 79 54 7E 39 F3 0F 10 5B "
    "30 48 8D 41 38 F3 0F 10 43 34 4C 8D 43 5C F3 0F 59 5D 00 48 8D 54 24 70 4C 89 74 24 30 48 8D 4B 50 48 89 44 24 "
    "28 F3 0F 11 44 24 20 E8 ?? ?? ?? ?? 48 8B 4B 40 8B 41 54 85 C0 0F 8E ?? ?? ?? ?? F2 0F 10 43 50 66 0F 6E C8";
constexpr char kOnce3d1532[] =
    "4C 8B DC 56 57 41 54 41 55 41 56 41 57 48 81 EC 98 00 00 00 0F 29 74 24 70 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 "
    "44 24 68 41 8B 71 18 4D 8B E9 F3 0F 10 35 ?? ?? ?? ?? 4D 8B F0 49 89 5B C8 4C 8B FA 49 89 6B C0 48 8B F9 45 33 "
    "E4 0F 1F 44 00 00 8B 57 78 8B CA 85 D2 0F 84 ?? ?? ?? ?? 83 E9 01 74 05 83 F9 01 75 E9 83 FA 02 75 04 44 89 67 "
    "30 48 8D 44 24 40 44 89 64 24 40 48 8D 57 38 48 89 44 24 20 44 8B CE 4C 8D 87 B0 00 00 00 49 8B CF E8 ?? ?? ?? "
    "?? 84 C0 0F 84 ?? ?? ?? ?? F3 0F 10 4F 30 4C 8D 8F B0 00 00 00 44 8B C6 48 8D 8F B0 00 00 00 E8 ?? ?? ?? ?? 8B "
    "D6 48 8D 8F 90 00 00 00 E8 ?? ?? ?? ?? 0F 2F F0 76 1C 8B D6 48 8D 8F B0 00 00 00 E8 ?? ?? ?? ?? F3 41 0F 59 06 "
    "0F 2F F0 0F 87 ?? ?? ?? ?? F3 41 0F 10 0E 4C 8D 4C 24 48 44 8B C6 48 8D 8F B0 00 00 00 E8 ?? ?? ?? ?? 48 8B 87 "
    "80 00 00 00 44 89 64 24 44 44 39 60 54 7E 49 F3 0F 10 47 34 48 8D 8F 88 00 00 00 48 63 54 24 40 4C 8D 4C 24 48 "
    "48 C1 E2 05 4C 8D 87 90 00 00 00 49 03 D5 48 83 C0 38 48 89 54 24 30 48 8D 54 24 44 48 89 44 24 28 F3 0F 11 44 "
    "24 20 E8 ?? ?? ?? ?? 48 8B 87 80 00 00 00 8B 48 54 85 C9 7E 1A F2 0F 10 87 88 00 00 00 66 0F 6E C9";

constexpr size_t kTrackSize = 0x20, kTrackInstance = 0x00, kTrackDuration = 0x14, kTrackCount = 0x18, kTrackLoops = 0x1c;
constexpr size_t kMusicRing = 0x50, kMusicCap = 0x58, kMusicHead = 0x5c, kMusicCount = 0x60;
constexpr size_t kStreamDesc = 0x28, kStreamTile = 0x40, kStreamPos = 0x50;
constexpr size_t kTileFrames = 0x54;
size_t g_desc_tiles = 0x78;
constexpr int kNearEnd = 2048; // ~46 ms before the last tile's end: the stop fades over one 20 ms block
constexpr uint32_t kMaxTracks = 64, kMaxTiles = 4096;

using MusicPass_t = void(__fastcall*)(uint8_t*);
MusicPass_t o_music = nullptr;
using Clock_t = uint32_t(__fastcall*)();
Clock_t g_clock = nullptr;
uintptr_t g_stream_vtable = 0;
std::vector<sound_progress::Track> g_tracks; // the pass's own thread (one music player per application state)
std::mutex g_tracks_mu;
volatile LONG g_music_held = 0, g_music_ended = 0;

struct StreamView {
    const void* desc = nullptr;
    int tile = -1, tiles = 0, frames = 0;
    double pos = 0;
};

// The playing tile of a stream instance (audio thread writes it; aligned reads only). False when it isn't one.
bool read_stream(const uint8_t* inst, StreamView& v)
{
    __try {
        if (*reinterpret_cast<const uintptr_t*>(inst) != g_stream_vtable) return false;
        const uint8_t* desc = *reinterpret_cast<uint8_t* const*>(inst + kStreamDesc);
        if (!desc) return false;
        v.desc = desc;
        const uint32_t n = *reinterpret_cast<const uint32_t*>(desc + g_desc_tiles + 0x10);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(desc + g_desc_tiles + 0x8);
        const uint32_t head = *reinterpret_cast<const uint32_t*>(desc + g_desc_tiles + 0xc);
        const uint8_t* const* ring = *reinterpret_cast<uint8_t* const* const*>(desc + g_desc_tiles);
        const uint8_t* tile = *reinterpret_cast<uint8_t* const*>(inst + kStreamTile);
        v.pos = *reinterpret_cast<const double*>(inst + kStreamPos);
        if (*reinterpret_cast<uint8_t* const volatile*>(inst + kStreamTile) != tile) return true; // changing tile: unknown
        v.tiles = int(n);
        if (!tile || !ring || !cap || n > cap || n > kMaxTiles) return true; // not started (or no tiles): tile -1
        v.frames = *reinterpret_cast<const int*>(tile + kTileFrames);
        for (uint32_t i = 0; i < n; i++)
            if (ring[(head + i) % cap] == tile) {
                v.tile = int(i);
                break;
            }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint8_t* track_entry(uint8_t* music, uint32_t i)
{
    __try {
        const uint32_t n = *reinterpret_cast<const uint32_t*>(music + kMusicCount);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(music + kMusicCap);
        uint8_t* data = *reinterpret_cast<uint8_t**>(music + kMusicRing);
        if (i >= n || !cap || !data || n > cap) return nullptr;
        return data + size_t((*reinterpret_cast<const uint32_t*>(music + kMusicHead) + i) % cap) * kTrackSize;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void music_tracks(uint8_t* music)
{
    std::lock_guard lock(g_tracks_mu);
    std::vector<sound_progress::Track> seen;
    for (uint32_t i = 0; i < kMaxTracks; i++) {
        uint8_t* e = track_entry(music, i);
        if (!e) break;
        const uint8_t* inst = *reinterpret_cast<uint8_t* const*>(e + kTrackInstance);
        const float duration = *reinterpret_cast<const float*>(e + kTrackDuration);
        if (!inst || e[kTrackLoops] || !(duration > 0.0f)) continue;
        StreamView v;
        if (!read_stream(inst, v)) continue; // another kind of sound: the game's count
        sound_progress::Track t;
        for (const auto& old : g_tracks)
            if (old.instance == inst && old.descriptor == v.desc) t = old;
        t.instance = inst;
        t.descriptor = v.desc;
        const bool was_done = t.done;
        const bool done = sound_progress::observe(t, v.tile, v.pos, v.tiles, v.frames, kNearEnd);
        uint32_t& count = *reinterpret_cast<uint32_t*>(e + kTrackCount); // 1.15.32: the track's start (ms)
        if (g_clock) {
            const uint32_t now = g_clock();
            if (!t.timed) t.timed = true, t.first_ms = now;
            const uint32_t start = sound_progress::start_before_update(count, now, duration, done, t.first_ms);
            if (uint32_t(now - start) < uint32_t(now - count)) InterlockedIncrement(&g_music_held);
            if (done && !was_done) InterlockedIncrement(&g_music_ended);
            count = start;
            seen.push_back(t);
            continue;
        }
        const uint32_t want = sound_progress::count_before_update(count, duration, done, t.passes);
        if (want < count) InterlockedIncrement(&g_music_held);
        if (done && !was_done) InterlockedIncrement(&g_music_ended);
        count = want;
        seen.push_back(t);
    }
    g_tracks.swap(seen);
}

void __fastcall music_detour(uint8_t* music)
{
    if (music) music_tracks(music);
    o_music(music);
}

bool install_music()
{
    if (!GetPrivateProfileIntW(L"sound", L"music_end", 1, settings_ini())) {
        swlog("sound fixes: music end off in settings.ini");
        return true;
    }
    uintptr_t pass = native_find_pattern(kMusicUpdate), mix = native_find_pattern(kStreamMix);
    if (!pass && !mix) { // 1.15.32: the pass times tracks with the game clock, the descriptor's tile ring moved
        pass = native_find_pattern(kMusicUpdate1532);
        mix = native_find_pattern(kStreamMix1532);
        const uint8_t* p = reinterpret_cast<const uint8_t*>(pass);
        for (size_t i = 0; pass && i + 8 <= (sizeof kMusicUpdate1532) / 3; i++)
            if (p[i] == 0xE8 && p[i + 5] == 0x2B && p[i + 6] == 0x43 && p[i + 7] == 0x18) {
                int32_t rel;
                memcpy(&rel, p + i + 1, 4);
                g_clock = reinterpret_cast<Clock_t>(pass + i + 5 + intptr_t(rel));
                break;
            }
        if (!g_clock) pass = 0;
        g_desc_tiles = 0x80;
    }
    g_stream_vtable = native_find_vtable("instance_play_stream@mm_audio_effect");
    if (!pass || !g_stream_vtable || !mix || reinterpret_cast<const uintptr_t*>(g_stream_vtable)[1] != mix) {
        swlog("sound fixes: music end off, the music player's or the stream mixer's code changed");
        return true;
    }
    if (!game_code_unpatched(pass, 16)) {
        swlog("sound fixes: music end off, something else already changed the music player");
        return true;
    }
    const HookYield y = hook_address_yielding(pass, reinterpret_cast<void*>(&music_detour), reinterpret_cast<void**>(&o_music));
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) {
        swlog("sound fixes: music end off, another mod already changes the music player");
        return true;
    }
    swlog("sound fixes: music end on (a track that doesn't loop ends when its stream reaches its end, not %s)",
          g_clock ? "when the game's clock says its length has passed" : "after a count of 60 updates a second");
    return true;
}

// --- 4. one-shots through silence ----------------------------------------------------------------------------------

constexpr size_t kPitch = 0x34, kState2d = 0x38, kTile2d = 0x40, kPos2d = 0x48, kState3d = 0x78, kTile3d = 0x80,
                 kPos3d = 0x88, kBlockFrames = 0x1c;
using Once2d_t = bool(__fastcall*)(uint8_t*, const float*, uint8_t*);
using Once3d_t = bool(__fastcall*)(uint8_t*, void*, const float*, uint8_t*);
Once2d_t o_once2d = nullptr;
Once3d_t o_once3d = nullptr;
volatile LONG g_kept = 0;

// After the mixer said finished: true when it is (see sound_progress::really_finished), else the position moved on.
bool finished(uint8_t* inst, size_t state, size_t tile, size_t pos, const uint8_t* out)
{
    __try {
        const uint8_t* t = *reinterpret_cast<uint8_t* const*>(inst + tile);
        if (!t || !out) return true;
        double p = *reinterpret_cast<const double*>(inst + pos);
        const bool done = sound_progress::really_finished(*reinterpret_cast<const int*>(inst + state),
                                                          *reinterpret_cast<const int*>(t + kTileFrames), p,
                                                          *reinterpret_cast<const int*>(out + kBlockFrames),
                                                          *reinterpret_cast<const float*>(inst + kPitch));
        if (!done) {
            *reinterpret_cast<double*>(inst + pos) = p;
            InterlockedIncrement(&g_kept);
        }
        return done;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

bool __fastcall once2d_detour(uint8_t* inst, const float* group, uint8_t* out)
{
    if (!o_once2d(inst, group, out)) return false;
    return finished(inst, kState2d, kTile2d, kPos2d, out);
}

bool __fastcall once3d_detour(uint8_t* inst, void* listener, const float* group, uint8_t* outs)
{
    if (!o_once3d(inst, listener, group, outs)) return false;
    return finished(inst, kState3d, kTile3d, kPos3d, outs);
}

bool hook_once(const char* cls, const char* pattern, const char* pattern1532, void* detour, void** original,
               const char* what)
{
    const uintptr_t vt = native_find_vtable(cls);
    uintptr_t mix = native_find_pattern(pattern);
    if (!mix && pattern1532) mix = native_find_pattern(pattern1532);
    if (!vt || !mix || reinterpret_cast<const uintptr_t*>(vt)[1] != mix) {
        swlog("sound fixes: %s one-shots through silence off, the mixer's code changed", what);
        return true;
    }
    if (!game_code_unpatched(mix, 16)) {
        swlog("sound fixes: %s one-shots through silence off, something else already changed the mixer", what);
        return true;
    }
    const HookYield y = hook_address_yielding(mix, detour, original);
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) swlog("sound fixes: %s one-shots through silence off, another mod changes the mixer", what);
    return true;
}

bool install_silence()
{
    if (!GetPrivateProfileIntW(L"sound", L"one_shots_through_silence", 1, settings_ini())) {
        swlog("sound fixes: one-shots through silence off in settings.ini");
        return true;
    }
    if (!hook_once("instance_play_once@mm_audio_effect", kOnce2d, nullptr, reinterpret_cast<void*>(&once2d_detour),
                   reinterpret_cast<void**>(&o_once2d), "2D") ||
        !hook_once("instance_play_once@mm_audio_effect_3d", kOnce3d, kOnce3d1532, reinterpret_cast<void*>(&once3d_detour),
                   reinterpret_cast<void**>(&o_once3d), "3D"))
        return false;
    if (o_once2d || o_once3d)
        swlog("sound fixes: one-shots through silence on (%s%s%s: a one-shot that falls silent or out of range plays on "
              "unheard to its end instead of ending)",
              o_once2d ? "2D" : "", o_once2d && o_once3d ? " and " : "", o_once3d ? "3D" : "");
    return true;
}

// --- 5. music at exit ---------------------------------------------------------------------------------------------

using ExitThunk_t = void(__cdecl*)();
ExitThunk_t o_exit_thunk = nullptr;
uint8_t* g_music_player = nullptr;

void __cdecl exit_thunk_detour()
{
    __try {
        *reinterpret_cast<volatile uint32_t*>(g_music_player + music_exit::kCount) = 0; // tracks left to the process end
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    o_exit_thunk();
}

bool install_music_exit()
{
    if (!GetPrivateProfileIntW(L"sound", L"music_exit", 1, settings_ini())) {
        swlog("sound fixes: music at exit off in settings.ini");
        return true;
    }
    const uintptr_t init = native_find_pattern(music_exit::kInit), thunk = native_find_pattern(music_exit::kThunk);
    const auto read = [](uint64_t va, void* out, size_t n) {
        __try {
            memcpy(out, reinterpret_cast<const void*>(va), n);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    };
    const uint64_t music = init && thunk ? music_exit::music_global(reinterpret_cast<const uint8_t*>(init), init,
                                                                    reinterpret_cast<const uint8_t*>(thunk), thunk, read)
                                         : 0;
    static_assert(music_exit::kCount == kMusicCount && music_exit::kRing == kMusicRing, "one music player layout");
    if (!music) {
        swlog("sound fixes: music at exit off, the music player's code changed");
        return true;
    }
    if (!game_code_unpatched(thunk, 16)) {
        swlog("sound fixes: music at exit off, something else already changed the music player's exit");
        return true;
    }
    g_music_player = reinterpret_cast<uint8_t*>(music);
    const HookYield y = hook_address_yielding(thunk, reinterpret_cast<void*>(&exit_thunk_detour), reinterpret_cast<void**>(&o_exit_thunk));
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) {
        swlog("sound fixes: music at exit off, another mod already changes the music player's exit");
        return true;
    }
    swlog("sound fixes: music at exit on (quitting leaves the music player's tracks to the process end instead of "
          "releasing them after the audio engine deleted their sound data)");
    return true;
}

uint64_t g_next_log = 0;
void on_frame(double, void*)
{
    const uint64_t now = GetTickCount64();
    if (now < g_next_log) return;
    g_next_log = now + 10000;
    const LONG stopped = InterlockedExchange(&g_stopped, 0);
    if (stopped) swlog("sound fixes 10s: %ld older copies of a one-shot faded out", stopped);
    const LONG held = InterlockedExchange(&g_music_held, 0), ended = InterlockedExchange(&g_music_ended, 0);
    if (held || ended) swlog("sound fixes 10s: music held %ld updates past its counted length, %ld tracks ended at their end", held, ended);
    const LONG kept = InterlockedExchange(&g_kept, 0);
    if (kept) swlog("sound fixes 10s: one-shots played on unheard for %ld mixer blocks instead of ending", kept);
}

bool install()
{
    if (!native_find_vtable("event_add_descriptor@mm_audio")) return true; // the old engine: nothing to fix here
    if (GetPrivateProfileIntW(L"sound", L"limiter", 1, settings_ini()) != 0) {
        if (!install_limiter()) return false;
    } else {
        swlog("sound fixes: output limiter off in settings.ini");
    }
    if (!install_cap()) return false;
    if (!install_music()) return false;
    if (!install_silence()) return false;
    if (!install_music_exit()) return false;
    swml()->on_frame(swml_self(), &on_frame, nullptr);
    return true;
}

HookRegistrar reg{{"sound engine fixes", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
