
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr uintptr_t kBindTarget = 0x1401ae030; // (target, clear colour, clear depth, clear stencil)
constexpr uintptr_t kGlBindFramebuffer = 0x140ce5688; // the game's glBindFramebuffer pointer
constexpr uint32_t kTargetFbo = 0x28, kTargetW = 0x2c, kTargetH = 0x30, kMultipleColours = 0x58;
constexpr int kTraceFrames = 3;
constexpr size_t kMaxRecords = 512;

using Bind_t = void(__fastcall*)(void*, char, char, char);
using GetIntegerv_t = void(WINAPI*)(unsigned, int*);
using BindFramebuffer_t = void(WINAPI*)(unsigned, unsigned);
using GetFbAttachment_t = void(WINAPI*)(unsigned, unsigned, unsigned, int*);
using GetTexLevel_t = void(WINAPI*)(unsigned, int, unsigned, int*);
using BindTexture_t = void(WINAPI*)(unsigned, unsigned);
using IsEnabled_t = unsigned char(WINAPI*)(unsigned);
using DrawElements_t = void(WINAPI*)(unsigned, int, unsigned, const void*);
using DrawArrays_t = void(WINAPI*)(unsigned, int, int);
using Clear_t = void(WINAPI*)(unsigned);
Bind_t o_bind = nullptr;
IsEnabled_t p_is_enabled = nullptr;
DrawElements_t o_draw_elements = nullptr;
DrawArrays_t o_draw_arrays = nullptr;
Clear_t o_clear = nullptr;
GetIntegerv_t p_get_integerv = nullptr;
BindFramebuffer_t g_game_bind_fb = nullptr; // the game's own pointer value
BindFramebuffer_t* g_bind_fb_slot = nullptr;
GetFbAttachment_t p_fb_attachment = nullptr;
GetTexLevel_t p_tex_level = nullptr;
BindTexture_t p_bind_texture = nullptr;
struct FbBind {
    int frame;
    size_t after; // number of target binds before it
    unsigned target, fb;
    uintptr_t caller;
};
std::vector<FbBind> g_fb_binds;
std::vector<unsigned> g_fb_seen;
char g_fb_info[64][200];
int g_fb_infos = 0;
uintptr_t g_vt_target = 0, g_vt_multiple = 0, g_vt_mipmapped = 0;

// Draw state (first traced frame): logged when it changes; draws counted per state.
constexpr unsigned kStateQueries[] = {0x8CA6 /* draw fb */,  0x8B8D /* program */, 0x0B92, 0x0B97, 0x0B93, 0x0B98,
                                      0x0B94, 0x0B95, 0x0B96, 0x8800, 0x8CA3, 0x8CA4, 0x8CA5, 0x8801, 0x8802, 0x8803,
                                      0x0B74, 0x0B72};
constexpr int kQ = sizeof kStateQueries / sizeof kStateQueries[0];
struct DrawState {
    int q[kQ];
    int stencil_test, depth_test, blend, cull, colour_mask[4];
    bool operator==(const DrawState& o) const
    { // the program is listed, not compared (it changes with every material)
        return memcmp(q, o.q, sizeof(int)) == 0 && memcmp(q + 2, o.q + 2, sizeof(int) * (kQ - 2)) == 0 &&
               stencil_test == o.stencil_test && depth_test == o.depth_test && blend == o.blend && cull == o.cull &&
               memcmp(colour_mask, o.colour_mask, sizeof colour_mask) == 0;
    }
};
struct StateEvent {
    size_t fb_binds, target_binds; // position: after this many framebuffer / target binds
    DrawState s;
    int draws;
    uintptr_t caller;
    unsigned clear_mask; // a glClear instead of a state (s.q[0] its framebuffer)
};
std::vector<StateEvent> g_states;
DrawState g_last_state{};
bool g_have_state = false;
constexpr size_t kMaxStates = 4096;

struct Record {
    int frame;
    const void* target;
    uintptr_t vtable;
    int colours;
    int fbo, w, h;
    char clears[3];
    uintptr_t caller;
    int previous_fb;
};
std::vector<Record> g_records;
int g_trace_after_ms = 0;
uint64_t g_first_present = 0;
int g_frame = -1; // frame index while tracing, -1 before, kTraceFrames after
bool g_logged = false;

const char* kind(uintptr_t vt)
{
    if (vt && vt == g_vt_multiple) return "multiple";
    if (vt && vt == g_vt_mipmapped) return "mipmapped";
    if (vt && vt == g_vt_target) return "target";
    return "other";
}

