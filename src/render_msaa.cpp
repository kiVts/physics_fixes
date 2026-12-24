
#include "render_msaa.h"
#include "render_msaa_copy.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "render_aa.h"
#include "resolve.h"
#include "sdk.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <intrin.h>

namespace msaa {
namespace {

constexpr uintptr_t kRender = 0x1406d2030; // main scene render: 8 arguments, the 5th the frame's targets
constexpr uintptr_t kBindTarget = 0x1401ae030; // (target, clear colour, clear depth, clear stencil)
constexpr uintptr_t kGlBindFramebuffer = 0x140ce5688; // the game's glBindFramebuffer pointer (its GL table)
constexpr size_t kTargetFbo = 0x28, kTargetW = 0x2c, kTargetH = 0x30, kMultipleColours = 0x58;

using GLenum = unsigned int;
using GLuint = unsigned int;
using GLint = int;
using GLsizei = int;
using GLboolean = unsigned char;
using GLchar = char;
using GLuint64 = unsigned long long;

constexpr GLenum TEXTURE_2D = 0x0DE1, TEXTURE_2D_MULTISAMPLE = 0x9100, TEXTURE_BINDING_2D = 0x8069,
                 TEXTURE_BINDING_2D_MULTISAMPLE = 0x9104, TEXTURE0 = 0x84C0, ACTIVE_TEXTURE = 0x84E0,
                 FRAMEBUFFER = 0x8D40, DRAW_FRAMEBUFFER = 0x8CA9, READ_FRAMEBUFFER = 0x8CA8,
                 DRAW_FRAMEBUFFER_BINDING = 0x8CA6, READ_FRAMEBUFFER_BINDING = 0x8CAA, COLOR_ATTACHMENT0 = 0x8CE0,
                 DEPTH_ATTACHMENT = 0x8D00, STENCIL_ATTACHMENT = 0x8D20, DEPTH_STENCIL_ATTACHMENT = 0x821A,
                 ATTACHMENT_OBJECT_TYPE = 0x8CD0, ATTACHMENT_OBJECT_NAME = 0x8CD1, ATTACHMENT_TEXTURE_LEVEL = 0x8CD2,
                 TEXTURE = 0x1702, TEXTURE_WIDTH = 0x1000, TEXTURE_HEIGHT = 0x1001, TEXTURE_INTERNAL_FORMAT = 0x1003,
                 FRAMEBUFFER_COMPLETE = 0x8CD5, DRAW_BUFFER0 = 0x8825, MAX_DRAW_BUFFERS = 0x8824, NONE = 0,
                 CURRENT_PROGRAM = 0x8B8D, VERTEX_ARRAY_BINDING = 0x85B5, VIEWPORT = 0x0BA2, BLEND = 0x0BE2,
                 DEPTH_TEST = 0x0B71, STENCIL_TEST = 0x0B90, SCISSOR_TEST = 0x0C11, CULL_FACE = 0x0B44,
                 COLOR_WRITEMASK = 0x0C23, DEPTH_WRITEMASK = 0x0B72, DEPTH_FUNC = 0x0B74, ALWAYS = 0x0207,
                 STENCIL_FUNC = 0x0B92, STENCIL_VALUE_MASK = 0x0B93, STENCIL_REF = 0x0B97, STENCIL_FAIL = 0x0B94,
                 STENCIL_PASS_DEPTH_FAIL = 0x0B95, STENCIL_PASS_DEPTH_PASS = 0x0B96, STENCIL_WRITEMASK = 0x0B98,
                 STENCIL_BACK_FUNC = 0x8800, STENCIL_BACK_FAIL = 0x8801, STENCIL_BACK_PASS_DEPTH_FAIL = 0x8802,
                 STENCIL_BACK_PASS_DEPTH_PASS = 0x8803, STENCIL_BACK_REF = 0x8CA3, STENCIL_BACK_VALUE_MASK = 0x8CA4,
                 STENCIL_BACK_WRITEMASK = 0x8CA5, STENCIL_CLEAR_VALUE = 0x0B91, FRONT = 0x0404, BACK = 0x0405,
                 KEEP = 0x1E00, REPLACE = 0x1E01, SAMPLER_BINDING = 0x8919, NEAREST = 0x2600, MIN_FILTER = 0x2801,
                 MAG_FILTER = 0x2800, DEPTH_STENCIL_TEXTURE_MODE = 0x90EA, STENCIL_INDEX = 0x1901,
                 COLOR_BUFFER_BIT = 0x4000, DEPTH_BUFFER_BIT = 0x0100, STENCIL_BUFFER_BIT = 0x0400, TRIANGLES = 0x0004,
                 VERTEX_SHADER = 0x8B31, FRAGMENT_SHADER = 0x8B30, COMPILE_STATUS = 0x8B81, LINK_STATUS = 0x8B82,
                 MAX_SAMPLES = 0x8D57, MAX_COLOR_TEXTURE_SAMPLES = 0x910E, MAX_DEPTH_TEXTURE_SAMPLES = 0x910F,
                 SAMPLE_POSITION = 0x8E50, MAJOR_VERSION = 0x821B, MINOR_VERSION = 0x821C, NUM_EXTENSIONS = 0x821D,
                 EXTENSIONS = 0x1F03, TIMESTAMP = 0x8E28, TIME_ELAPSED = 0x88BF, QUERY_RESULT = 0x8866,
                 QUERY_RESULT_AVAILABLE = 0x8867, RGBA8 = 0x8058, RGBA = 0x1908, UNSIGNED_BYTE = 0x1401, GL_OK = 0;

#define GLF(ret, name, ...) using name##_t = ret(WINAPI*)(__VA_ARGS__); name##_t name = nullptr;
// opengl32.dll exports (GL 1.1)
GLF(void, GetIntegerv, GLenum, GLint*)
GLF(void, GetBooleanv, GLenum, GLboolean*)
GLF(GLboolean, IsEnabled, GLenum)
GLF(void, Enable, GLenum)
GLF(void, Disable, GLenum)
GLF(void, Viewport, GLint, GLint, GLsizei, GLsizei)
GLF(void, Clear, unsigned)
GLF(void, ClearStencil, GLint)
GLF(void, ColorMask, GLboolean, GLboolean, GLboolean, GLboolean)
GLF(void, DepthMask, GLboolean)
GLF(void, DepthFunc, GLenum)
GLF(void, StencilFunc, GLenum, GLint, GLuint)
GLF(void, StencilOp, GLenum, GLenum, GLenum)
GLF(void, StencilMask, GLuint)
GLF(void, DrawArrays, GLenum, GLint, GLsizei)
GLF(void, GenTextures, GLsizei, GLuint*)
GLF(void, DeleteTextures, GLsizei, const GLuint*)
GLF(void, BindTexture, GLenum, GLuint)
GLF(void, TexImage2D, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*)
GLF(void, TexParameteri, GLenum, GLenum, GLint)
GLF(void, GetTexParameteriv, GLenum, GLenum, GLint*)
GLF(void, GetTexLevelParameteriv, GLenum, GLint, GLenum, GLint*)
GLF(GLenum, GetError, void)
// wglGetProcAddress (GL 1.3 - 4.3)
GLF(void, ActiveTexture, GLenum)
GLF(GLuint, CreateShader, GLenum)
GLF(void, ShaderSource, GLuint, GLsizei, const GLchar* const*, const GLint*)
GLF(void, CompileShader, GLuint)
GLF(void, GetShaderiv, GLuint, GLenum, GLint*)
GLF(void, GetShaderInfoLog, GLuint, GLsizei, GLsizei*, GLchar*)
GLF(void, DeleteShader, GLuint)
GLF(GLuint, CreateProgram, void)
GLF(void, AttachShader, GLuint, GLuint)
GLF(void, LinkProgram, GLuint)
GLF(void, GetProgramiv, GLuint, GLenum, GLint*)
GLF(void, GetProgramInfoLog, GLuint, GLsizei, GLsizei*, GLchar*)
GLF(void, UseProgram, GLuint)
GLF(GLint, GetUniformLocation, GLuint, const GLchar*)
GLF(void, Uniform1i, GLint, GLint)
GLF(void, Uniform1ui, GLint, GLuint)
GLF(void, GenVertexArrays, GLsizei, GLuint*)
GLF(void, BindVertexArray, GLuint)
GLF(void, GenFramebuffers, GLsizei, GLuint*)
GLF(void, DeleteFramebuffers, GLsizei, const GLuint*)
GLF(void, BindFramebuffer, GLenum, GLuint)
GLF(void, FramebufferTexture2D, GLenum, GLenum, GLenum, GLuint, GLint)
GLF(GLenum, CheckFramebufferStatus, GLenum)
GLF(void, DrawBuffers, GLsizei, const GLenum*)
GLF(void, GetFramebufferAttachmentParameteriv, GLenum, GLenum, GLenum, GLint*)
GLF(void, TexImage2DMultisample, GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLboolean)
GLF(void, GetMultisamplefv, GLenum, GLuint, float*)
GLF(void, BlitFramebuffer, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, unsigned, GLenum)
GLF(void, GenSamplers, GLsizei, GLuint*)
GLF(void, SamplerParameteri, GLuint, GLenum, GLint)
GLF(void, BindSampler, GLuint, GLuint)
GLF(void, StencilFuncSeparate, GLenum, GLenum, GLint, GLuint)
GLF(void, StencilOpSeparate, GLenum, GLenum, GLenum, GLenum)
GLF(void, StencilMaskSeparate, GLenum, GLuint)
GLF(const unsigned char*, GetStringi, GLenum, GLuint)
GLF(void, GenQueries, GLsizei, GLuint*)
GLF(void, QueryCounter, GLuint, GLenum)
GLF(void, BeginQuery, GLenum, GLuint)
GLF(void, EndQuery, GLenum)
GLF(void, GetQueryObjectiv, GLuint, GLenum, GLint*)
GLF(void, GetQueryObjectui64v, GLuint, GLenum, GLuint64*)
#undef GLF

using Render_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Bind_t = void(__fastcall*)(void*, char, char, char);
using BindFramebuffer_t = void(WINAPI*)(GLenum, GLuint);
Render_t o_render = nullptr;
Bind_t o_bind = nullptr;
BindFramebuffer_t* g_slot = nullptr;   // the game's glBindFramebuffer pointer
BindFramebuffer_t g_game_bind_fb = nullptr; // its value (the driver's function)
PROC(WINAPI* g_wgl_get_proc)(LPCSTR) = nullptr;
uintptr_t g_vt_multiple = 0;
bool g_timing = false; // [render] post_aa_log: G-buffer pass GPU time also without MSAA, for comparison

enum GlState { untried, ready, failed };
GlState g_gl = untried;
const char* g_failure = nullptr;
char g_failure_text[512];

void fail(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_failure_text, sizeof g_failure_text, fmt, ap);
    va_end(ap);
    g_failure = g_failure_text;
    g_gl = failed;
    swlog("MSAA: off (%s); the antialiasing choice is drawn with SMAA only", g_failure_text);
}

// Errors the game left set are taken first, so only ours count.
void drain_errors()
{
    for (int i = 0; i < 16 && GetError() != GL_OK; ++i) {
    }
}
bool check(const char* what)
{
    const GLenum e = GetError();
    if (e == GL_OK) return true;
    fail("GL error 0x%x after %s", e, what);
    return false;
}

// ---- GL state saved around every pass ----
constexpr int kUnits = 6;
struct Saved {
    GLint program, vao, draw_fb, read_fb, viewport[4], active;
    GLint tex2d[kUnits], texms[kUnits], sampler[kUnits];
    GLboolean blend, depth_test, stencil_test, cull, scissor, depth_mask, colour_mask[4];
    GLint depth_func, clear_stencil;
    GLint sf[6], sb[6], wm_front, wm_back; // func, ref, mask, fail, zfail, zpass
};
void save(Saved& s)
{
    GetIntegerv(CURRENT_PROGRAM, &s.program);
    GetIntegerv(VERTEX_ARRAY_BINDING, &s.vao);
    GetIntegerv(DRAW_FRAMEBUFFER_BINDING, &s.draw_fb);
    GetIntegerv(READ_FRAMEBUFFER_BINDING, &s.read_fb);
    GetIntegerv(VIEWPORT, s.viewport);
    GetIntegerv(ACTIVE_TEXTURE, &s.active);
    for (int i = 0; i < kUnits; ++i) {
        ActiveTexture(TEXTURE0 + i);
        GetIntegerv(TEXTURE_BINDING_2D, &s.tex2d[i]);
        GetIntegerv(TEXTURE_BINDING_2D_MULTISAMPLE, &s.texms[i]);
        GetIntegerv(SAMPLER_BINDING, &s.sampler[i]);
    }
    ActiveTexture(GLenum(s.active));
    s.blend = IsEnabled(BLEND);
    s.depth_test = IsEnabled(DEPTH_TEST);
    s.stencil_test = IsEnabled(STENCIL_TEST);
    s.cull = IsEnabled(CULL_FACE);
    s.scissor = IsEnabled(SCISSOR_TEST);
    GetBooleanv(DEPTH_WRITEMASK, &s.depth_mask);
    GetBooleanv(COLOR_WRITEMASK, s.colour_mask);
    GetIntegerv(DEPTH_FUNC, &s.depth_func);
    GetIntegerv(STENCIL_CLEAR_VALUE, &s.clear_stencil);
    const GLenum front[6] = {STENCIL_FUNC, STENCIL_REF, STENCIL_VALUE_MASK, STENCIL_FAIL, STENCIL_PASS_DEPTH_FAIL, STENCIL_PASS_DEPTH_PASS};
    const GLenum back[6] = {STENCIL_BACK_FUNC, STENCIL_BACK_REF, STENCIL_BACK_VALUE_MASK, STENCIL_BACK_FAIL,
                            STENCIL_BACK_PASS_DEPTH_FAIL, STENCIL_BACK_PASS_DEPTH_PASS};
    for (int i = 0; i < 6; ++i) {
        GetIntegerv(front[i], &s.sf[i]);
        GetIntegerv(back[i], &s.sb[i]);
    }
    GetIntegerv(STENCIL_WRITEMASK, &s.wm_front);
    GetIntegerv(STENCIL_BACK_WRITEMASK, &s.wm_back);
}
void set_cap(GLenum cap, GLboolean on) { on ? Enable(cap) : Disable(cap); }
void restore(const Saved& s)
{
    UseProgram(GLuint(s.program));
    BindVertexArray(GLuint(s.vao));
    BindFramebuffer(DRAW_FRAMEBUFFER, GLuint(s.draw_fb));
    BindFramebuffer(READ_FRAMEBUFFER, GLuint(s.read_fb));
    Viewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    for (int i = 0; i < kUnits; ++i) {
        ActiveTexture(TEXTURE0 + i);
        BindTexture(TEXTURE_2D, GLuint(s.tex2d[i]));
        BindTexture(TEXTURE_2D_MULTISAMPLE, GLuint(s.texms[i]));
        BindSampler(GLuint(i), GLuint(s.sampler[i]));
    }
    ActiveTexture(GLenum(s.active));
    set_cap(BLEND, s.blend);
    set_cap(DEPTH_TEST, s.depth_test);
    set_cap(STENCIL_TEST, s.stencil_test);
    set_cap(CULL_FACE, s.cull);
    set_cap(SCISSOR_TEST, s.scissor);
    DepthMask(s.depth_mask);
    ColorMask(s.colour_mask[0], s.colour_mask[1], s.colour_mask[2], s.colour_mask[3]);
    DepthFunc(GLenum(s.depth_func));
    ClearStencil(s.clear_stencil);
    StencilFuncSeparate(FRONT, GLenum(s.sf[0]), s.sf[1], GLuint(s.sf[2]));
    StencilFuncSeparate(BACK, GLenum(s.sb[0]), s.sb[1], GLuint(s.sb[2]));
    StencilOpSeparate(FRONT, GLenum(s.sf[3]), GLenum(s.sf[4]), GLenum(s.sf[5]));
    StencilOpSeparate(BACK, GLenum(s.sb[3]), GLenum(s.sb[4]), GLenum(s.sb[5]));
    StencilMaskSeparate(FRONT, GLuint(s.wm_front));
    StencilMaskSeparate(BACK, GLuint(s.wm_back));
}
// A plain full-screen pass: no blending, culling, scissor or stencil test, colour writes on.
void plain_pass_state()
{
    Disable(BLEND);
    Disable(CULL_FACE);
    Disable(SCISSOR_TEST);
    Disable(STENCIL_TEST);
    ColorMask(1, 1, 1, 1);
}

// ---- GL loading ----
template <typename T> bool load_export(HMODULE gl, T& fn, const char* name)
{
    fn = reinterpret_cast<T>(GetProcAddress(gl, name));
    return fn != nullptr;
}
template <typename T> bool load_ext(T& fn, const char* name)
{
    const PROC p = g_wgl_get_proc(name);
    const auto v = reinterpret_cast<intptr_t>(p);
    fn = v > 3 && v != -1 ? reinterpret_cast<T>(p) : nullptr; // wglGetProcAddress may return 1, 2, 3 or -1 for missing
    return fn != nullptr;
}
bool has_extension(const char* name)
{
    GLint n = 0;
    GetIntegerv(NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; ++i) {
        const auto* e = reinterpret_cast<const char*>(GetStringi(EXTENSIONS, GLuint(i)));
        if (e && strcmp(e, name) == 0) return true;
    }
    return false;
}

GLuint g_vao = 0, g_nearest = 0;
GLint g_max_samples = 0;

bool load_gl()
{
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl) return fail("opengl32.dll not loaded"), false;
    bool ok = load_export(gl, GetIntegerv, "glGetIntegerv") && load_export(gl, GetBooleanv, "glGetBooleanv") &&
              load_export(gl, IsEnabled, "glIsEnabled") && load_export(gl, Enable, "glEnable") &&
              load_export(gl, Disable, "glDisable") && load_export(gl, Viewport, "glViewport") &&
              load_export(gl, Clear, "glClear") && load_export(gl, ClearStencil, "glClearStencil") &&
              load_export(gl, ColorMask, "glColorMask") && load_export(gl, DepthMask, "glDepthMask") &&
              load_export(gl, DepthFunc, "glDepthFunc") && load_export(gl, StencilFunc, "glStencilFunc") &&
              load_export(gl, StencilOp, "glStencilOp") && load_export(gl, StencilMask, "glStencilMask") &&
              load_export(gl, DrawArrays, "glDrawArrays") && load_export(gl, GenTextures, "glGenTextures") &&
              load_export(gl, DeleteTextures, "glDeleteTextures") && load_export(gl, BindTexture, "glBindTexture") &&
              load_export(gl, TexImage2D, "glTexImage2D") && load_export(gl, TexParameteri, "glTexParameteri") &&
              load_export(gl, GetTexParameteriv, "glGetTexParameteriv") &&
              load_export(gl, GetTexLevelParameteriv, "glGetTexLevelParameteriv") && load_export(gl, GetError, "glGetError");
    if (!ok) return fail("opengl32.dll lacks a GL 1.1 export"), false;
    ok = load_ext(ActiveTexture, "glActiveTexture") && load_ext(CreateShader, "glCreateShader") &&
         load_ext(ShaderSource, "glShaderSource") && load_ext(CompileShader, "glCompileShader") &&
         load_ext(GetShaderiv, "glGetShaderiv") && load_ext(GetShaderInfoLog, "glGetShaderInfoLog") &&
         load_ext(DeleteShader, "glDeleteShader") && load_ext(CreateProgram, "glCreateProgram") &&
         load_ext(AttachShader, "glAttachShader") && load_ext(LinkProgram, "glLinkProgram") &&
         load_ext(GetProgramiv, "glGetProgramiv") && load_ext(GetProgramInfoLog, "glGetProgramInfoLog") &&
         load_ext(UseProgram, "glUseProgram") && load_ext(GetUniformLocation, "glGetUniformLocation") &&
         load_ext(Uniform1i, "glUniform1i") && load_ext(Uniform1ui, "glUniform1ui") &&
         load_ext(GenVertexArrays, "glGenVertexArrays") && load_ext(BindVertexArray, "glBindVertexArray") &&
         load_ext(GenFramebuffers, "glGenFramebuffers") && load_ext(DeleteFramebuffers, "glDeleteFramebuffers") &&
         load_ext(BindFramebuffer, "glBindFramebuffer") && load_ext(FramebufferTexture2D, "glFramebufferTexture2D") &&
         load_ext(CheckFramebufferStatus, "glCheckFramebufferStatus") && load_ext(DrawBuffers, "glDrawBuffers") &&
         load_ext(GetFramebufferAttachmentParameteriv, "glGetFramebufferAttachmentParameteriv") &&
         load_ext(TexImage2DMultisample, "glTexImage2DMultisample") && load_ext(GetMultisamplefv, "glGetMultisamplefv") &&
         load_ext(BlitFramebuffer, "glBlitFramebuffer") && load_ext(GenSamplers, "glGenSamplers") &&
         load_ext(SamplerParameteri, "glSamplerParameteri") && load_ext(BindSampler, "glBindSampler") &&
         load_ext(StencilFuncSeparate, "glStencilFuncSeparate") && load_ext(StencilOpSeparate, "glStencilOpSeparate") &&
         load_ext(StencilMaskSeparate, "glStencilMaskSeparate") && load_ext(GetStringi, "glGetStringi") &&
         load_ext(GenQueries, "glGenQueries") && load_ext(QueryCounter, "glQueryCounter") &&
         load_ext(BeginQuery, "glBeginQuery") && load_ext(EndQuery, "glEndQuery") &&
         load_ext(GetQueryObjectiv, "glGetQueryObjectiv") && load_ext(GetQueryObjectui64v, "glGetQueryObjectui64v");
    if (!ok) return fail("the driver lacks a GL 3.3 function"), false;
    GLint major = 0, minor = 0;
    GetIntegerv(MAJOR_VERSION, &major);
    GetIntegerv(MINOR_VERSION, &minor);
    if (major * 10 + minor < 43 && !has_extension("GL_ARB_stencil_texturing"))
        return fail("GL %d.%d without stencil texturing (needs GL 4.3)", major, minor), false;
    GLint s1 = 0, s2 = 0, s3 = 0;
    GetIntegerv(MAX_SAMPLES, &s1);
    GetIntegerv(MAX_COLOR_TEXTURE_SAMPLES, &s2);
    GetIntegerv(MAX_DEPTH_TEXTURE_SAMPLES, &s3);
    g_max_samples = s1 < s2 ? s1 : s2;
    if (s3 < g_max_samples) g_max_samples = s3;
    if (g_max_samples < 4) return fail("the GPU allows %d samples per pixel", g_max_samples), false;
    return true;
}

