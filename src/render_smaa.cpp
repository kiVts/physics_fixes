
#include "render_smaa.h"

#include "log.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace smaa {
namespace {

#include "third_party/smaa/AreaTex.h"
#include "third_party/smaa/SearchTex.h"

const char* const kSmaaSource[] = {
#include "third_party/smaa/smaa_source.inc"
};

using GLenum = unsigned int;
using GLuint = unsigned int;
using GLint = int;
using GLsizei = int;
using GLboolean = unsigned char;
using GLchar = char;
using GLuint64 = unsigned long long;

constexpr GLenum TEXTURE_2D = 0x0DE1, TEXTURE0 = 0x84C0, ACTIVE_TEXTURE = 0x84E0, TEXTURE_BINDING_2D = 0x8069,
                 FRAMEBUFFER = 0x8D40, DRAW_FRAMEBUFFER = 0x8CA9, READ_FRAMEBUFFER = 0x8CA8,
                 DRAW_FRAMEBUFFER_BINDING = 0x8CA6, READ_FRAMEBUFFER_BINDING = 0x8CAA, COLOR_ATTACHMENT0 = 0x8CE0,
                 FRAMEBUFFER_COMPLETE = 0x8CD5, CURRENT_PROGRAM = 0x8B8D, VERTEX_ARRAY_BINDING = 0x85B5,
                 VIEWPORT = 0x0BA2, BLEND = 0x0BE2, DEPTH_TEST = 0x0B71, STENCIL_TEST = 0x0B90, SCISSOR_TEST = 0x0C11,
                 CULL_FACE = 0x0B44, COLOR_WRITEMASK = 0x0C23, DEPTH_WRITEMASK = 0x0B72, SAMPLER_BINDING = 0x8919,
                 UNPACK_ALIGNMENT = 0x0CF5, UNPACK_ROW_LENGTH = 0x0CF2, PIXEL_UNPACK_BUFFER_BINDING = 0x88EF,
                 PIXEL_UNPACK_BUFFER = 0x88EC, RG8 = 0x822B, RG = 0x8227, R8 = 0x8229, RED = 0x1903, RGBA8 = 0x8058,
                 RGBA = 0x1908, UNSIGNED_BYTE = 0x1401, LINEAR = 0x2601, NEAREST = 0x2600, CLAMP_TO_EDGE = 0x812F,
                 WRAP_S = 0x2802, WRAP_T = 0x2803, MIN_FILTER = 0x2801, MAG_FILTER = 0x2800, MAX_LEVEL = 0x813D,
                 COLOR_BUFFER_BIT = 0x4000, TRIANGLES = 0x0004, VERTEX_SHADER = 0x8B31, FRAGMENT_SHADER = 0x8B30,
                 COMPILE_STATUS = 0x8B81, LINK_STATUS = 0x8B82, INFO_LOG_LENGTH = 0x8B84, TIME_ELAPSED = 0x88BF,
                 QUERY_RESULT = 0x8866, QUERY_RESULT_AVAILABLE = 0x8867, VERSION = 0x1F02, GL_OK = 0;

#define GLF(ret, name, ...) using name##_t = ret(WINAPI*)(__VA_ARGS__); name##_t name = nullptr;
// opengl32.dll exports (GL 1.1)
GLF(void, GetIntegerv, GLenum, GLint*)
GLF(void, GetBooleanv, GLenum, GLboolean*)
GLF(GLboolean, IsEnabled, GLenum)
GLF(void, Enable, GLenum)
GLF(void, Disable, GLenum)
GLF(void, Viewport, GLint, GLint, GLsizei, GLsizei)
GLF(void, ClearColor, float, float, float, float)
GLF(void, Clear, unsigned)
GLF(void, ColorMask, GLboolean, GLboolean, GLboolean, GLboolean)
GLF(void, DepthMask, GLboolean)
GLF(void, DrawArrays, GLenum, GLint, GLsizei)
GLF(void, GenTextures, GLsizei, GLuint*)
GLF(void, DeleteTextures, GLsizei, const GLuint*)
GLF(void, BindTexture, GLenum, GLuint)
GLF(void, TexImage2D, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*)
GLF(void, TexParameteri, GLenum, GLenum, GLint)
GLF(void, PixelStorei, GLenum, GLint)
GLF(GLenum, GetError, void)
GLF(const unsigned char*, GetString, GLenum)
GLF(void, ReadPixels, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*)
GLF(void, GetTexImage, GLenum, GLint, GLenum, GLenum, void*)
GLF(void, ReadBuffer, GLenum)
// wglGetProcAddress (GL 1.3 - 3.3)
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
GLF(void, Uniform4f, GLint, float, float, float, float)
GLF(void, GenVertexArrays, GLsizei, GLuint*)
GLF(void, BindVertexArray, GLuint)
GLF(void, GenFramebuffers, GLsizei, GLuint*)
GLF(void, BindFramebuffer, GLenum, GLuint)
GLF(void, FramebufferTexture2D, GLenum, GLenum, GLenum, GLuint, GLint)
GLF(GLenum, CheckFramebufferStatus, GLenum)
GLF(void, BindSampler, GLuint, GLuint)
GLF(void, BindBuffer, GLenum, GLuint)
GLF(void, GenQueries, GLsizei, GLuint*)
GLF(void, BeginQuery, GLenum, GLuint)
GLF(void, EndQuery, GLenum)
GLF(void, GetQueryObjectiv, GLuint, GLenum, GLint*)
GLF(void, GetQueryObjectui64v, GLuint, GLenum, GLuint64*)
#undef GLF

enum State { untried, ready, failed };
State g_state = untried;
const char* g_failure = nullptr;
char g_failure_text[512];

enum Program { kCopy, kEdges, kWeights, kBlend, kPrograms };
GLuint g_prog[2][kPrograms] = {}; // per quality
GLint g_metrics[2][kPrograms] = {}, g_flip[2][kPrograms] = {};
GLuint g_vao = 0, g_fbo = 0, g_area = 0, g_search = 0, g_color = 0, g_edges = 0, g_weights = 0;
int g_w = 0, g_h = 0;

// GPU timers (GL_TIME_ELAPSED): channel 0 = SMAA, 1 = the game's FXAA draw (for comparison). Results are read a
// few frames later, never waited for.
constexpr int kQueries = 4, kChannels = 2;
GLuint g_query[kChannels][kQueries] = {};
bool g_query_live[kChannels][kQueries] = {};
int g_query_next[kChannels] = {};
int g_query_open = -1; // channel with a query running
std::atomic<uint32_t> g_frames[kChannels]{};
std::atomic<uint64_t> g_total_ns[kChannels]{}, g_worst_ns[kChannels]{};
bool g_queries_made = false;

// GL's error flag is sticky: errors the game left earlier in the frame would show up in our check. They are taken
// (and counted, for the log) before our own calls, so only our calls decide.
std::atomic<uint32_t> g_game_errors{0};
GLenum g_last_game_error = 0;
void drain_errors()
{
    if (!GetError) return;
    for (int i = 0; i < 16; ++i) {
        const GLenum e = GetError();
        if (e == 0) break;
        g_game_errors.fetch_add(1, std::memory_order_relaxed);
        g_last_game_error = e;
    }
}

void fail(const char* what, const char* detail = nullptr)
{
    std::snprintf(g_failure_text, sizeof g_failure_text, "%s%s%s", what, detail ? ": " : "", detail ? detail : "");
    g_failure = g_failure_text;
    g_state = failed;
    swlog("smaa: off, %s (the game's FXAA is drawn instead)", g_failure_text);
}

template <typename T> bool load(T& f, HMODULE gl, GetProc get_proc, const char* name, bool exported)
{
    PROC p = exported ? GetProcAddress(gl, name) : get_proc(name);
    if (!p || p == reinterpret_cast<PROC>(1) || p == reinterpret_cast<PROC>(2) || p == reinterpret_cast<PROC>(3) ||
        p == reinterpret_cast<PROC>(-1)) {
        return false;
    }
    f = reinterpret_cast<T>(p);
    return true;
}

bool load_all(GetProc get_proc)
{
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl || !get_proc) return false;
    bool ok = true;
#define EXP(n) ok = load(n, gl, get_proc, "gl" #n, true) && ok;
#define EXT(n) ok = load(n, gl, get_proc, "gl" #n, false) && ok;
    EXP(GetIntegerv) EXP(GetBooleanv) EXP(IsEnabled) EXP(Enable) EXP(Disable) EXP(Viewport) EXP(ClearColor) EXP(Clear)
    EXP(ColorMask) EXP(DepthMask) EXP(DrawArrays) EXP(GenTextures) EXP(DeleteTextures) EXP(BindTexture)
    EXP(TexImage2D) EXP(TexParameteri) EXP(PixelStorei) EXP(GetError) EXP(GetString) EXP(ReadPixels) EXP(GetTexImage) EXP(ReadBuffer)
    EXT(ActiveTexture) EXT(CreateShader) EXT(ShaderSource) EXT(CompileShader) EXT(GetShaderiv) EXT(GetShaderInfoLog)
    EXT(DeleteShader) EXT(CreateProgram) EXT(AttachShader) EXT(LinkProgram) EXT(GetProgramiv) EXT(GetProgramInfoLog)
    EXT(UseProgram) EXT(GetUniformLocation) EXT(Uniform1i) EXT(Uniform4f) EXT(GenVertexArrays) EXT(BindVertexArray)
    EXT(GenFramebuffers) EXT(BindFramebuffer) EXT(FramebufferTexture2D) EXT(CheckFramebufferStatus) EXT(BindSampler)
    EXT(BindBuffer) EXT(GenQueries) EXT(BeginQuery) EXT(EndQuery) EXT(GetQueryObjectiv) EXT(GetQueryObjectui64v)
#undef EXP
#undef EXT
    return ok;
}