void read_target(const void* t, Record& r)
{
    __try {
        const auto* p = static_cast<const uint8_t*>(t);
        r.vtable = *reinterpret_cast<const uintptr_t*>(p);
        r.fbo = *reinterpret_cast<const int*>(p + kTargetFbo);
        r.w = *reinterpret_cast<const int*>(p + kTargetW);
        r.h = *reinterpret_cast<const int*>(p + kTargetH);
        r.colours = r.vtable == g_vt_multiple ? *reinterpret_cast<const int*>(p + kMultipleColours) : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        r.vtable = 0;
    }
}

// What is attached to the bound framebuffer (render thread, inside its bind).
void describe_fb(unsigned fb)
{
    if (!fb || !p_fb_attachment || !p_tex_level || g_fb_infos >= 64) return;
    for (unsigned seen : g_fb_seen)
        if (seen == fb) return;
    g_fb_seen.push_back(fb);
    char* line = g_fb_info[g_fb_infos++];
    int n = std::snprintf(line, 200, "fbo %u:", fb);
    int bound = 0;
    p_get_integerv(0x8069 /* GL_TEXTURE_BINDING_2D */, &bound);
    const unsigned points[] = {0x8CE0, 0x8CE1, 0x8CE2, 0x8CE3, 0x8D00, 0x8D20};
    const char* names[] = {"c0", "c1", "c2", "c3", "depth", "stencil"};
    for (int i = 0; i < 6 && n < 190; ++i) {
        int type = 0, name = 0;
        p_fb_attachment(0x8D40, points[i], 0x8CD0 /* OBJECT_TYPE */, &type);
        if (!type) continue;
        p_fb_attachment(0x8D40, points[i], 0x8CD1 /* OBJECT_NAME */, &name);
        int w = 0, h = 0, fmt = 0, samples = 0;
        if (type == 0x1702 /* GL_TEXTURE */) {
            p_bind_texture(0x0DE1, unsigned(name));
            p_tex_level(0x0DE1, 0, 0x1000, &w);
            p_tex_level(0x0DE1, 0, 0x1001, &h);
            p_tex_level(0x0DE1, 0, 0x1003, &fmt);
        }
        n += std::snprintf(line + n, 200 - n, " %s %s %d %dx%d fmt 0x%x", names[i], type == 0x1702 ? "tex" : "rb", name, w,
                           h, fmt);
        (void)samples;
    }
    p_bind_texture(0x0DE1, unsigned(bound));
}

void read_state(DrawState& s)
{
    memset(&s, 0, sizeof s);
    for (int i = 0; i < kQ; ++i) p_get_integerv(kStateQueries[i], &s.q[i]);
    s.stencil_test = p_is_enabled(0x0B90);
    s.depth_test = p_is_enabled(0x0B71);
    s.blend = p_is_enabled(0x0BE2);
    s.cull = p_is_enabled(0x0B44);
    p_get_integerv(0x0C23 /* GL_COLOR_WRITEMASK */, s.colour_mask);
}

void note_draw(uintptr_t caller)
{
    if (g_frame != 0 || g_states.size() >= kMaxStates || !p_is_enabled) return;
    DrawState s;
    read_state(s);
    if (g_have_state && s == g_last_state && !g_states.empty() && !g_states.back().clear_mask) {
        ++g_states.back().draws;
        return;
    }
    g_last_state = s;
    g_have_state = true;
    g_states.push_back({g_fb_binds.size(), g_records.size(), s, 1, caller, 0});
}

void WINAPI draw_elements_detour(unsigned mode, int count, unsigned type, const void* indices)
{
    note_draw(reinterpret_cast<uintptr_t>(_ReturnAddress()));
    o_draw_elements(mode, count, type, indices);
}
void WINAPI draw_arrays_detour(unsigned mode, int first, int count)
{
    note_draw(reinterpret_cast<uintptr_t>(_ReturnAddress()));
    o_draw_arrays(mode, first, count);
}
void WINAPI clear_detour(unsigned mask)
{
    if (g_frame == 0 && g_states.size() < kMaxStates && p_is_enabled) {
        StateEvent e{g_fb_binds.size(), g_records.size(), {}, 0, reinterpret_cast<uintptr_t>(_ReturnAddress()), mask};
        read_state(e.s);
        g_states.push_back(e);
        g_have_state = false;
    }
    o_clear(mask);
}