// ---- shaders ----
const char* const kVertex = R"(#version 330
void main()
{
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

const char* const kStencilFill = R"(#version 330
uniform usampler2D u_stencil;
uniform uint u_bit;
void main()
{
    if ((texelFetch(u_stencil, ivec2(gl_FragCoord.xy), 0).r & u_bit) == 0u) discard;
}
)";

// Subpixel reconstruction: see the top of this file. Depth is the game's logarithmic depth (depth_utils.glslh:
// log2(w * 0.01 + 1) / log2(20100 * 0.01 + 1)); normals are stored as they are (xyz of the first colour target).
const char* const kRebuild = R"(#version 330
uniform sampler2DMS u_depth;
uniform sampler2DMS u_normal;
uniform sampler2D u_color;
uniform int u_samples;
uniform int u_own;
out vec4 o_color;
const float kFC = log2(20100.0 * 0.01 + 1.0);
float lin(float d) { return (exp2(d * kFC) - 1.0) * 100.0; }
vec3 nrm(vec3 v) { float l = dot(v, v); return l > 1e-8 ? v * inversesqrt(l) : vec3(0.0); }
float cost(float za, vec3 na, float zb, vec3 nb)
{
    if (za > 20000.0 && zb > 20000.0) return 0.0;
    float rel = abs(za - zb) / max(min(za, zb), 0.05);
    float nd = (dot(na, na) < 0.5 && dot(nb, nb) < 0.5) ? 0.0 : 1.0 - dot(na, nb);
    return rel * 20.0 + nd * 2.0;
}
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    ivec2 lim = textureSize(u_color, 0) - ivec2(1);
    vec4 own = texelFetch(u_color, p, 0);
    float z0 = lin(texelFetch(u_depth, p, u_own).r);
    vec3 n0 = nrm(texelFetch(u_normal, p, u_own).xyz);
    float zs[8];
    vec3 ns[8];
    bool edge = false;
    for (int s = 0; s < u_samples; ++s) {
        zs[s] = lin(texelFetch(u_depth, p, s).r);
        ns[s] = nrm(texelFetch(u_normal, p, s).xyz);
        if (cost(zs[s], ns[s], z0, n0) > 0.05) edge = true;
    }
    if (!edge) {
        o_color = own;
        return;
    }
    const ivec2 off[8] = ivec2[8](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1), ivec2(-1, -1), ivec2(1, -1),
                                  ivec2(-1, 1), ivec2(1, 1));
    float zq[8];
    vec3 nq[8];
    vec4 cq[8];
    for (int k = 0; k < 8; ++k) {
        ivec2 q = clamp(p + off[k], ivec2(0), lim);
        zq[k] = lin(texelFetch(u_depth, q, u_own).r);
        nq[k] = nrm(texelFetch(u_normal, q, u_own).xyz);
        cq[k] = texelFetch(u_color, q, 0);
    }
    vec4 sum = vec4(0.0);
    for (int s = 0; s < u_samples; ++s) {
        float best = cost(zs[s], ns[s], z0, n0);
        vec4 pick = own;
        if (best > 0.05) {
            for (int k = 0; k < 8; ++k) {
                float c = cost(zs[s], ns[s], zq[k], nq[k]);
                if (c < best) {
                    best = c;
                    pick = cq[k];
                }
            }
            if (best > 1.0) pick = own; // no neighbour shows this surface (thinner than a pixel)
        }
        sum += pick;
    }
    o_color = sum / float(u_samples);
}
)";