// --- shaders ---------------------------------------------------------------------------------------------------------

// Full-screen triangle from gl_VertexID. v_tex is the SMAA (Direct3D) texture coordinate: y = 0 at the top of the
// image. Internal targets store the image top row first (gl_Position y = 2t - 1); the final pass draws upright into
// the game's framebuffer (u_flip = 1: y = 1 - 2t).
const char kVsHead[] =
    "out vec2 v_tex;\n"
    "uniform int u_flip;\n"
    "vec2 smaa_fullscreen() {\n"
    "    vec2 t = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "    gl_Position = vec4(t.x * 2.0 - 1.0, u_flip != 0 ? 1.0 - t.y * 2.0 : t.y * 2.0 - 1.0, 0.0, 1.0);\n"
    "    return t;\n"
    "}\n";

const char kCopyVs[] = "void main() { v_tex = smaa_fullscreen(); }\n";
// exact texel copy, turned top row first: internal row y is the game's row (height - 1 - y)
const char kCopyFs[] =
    "in vec2 v_tex;\n"
    "out vec4 o_color;\n"
    "uniform sampler2D u_src;\n"
    "void main() {\n"
    "    ivec2 size = textureSize(u_src, 0);\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    o_color = vec4(texelFetch(u_src, ivec2(p.x, size.y - 1 - p.y), 0).rgb, 1.0);\n"
    "}\n";