const char* stencil_op(int op)
{
    switch (op) {
    case 0x1E00: return "keep";
    case 0: return "zero";
    case 0x1E01: return "replace";
    case 0x1E02: return "incr";
    case 0x1E03: return "decr";
    case 0x150A: return "invert";
    case 0x8507: return "incr_wrap";
    case 0x8508: return "decr_wrap";
    default: return "?";
    }
}
const char* compare(int f)
{
    static const char* names[] = {"never", "less", "equal", "lequal", "greater", "notequal", "gequal", "always"};
    return f >= 0x200 && f <= 0x207 ? names[f - 0x200] : "?";
}

void log_state(const StateEvent& e)
{
    const DrawState& s = e.s;
    const unsigned long long rva = e.caller >= game_base() ? e.caller - game_base() : e.caller;
    if (e.clear_mask) {
        swlog("msaa trace state: after fb bind %zu / target bind %zu: glClear(%s%s%s) on fb %d from +%llx (stencil write "
              "mask 0x%x, depth write %d, colour mask %d%d%d%d)", e.fb_binds, e.target_binds, e.clear_mask & 0x4000 ? "C" : "",
              e.clear_mask & 0x100 ? "D" : "", e.clear_mask & 0x400 ? "S" : "", s.q[0], rva, s.q[5], s.q[17],
              s.colour_mask[0], s.colour_mask[1], s.colour_mask[2], s.colour_mask[3]);
        return;
    }
    char stencil[200] = "off";
    if (s.stencil_test)
        std::snprintf(stencil, sizeof stencil, "front %s ref %d mask 0x%x write 0x%x ops %s/%s/%s, back %s ref %d mask 0x%x "
                      "write 0x%x ops %s/%s/%s", compare(s.q[2]), s.q[3], s.q[4], s.q[5], stencil_op(s.q[6]),
                      stencil_op(s.q[7]), stencil_op(s.q[8]), compare(s.q[9]), s.q[10], s.q[11], s.q[12],
                      stencil_op(s.q[13]), stencil_op(s.q[14]), stencil_op(s.q[15]));
    swlog("msaa trace state: after fb bind %zu / target bind %zu: fb %d, %d draws (first program %d, from +%llx): stencil "
          "%s; depth %s %s write %d; blend %d cull %d colour mask %d%d%d%d", e.fb_binds, e.target_binds, s.q[0], e.draws,
          s.q[1], rva, stencil, s.depth_test ? "on" : "off", compare(s.q[16]), s.q[17], s.blend, s.cull,
          s.colour_mask[0], s.colour_mask[1], s.colour_mask[2], s.colour_mask[3]);
}

void WINAPI bind_fb_wrapper(unsigned target, unsigned fb)
{
    g_game_bind_fb(target, fb);
    if (g_frame >= 0 && g_frame < kTraceFrames && g_fb_binds.size() < kMaxRecords) {
        g_fb_binds.push_back({g_frame, g_records.size(), target, fb,
                              reinterpret_cast<uintptr_t>(_ReturnAddress()) - game_base()});
        if (target == 0x8D40 || target == 0x8CA9) describe_fb(fb);
    }
}

void __fastcall bind_detour(void* target, char colour, char depth, char stencil)
{
    if (g_frame >= 0 && g_frame < kTraceFrames && g_records.size() < kMaxRecords && target) {
        Record r{};
        r.frame = g_frame;
        r.target = target;
        r.clears[0] = colour, r.clears[1] = depth, r.clears[2] = stencil;
        r.caller = reinterpret_cast<uintptr_t>(_ReturnAddress()) - game_base();
        r.previous_fb = -1;
        if (p_get_integerv) p_get_integerv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &r.previous_fb);
        read_target(target, r);
        g_records.push_back(r);
    }
    o_bind(target, colour, depth, stencil);
}