GLuint compile(GLenum type, const char* src, const char* what)
{
    const GLuint s = CreateShader(type);
    ShaderSource(s, 1, &src, nullptr);
    CompileShader(s);
    GLint ok = 0;
    GetShaderiv(s, COMPILE_STATUS, &ok);
    if (!ok) {
        char log[400] = {};
        GetShaderInfoLog(s, sizeof log - 1, nullptr, log);
        for (char* c = log; *c; ++c)
            if (*c == '\r' || *c == '\n') *c = ' ';
        fail("%s shader didn't compile: %s", what, log);
        DeleteShader(s);
        return 0;
    }
    return s;
}
GLuint link(const char* fragment, const char* what)
{
    const GLuint v = compile(VERTEX_SHADER, kVertex, what);
    const GLuint f = v ? compile(FRAGMENT_SHADER, fragment, what) : 0;
    if (!f) return 0;
    const GLuint p = CreateProgram();
    AttachShader(p, v);
    AttachShader(p, f);
    LinkProgram(p);
    DeleteShader(v);
    DeleteShader(f);
    GLint ok = 0;
    GetProgramiv(p, LINK_STATUS, &ok);
    if (!ok) {
        char log[400] = {};
        GetProgramInfoLog(p, sizeof log - 1, nullptr, log);
        for (char* c = log; *c; ++c)
            if (*c == '\r' || *c == '\n') *c = ' ';
        fail("%s program didn't link: %s", what, log);
        return 0;
    }
    return p;
}