const char kEdgesVs[] =
    "out vec4 v_offset[3];\n"
    "void main() { v_tex = smaa_fullscreen(); SMAAEdgeDetectionVS(v_tex, v_offset); }\n";
// Colour, not luma: an edge is the largest step in any of R, G or B. Saturated paint next to a dark surface of the same
// brightness (red buttons on a dark grey panel) has almost no luma step, so luma detection left those edges jagged.
const char kEdgesFs[] =
    "in vec2 v_tex;\n"
    "in vec4 v_offset[3];\n"
    "out vec4 o_color;\n"
    "uniform sampler2D u_color;\n"
    "void main() { o_color = vec4(SMAAColorEdgeDetectionPS(v_tex, v_offset, u_color), 0.0, 0.0); }\n";

const char kWeightsVs[] =
    "out vec2 v_pix;\n"
    "out vec4 v_offset[3];\n"
    "void main() { v_tex = smaa_fullscreen(); SMAABlendingWeightCalculationVS(v_tex, v_pix, v_offset); }\n";
const char kWeightsFs[] =
    "in vec2 v_tex;\n"
    "in vec2 v_pix;\n"
    "in vec4 v_offset[3];\n"
    "out vec4 o_color;\n"
    "uniform sampler2D u_edges;\n"
    "uniform sampler2D u_area;\n"
    "uniform sampler2D u_search;\n"
    "void main() {\n"
    "    o_color = SMAABlendingWeightCalculationPS(v_tex, v_pix, v_offset, u_edges, u_area, u_search, vec4(0.0));\n"
    "}\n";

const char kBlendVs[] =
    "out vec4 v_offset;\n"
    "void main() { v_tex = smaa_fullscreen(); SMAANeighborhoodBlendingVS(v_tex, v_offset); }\n";
const char kBlendFs[] =
    "in vec2 v_tex;\n"
    "in vec4 v_offset;\n"
    "out vec4 o_color;\n"
    "uniform sampler2D u_color;\n"
    "uniform sampler2D u_blend;\n"
    "void main() { o_color = SMAANeighborhoodBlendingPS(v_tex, v_offset, u_color, u_blend); }\n";