void __cdecl on_present(void*, void*)
{
    const uint64_t now = GetTickCount64();
    if (!g_first_present) g_first_present = now;
    if (g_frame < 0) {
        if (now - g_first_present >= uint64_t(g_trace_after_ms)) {
            g_frame = 0;
            if (g_bind_fb_slot && *g_bind_fb_slot == g_game_bind_fb) *g_bind_fb_slot = &bind_fb_wrapper;
        }
        return;
    }
    if (g_frame < kTraceFrames) {
        ++g_frame;
        return;
    }
    if (g_logged) return;
    g_logged = true;
    if (g_bind_fb_slot && *g_bind_fb_slot == &bind_fb_wrapper) *g_bind_fb_slot = g_game_bind_fb;
    for (int i = 0; i < g_fb_infos; ++i) swlog("msaa trace %s", g_fb_info[i]);
    for (const StateEvent& e : g_states) log_state(e);
    for (const FbBind& b : g_fb_binds)
        swlog("msaa trace f%d glBindFramebuffer(0x%x, %u) from +%llx after target bind #%zu", b.frame, b.target, b.fb,
              static_cast<unsigned long long>(b.caller), b.after);
    swlog("msaa trace: %zu target binds in %d frames (image offsets of the callers; previous = the framebuffer bound "
          "before the call)", g_records.size(), kTraceFrames);
    for (size_t i = 0; i < g_records.size(); ++i) {
        const Record& r = g_records[i];
        char colours[24] = "";
        if (r.colours >= 0) std::snprintf(colours, sizeof colours, " colours %d", r.colours);
        swlog("msaa trace f%d #%zu: %p %s%s fbo %d %dx%d clear %c%c%c from +%llx previous fb %d", r.frame, i, r.target,
              kind(r.vtable), colours, r.fbo, r.w, r.h,
              r.clears[0] ? 'C' : '-', r.clears[1] ? 'D' : '-', r.clears[2] ? 'S' : '-',
              static_cast<unsigned long long>(r.caller), r.previous_fb);
    }
}

bool install()
{
    g_trace_after_ms = int(GetPrivateProfileIntW(L"render", L"msaa_trace", 0, settings_ini())) * 1000;
    if (g_trace_after_ms <= 0) return true;
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    p_get_integerv = gl ? reinterpret_cast<GetIntegerv_t>(GetProcAddress(gl, "glGetIntegerv")) : nullptr;
    p_fb_attachment = reinterpret_cast<GetFbAttachment_t>(
        reinterpret_cast<PROC(WINAPI*)(LPCSTR)>(GetProcAddress(gl, "wglGetProcAddress"))("glGetFramebufferAttachmentParameteriv"));
    p_tex_level = gl ? reinterpret_cast<GetTexLevel_t>(GetProcAddress(gl, "glGetTexLevelParameteriv")) : nullptr;
    p_bind_texture = gl ? reinterpret_cast<BindTexture_t>(GetProcAddress(gl, "glBindTexture")) : nullptr;
    p_is_enabled = gl ? reinterpret_cast<IsEnabled_t>(GetProcAddress(gl, "glIsEnabled")) : nullptr;
    g_states.reserve(kMaxStates);
    if (!p_is_enabled || !p_get_integerv ||
        !hook_api(L"opengl32.dll", "glDrawElements", reinterpret_cast<void*>(&draw_elements_detour), reinterpret_cast<void**>(&o_draw_elements)) ||
        !hook_api(L"opengl32.dll", "glDrawArrays", reinterpret_cast<void*>(&draw_arrays_detour), reinterpret_cast<void**>(&o_draw_arrays)) ||
        !hook_api(L"opengl32.dll", "glClear", reinterpret_cast<void*>(&clear_detour), reinterpret_cast<void**>(&o_clear))) {
        p_is_enabled = nullptr; // no draw states, the binds are still traced
        swlog("msaa trace: draw states off (opengl32 exports not hooked)");
    }
    g_bind_fb_slot = game_ptr<BindFramebuffer_t*>(kGlBindFramebuffer);
    g_game_bind_fb = g_bind_fb_slot ? *g_bind_fb_slot : nullptr;
    if (!g_game_bind_fb) g_bind_fb_slot = nullptr;
    g_fb_binds.reserve(kMaxRecords);
    g_vt_target = native_find_vtable("mm_resource_target");
    g_vt_multiple = native_find_vtable("mm_resource_target_multiple");
    g_vt_mipmapped = native_find_vtable("mm_resource_target_mipmapped");
    g_records.reserve(kMaxRecords);
    if (!hook_game(kBindTarget, reinterpret_cast<void*>(&bind_detour), reinterpret_cast<void**>(&o_bind))) {
        swlog("msaa trace: off, the game's render target bind wasn't found");
        return true;
    }
    swml()->on_present(swml_self(), &on_present, nullptr);
    swlog("msaa trace: on (%d frames after %d s)", kTraceFrames, g_trace_after_ms / 1000);
    return true;
}

HookRegistrar reg{{"render target trace (MSAA design)", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