GLuint g_fill_prog = 0, g_rebuild_prog = 0;
GLint g_fill_bit = -1, g_rb_samples = -1, g_rb_own = -1;

bool init_gl()
{
    if (g_gl == ready) return true;
    if (g_gl == failed) return false;
    if (!load_gl()) return false;
    drain_errors();
    g_fill_prog = link(kStencilFill, "stencil copy");
    g_rebuild_prog = g_fill_prog ? link(kRebuild, "edge rebuild") : 0;
    if (!g_rebuild_prog) return false;
    GLint prog = 0;
    GetIntegerv(CURRENT_PROGRAM, &prog);
    UseProgram(g_fill_prog);
    Uniform1i(GetUniformLocation(g_fill_prog, "u_stencil"), 0);
    g_fill_bit = GetUniformLocation(g_fill_prog, "u_bit");
    UseProgram(g_rebuild_prog);
    Uniform1i(GetUniformLocation(g_rebuild_prog, "u_depth"), 0);
    Uniform1i(GetUniformLocation(g_rebuild_prog, "u_normal"), 1);
    Uniform1i(GetUniformLocation(g_rebuild_prog, "u_color"), 2);
    g_rb_samples = GetUniformLocation(g_rebuild_prog, "u_samples");
    g_rb_own = GetUniformLocation(g_rebuild_prog, "u_own");
    UseProgram(GLuint(prog));
    GLint vao = 0;
    GetIntegerv(VERTEX_ARRAY_BINDING, &vao);
    GenVertexArrays(1, &g_vao);
    BindVertexArray(GLuint(vao));
    GenSamplers(1, &g_nearest);
    SamplerParameteri(g_nearest, MIN_FILTER, NEAREST);
    SamplerParameteri(g_nearest, MAG_FILTER, NEAREST);
    if (!check("creating the shaders")) return false;
    g_gl = ready;
    return true;
}