GLuint compile(GLenum type, const char* const* pieces, GLsizei n, const char* what)
{
    const GLuint s = CreateShader(type);
    if (!s) return 0;
    ShaderSource(s, n, pieces, nullptr);
    CompileShader(s);
    GLint ok = 0;
    GetShaderiv(s, COMPILE_STATUS, &ok);
    if (!ok) {
        char log[400] = {};
        GetShaderInfoLog(s, sizeof log - 1, nullptr, log);
        for (char* c = log; *c; ++c)
            if (*c == '\n' || *c == '\r') *c = ' ';
        char detail[480];
        std::snprintf(detail, sizeof detail, "%s: %s", what, log);
        fail("a shader did not compile", detail);
        DeleteShader(s);
        return 0;
    }
    return s;
}

// header + (for the SMAA stages) the reference source + the stage's main
GLuint program(int quality, bool smaa, const char* vs_main, const char* fs_main, const char* what)
{
    char head_vs[512], head_fs[512];
    const char* preset = quality ? "#define SMAA_PRESET_ULTRA 1\n" : "#define SMAA_PRESET_HIGH 1\n";
    std::snprintf(head_vs, sizeof head_vs,
                  "#version 330\n#define SMAA_GLSL_3 1\n%s#define SMAA_RT_METRICS u_rt_metrics\nuniform vec4 u_rt_metrics;\n"
                  "#define SMAA_INCLUDE_VS 1\n#define SMAA_INCLUDE_PS 0\n",
                  preset);
    std::snprintf(head_fs, sizeof head_fs,
                  "#version 330\n#define SMAA_GLSL_3 1\n%s#define SMAA_RT_METRICS u_rt_metrics\nuniform vec4 u_rt_metrics;\n"
                  "#define SMAA_INCLUDE_VS 0\n#define SMAA_INCLUDE_PS 1\n",
                  preset);
    constexpr int kSource = int(sizeof kSmaaSource / sizeof kSmaaSource[0]);
    const char* vs[kSource + 3];
    const char* fs[kSource + 2];
    int nv = 0, nf = 0;
    vs[nv++] = head_vs;
    fs[nf++] = head_fs;
    for (int i = 0; smaa && i < kSource; ++i) vs[nv++] = kSmaaSource[i], fs[nf++] = kSmaaSource[i];
    vs[nv++] = kVsHead;
    vs[nv++] = vs_main;
    fs[nf++] = fs_main;
    const GLuint v = compile(VERTEX_SHADER, vs, nv, what);
    if (!v) return 0;
    const GLuint f = compile(FRAGMENT_SHADER, fs, nf, what);
    if (!f) {
        DeleteShader(v);
        return 0;
    }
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
            if (*c == '\n' || *c == '\r') *c = ' ';
        fail("a program did not link", log);
        return 0;
    }
    return p;
}

void set_sampler(GLuint p, const char* name, int unit)
{
    const GLint at = GetUniformLocation(p, name);
    if (at >= 0) Uniform1i(at, unit);
}

GLuint make_texture(GLenum internal, GLenum format, int w, int h, const void* data, GLenum filter)
{
    GLuint t = 0;
    GenTextures(1, &t);
    BindTexture(TEXTURE_2D, t);
    TexParameteri(TEXTURE_2D, MIN_FILTER, GLint(filter));
    TexParameteri(TEXTURE_2D, MAG_FILTER, GLint(filter));
    TexParameteri(TEXTURE_2D, WRAP_S, GLint(CLAMP_TO_EDGE));
    TexParameteri(TEXTURE_2D, WRAP_T, GLint(CLAMP_TO_EDGE));
    TexParameteri(TEXTURE_2D, MAX_LEVEL, 0);
    TexImage2D(TEXTURE_2D, 0, GLint(internal), w, h, 0, format, UNSIGNED_BYTE, data);
    return t;
}

// --- saved GL state ----------------------------------------------------------------------------------------------------

struct Saved {
    GLint program, vao, draw_fb, read_fb, viewport[4], active, tex[3], sampler[3], unpack_align, unpack_row, unpack_buf;
    GLboolean blend, depth, stencil, scissor, cull, color_mask[4], depth_mask;
};

