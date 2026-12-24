
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "render_aa.h"
#include "render_msaa.h"
#include "render_smaa.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <intrin.h>
#include <vector>

namespace {

using GLenum = unsigned int;
using GLint = int;
using GLuint = unsigned int;
constexpr GLenum GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE_MAG_FILTER = 0x2800, GL_TEXTURE_MIN_FILTER = 0x2801,
                 GL_NEAREST = 0x2600, GL_LINEAR = 0x2601, GL_NEAREST_MIPMAP_NEAREST = 0x2700,
                 GL_LINEAR_MIPMAP_NEAREST = 0x2701, GL_NEAREST_MIPMAP_LINEAR = 0x2702, GL_TEXTURE0 = 0x84C0,
                 GL_ACTIVE_TEXTURE = 0x84E0, GL_TEXTURE_BINDING_2D = 0x8069;

using TexParameteri_t = void(WINAPI*)(GLenum, GLenum, GLint);
using GetTexParameteriv_t = void(WINAPI*)(GLenum, GLenum, GLint*);
using GetIntegerv_t = void(WINAPI*)(GLenum, GLint*);
using BindTexture_t = void(WINAPI*)(GLenum, GLuint);
using ActiveTexture_t = void(WINAPI*)(GLenum);

TexParameteri_t o_tex_parameteri = nullptr; // original (or unhooked export)
GetTexParameteriv_t p_get_tex_parameteriv = nullptr;
GetIntegerv_t p_get_integerv = nullptr;
BindTexture_t p_bind_texture = nullptr;
ActiveTexture_t p_active_texture = nullptr; // GL 1.3: from wglGetProcAddress on the render thread
using WglGetProcAddress_t = PROC(WINAPI*)(LPCSTR);
WglGetProcAddress_t p_wgl_get_proc = nullptr;

constexpr char kFxaaDraw[] =
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 41 8B 40 30 0F 57 C0 F3 0F 10 0D ?? ?? ?? ?? 48 8B F9 0F 28 D1 49 "
    "8B D8 48 8B F2 F3 48 0F 2A C0 41 8B 40 2C F3 0F 5E D0 0F 57 C0 F3 48 0F 2A C0 48 8B 41 30 8B 48 08 F3 0F 5E C8 "
    "FF 15 ?? ?? ?? ?? 33 C9 E8 ?? ?? ?? ?? 8B C8 FF 15 ?? ?? ?? ?? 8B 53 48 B9 E1 0D 00 00";
constexpr size_t kTargetColor = 0x48, kTargetWidth = 0x2c, kTargetHeight = 0x30;
constexpr int kBloomUnits = 5; // tonemap binds the bloom layers on units 1..5 and leaves them bound

using FxaaDraw_t = void(__fastcall*)(void*, void*, void*);
FxaaDraw_t o_fxaa = nullptr;

bool g_fix = true, g_probe = false;

// Post anti-aliasing in the game's FXAA slot (render_aa.h: [render] antialiasing or the game's Antialiasing Mode list):
// SMAA (render_smaa.cpp) is drawn instead of the game's FXAA, from the same image into the same framebuffer, for the
// SMAA and MSAA choices. Only reached while the game's mode is FXAA. g_smaa_off: SMAA failed, the game's FXAA is drawn.
std::atomic<bool> g_smaa_off{false};
smaa::Quality g_smaa_quality = smaa::Quality::ultra;
bool g_time_fxaa = false; // [render] post_aa_log: also time the game's FXAA draw (GPU), for comparison
uint64_t g_next_aa_log = 0;
// [render] aa_capture=N (debug): N s after the first FXAA draw, and every N s after that up to aa_capture_count times,
// one frame is drawn offscreen without AA, with the game's FXAA and with SMAA high / ultra and saved as BMP files in
// the logs folder (aa_<n>_<method>.bmp), for side-by-side comparisons. The frame on screen is drawn as usual.
int g_capture_every = 0, g_capture_count = 1, g_captures = 0;
uint64_t g_capture_last = 0;

constexpr char kOverlayStray[] =
    "FF 15 ?? ?? ?? ?? BA 00 28 00 00 B9 E1 0D 00 00 41 B8 00 26 00 00 FF 15 ?? ?? ?? ?? BA 01 28 00 00 B9 E1 0D 00 00 "
    "41 B8 00 26 00 00 FF 15 ?? ?? ?? ?? 33 C9 E8 ?? ?? ?? ?? 8B C8 FF 15 ?? ?? ?? ?? 8B 53 48 B9 E1 0D 00 00";
constexpr size_t kStrayCalls[2] = {22, 44};
constexpr char kOverlayFixedByGame[] =
    "F3 0F 11 44 24 20 FF 15 ?? ?? ?? ?? 33 C9 E8 ?? ?? ?? ?? 8B C8 FF 15 ?? ?? ?? ?? 8B 53 48 B9 E1 0D 00 00 FF 15 ?? ?? "
    "?? ?? BA 00 28 00 00 B9 E1 0D 00 00 41 B8 00 26 00 00 FF 15 ?? ?? ?? ?? BA 01 28 00 00 B9 E1 0D 00 00 41 B8 00 26 "
    "00 00 FF 15 ?? ?? ?? ??";

bool patch_overlay_stray()
{
    const uintptr_t site = native_find_pattern(kOverlayStray);
    if (!site && native_find_pattern(kOverlayFixedByGame)) {
        swlog("post filters: overlay filter fix not needed on this build (the game's overlay draw no longer sets nearest "
              "filtering on the texture that happens to be bound)");
        return false;
    }
    if (!site) {
        swlog("post filters: overlay filter fix off, the overlay draw's code changed");
        return false;
    }
    for (size_t off : kStrayCalls)
        if (!game_code_unpatched(site + off, 6)) {
            swlog("post filters: overlay filter fix off, something else already changed that code");
            return false;
        }
    static const uint8_t nop6[6] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    for (size_t off : kStrayCalls) {
        auto* at = reinterpret_cast<uint8_t*>(site + off);
        DWORD old;
        if (!VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
        std::memcpy(at, nop6, 6);
        VirtualProtect(at, 6, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, 6);
    }
    return true;
}
int g_gl = 0; // render thread: 0 not loaded, 1 loaded, -1 missing
std::atomic<GLuint> g_fxaa_input{0};
std::atomic<GLuint> g_bloom[kBloomUnits]{};
std::atomic<uint32_t> g_fxaa_calls{0}, g_restored{0}, g_bloom_nearest{0};
std::atomic<GLint> g_last_min{0}, g_last_mag{0};
std::atomic<uint32_t> g_size{0};

using PlatformUpdate_t = void(__fastcall*)(void*);
PlatformUpdate_t o_platform = nullptr;
uint32_t g_off_window = 0, g_off_hwnd = 0, g_off_size = 0; // read from the check's own code
std::atomic<uint32_t> g_platform_calls{0};
std::atomic<uint64_t> g_platform_hwnd{0};
std::atomic<uint32_t> g_platform_client{0}, g_platform_stored{0}, g_platform_alive{0};
std::atomic<uint64_t> g_gl_hwnd{0};
std::atomic<uint32_t> g_gl_client{0}, g_gl_viewport{0};
using WglGetCurrentDC_t = HDC(WINAPI*)();
WglGetCurrentDC_t p_wgl_current_dc = nullptr;

uint32_t pack(long w, long h) { return uint32_t(w & 0xffff) << 16 | uint32_t(h & 0xffff); }

void __fastcall platform_detour(void* self)
{
    o_platform(self);
    __try {
        g_platform_calls.fetch_add(1, std::memory_order_relaxed);
        const auto* p = static_cast<const uint8_t*>(self);
        const uint8_t* window = *reinterpret_cast<uint8_t* const*>(p + g_off_window);
        HWND hwnd = window ? *reinterpret_cast<HWND const*>(window + g_off_hwnd) : nullptr;
        g_platform_hwnd.store(reinterpret_cast<uint64_t>(hwnd), std::memory_order_relaxed);
        RECT r{};
        g_platform_alive.store(hwnd && IsWindow(hwnd) ? 1u : 0u, std::memory_order_relaxed);
        if (hwnd && GetClientRect(hwnd, &r)) g_platform_client.store(pack(r.right, r.bottom), std::memory_order_relaxed);
        g_platform_stored.store(pack(*reinterpret_cast<const int*>(p + g_off_size), *reinterpret_cast<const int*>(p + g_off_size + 4)),
                                std::memory_order_relaxed);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool read_platform_offsets(uintptr_t fn)
{
    const auto* b = reinterpret_cast<const uint8_t*>(fn);
    uint32_t loads[2]{}; int n = 0;
    for (int i = 0; i < 0x90 && n < 2; ++i)
        if (b[i] == 0x48 && b[i + 1] == 0x8B && b[i + 2] == 0x89) { std::memcpy(&loads[n++], b + i + 3, 4); i += 6; }
    for (int i = 0; i < 0xC0; ++i)
        if (b[i] == 0x39 && b[i + 1] == 0xAB) { std::memcpy(&g_off_size, b + i + 2, 4); break; }
    if (n < 2 || !g_off_size || loads[0] > 0x10000 || loads[1] > 0x10000 || g_off_size > 0x10000) return false;
    g_off_window = loads[0];
    g_off_hwnd = loads[1];
    return true;
}

// Readback probe (every 2 s): a 256x64 strip of the FXAA input (float RGBA: is alpha the luma FXAA needs?) and of
// the same pixels in the output right after the FXAA draw (did FXAA change edge pixels?).
using GenFramebuffers_t = void(WINAPI*)(int, GLuint*);
using BindFramebuffer_t = void(WINAPI*)(GLenum, GLuint);
using FramebufferTexture2D_t = void(WINAPI*)(GLenum, GLenum, GLenum, GLuint, GLint);
using ReadPixels_t = void(WINAPI*)(GLint, GLint, int, int, GLenum, GLenum, void*);
using ReadBuffer_t = void(WINAPI*)(GLenum);
using BindBuffer_t = void(WINAPI*)(GLenum, GLuint);
using PixelStorei_t = void(WINAPI*)(GLenum, GLint);
GenFramebuffers_t p_gen_fb = nullptr;
BindFramebuffer_t p_bind_fb = nullptr;
FramebufferTexture2D_t p_fb_tex = nullptr;
ReadPixels_t p_read_pixels = nullptr;
ReadBuffer_t p_read_buffer = nullptr;
BindBuffer_t p_bind_buffer = nullptr;
PixelStorei_t p_pixel_storei = nullptr;
GLuint g_read_fb = 0;
constexpr int kStripW = 256, kStripH = 64;
float g_in[kStripW * kStripH * 4], g_out[kStripW * kStripH * 4], g_shown[kStripW * kStripH * 4];
bool g_present_pending = false; // render thread
int g_present_x = 0, g_present_y = 0;
uint64_t g_next_readback = 0;
char g_readback_line[320] = {};
SRWLOCK g_line_lock = SRWLOCK_INIT;

bool load_readback()
{
    if (!p_wgl_get_proc) return false;
    p_gen_fb = reinterpret_cast<GenFramebuffers_t>(p_wgl_get_proc("glGenFramebuffers"));
    p_bind_fb = reinterpret_cast<BindFramebuffer_t>(p_wgl_get_proc("glBindFramebuffer"));
    p_fb_tex = reinterpret_cast<FramebufferTexture2D_t>(p_wgl_get_proc("glFramebufferTexture2D"));
    p_bind_buffer = reinterpret_cast<BindBuffer_t>(p_wgl_get_proc("glBindBuffer"));
    return p_gen_fb && p_bind_fb && p_fb_tex && p_bind_buffer && p_read_pixels && p_read_buffer && p_pixel_storei;
}

struct ReadState { GLint read_fb, read_buf, pack_buf, pack_align; };
ReadState begin_read()
{
    ReadState r{};
    p_get_integerv(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */, &r.read_fb);
    p_get_integerv(0x0C02 /* GL_READ_BUFFER */, &r.read_buf);
    p_get_integerv(0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */, &r.pack_buf);
    p_get_integerv(0x0D05 /* GL_PACK_ALIGNMENT */, &r.pack_align);
    p_bind_buffer(0x88EB /* GL_PIXEL_PACK_BUFFER */, 0);
    p_pixel_storei(0x0D05, 4);
    return r;
}
void end_read(const ReadState& r)
{
    p_bind_fb(0x8CA8 /* GL_READ_FRAMEBUFFER */, GLuint(r.read_fb));
    p_read_buffer(GLenum(r.read_buf));
    p_bind_buffer(0x88EB, GLuint(r.pack_buf));
    p_pixel_storei(0x0D05, r.pack_align);
}

void read_input(GLuint tex, int x, int y)
{
    if (!g_read_fb) p_gen_fb(1, &g_read_fb);
    const ReadState st = begin_read();
    p_bind_fb(0x8CA8, g_read_fb);
    p_fb_tex(0x8CA8, 0x8CE0 /* COLOR_ATTACHMENT0 */, GL_TEXTURE_2D, tex, 0);
    p_read_buffer(0x8CE0);
    p_read_pixels(x, y, kStripW, kStripH, 0x1908 /* RGBA */, 0x1406 /* FLOAT */, g_in);
    p_fb_tex(0x8CA8, 0x8CE0, GL_TEXTURE_2D, 0, 0);
    end_read(st);
}

void read_output(int x, int y)
{
    const ReadState st = begin_read();
    GLint draw_fb = 0;
    p_get_integerv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &draw_fb);
    p_bind_fb(0x8CA8, GLuint(draw_fb));
    p_read_buffer(draw_fb ? 0x8CE0 : 0x0405 /* GL_BACK */);
    p_read_pixels(x, y, kStripW, kStripH, 0x1908, 0x1406, g_out);
    end_read(st);
}

void compare_strip(GLint draw_fb)
{
    double alpha_err = 0, alpha_min = 1e9, alpha_max = -1e9;
    int edges = 0, edges_changed = 0, changed = 0;
    auto luma = [](const float* p) { return 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]; };
    for (int y = 0; y < kStripH; ++y)
        for (int x = 0; x < kStripW; ++x) {
            const float* i = g_in + 4 * (y * kStripW + x);
            const float* o = g_out + 4 * (y * kStripW + x);
            const double a = i[3];
            alpha_err += a > luma(i) ? a - luma(i) : luma(i) - a;
            if (a < alpha_min) alpha_min = a;
            if (a > alpha_max) alpha_max = a;
            bool diff = false;
            for (int c = 0; c < 3; ++c) {
                const float ic = i[c] < 0 ? 0 : (i[c] > 1 ? 1 : i[c]);
                if ((o[c] > ic ? o[c] - ic : ic - o[c]) > 1.5f / 255.0f) diff = true;
            }
            changed += diff;
            if (x + 1 < kStripW && y + 1 < kStripH) {
                const double l = luma(i), r = luma(i + 4), d = luma(i + 4 * kStripW);
                if ((l > r ? l - r : r - l) > 0.15 || (l > d ? l - d : d - l) > 0.15) {
                    ++edges;
                    edges_changed += diff;
                }
            }
        }
    char line[320];
    sprintf_s(line, "post filters readback: input alpha %.3f..%.3f (avg |alpha - luma| %.4f); output fb %d: %d of %d "
                    "pixels differ from the input, %d of %d edge pixels",
              alpha_min, alpha_max, alpha_err / (kStripW * kStripH), int(draw_fb), changed, kStripW * kStripH,
              edges_changed, edges);
    AcquireSRWLockExclusive(&g_line_lock);
    strcpy_s(g_readback_line, line);
    ReleaseSRWLockExclusive(&g_line_lock);
}

char g_present_line[320] = {};
void on_present(void*, void*)
{
    if (!g_present_pending) return;
    g_present_pending = false;
    __try {
        const ReadState st = begin_read();
        p_bind_fb(0x8CA8, 0);
        p_read_buffer(0x0405 /* GL_BACK */);
        p_read_pixels(g_present_x, g_present_y, kStripW, kStripH, 0x1908, 0x1406, g_shown);
        end_read(st);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    auto luma = [](const float* p) { return 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]; };
    auto same = [](const float* a, const float* b) {
        for (int c = 0; c < 3; ++c) {
            const float x = a[c] < 0 ? 0 : (a[c] > 1 ? 1 : a[c]);
            if ((x > b[c] ? x - b[c] : b[c] - x) > 1.5f / 255.0f) return false;
        }
        return true;
    };
    int edges = 0, as_fxaa = 0, as_input = 0, other = 0;
    for (int y = 0; y + 1 < kStripH; ++y)
        for (int x = 0; x + 1 < kStripW; ++x) {
            const float* i = g_in + 4 * (y * kStripW + x);
            const double l = luma(i), r = luma(i + 4), d = luma(i + 4 * kStripW);
            if (!((l > r ? l - r : r - l) > 0.15 || (l > d ? l - d : d - l) > 0.15)) continue;
            const float* o = g_out + 4 * (y * kStripW + x);
            const float* v = g_shown + 4 * (y * kStripW + x);
            if (same(o, i)) continue; // FXAA left it alone: tells nothing
            ++edges;
            if (same(o, v)) ++as_fxaa;
            else if (same(i, v)) ++as_input;
            else ++other;
        }
    char line[320];
    sprintf_s(line, "post filters at present: of %d edge pixels FXAA changed, %d still show FXAA's result, %d show the "
                    "unsmoothed image again, %d show something else (HUD, later drawing)",
              edges, as_fxaa, as_input, other);
    AcquireSRWLockExclusive(&g_line_lock);
    strcpy_s(g_present_line, line);
    ReleaseSRWLockExclusive(&g_line_lock);
}

constexpr int kCulprits = 8;
std::atomic<uintptr_t> g_culprit_rva[kCulprits]{};
std::atomic<uint32_t> g_culprit_hits[kCulprits]{};
std::atomic<uint32_t> g_culprit_kind[kCulprits]{}; // 1 FXAA input, 2 bloom layer

bool nearest(GLint f)
{
    return f == GLint(GL_NEAREST) || f == GLint(GL_NEAREST_MIPMAP_NEAREST) || f == GLint(GL_NEAREST_MIPMAP_LINEAR) ||
           f == GLint(GL_LINEAR_MIPMAP_NEAREST);
}

void note_culprit(uintptr_t ret, uint32_t kind)
{
    const uintptr_t base = game_base();
    const uintptr_t rva = ret >= base && ret - base < 0x10000000 ? ret - base : ret; // outside the game: absolute
    for (int i = 0; i < kCulprits; ++i) {
        uintptr_t cur = g_culprit_rva[i].load(std::memory_order_relaxed);
        if (cur == 0) {
            if (g_culprit_rva[i].compare_exchange_strong(cur, rva)) cur = rva;
        }
        if (cur == rva) {
            g_culprit_hits[i].fetch_add(1, std::memory_order_relaxed);
            g_culprit_kind[i].fetch_or(kind, std::memory_order_relaxed);
            return;
        }
    }
}

void WINAPI tex_parameteri_detour(GLenum target, GLenum pname, GLint param)
{
    if (g_probe && target == GL_TEXTURE_2D && (pname == GL_TEXTURE_MIN_FILTER || pname == GL_TEXTURE_MAG_FILTER) &&
        nearest(param) && p_get_integerv) {
        GLint bound = 0;
        p_get_integerv(GL_TEXTURE_BINDING_2D, &bound);
        if (bound) {
            uint32_t kind = GLuint(bound) == g_fxaa_input.load(std::memory_order_relaxed) ? 1u : 0u;
            for (const auto& b : g_bloom)
                if (GLuint(bound) == b.load(std::memory_order_relaxed)) kind |= 2u;
            if (kind) note_culprit(reinterpret_cast<uintptr_t>(_ReturnAddress()), kind);
        }
    }
    o_tex_parameteri(target, pname, param);
}

bool load_gl()
{
    p_active_texture = p_wgl_get_proc ? reinterpret_cast<ActiveTexture_t>(p_wgl_get_proc("glActiveTexture")) : nullptr;
    if (!p_active_texture) {
        swlog("post filters: off, no GL glActiveTexture");
        return false;
    }
    return true;
}

// Restores linear filtering on the bound texture; returns whether it had to.
bool check_bound(GLint* min_out, GLint* mag_out)
{
    GLint min = 0, mag = 0;
    p_get_tex_parameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min);
    p_get_tex_parameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &mag);
    if (min_out) *min_out = min;
    if (mag_out) *mag_out = mag;
    if (!nearest(min) && !nearest(mag)) return false;
    if (g_fix) {
        o_tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        o_tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }
    return true;
}