// ---- the multisampled G-buffer ----
struct Attachment {
    GLenum point = 0;
    GLuint game = 0; // the game's texture
    GLint format = 0;   // sized (actual_format)
    GLint reported = 0; // as the driver reports it
    GLuint ms = 0;
};
struct Set {
    const void* target = nullptr;
    GLuint game_fbo = 0, fbo = 0;
    int w = 0, h = 0, samples = 0, centre = 0;
    Attachment colour[4];
    int colours = 0;
    Attachment depth;
    bool has_stencil = false;
    GLenum draw[4] = {};
    int draws = 0;
    int normal = -1; // colour index holding the normals (the RGBA16F one)
    GLuint resolve_prog = 0;
    GLint resolve_sample = -1;
};
Set g_set;
bool g_set_ok = false;
GLuint g_out_fbo = 0, g_out_tex = 0;
int g_out_w = 0, g_out_h = 0;

// The sized format of the bound 2D texture's level 0, from its channel sizes and types: the game makes some targets
// with an unsized format (GL_RGBA with a float or byte type) and the driver reports the format as asked, while a
// multisampled texture needs a sized one. 0 when it isn't one handled here.
GLint actual_format()
{
    auto q = [](GLenum p) {
        GLint v = 0;
        GetTexLevelParameteriv(TEXTURE_2D, 0, p, &v);
        return v;
    };
    const GLint depth = q(0x884A /* DEPTH_SIZE */), stencil = q(0x88F1 /* STENCIL_SIZE */);
    if (depth) {
        const bool fl = q(0x8C16 /* DEPTH_TYPE */) == 0x1406 /* FLOAT */;
        if (stencil == 8) return depth == 32 && fl ? 0x8CAD : depth == 24 ? 0x88F0 : 0;
        if (stencil) return 0;
        return depth == 32 && fl ? 0x8CAC : depth == 24 ? 0x81A6 : depth == 16 ? 0x81A5 : 0;
    }
    const GLint r = q(0x805C), g = q(0x805D), b = q(0x805E), a = q(0x805F); // RED/GREEN/BLUE/ALPHA_SIZE
    const GLint type = q(0x8C10); // RED_TYPE
    const int channels = a ? 4 : b ? 3 : g ? 2 : r ? 1 : 0;
    if (type == 0x1406) { // FLOAT
        if (r == 16) return channels == 4 ? 0x881A : channels == 3 ? 0x881B : channels == 2 ? 0x822F : 0x822D;
        if (r == 32) return channels == 4 ? 0x8814 : channels == 2 ? 0x8230 : channels == 1 ? 0x822E : 0;
        if (r == 11 && g == 11 && b == 10) return 0x8C3A;
        return 0;
    }
    if (type == 0x8C17) { // UNSIGNED_NORMALIZED
        if (r == 8) return channels == 4 ? 0x8058 : channels == 3 ? 0x8051 : channels == 2 ? 0x822B : 0x8229;
        if (r == 16 && channels == 4) return 0x805B;
        if (r == 10 && a == 2) return 0x8059;
    }
    return 0;
}
int bytes_of(GLint f)
{
    switch (f) {
    case 0x8058: // RGBA8
    case 0x8C43: // SRGB8_ALPHA8
    case 0x8059: // RGB10_A2
    case 0x8C3A: // R11F_G11F_B10F
    case 0x822F: // RG16F
    case 0x822E: // R32F
        return 4;
    case 0x881A: // RGBA16F
    case 0x805B: // RGBA16
    case 0x8230: // RG32F
        return 8;
    case 0x8814: return 16; // RGBA32F
    case 0x881B: return 6; // RGB16F
    case 0x8051: return 3; // RGB8
    case 0x822D: // R16F
    case 0x822B: // RG8
        return 2;
    case 0x8229: return 1;
    default: return 0; // not a float / normalized colour format copied with a float sampler
    }
}
int depth_bytes(GLint f, bool& stencil)
{
    stencil = f == 0x88F0 || f == 0x8CAD;
    switch (f) {
    case 0x88F0: return 4; // DEPTH24_STENCIL8
    case 0x8CAD: return 8; // DEPTH32F_STENCIL8
    case 0x81A6: case 0x8CAC: return 4; // DEPTH_COMPONENT24, 32F
    case 0x81A5: return 2; // DEPTH_COMPONENT16
    default: return 0;
    }
}

void destroy_set()
{
    if (g_set.fbo) DeleteFramebuffers(1, &g_set.fbo);
    for (int i = 0; i < g_set.colours; ++i)
        if (g_set.colour[i].ms) DeleteTextures(1, &g_set.colour[i].ms);
    if (g_set.depth.ms) DeleteTextures(1, &g_set.depth.ms);
    g_set = Set{};
    g_set_ok = false;
}

GLuint resolve_program(int n)
{
    return link(aa::msaa_copy_source(n).c_str(), "G-buffer copy");
}