void save(Saved& s)
{
    GetIntegerv(CURRENT_PROGRAM, &s.program);
    GetIntegerv(VERTEX_ARRAY_BINDING, &s.vao);
    GetIntegerv(DRAW_FRAMEBUFFER_BINDING, &s.draw_fb);
    GetIntegerv(READ_FRAMEBUFFER_BINDING, &s.read_fb);
    GetIntegerv(VIEWPORT, s.viewport);
    GetIntegerv(ACTIVE_TEXTURE, &s.active);
    for (int i = 0; i < 3; ++i) {
        ActiveTexture(TEXTURE0 + i);
        GetIntegerv(TEXTURE_BINDING_2D, &s.tex[i]);
        GetIntegerv(SAMPLER_BINDING, &s.sampler[i]);
    }
    GetIntegerv(UNPACK_ALIGNMENT, &s.unpack_align);
    GetIntegerv(UNPACK_ROW_LENGTH, &s.unpack_row);
    GetIntegerv(PIXEL_UNPACK_BUFFER_BINDING, &s.unpack_buf);
    s.blend = IsEnabled(BLEND);
    s.depth = IsEnabled(DEPTH_TEST);
    s.stencil = IsEnabled(STENCIL_TEST);
    s.scissor = IsEnabled(SCISSOR_TEST);
    s.cull = IsEnabled(CULL_FACE);
    GetBooleanv(COLOR_WRITEMASK, s.color_mask);
    GetBooleanv(DEPTH_WRITEMASK, &s.depth_mask);
}

void enable(GLenum cap, GLboolean on)
{
    if (on) Enable(cap);
    else Disable(cap);
}

void restore(const Saved& s)
{
    UseProgram(GLuint(s.program));
    BindVertexArray(GLuint(s.vao));
    BindFramebuffer(DRAW_FRAMEBUFFER, GLuint(s.draw_fb));
    BindFramebuffer(READ_FRAMEBUFFER, GLuint(s.read_fb));
    Viewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    for (int i = 0; i < 3; ++i) {
        ActiveTexture(TEXTURE0 + i);
        BindTexture(TEXTURE_2D, GLuint(s.tex[i]));
        BindSampler(GLuint(i), GLuint(s.sampler[i]));
    }
    ActiveTexture(GLenum(s.active));
    PixelStorei(UNPACK_ALIGNMENT, s.unpack_align);
    PixelStorei(UNPACK_ROW_LENGTH, s.unpack_row);
    BindBuffer(PIXEL_UNPACK_BUFFER, GLuint(s.unpack_buf));
    enable(BLEND, s.blend);
    enable(DEPTH_TEST, s.depth);
    enable(STENCIL_TEST, s.stencil);
    enable(SCISSOR_TEST, s.scissor);
    enable(CULL_FACE, s.cull);
    ColorMask(s.color_mask[0], s.color_mask[1], s.color_mask[2], s.color_mask[3]);
    DepthMask(s.depth_mask);
}

// --- set-up ------------------------------------------------------------------------------------------------------------

bool setup(GetProc get_proc)
{
    if (!load_all(get_proc)) {
        fail("an OpenGL 3.3 function is missing");
        return false;
    }
    int major = 0, minor = 0;
    const char* version = reinterpret_cast<const char*>(GetString(VERSION));
    if (!version || sscanf_s(version, "%d.%d", &major, &minor) != 2 || major * 10 + minor < 33) {
        fail("needs OpenGL 3.3", version);
        return false;
    }
    while (GetError() != GL_OK) {
    }
    for (int q = 0; q < 2; ++q) {
        g_prog[q][kCopy] = program(q, false, kCopyVs, kCopyFs, "copy");
        g_prog[q][kEdges] = g_prog[q][kCopy] ? program(q, true, kEdgesVs, kEdgesFs, "edge detection") : 0;
        g_prog[q][kWeights] = g_prog[q][kEdges] ? program(q, true, kWeightsVs, kWeightsFs, "blending weights") : 0;
        g_prog[q][kBlend] = g_prog[q][kWeights] ? program(q, true, kBlendVs, kBlendFs, "neighbourhood blending") : 0;
        if (!g_prog[q][kBlend]) return false;
        for (int p = 0; p < kPrograms; ++p) {
            const GLuint id = g_prog[q][p];
            UseProgram(id);
            g_metrics[q][p] = GetUniformLocation(id, "u_rt_metrics");
            g_flip[q][p] = GetUniformLocation(id, "u_flip");
            set_sampler(id, "u_src", 0);
            set_sampler(id, "u_color", 0);
            set_sampler(id, "u_edges", 0);
            set_sampler(id, "u_area", 1);
            set_sampler(id, "u_search", 2);
            set_sampler(id, "u_blend", 1);
        }
    }
    GenVertexArrays(1, &g_vao);
    GenFramebuffers(1, &g_fbo);
    PixelStorei(UNPACK_ALIGNMENT, 1);
    PixelStorei(UNPACK_ROW_LENGTH, 0);
    BindBuffer(PIXEL_UNPACK_BUFFER, 0);
    g_area = make_texture(RG8, RG, AREATEX_WIDTH, AREATEX_HEIGHT, areaTexBytes, LINEAR);
    g_search = make_texture(R8, RED, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, searchTexBytes, NEAREST);
    if (!g_queries_made) {
        for (auto& q : g_query) GenQueries(kQueries, q);
        g_queries_made = true;
    }
    const GLenum e = GetError();
    if (e != GL_OK || !g_vao || !g_fbo || !g_area || !g_search) {
        char detail[64];
        std::snprintf(detail, sizeof detail, "GL error 0x%x", e);
        fail("setting up its textures failed", detail);
        return false;
    }
    return true;
}