// The FXAA input target's colour texture and size (game memory: read guarded).
bool read_target(const void* target, GLuint& input, int& w, int& h)
{
    __try {
        const auto* t = static_cast<const uint8_t*>(target);
        input = *reinterpret_cast<const GLuint*>(t + kTargetColor);
        w = *reinterpret_cast<const int*>(t + kTargetWidth);
        h = *reinterpret_cast<const int*>(t + kTargetHeight);
        return input != 0 && w > 0 && h > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void capture_frame(void* material, void* quad, void* target)
{
    GLuint input = 0;
    int w = 0, h = 0;
    if (!read_target(target, input, w, h)) return;
    const auto get = reinterpret_cast<smaa::GetProc>(p_wgl_get_proc);
    std::vector<uint8_t> none, fxaa, high, ultra, rebuilt, msaa_px;
    const bool got_none = smaa::read_texture(get, input, w, h, none);
    bool got_fxaa = false, got_high = false, got_ultra = false, got_rebuilt = false, got_msaa = false;
    if (smaa::capture_begin(get, w, h)) {
        o_fxaa(material, quad, target);
        got_fxaa = smaa::capture_read(fxaa);
        smaa::capture_end();
    }
    if (smaa::capture_begin(get, w, h)) {
        got_high = smaa::run(get, input, w, h, smaa::Quality::high) && smaa::capture_read(high);
        smaa::capture_end();
    }
    if (smaa::capture_begin(get, w, h)) {
        got_ultra = smaa::run(get, input, w, h, smaa::Quality::ultra) && smaa::capture_read(ultra);
        smaa::capture_end();
    }
    // MSAA choice: the same frame with its edges rebuilt from the multisampled G-buffer, alone and with SMAA ultra.
    const int samples = aa::msaa_samples(aa::mode());
    if (const GLuint r = samples ? msaa::rebuild(reinterpret_cast<msaa::GetProc>(p_wgl_get_proc), input, w, h) : 0) {
        got_rebuilt = smaa::read_texture(get, r, w, h, rebuilt);
        if (smaa::capture_begin(get, w, h)) {
            got_msaa = smaa::run(get, r, w, h, smaa::Quality::ultra) && smaa::capture_read(msaa_px);
            smaa::capture_end();
        }
    }
    ++g_captures;
    int written = 0;
    auto save = [&](bool got, const std::vector<uint8_t>& px, const wchar_t* name) {
        if (!got) return;
        wchar_t path[MAX_PATH];
        swprintf_s(path, L"%s\\aa_%d_%s.bmp", log_dir(), g_captures, name);
        if (smaa::write_bmp(path, px, w, h)) ++written;
    };
    save(got_none, none, L"none");
    save(got_fxaa, fxaa, L"fxaa");
    save(got_high, high, L"smaa_high");
    save(got_ultra, ultra, L"smaa_ultra");
    wchar_t name_rebuilt[24], name_msaa[24];
    swprintf_s(name_rebuilt, L"msaa%d_rebuild", samples);
    swprintf_s(name_msaa, L"msaa%d_smaa", samples);
    save(got_rebuilt, rebuilt, name_rebuilt);
    save(got_msaa, msaa_px, name_msaa);
    swlog("post AA capture %d: %dx%d, %d of %d images written to the logs folder (aa_%d_*.bmp)%s%s", g_captures, w, h,
          written, samples ? 6 : 4, g_captures, smaa::failure() ? "; SMAA: " : "", smaa::failure() ? smaa::failure() : "");
}

void __fastcall fxaa_detour(void* material, void* quad, void* target)
{
    if (g_capture_every > 0 && g_captures < g_capture_count && target && g_gl > 0) {
        const uint64_t now = GetTickCount64();
        if (!g_capture_last) g_capture_last = now;
        if (now - g_capture_last >= uint64_t(g_capture_every) * 1000) {
            g_capture_last = now;
            capture_frame(material, quad, target);
        }
    }
    if (!g_gl) g_gl = load_gl() ? 1 : -1;
    if (g_gl > 0 && target) {
        __try {
            const auto* t = static_cast<const uint8_t*>(target);
            const GLuint input = *reinterpret_cast<const GLuint*>(t + kTargetColor);
            const uint32_t w = *reinterpret_cast<const uint32_t*>(t + kTargetWidth);
            const uint32_t h = *reinterpret_cast<const uint32_t*>(t + kTargetHeight);
            g_fxaa_calls.fetch_add(1, std::memory_order_relaxed);
            g_size.store((w & 0xffff) << 16 | (h & 0xffff), std::memory_order_relaxed);
            if (g_probe) {
                GLint vp[4]{};
                p_get_integerv(0x0BA2 /* GL_VIEWPORT */, vp);
                g_gl_viewport.store(pack(vp[2], vp[3]), std::memory_order_relaxed);
            }
            if (g_probe && p_wgl_current_dc) {
                HWND gw = WindowFromDC(p_wgl_current_dc());
                RECT r{};
                g_gl_hwnd.store(reinterpret_cast<uint64_t>(gw), std::memory_order_relaxed);
                if (gw && GetClientRect(gw, &r)) g_gl_client.store(pack(r.right, r.bottom), std::memory_order_relaxed);
            }
            if (input) {
                g_fxaa_input.store(input, std::memory_order_relaxed);
                GLint active = 0, unit0 = 0;
                p_get_integerv(GL_ACTIVE_TEXTURE, &active);
                // The bloom layers tonemap just bound (units 1..5): only looked at, their filtering is left alone.
                for (int i = 0; g_probe && i < kBloomUnits; ++i) {
                    GLint b = 0;
                    p_active_texture(GL_TEXTURE0 + 1 + i);
                    p_get_integerv(GL_TEXTURE_BINDING_2D, &b);
                    g_bloom[i].store(GLuint(b), std::memory_order_relaxed);
                    if (b && g_probe) {
                        GLint min = 0, mag = 0;
                        p_get_tex_parameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min);
                        p_get_tex_parameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &mag);
                        if (nearest(min) || nearest(mag)) g_bloom_nearest.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                p_active_texture(GL_TEXTURE0);
                p_get_integerv(GL_TEXTURE_BINDING_2D, &unit0);
                p_bind_texture(GL_TEXTURE_2D, input);
                GLint min = 0, mag = 0;
                if (check_bound(&min, &mag)) g_restored.fetch_add(1, std::memory_order_relaxed);
                g_last_min.store(min, std::memory_order_relaxed);
                g_last_mag.store(mag, std::memory_order_relaxed);
                p_bind_texture(GL_TEXTURE_2D, GLuint(unit0));
                p_active_texture(GLenum(active));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    bool readback = false;
    int rx = 0, ry = 0;
    if (g_probe && g_gl > 0 && target && GetTickCount64() >= g_next_readback) {
        static int rb = 0; // 0 not loaded, 1 ok, -1 missing
        if (!rb) rb = load_readback() ? 1 : -1;
        if (rb > 0) {
            g_next_readback = GetTickCount64() + 2000;
            __try {
                const auto* t = static_cast<const uint8_t*>(target);
                const int w = *reinterpret_cast<const int*>(t + kTargetWidth), h = *reinterpret_cast<const int*>(t + kTargetHeight);
                if (w > kStripW && h > kStripH) {
                    rx = (w - kStripW) / 2;
                    ry = (h - kStripH) / 2;
                    read_input(*reinterpret_cast<const GLuint*>(t + kTargetColor), rx, ry);
                    readback = true;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
    bool drawn = false;
    if (aa::smaa_post(aa::mode()) && !g_smaa_off.load(std::memory_order_relaxed) && g_gl > 0 && target) {
        GLuint input = 0;
        int w = 0, h = 0;
        if (read_target(target, input, w, h)) {
            // MSAA choices: the edges rebuilt from the multisampled G-buffer first (0: none this frame).
            if (aa::msaa_samples(aa::mode()))
                if (const GLuint r = msaa::rebuild(reinterpret_cast<msaa::GetProc>(p_wgl_get_proc), input, w, h)) input = r;
            drawn = smaa::run(reinterpret_cast<smaa::GetProc>(p_wgl_get_proc), input, w, h, g_smaa_quality);
        }
    }
    if (!drawn) {
        const bool timed = g_time_fxaa && smaa::time_game_fxaa(reinterpret_cast<smaa::GetProc>(p_wgl_get_proc), true);
        o_fxaa(material, quad, target);
        if (timed) smaa::time_game_fxaa(nullptr, false);
    }
    if (readback) {
        GLint draw_fb = 0;
        p_get_integerv(0x8CA6, &draw_fb);
        read_output(rx, ry);
        compare_strip(draw_fb);
        g_present_pending = draw_fb == 0; // the window: read the same pixels again just before SwapBuffers
        g_present_x = rx;
        g_present_y = ry;
    }
}

const char* filter_name(GLint f)
{
    switch (f) {
    case GL_NEAREST: return "nearest";
    case GL_LINEAR: return "linear";
    case GL_NEAREST_MIPMAP_NEAREST: return "nearest-mip-nearest";
    case GL_LINEAR_MIPMAP_NEAREST: return "linear-mip-nearest";
    case GL_NEAREST_MIPMAP_LINEAR: return "nearest-mip-linear";
    case 0x2703: return "linear-mip-linear";
    default: return "?";
    }
}

uint64_t g_next_log = 0;
uint32_t g_logged_culprits = 0;
void log_post_aa(uint64_t now)
{
    if (now < g_next_aa_log) return;
    g_next_aa_log = now + 10000;
    const smaa::Timing s = smaa::take_timing(0), f = smaa::take_timing(1);
    if (s.frames)
        swlog("post AA 10s: SMAA %s %.3f ms GPU per frame (worst %.3f, %u frames measured)",
              g_smaa_quality == smaa::Quality::ultra ? "ultra" : "high", s.total_ms / s.frames, s.worst_ms, s.frames);
    if (f.frames)
        swlog("post AA 10s: the game's FXAA %.3f ms GPU per frame (worst %.3f, %u frames measured)", f.total_ms / f.frames,
              f.worst_ms, f.frames);
    const msaa::Timing m = msaa::take_timing();
    if (m.frames)
        swlog("post AA 10s: G-buffer pass %.3f ms GPU per frame (worst %.3f, %u frames, %s)%s", m.gbuffer_ms,
              m.gbuffer_worst_ms, m.frames, m.samples ? (m.samples == 8 ? "MSAA x8" : "MSAA x4") : "the game's G-buffer", "");
    if (m.rebuilds)
        swlog("post AA 10s: MSAA edge rebuild %.3f ms GPU per frame (%u frames)", m.rebuild_ms, m.rebuilds);
    unsigned last = 0;
    static bool errors_logged = false; // the game leaves one GL_INVALID_VALUE per frame (1.15.32): said once
    if (const uint32_t n = smaa::take_game_errors(&last); n && !errors_logged) {
        errors_logged = true;
        swlog("post AA: the game leaves GL errors set before its FXAA draw (%u in 10 s, last 0x%x); cleared before "
              "SMAA's own calls, so only SMAA's errors switch it off", n, last);
    }
    if (!g_smaa_off.load(std::memory_order_relaxed) && smaa::failure()) {
        swlog("post AA: SMAA is off (%s); the game's FXAA is drawn", smaa::failure());
        g_smaa_off.store(true, std::memory_order_relaxed);
    }
}

void on_frame(double, void*)
{
    const uint64_t now = GetTickCount64();
    log_post_aa(now);
    if (now < g_next_log) return;
    g_next_log = now + 2000;
    const uint32_t calls = g_fxaa_calls.exchange(0), restored = g_restored.exchange(0),
                   bloom = g_bloom_nearest.exchange(0), size = g_size.load();
    if (g_probe && (calls || restored))
        swlog("post filters 2s: FXAA draws %u (input %ux%u, texture %u, min %s, mag %s), input on nearest %u%s, bloom "
              "layers on nearest %u",
              calls, size >> 16, size & 0xffff, g_fxaa_input.load(), filter_name(g_last_min.load()),
              filter_name(g_last_mag.load()), restored, restored ? (g_fix ? " (restored to linear)" : " (left: fxaa_filter=0)") : "",
              bloom);
    if (g_probe && calls) {
        const uint32_t pc = g_platform_client.load(), ps = g_platform_stored.load(), gc = g_gl_client.load(), vp = g_gl_viewport.load();
        swlog("post filters window 2s: GL window %llx client %ux%u, FXAA viewport %ux%u | game window check %u calls, window "
              "%llx (%s) client %ux%u, stored size %ux%u",
              static_cast<unsigned long long>(g_gl_hwnd.load()), gc >> 16, gc & 0xffff, vp >> 16, vp & 0xffff,
              g_platform_calls.exchange(0), static_cast<unsigned long long>(g_platform_hwnd.load()),
              g_platform_alive.load() ? "exists" : "gone", pc >> 16, pc & 0xffff, ps >> 16, ps & 0xffff);
    }
    if (g_probe) {
        char line[320];
        AcquireSRWLockExclusive(&g_line_lock);
        strcpy_s(line, g_readback_line);
        g_readback_line[0] = 0;
        ReleaseSRWLockExclusive(&g_line_lock);
        if (line[0]) swlog("%s", line);
        AcquireSRWLockExclusive(&g_line_lock);
        strcpy_s(line, g_present_line);
        g_present_line[0] = 0;
        ReleaseSRWLockExclusive(&g_line_lock);
        if (line[0]) swlog("%s", line);
    }
    for (int i = 0; i < kCulprits; ++i) {
        const uintptr_t rva = g_culprit_rva[i].load();
        if (!rva) break;
        if (g_logged_culprits & (1u << i)) continue;
        g_logged_culprits |= 1u << i;
        const uint32_t kind = g_culprit_kind[i].load();
        swlog("post filters: nearest filtering set on the %s%s%s by the code returning to %s+0x%llx",
              kind & 1 ? "FXAA input" : "", kind == 3 ? " and " : "", kind & 2 ? "bloom layers" : "",
              rva < 0x10000000 ? "stormworks64.exe" : "address", static_cast<unsigned long long>(rva));
    }
}

bool install()
{
    g_fix = GetPrivateProfileIntW(L"render", L"fxaa_filter", 1, settings_ini()) != 0;
    g_probe = GetPrivateProfileIntW(L"render", L"post_probe", 0, settings_ini()) != 0;
    wchar_t aa_name[32] = {}, quality[32] = {};
    GetPrivateProfileStringW(L"render", L"antialiasing", L"game", aa_name, 32, settings_ini());
    GetPrivateProfileStringW(L"render", L"smaa_quality", L"ultra", quality, 32, settings_ini());
    aa::set_mode(aa::parse(aa_name));
    g_smaa_quality = _wcsicmp(quality, L"high") == 0 ? smaa::Quality::high : smaa::Quality::ultra;
    g_time_fxaa = GetPrivateProfileIntW(L"render", L"post_aa_log", 0, settings_ini()) != 0;
    g_capture_every = int(GetPrivateProfileIntW(L"render", L"aa_capture", 0, settings_ini()));
    g_capture_count = int(GetPrivateProfileIntW(L"render", L"aa_capture_count", 1, settings_ini()));
    if (GetPrivateProfileIntW(L"render", L"overlay_filter_fix", 1, settings_ini()) != 0 && patch_overlay_stray())
        swlog("post filters: overlay filter fix on (the overlay draw no longer sets nearest filtering on the texture "
              "that happens to be bound; bloom and FXAA keep linear filtering)");
    const uintptr_t fxaa = native_find_pattern(kFxaaDraw);
    if (!fxaa) {
        game_code_missing("FXAA draw");
        return false;
    }
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl) {
        swlog("post filters: off, opengl32.dll not loaded");
        return true;
    }
    auto export_of = [&](const char* name) { return reinterpret_cast<uintptr_t>(GetProcAddress(gl, name)); };
    const uintptr_t tex_parameteri = export_of("glTexParameteri");
    p_get_tex_parameteriv = reinterpret_cast<GetTexParameteriv_t>(export_of("glGetTexParameteriv"));
    p_get_integerv = reinterpret_cast<GetIntegerv_t>(export_of("glGetIntegerv"));
    p_bind_texture = reinterpret_cast<BindTexture_t>(export_of("glBindTexture"));
    p_wgl_get_proc = reinterpret_cast<WglGetProcAddress_t>(export_of("wglGetProcAddress"));
    p_wgl_current_dc = reinterpret_cast<WglGetCurrentDC_t>(export_of("wglGetCurrentDC"));
    p_read_pixels = reinterpret_cast<ReadPixels_t>(export_of("glReadPixels"));
    p_read_buffer = reinterpret_cast<ReadBuffer_t>(export_of("glReadBuffer"));
    p_pixel_storei = reinterpret_cast<PixelStorei_t>(export_of("glPixelStorei"));
    if (!tex_parameteri || !p_get_tex_parameteriv || !p_get_integerv || !p_bind_texture || !p_wgl_get_proc) {
        swlog("post filters: off, opengl32.dll lacks a GL 1.1 export");
        return true;
    }
    o_tex_parameteri = reinterpret_cast<TexParameteri_t>(tex_parameteri);
    if (!game_code_unpatched(fxaa, 16)) {
        swlog("post filters: off, something else already changed the game's FXAA draw");
        return true;
    }
    const HookYield y = hook_address_yielding(fxaa, reinterpret_cast<void*>(&fxaa_detour), reinterpret_cast<void**>(&o_fxaa));
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) {
        swlog("post filters: off, another mod already changes the game's FXAA draw");
        return true;
    }
    if (g_probe) { // which code sets nearest on the post textures; a GL export, not game code
        void* original = nullptr;
        if (hook_address_yielding(tex_parameteri, reinterpret_cast<void*>(&tex_parameteri_detour), &original) == HookYield::hooked)
            o_tex_parameteri = reinterpret_cast<TexParameteri_t>(original);
        else
            swlog("post filters: the nearest-filter source log is off (glTexParameteri already hooked)");
    }
    if (g_probe) {
        const uintptr_t vt = native_find_vtable("mm_platform");
        const uintptr_t fn = vt ? reinterpret_cast<const uintptr_t*>(vt)[1] : 0;
        if (fn && read_platform_offsets(fn) &&
            hook_address_yielding(fn, reinterpret_cast<void*>(&platform_detour), reinterpret_cast<void**>(&o_platform)) == HookYield::hooked)
            swlog("post filters: window probe on (window +0x%x, handle +0x%x, stored size +0x%x)", g_off_window, g_off_hwnd, g_off_size);
        else
            swlog("post filters: window probe off (the game's window check was not found or is already hooked)");
    }
    if (g_probe) swml()->on_present(swml_self(), &on_present, nullptr);
    swml()->on_frame(swml_self(), &on_frame, nullptr);
    swlog("post filters: on (%s%s); \"post filters\" lines every 2 s while FXAA draws",
          g_fix ? "FXAA input kept on linear filtering" : "log only", g_probe ? ", probe" : "");
    aa::smaa_ready_ref().store(true);
    swlog("post AA: SMAA (%s) can be drawn in place of the game's FXAA (now: %s; the game's Antialiasing Mode list has "
          "the choices; \"post AA 10s\" lines: its GPU time)", g_smaa_quality == smaa::Quality::ultra ? "ultra" : "high",
          aa::mode() == aa::kGame ? "the game's mode" : aa::label(aa::mode()));
    return true;
}

HookRegistrar reg{{"post filters (FXAA input)", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