// Builds the multisampled copy of the game's G-buffer (its framebuffer is bound). Saved state is put back by the caller.
bool make_set(const void* target, GLuint game_fbo, int w, int h, int samples)
{
    destroy_set();
    Set& s = g_set;
    s.target = target;
    s.game_fbo = game_fbo;
    s.w = w, s.h = h, s.samples = samples;
    BindFramebuffer(FRAMEBUFFER, game_fbo);
    ActiveTexture(TEXTURE0);
    auto describe = [&](GLenum point, Attachment& a) -> bool {
        GLint type = 0, name = 0, level = 0;
        GetFramebufferAttachmentParameteriv(FRAMEBUFFER, point, ATTACHMENT_OBJECT_TYPE, &type);
        if (type != GLint(TEXTURE)) return false;
        GetFramebufferAttachmentParameteriv(FRAMEBUFFER, point, ATTACHMENT_OBJECT_NAME, &name);
        GetFramebufferAttachmentParameteriv(FRAMEBUFFER, point, ATTACHMENT_TEXTURE_LEVEL, &level);
        if (level != 0) return false;
        BindTexture(TEXTURE_2D, GLuint(name));
        GLint tw = 0, th = 0;
        GetTexLevelParameteriv(TEXTURE_2D, 0, TEXTURE_WIDTH, &tw);
        GetTexLevelParameteriv(TEXTURE_2D, 0, TEXTURE_HEIGHT, &th);
        GetTexLevelParameteriv(TEXTURE_2D, 0, TEXTURE_INTERNAL_FORMAT, &a.reported);
        a.format = actual_format();
        a.point = point;
        a.game = GLuint(name);
        return tw == w && th == h;
    };
    for (int i = 0; i < 4; ++i) {
        Attachment a;
        GLint type = 0;
        GetFramebufferAttachmentParameteriv(FRAMEBUFFER, COLOR_ATTACHMENT0 + i, ATTACHMENT_OBJECT_TYPE, &type);
        if (!type) continue;
        if (!describe(COLOR_ATTACHMENT0 + i, a) || !bytes_of(a.format)) {
            fail("G-buffer colour %d isn't a %dx%d float or normalized 2D texture (format 0x%x, as made 0x%x)", i, w, h,
                 a.format, a.reported);
            return false;
        }
        if (a.format == 0x881A && s.normal < 0) s.normal = s.colours;
        s.colour[s.colours++] = a;
    }
    if (!describe(DEPTH_ATTACHMENT, s.depth)) {
        fail("G-buffer depth isn't a %dx%d 2D texture", w, h);
        return false;
    }
    GLint stencil_name = 0;
    GetFramebufferAttachmentParameteriv(FRAMEBUFFER, STENCIL_ATTACHMENT, ATTACHMENT_OBJECT_NAME, &stencil_name);
    bool combined = false;
    if (!depth_bytes(s.depth.format, combined) || (stencil_name && GLuint(stencil_name) != s.depth.game)) {
        fail("G-buffer depth format 0x%x (as made 0x%x) / stencil %d not handled", s.depth.format, s.depth.reported,
             stencil_name);
        return false;
    }
    s.has_stencil = combined && stencil_name;
    GLint max_draw = 0;
    GetIntegerv(MAX_DRAW_BUFFERS, &max_draw);
    for (int i = 0; i < 4 && i < max_draw; ++i) {
        GLint b = 0;
        GetIntegerv(DRAW_BUFFER0 + i, &b);
        s.draw[i] = GLenum(b);
        if (b != GLint(NONE)) s.draws = i + 1;
    }
    if (!s.colours || s.normal < 0 || !s.draws) {
        fail("G-buffer layout not recognised (%d colours, normals %d, %d draw buffers)", s.colours, s.normal, s.draws);
        return false;
    }
    // Every draw buffer must be one of the colour attachments, so the copy back knows what to write where.
    for (int i = 0; i < s.draws; ++i) {
        bool known = s.draw[i] == NONE;
        for (int c = 0; c < s.colours; ++c) known |= s.draw[i] == s.colour[c].point;
        if (!known) {
            fail("G-buffer draw buffer %d is 0x%x", i, s.draw[i]);
            return false;
        }
    }
    if (!check("reading the G-buffer")) return false;
    auto make_ms = [&](Attachment& a) {
        GenTextures(1, &a.ms);
        BindTexture(TEXTURE_2D_MULTISAMPLE, a.ms);
        TexImage2DMultisample(TEXTURE_2D_MULTISAMPLE, samples, GLenum(a.format), w, h, 1);
    };
    for (int i = 0; i < s.colours; ++i) make_ms(s.colour[i]);
    make_ms(s.depth);
    if (!check("creating the multisampled textures")) return false;
    GenFramebuffers(1, &s.fbo);
    BindFramebuffer(FRAMEBUFFER, s.fbo);
    for (int i = 0; i < s.colours; ++i) FramebufferTexture2D(FRAMEBUFFER, s.colour[i].point, TEXTURE_2D_MULTISAMPLE, s.colour[i].ms, 0);
    FramebufferTexture2D(FRAMEBUFFER, s.has_stencil ? DEPTH_STENCIL_ATTACHMENT : DEPTH_ATTACHMENT, TEXTURE_2D_MULTISAMPLE,
                         s.depth.ms, 0);
    DrawBuffers(s.draws, s.draw);
    const GLenum status = CheckFramebufferStatus(FRAMEBUFFER);
    if (status != FRAMEBUFFER_COMPLETE) {
        fail("multisampled G-buffer incomplete (0x%x)", status);
        return false;
    }
    // The sample nearest the pixel centre is the one copied back.
    float best = 2.0f;
    for (int i = 0; i < samples; ++i) {
        float pos[2] = {0.5f, 0.5f};
        GetMultisamplefv(SAMPLE_POSITION, GLuint(i), pos);
        const float d = (pos[0] - 0.5f) * (pos[0] - 0.5f) + (pos[1] - 0.5f) * (pos[1] - 0.5f);
        if (d < best) best = d, s.centre = i;
    }
    // Copy-back program: output i = draw buffer i's attachment.
    s.resolve_prog = resolve_program(s.draws);
    if (!s.resolve_prog) return false;
    UseProgram(s.resolve_prog);
    Uniform1i(GetUniformLocation(s.resolve_prog, "u_depth"), s.draws);
    for (int i = 0; i < s.draws; ++i) {
        char name[16];
        std::snprintf(name, sizeof name, "u_c%d", i);
        Uniform1i(GetUniformLocation(s.resolve_prog, name), i);
    }
    s.resolve_sample = GetUniformLocation(s.resolve_prog, "u_sample");
    Uniform1i(GetUniformLocation(s.resolve_prog, "u_samples"), samples);
    if (!check("creating the multisampled G-buffer")) return false;
    int bytes = 0;
    for (int i = 0; i < s.colours; ++i) bytes += bytes_of(s.colour[i].format);
    bytes += depth_bytes(s.depth.format, combined);
    char formats[96] = "";
    for (int i = 0, k = 0; i < s.colours; ++i)
        k += std::snprintf(formats + k, sizeof formats - k, "%s0x%x%s", i ? " " : "", s.colour[i].format, i == s.normal ? " (normals)" : "");
    swlog("MSAA x%d: multisampled G-buffer %dx%d (colours %s, depth 0x%x%s), %.0f MB of GPU memory; sample %d "
          "(nearest the pixel centre) is copied back", samples, w, h, formats, s.depth.format,
          s.has_stencil ? " with stencil" : "", double(bytes) * w * h * samples / (1024.0 * 1024.0), s.centre);
    g_set_ok = true;
    return true;
}

// MS stencil = the game's stencil, per pixel: 8 passes writing one bit each where the game's stencil has it.
void fill_stencil()
{
    ActiveTexture(TEXTURE0);
    BindTexture(TEXTURE_2D, g_set.depth.game);
    GLint mode = 0;
    GetTexParameteriv(TEXTURE_2D, DEPTH_STENCIL_TEXTURE_MODE, &mode);
    TexParameteri(TEXTURE_2D, DEPTH_STENCIL_TEXTURE_MODE, GLint(STENCIL_INDEX));
    BindSampler(0, g_nearest);
    BindFramebuffer(FRAMEBUFFER, g_set.fbo);
    Viewport(0, 0, g_set.w, g_set.h);
    Disable(BLEND);
    Disable(CULL_FACE);
    Disable(SCISSOR_TEST);
    Disable(DEPTH_TEST);
    ColorMask(0, 0, 0, 0);
    StencilMask(0xff);
    ClearStencil(0);
    Clear(STENCIL_BUFFER_BIT);
    Enable(STENCIL_TEST);
    StencilFunc(ALWAYS, 0xff, 0xff);
    StencilOp(KEEP, KEEP, REPLACE);
    UseProgram(g_fill_prog);
    BindVertexArray(g_vao);
    for (GLuint bit = 1; bit < 0x100; bit <<= 1) {
        StencilMask(bit);
        Uniform1ui(g_fill_bit, bit);
        DrawArrays(TRIANGLES, 0, 3);
    }
    TexParameteri(TEXTURE_2D, DEPTH_STENCIL_TEXTURE_MODE, mode);
}

// ---- GPU timing ----
constexpr int kSlots = 8;
struct Slot {
    GLuint start = 0, end = 0, rebuild = 0;
    bool live = false, has_end = false, has_rebuild = false;
    int samples = 0;
};
Slot g_slots[kSlots];
int g_next_slot = 0;
bool g_queries_made = false;
std::atomic<uint32_t> g_frames{0}, g_rebuilds{0};
std::atomic<uint64_t> g_gbuffer_ns{0}, g_gbuffer_worst_ns{0}, g_rebuild_ns{0};
std::atomic<int> g_timed_samples{0};