bool resize(int w, int h)
{
    if (w == g_w && h == g_h && g_color) return true;
    GLuint old[3] = {g_color, g_edges, g_weights};
    if (g_color) DeleteTextures(3, old);
    g_color = make_texture(RGBA8, RGBA, w, h, nullptr, LINEAR);
    g_edges = make_texture(RG8, RG, w, h, nullptr, LINEAR);
    g_weights = make_texture(RGBA8, RGBA, w, h, nullptr, LINEAR);
    BindFramebuffer(FRAMEBUFFER, g_fbo);
    for (GLuint t : {g_color, g_edges, g_weights}) {
        FramebufferTexture2D(FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, t, 0);
        if (CheckFramebufferStatus(FRAMEBUFFER) != FRAMEBUFFER_COMPLETE) {
            fail("its render targets are incomplete");
            return false;
        }
    }
    g_w = w;
    g_h = h;
    swlog("smaa: %dx%d targets", w, h);
    return true;
}

void collect_timing(int c)
{
    for (int i = 0; i < kQueries; ++i) {
        if (!g_query_live[c][i]) continue;
        GLint available = 0;
        GetQueryObjectiv(g_query[c][i], QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;
        GLuint64 ns = 0;
        GetQueryObjectui64v(g_query[c][i], QUERY_RESULT, &ns);
        g_query_live[c][i] = false;
        g_frames[c].fetch_add(1, std::memory_order_relaxed);
        g_total_ns[c].fetch_add(ns, std::memory_order_relaxed);
        uint64_t worst = g_worst_ns[c].load(std::memory_order_relaxed);
        while (ns > worst && !g_worst_ns[c].compare_exchange_weak(worst, ns, std::memory_order_relaxed)) {
        }
    }
}

// Starts channel c's timer unless all its queries are still in flight; false when not started.
bool timer_begin(int c)
{
    if (g_query_open >= 0 || !g_queries_made) return false;
    collect_timing(c);
    const int slot = g_query_next[c];
    if (g_query_live[c][slot]) return false;
    BeginQuery(TIME_ELAPSED, g_query[c][slot]);
    g_query_open = c;
    return true;
}

void timer_end()
{
    if (g_query_open < 0) return;
    const int c = g_query_open, slot = g_query_next[c];
    EndQuery(TIME_ELAPSED);
    g_query_live[c][slot] = true;
    g_query_next[c] = (slot + 1) % kQueries;
    g_query_open = -1;
}

void pass(int q, Program p, int w, int h, bool to_game)
{
    UseProgram(g_prog[q][p]);
    if (g_metrics[q][p] >= 0) Uniform4f(g_metrics[q][p], 1.0f / float(w), 1.0f / float(h), float(w), float(h));
    if (g_flip[q][p] >= 0) Uniform1i(g_flip[q][p], to_game ? 1 : 0);
    DrawArrays(TRIANGLES, 0, 3);
}

void attach(GLuint texture, int w, int h, bool clear)
{
    BindFramebuffer(FRAMEBUFFER, g_fbo);
    FramebufferTexture2D(FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, texture, 0);
    Viewport(0, 0, w, h);
    if (clear) Clear(COLOR_BUFFER_BIT);
}

void bind(int unit, GLuint texture)
{
    ActiveTexture(TEXTURE0 + unit);
    BindTexture(TEXTURE_2D, texture);
    BindSampler(GLuint(unit), 0); // the texture's own filtering (the game may use sampler objects)
}

} // namespace