void collect()
{
    for (Slot& s : g_slots) {
        if (!s.live) continue;
        GLint ready_end = 1, ready_rb = 1;
        if (s.has_end) GetQueryObjectiv(s.end, QUERY_RESULT_AVAILABLE, &ready_end);
        if (s.has_rebuild) GetQueryObjectiv(s.rebuild, QUERY_RESULT_AVAILABLE, &ready_rb);
        if (!ready_end || !ready_rb) continue;
        if (s.has_end) {
            GLuint64 a = 0, b = 0;
            GetQueryObjectui64v(s.start, QUERY_RESULT, &a);
            GetQueryObjectui64v(s.end, QUERY_RESULT, &b);
            const uint64_t ns = b > a ? b - a : 0;
            g_frames.fetch_add(1);
            g_gbuffer_ns.fetch_add(ns);
            if (ns > g_gbuffer_worst_ns.load()) g_gbuffer_worst_ns.store(ns);
            g_timed_samples.store(s.samples);
        }
        if (s.has_rebuild) {
            GLuint64 ns = 0;
            GetQueryObjectui64v(s.rebuild, QUERY_RESULT, &ns);
            g_rebuilds.fetch_add(1);
            g_rebuild_ns.fetch_add(ns);
        }
        s.live = s.has_end = s.has_rebuild = false;
    }
}

// ---- per render call ----
int g_depth = 0;        // render call nesting
const void* g_main = nullptr; // this call's G-buffer target
int g_samples = 0;      // this call's sample count (0: the game's G-buffer)
bool g_ms_bound = false; // the multisampled copy is bound in place of the game's G-buffer
bool g_ms_drawn = false; // ... and was drawn in this call (the rebuild may use it)
// GL_MULTISAMPLE as the game had it when the copy was bound: multisampled rasterization is switched on for the G-buffer
// pass (with it off, every sample of a pixel gets the same coverage) and back afterwards.
bool g_ms_raster_was_on = true;
bool g_ms_raster_logged = false;
constexpr GLenum MULTISAMPLE = 0x809D;
bool g_pass_open = false; // timing: between a G-buffer bind and the next framebuffer bind
bool g_timed = false;     // timing: this call has a start timestamp
Slot* g_cur = nullptr;
// The multisampled copy belongs to one G-buffer (the scene render has 6 callers; other views have their own targets):
// another one gets the game's G-buffer until the copy's own target hasn't been drawn for kRetarget render calls.
constexpr uint64_t kRetarget = 60;
uint64_t g_calls = 0, g_set_seen = 0;
bool g_other_logged = false;

void end_pass_timing()
{
    if (!g_pass_open || !g_cur) return;
    g_pass_open = false;
    QueryCounter(g_cur->end, TIMESTAMP);
    g_cur->has_end = true;
}

// Copies the sample nearest the centre back into the game's G-buffer (render thread, before the next bind).
void copy_back()
{
    g_ms_bound = false;
    Saved st;
    save(st);
    drain_errors();
    BindFramebuffer(DRAW_FRAMEBUFFER, g_set.game_fbo);
    Viewport(0, 0, g_set.w, g_set.h);
    plain_pass_state();
    Enable(DEPTH_TEST);
    DepthFunc(ALWAYS);
    DepthMask(1);
    UseProgram(g_set.resolve_prog);
    Uniform1i(g_set.resolve_sample, g_set.centre);
    for (int i = 0; i < g_set.draws; ++i) {
        ActiveTexture(TEXTURE0 + i);
        GLuint tex = 0;
        for (int c = 0; c < g_set.colours; ++c)
            if (g_set.colour[c].point == g_set.draw[i]) tex = g_set.colour[c].ms;
        BindTexture(TEXTURE_2D_MULTISAMPLE, tex);
        BindSampler(GLuint(i), 0);
    }
    ActiveTexture(TEXTURE0 + g_set.draws);
    BindTexture(TEXTURE_2D_MULTISAMPLE, g_set.depth.ms);
    BindSampler(GLuint(g_set.draws), 0);
    BindVertexArray(g_vao);
    DrawArrays(TRIANGLES, 0, 3);
    if (g_set.has_stencil) {
        StencilMaskSeparate(FRONT, 0xff);
        StencilMaskSeparate(BACK, 0xff);
        BindFramebuffer(READ_FRAMEBUFFER, g_set.fbo);
        BlitFramebuffer(0, 0, g_set.w, g_set.h, 0, 0, g_set.w, g_set.h, STENCIL_BUFFER_BIT, NEAREST);
    }
    restore(st);
    if (!g_ms_raster_was_on) Disable(MULTISAMPLE);
    check("copying the G-buffer back");
    end_pass_timing();
}

void WINAPI bind_fb_wrapper(GLenum target, GLuint fb)
{
    if (g_depth > 0) {
        if (g_ms_bound) copy_back();
        else end_pass_timing();
    }
    g_game_bind_fb(target, fb);
}

void __fastcall bind_detour(void* target, char colour, char depth, char stencil)
{
    o_bind(target, colour, depth, stencil);
    if (g_depth != 1 || !target || target != g_main) return;
    if (g_timing && g_cur && g_gl == ready) {
        if (!g_timed) {
            QueryCounter(g_cur->start, TIMESTAMP);
            g_cur->live = g_timed = true;
            g_cur->samples = g_samples;
        }
        g_pass_open = true;
    }
    if (!g_samples || g_gl != ready) return;
    const auto* t = static_cast<const uint8_t*>(target);
    const GLuint fbo = *reinterpret_cast<const GLuint*>(t + kTargetFbo);
    const int w = *reinterpret_cast<const int*>(t + kTargetW), h = *reinterpret_cast<const int*>(t + kTargetH);
    if (g_set_ok && g_set.target != target && g_calls - g_set_seen < kRetarget) {
        if (!g_other_logged) {
            g_other_logged = true;
            swlog("MSAA: another view's G-buffer (%dx%d) is drawn without MSAA while the main view's is in use", w, h);
        }
        return;
    }
    g_set_seen = g_calls;
    Saved st;
    save(st);
    drain_errors();
    bool ok = g_set_ok && g_set.target == target && g_set.game_fbo == fbo && g_set.w == w && g_set.h == h &&
              g_set.samples == g_samples;
    if (!ok) ok = make_set(target, fbo, w, h, g_samples);
    if (ok && g_set.has_stencil) fill_stencil();
    restore(st);
    if (!ok || !check("preparing the multisampled G-buffer")) {
        if (g_set_ok || g_set.fbo) destroy_set();
        return;
    }
    BindFramebuffer(FRAMEBUFFER, g_set.fbo); // the target bind's viewport and write masks stay as it left them
    const unsigned mask = (colour ? COLOR_BUFFER_BIT : 0) | (depth ? DEPTH_BUFFER_BIT : 0) | (stencil ? STENCIL_BUFFER_BIT : 0);
    if (mask) Clear(mask);
    g_ms_raster_was_on = IsEnabled(MULTISAMPLE) != 0;
    if (!g_ms_raster_was_on) {
        Enable(MULTISAMPLE);
        if (!g_ms_raster_logged) {
            g_ms_raster_logged = true;
            swlog("MSAA: the game draws with multisampled rasterization off; it is on for its G-buffer pass only");
        }
    }
    g_ms_bound = g_ms_drawn = true;
}