bool run(GetProc get_proc, unsigned input, int w, int h, Quality quality)
{
    if (g_state == failed || !input || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    if (!GetIntegerv && !load_all(get_proc)) {
        fail("an OpenGL 3.3 function is missing");
        return false;
    }
    drain_errors();
    Saved s;
    save(s);
    bool ok = true;
    if (g_state == untried) {
        ok = setup(get_proc);
        if (ok) g_state = ready;
    }
    if (ok) ok = resize(w, h);
    if (ok) {
        const int q = quality == Quality::ultra ? 1 : 0;
        const bool timed = timer_begin(0);
        Disable(BLEND);
        Disable(DEPTH_TEST);
        Disable(STENCIL_TEST);
        Disable(SCISSOR_TEST);
        Disable(CULL_FACE);
        ColorMask(1, 1, 1, 1);
        DepthMask(0);
        ClearColor(0, 0, 0, 0);
        BindVertexArray(g_vao);
        // 1. the game's image, top row first
        attach(g_color, w, h, false);
        bind(0, GLuint(input));
        pass(q, kCopy, w, h, false);
        // 2. edges
        attach(g_edges, w, h, true);
        bind(0, g_color);
        pass(q, kEdges, w, h, false);
        // 3. blending weights
        attach(g_weights, w, h, true);
        bind(0, g_edges);
        bind(1, g_area);
        bind(2, g_search);
        pass(q, kWeights, w, h, false);
        // 4. neighbourhood blending into the game's framebuffer and viewport
        BindFramebuffer(DRAW_FRAMEBUFFER, GLuint(s.draw_fb));
        Viewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
        bind(0, g_color);
        bind(1, g_weights);
        pass(q, kBlend, w, h, true);
        if (timed) timer_end();
        const GLenum e = GetError();
        if (e != GL_OK) {
            char detail[64];
            std::snprintf(detail, sizeof detail, "GL error 0x%x", e);
            fail("drawing failed", detail);
            ok = false;
        }
    }
    restore(s);
    return ok;
}

const char* failure() { return g_failure; }

namespace {
GLuint g_cap_fbo = 0, g_cap_tex = 0;
int g_cap_w = 0, g_cap_h = 0;
GLint g_cap_draw = 0, g_cap_read = 0, g_cap_viewport[4] = {}, g_cap_pack = 4;
constexpr GLenum PACK_ALIGNMENT = 0x0D05, PIXEL_PACK_BUFFER_BINDING = 0x88ED, PIXEL_PACK_BUFFER = 0x88EB;
} // namespace

bool capture_begin(GetProc get_proc, int w, int h)
{
    if (!GetIntegerv && !load_all(get_proc)) return false;
    drain_errors();
    if (w <= 0 || h <= 0) return false;
    GetIntegerv(DRAW_FRAMEBUFFER_BINDING, &g_cap_draw);
    GetIntegerv(READ_FRAMEBUFFER_BINDING, &g_cap_read);
    GetIntegerv(VIEWPORT, g_cap_viewport);
    GLint active = 0, bound = 0;
    GetIntegerv(ACTIVE_TEXTURE, &active);
    GetIntegerv(TEXTURE_BINDING_2D, &bound);
    if (!g_cap_fbo) GenFramebuffers(1, &g_cap_fbo);
    if (w != g_cap_w || h != g_cap_h) {
        if (g_cap_tex) DeleteTextures(1, &g_cap_tex);
        g_cap_tex = make_texture(RGBA8, RGBA, w, h, nullptr, NEAREST);
        g_cap_w = w;
        g_cap_h = h;
    }
    BindTexture(TEXTURE_2D, GLuint(bound));
    BindFramebuffer(FRAMEBUFFER, g_cap_fbo);
    FramebufferTexture2D(FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, g_cap_tex, 0);
    if (CheckFramebufferStatus(FRAMEBUFFER) != FRAMEBUFFER_COMPLETE) {
        capture_end();
        return false;
    }
    Viewport(0, 0, w, h);
    return true;
}

bool capture_read(std::vector<uint8_t>& rgba)
{
    if (!g_cap_fbo || !g_cap_w) return false;
    rgba.assign(size_t(g_cap_w) * g_cap_h * 4, 0);
    GLint pack_buf = 0;
    GetIntegerv(PIXEL_PACK_BUFFER_BINDING, &pack_buf);
    GetIntegerv(PACK_ALIGNMENT, &g_cap_pack);
    BindBuffer(PIXEL_PACK_BUFFER, 0);
    PixelStorei(PACK_ALIGNMENT, 1);
    BindFramebuffer(READ_FRAMEBUFFER, g_cap_fbo);
    ReadBuffer(COLOR_ATTACHMENT0);
    ReadPixels(0, 0, g_cap_w, g_cap_h, RGBA, UNSIGNED_BYTE, rgba.data());
    PixelStorei(PACK_ALIGNMENT, g_cap_pack);
    BindBuffer(PIXEL_PACK_BUFFER, GLuint(pack_buf));
    BindFramebuffer(DRAW_FRAMEBUFFER, g_cap_fbo);
    return GetError() == GL_OK;
}

void capture_end()
{
    BindFramebuffer(DRAW_FRAMEBUFFER, GLuint(g_cap_draw));
    BindFramebuffer(READ_FRAMEBUFFER, GLuint(g_cap_read));
    Viewport(g_cap_viewport[0], g_cap_viewport[1], g_cap_viewport[2], g_cap_viewport[3]);
}

bool read_texture(GetProc get_proc, unsigned texture, int w, int h, std::vector<uint8_t>& rgba)
{
    if (!GetIntegerv && !load_all(get_proc)) return false;
    drain_errors();
    rgba.assign(size_t(w) * h * 4, 0);
    GLint bound = 0, pack_buf = 0, pack = 4;
    GetIntegerv(TEXTURE_BINDING_2D, &bound);
    GetIntegerv(PIXEL_PACK_BUFFER_BINDING, &pack_buf);
    GetIntegerv(PACK_ALIGNMENT, &pack);
    BindBuffer(PIXEL_PACK_BUFFER, 0);
    PixelStorei(PACK_ALIGNMENT, 1);
    BindTexture(TEXTURE_2D, GLuint(texture));
    GetTexImage(TEXTURE_2D, 0, RGBA, UNSIGNED_BYTE, rgba.data());
    BindTexture(TEXTURE_2D, GLuint(bound));
    PixelStorei(PACK_ALIGNMENT, pack);
    BindBuffer(PIXEL_PACK_BUFFER, GLuint(pack_buf));
    return GetError() == GL_OK;
}

bool write_bmp(const wchar_t* path, const std::vector<uint8_t>& rgba, int w, int h)
{
    if (rgba.size() < size_t(w) * h * 4) return false;
    const uint32_t row = uint32_t(w) * 3, pad = (4 - row % 4) % 4, image = (row + pad) * uint32_t(h);
    uint8_t header[54] = {'B', 'M'};
    auto put32 = [&](int at, uint32_t v) { std::memcpy(header + at, &v, 4); };
    put32(2, 54 + image);
    put32(10, 54);
    put32(14, 40);
    put32(18, uint32_t(w));
    put32(22, uint32_t(h)); // positive height: bottom row first, as read from GL
    header[26] = 1;
    header[28] = 24;
    put32(34, image);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"wb") || !f) return false;
    std::fwrite(header, 1, sizeof header, f);
    std::vector<uint8_t> line(row + pad, 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = rgba.data() + size_t(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            line[x * 3 + 0] = src[x * 4 + 2];
            line[x * 3 + 1] = src[x * 4 + 1];
            line[x * 3 + 2] = src[x * 4 + 0];
        }
        std::fwrite(line.data(), 1, line.size(), f);
    }
    std::fclose(f);
    return true;
}

bool time_game_fxaa(GetProc get_proc, bool begin)
{
    if (!begin) {
        timer_end();
        return true;
    }
    if (!GetIntegerv && !load_all(get_proc)) return false;
    if (!g_queries_made) {
        for (auto& q : g_query) GenQueries(kQueries, q);
        g_queries_made = true;
    }
    return timer_begin(1);
}

uint32_t take_game_errors(unsigned* last)
{
    if (last) *last = g_last_game_error;
    return g_game_errors.exchange(0, std::memory_order_relaxed);
}

Timing take_timing(int channel)
{
    Timing t;
    t.frames = g_frames[channel].exchange(0, std::memory_order_relaxed);
    t.total_ms = double(g_total_ns[channel].exchange(0, std::memory_order_relaxed)) / 1e6;
    t.worst_ms = double(g_worst_ns[channel].exchange(0, std::memory_order_relaxed)) / 1e6;
    return t;
}

} // namespace smaa