bool main_target(uintptr_t targets, const void*& g)
{
    __try {
        g = *reinterpret_cast<void* const*>(targets);
        if (!g) return false;
        const auto* t = static_cast<const uint8_t*>(g);
        return *reinterpret_cast<const uintptr_t*>(t) == g_vt_multiple && *reinterpret_cast<const int*>(t + kMultipleColours) == 3 &&
               *reinterpret_cast<const GLuint*>(t + kTargetFbo) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall render_detour(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g,
                              uintptr_t h)
{
    if (g_depth > 0) {
        ++g_depth;
        o_render(a, b, c, d, e, f, g, h);
        --g_depth;
        return;
    }
    const int samples = aa::msaa_samples(aa::mode());
    const bool active = (samples || g_timing) && g_gl != failed;
    if (active && g_gl == untried) init_gl();
    if (g_gl == ready && g_set_ok && (samples != g_set.samples)) {
        Saved st;
        save(st);
        destroy_set(); // other choice: the multisampled G-buffer's memory is given back
        restore(st);
    }
    if (g_gl != ready || !active) {
        o_render(a, b, c, d, e, f, g, h);
        return;
    }
    // The game fills its GL table when it makes its context; the wrapper goes (back) in whenever it isn't there.
    if (*g_slot != &bind_fb_wrapper) {
        g_game_bind_fb = *g_slot;
        if (g_game_bind_fb) *g_slot = &bind_fb_wrapper;
    }
    g_main = nullptr;
    const void* main = nullptr;
    if (main_target(e, main)) g_main = main;
    g_samples = samples > g_max_samples ? 4 : samples; // x8 where the GPU allows only 4: x4
    static bool warned = false;
    if (samples > g_max_samples && !warned) {
        warned = true;
        swlog("MSAA: the GPU allows %d samples per pixel; MSAA x8 runs as x4", g_max_samples);
    }
    if (g_timing) {
        if (!g_queries_made) {
            for (Slot& s : g_slots) {
                GenQueries(1, &s.start);
                GenQueries(1, &s.end);
                GenQueries(1, &s.rebuild);
            }
            g_queries_made = true;
        }
        collect();
        g_cur = &g_slots[g_next_slot];
        g_next_slot = (g_next_slot + 1) % kSlots;
        if (g_cur->live) g_cur = nullptr; // still waiting for its results: this frame isn't timed
    }
    g_ms_bound = g_ms_drawn = g_pass_open = g_timed = false;
    ++g_calls;
    g_depth = 1;
    o_render(a, b, c, d, e, f, g, h);
    g_depth = 0;
    if (g_ms_bound) copy_back();
    end_pass_timing();
    g_ms_drawn = false;
    g_cur = nullptr;
}

bool install()
{
    g_timing = GetPrivateProfileIntW(L"render", L"post_aa_log", 0, settings_ini()) != 0;
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    g_wgl_get_proc = gl ? reinterpret_cast<PROC(WINAPI*)(LPCSTR)>(GetProcAddress(gl, "wglGetProcAddress")) : nullptr;
    if (!g_wgl_get_proc) {
        swlog("MSAA: off, opengl32.dll not loaded");
        return true;
    }
    g_vt_multiple = native_find_vtable("mm_resource_target_multiple");
    if (!g_vt_multiple) {
        game_code_missing("multiple render target class (MSAA)");
        return false;
    }
    g_slot = game_ptr<BindFramebuffer_t*>(kGlBindFramebuffer);
    if (!g_slot) return false;
    if (!hook_game(kBindTarget, reinterpret_cast<void*>(&bind_detour), reinterpret_cast<void**>(&o_bind)) ||
        !hook_game(kRender, reinterpret_cast<void*>(&render_detour), reinterpret_cast<void**>(&o_render)))
        return false;
    aa::msaa_ready_ref().store(true);
    swlog("MSAA: ready (MSAA x4 / x8 in the game's Antialiasing Mode list; the G-buffer pass is multisampled, edges are "
          "rebuilt in the FXAA slot, then SMAA)");
    return true;
}

HookRegistrar reg{{"reconstructed MSAA", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace

unsigned rebuild(GetProc, unsigned input, int w, int h)
{
    if (g_gl != ready || !g_ms_drawn || !g_set_ok || g_set.w != w || g_set.h != h || !input) return 0;
    Saved st;
    save(st);
    drain_errors();
    if (!g_out_tex || g_out_w != w || g_out_h != h) {
        if (g_out_tex) DeleteTextures(1, &g_out_tex);
        if (!g_out_fbo) GenFramebuffers(1, &g_out_fbo);
        ActiveTexture(TEXTURE0);
        GenTextures(1, &g_out_tex);
        BindTexture(TEXTURE_2D, g_out_tex);
        TexImage2D(TEXTURE_2D, 0, GLint(RGBA8), w, h, 0, RGBA, UNSIGNED_BYTE, nullptr);
        TexParameteri(TEXTURE_2D, MIN_FILTER, 0x2601);
        TexParameteri(TEXTURE_2D, MAG_FILTER, 0x2601);
        TexParameteri(TEXTURE_2D, 0x2802, 0x812F);
        TexParameteri(TEXTURE_2D, 0x2803, 0x812F);
        BindFramebuffer(FRAMEBUFFER, g_out_fbo);
        FramebufferTexture2D(FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, g_out_tex, 0);
        const GLenum b = COLOR_ATTACHMENT0;
        DrawBuffers(1, &b);
        const GLenum status = CheckFramebufferStatus(FRAMEBUFFER);
        g_out_w = w, g_out_h = h;
        if (status != FRAMEBUFFER_COMPLETE) {
            restore(st);
            fail("edge rebuild target incomplete (0x%x)", status);
            return 0;
        }
    }
    BindFramebuffer(FRAMEBUFFER, g_out_fbo);
    Viewport(0, 0, w, h);
    plain_pass_state();
    Disable(DEPTH_TEST);
    DepthMask(0);
    UseProgram(g_rebuild_prog);
    Uniform1i(g_rb_samples, g_set.samples);
    Uniform1i(g_rb_own, g_set.centre);
    ActiveTexture(TEXTURE0);
    BindTexture(TEXTURE_2D_MULTISAMPLE, g_set.depth.ms);
    BindSampler(0, 0);
    ActiveTexture(TEXTURE0 + 1);
    BindTexture(TEXTURE_2D_MULTISAMPLE, g_set.colour[g_set.normal].ms);
    BindSampler(1, 0);
    ActiveTexture(TEXTURE0 + 2);
    BindTexture(TEXTURE_2D, input);
    BindSampler(2, g_nearest);
    BindVertexArray(g_vao);
    const bool timed = g_cur && g_timing;
    if (timed) BeginQuery(TIME_ELAPSED, g_cur->rebuild);
    DrawArrays(TRIANGLES, 0, 3);
    if (timed) {
        EndQuery(TIME_ELAPSED);
        g_cur->has_rebuild = true;
        g_cur->live = true;
    }
    restore(st);
    if (!check("rebuilding the edges")) return 0;
    return g_out_tex;
}

const char* failure() { return g_failure; }

Timing take_timing()
{
    Timing t{};
    t.frames = g_frames.exchange(0);
    const uint64_t ns = g_gbuffer_ns.exchange(0), worst = g_gbuffer_worst_ns.exchange(0), rb = g_rebuild_ns.exchange(0);
    t.rebuilds = g_rebuilds.exchange(0);
    t.gbuffer_ms = t.frames ? double(ns) / t.frames / 1e6 : 0;
    t.gbuffer_worst_ms = double(worst) / 1e6;
    t.rebuild_ms = t.rebuilds ? double(rb) / t.rebuilds / 1e6 : 0;
    t.samples = g_timed_samples.load();
    return t;
}

} // namespace msaa
