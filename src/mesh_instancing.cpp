// Scene mesh instancing: the GL side (mesh_instancing.h has the shader rewrite, the grouping and the packing; the hooks
// are mesh_cache.cpp's). A run (the scene loop between its set-up and its teardown) queues its items; the queue is drawn
// before the teardown, per mesh, with glDrawElementsInstanced and a copy of the game's program (the game's fragment
// shader object, its vertex shader source with the per-item uniforms read from a buffer texture).
//
// The same result as the game's draws: the same shader code, the same values (matrices copied, colours divided by the
// game's own 255, flags and light factor as the game sets them), the same vertex attributes, buffers and fragment
// outputs, every other uniform copied from the game's program at the flush. The loop's per-item state (polygon offset,
// front-face culling: two item flags) is applied per group; a run starts only when the loop's base state is what its
// toggles restore (offset off, back faces culled), so every group's state is the state the game drew its items with.
// What changes is the order inside the run: items are drawn per mesh (state class first, then first appearance). They
// are depth-tested opaque geometry, so only exactly coplanar overlaps of different meshes could pick another winner.
// After the flush the game's program is current again with the last item's uniforms, both buffers unbound.
//
// Needs OpenGL 4.5 (direct state access) for a buffer texture that touches no binding the game uses; otherwise, when
// the game's shader differs, or a name doesn't map to the game's uniform slot, the part stays off and the game draws.
#include "mesh_instancing.h"

#include "log.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

void gl_binds_touched(); // gl_binds.cpp: the pointers below are the driver's own

namespace mesh_instancing {
namespace {
using U = uint64_t;

// GL entry points (wglGetProcAddress, or opengl32's exports for 1.1)
using CreateShader_t = uint32_t(__stdcall*)(uint32_t);
using ShaderSource_t = void(__stdcall*)(uint32_t, int32_t, const char* const*, const int32_t*);
using CompileShader_t = void(__stdcall*)(uint32_t);
using GetShaderiv_t = void(__stdcall*)(uint32_t, uint32_t, int32_t*);
using GetInfoLog_t = void(__stdcall*)(uint32_t, int32_t, int32_t*, char*);
using CreateProgram_t = uint32_t(__stdcall*)();
using AttachShader_t = void(__stdcall*)(uint32_t, uint32_t);
using DeleteShader_t = void(__stdcall*)(uint32_t);
using BindLocation_t = void(__stdcall*)(uint32_t, uint32_t, const char*);
using LinkProgram_t = void(__stdcall*)(uint32_t);
using GetProgramiv_t = void(__stdcall*)(uint32_t, uint32_t, int32_t*);
using GetAttached_t = void(__stdcall*)(uint32_t, int32_t, int32_t*, uint32_t*);
using GetShaderSource_t = void(__stdcall*)(uint32_t, int32_t, int32_t*, char*);
using GetLocation_t = int32_t(__stdcall*)(uint32_t, const char*);
using GetActiveUniform_t = void(__stdcall*)(uint32_t, uint32_t, int32_t, int32_t*, int32_t*, uint32_t*, char*);
using GetUniformfv_t = void(__stdcall*)(uint32_t, int32_t, float*);
using GetUniformiv_t = void(__stdcall*)(uint32_t, int32_t, int32_t*);
using UseProgram_t = void(__stdcall*)(uint32_t);
using Uniform1i_t = void(__stdcall*)(int32_t, int32_t);
using Uniform1f_t = void(__stdcall*)(int32_t, float);
using Uniform4f_t = void(__stdcall*)(int32_t, float, float, float, float);
using UniformNfv_t = void(__stdcall*)(int32_t, int32_t, const float*);
using UniformNiv_t = void(__stdcall*)(int32_t, int32_t, const int32_t*);
using UniformMatrix_t = void(__stdcall*)(int32_t, int32_t, uint8_t, const float*);
using BindBuffer_t = void(__stdcall*)(uint32_t, uint32_t);
using AttribPointer_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void*);
using DrawInstanced_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, const void*, int32_t);
using CreateObjects_t = void(__stdcall*)(int32_t, uint32_t*);
using CreateTextures_t = void(__stdcall*)(uint32_t, int32_t, uint32_t*);
using TextureBuffer_t = void(__stdcall*)(uint32_t, uint32_t, uint32_t);
using NamedBufferData_t = void(__stdcall*)(uint32_t, intptr_t, const void*, uint32_t);
using BindTextureUnit_t = void(__stdcall*)(uint32_t, uint32_t);
using GetIntegerv_t = void(__stdcall*)(uint32_t, int32_t*);
using IsEnabled_t = uint8_t(__stdcall*)(uint32_t);
using Cap_t = void(__stdcall*)(uint32_t);
using CullFace_t = void(__stdcall*)(uint32_t);
using PolygonOffset_t = void(__stdcall*)(float, float);

struct Gl {
    CreateShader_t create_shader;
    ShaderSource_t shader_source;
    CompileShader_t compile_shader;
    GetShaderiv_t get_shaderiv;
    GetInfoLog_t shader_log;
    CreateProgram_t create_program;
    AttachShader_t attach;
    DeleteShader_t delete_shader;
    BindLocation_t bind_attrib, bind_frag;
    LinkProgram_t link;
    GetProgramiv_t get_programiv;
    GetInfoLog_t program_log;
    GetAttached_t attached;
    GetShaderSource_t shader_text;
    GetLocation_t uniform_location, attrib_location, frag_location;
    GetActiveUniform_t active_uniform;
    GetUniformfv_t get_uniformfv;
    GetUniformiv_t get_uniformiv;
    UseProgram_t use_program;
    Uniform1i_t uniform1i;
    Uniform1f_t uniform1f;
    Uniform4f_t uniform4f;
    UniformNfv_t uniform1fv, uniform2fv, uniform3fv, uniform4fv;
    UniformNiv_t uniform1iv, uniform2iv, uniform3iv, uniform4iv;
    UniformMatrix_t uniform_matrix4;
    BindBuffer_t bind_buffer;
    AttribPointer_t attrib_pointer;
    DrawInstanced_t draw_instanced;
    CreateObjects_t create_buffers;
    CreateTextures_t create_textures;
    TextureBuffer_t texture_buffer;
    NamedBufferData_t named_buffer_data;
    BindTextureUnit_t bind_texture_unit;
    GetIntegerv_t get_integerv;
    IsEnabled_t is_enabled;
    Cap_t enable, disable;
    CullFace_t cull_face;
    PolygonOffset_t polygon_offset;
};
Gl gl{};
int g_gl_state = 0; // 0 not loaded, 1 loaded, -1 missing (off)

template <class F> bool load(F& f, const char* name)
{
    void* p = reinterpret_cast<void*>(wglGetProcAddress(name));
    const auto v = reinterpret_cast<intptr_t>(p);
    if (!p || v == 1 || v == 2 || v == 3 || v == -1) p = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"opengl32.dll"), name));
    f = reinterpret_cast<F>(p);
    return p != nullptr;
}

bool load_gl()
{
    if (g_gl_state) return g_gl_state > 0;
    bool ok = true;
    ok &= load(gl.create_shader, "glCreateShader");
    ok &= load(gl.shader_source, "glShaderSource");
    ok &= load(gl.compile_shader, "glCompileShader");
    ok &= load(gl.get_shaderiv, "glGetShaderiv");
    ok &= load(gl.shader_log, "glGetShaderInfoLog");
    ok &= load(gl.create_program, "glCreateProgram");
    ok &= load(gl.attach, "glAttachShader");
    ok &= load(gl.delete_shader, "glDeleteShader");
    ok &= load(gl.bind_attrib, "glBindAttribLocation");
    ok &= load(gl.bind_frag, "glBindFragDataLocation");
    ok &= load(gl.link, "glLinkProgram");
    ok &= load(gl.get_programiv, "glGetProgramiv");
    ok &= load(gl.program_log, "glGetProgramInfoLog");
    ok &= load(gl.attached, "glGetAttachedShaders");
    ok &= load(gl.shader_text, "glGetShaderSource");
    ok &= load(gl.uniform_location, "glGetUniformLocation");
    ok &= load(gl.attrib_location, "glGetAttribLocation");
    ok &= load(gl.frag_location, "glGetFragDataLocation");
    ok &= load(gl.active_uniform, "glGetActiveUniform");
    ok &= load(gl.get_uniformfv, "glGetUniformfv");
    ok &= load(gl.get_uniformiv, "glGetUniformiv");
    ok &= load(gl.use_program, "glUseProgram");
    ok &= load(gl.uniform1i, "glUniform1i");
    ok &= load(gl.uniform1f, "glUniform1f");
    ok &= load(gl.uniform4f, "glUniform4f");
    ok &= load(gl.uniform1fv, "glUniform1fv");
    ok &= load(gl.uniform2fv, "glUniform2fv");
    ok &= load(gl.uniform3fv, "glUniform3fv");
    ok &= load(gl.uniform4fv, "glUniform4fv");
    ok &= load(gl.uniform1iv, "glUniform1iv");
    ok &= load(gl.uniform2iv, "glUniform2iv");
    ok &= load(gl.uniform3iv, "glUniform3iv");
    ok &= load(gl.uniform4iv, "glUniform4iv");
    ok &= load(gl.uniform_matrix4, "glUniformMatrix4fv");
    ok &= load(gl.bind_buffer, "glBindBuffer");
    ok &= load(gl.attrib_pointer, "glVertexAttribPointer");
    ok &= load(gl.draw_instanced, "glDrawElementsInstanced");
    ok &= load(gl.create_buffers, "glCreateBuffers");
    ok &= load(gl.create_textures, "glCreateTextures");
    ok &= load(gl.texture_buffer, "glTextureBuffer");
    ok &= load(gl.named_buffer_data, "glNamedBufferData");
    ok &= load(gl.bind_texture_unit, "glBindTextureUnit");
    ok &= load(gl.get_integerv, "glGetIntegerv");
    ok &= load(gl.is_enabled, "glIsEnabled");
    ok &= load(gl.enable, "glEnable");
    ok &= load(gl.disable, "glDisable");
    ok &= load(gl.cull_face, "glCullFace");
    ok &= load(gl.polygon_offset, "glPolygonOffset");
    if (ok) {
        // direct state access (the buffer texture) is core in 4.5: the context must say so, not only the entry points
        int32_t major = 0, minor = 0;
        gl.get_integerv(0x821B, &major); // GL_MAJOR_VERSION
        gl.get_integerv(0x821C, &minor); // GL_MINOR_VERSION
        if (major < 4 || (major == 4 && minor < 5)) {
            swlog("mesh instancing: off, the context is OpenGL %d.%d (4.5 needed)", major, minor);
            ok = false;
        }
    } else {
        swlog("mesh instancing: off, the GL 4.5 functions it needs aren't there");
    }
    g_gl_state = ok ? 1 : -1;
    return ok;
}

constexpr uint32_t GL_TEXTURE_BUFFER = 0x8C2A, GL_RGBA32F = 0x8814, GL_STREAM_DRAW = 0x88E0, GL_VERTEX_SHADER = 0x8B31,
                   GL_FRAGMENT_SHADER = 0x8B30, GL_SHADER_TYPE = 0x8B4F, GL_SHADER_SOURCE_LENGTH = 0x8B88,
                   GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82, GL_INFO_LOG_LENGTH = 0x8B84,
                   GL_ACTIVE_UNIFORMS = 0x8B86, GL_CULL_FACE_MODE = 0x0B45, GL_POLYGON_OFFSET_FILL = 0x8037,
                   GL_FRONT = 0x404, GL_BACK = 0x405, GL_ARRAY_BUFFER = 0x8892, GL_ELEMENT_ARRAY_BUFFER = 0x8893,
                   GL_MAX_TEXTURE_BUFFER_SIZE = 0x8C2B, GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS = 0x8B4D;
constexpr uint32_t T_FLOAT = 0x1406, T_VEC2 = 0x8B50, T_VEC3 = 0x8B51, T_VEC4 = 0x8B52, T_INT = 0x1404, T_IVEC2 = 0x8B53,
                   T_IVEC3 = 0x8B54, T_IVEC4 = 0x8B55, T_BOOL = 0x8B56, T_MAT4 = 0x8B5C;

int32_t slot_location(U shader, int field) { return *reinterpret_cast<const int32_t*>(*reinterpret_cast<const U*>(shader + field) + 8); }
uint32_t shader_program(U shader) { return *reinterpret_cast<const uint32_t*>(*reinterpret_cast<const U*>(shader + 8) + 0x50); }

std::string shader_source(uint32_t sh)
{
    int32_t len = 0, got = 0;
    gl.get_shaderiv(sh, GL_SHADER_SOURCE_LENGTH, &len);
    if (len <= 1 || len > (1 << 22)) return {};
    std::string s(size_t(len), '\0');
    gl.shader_text(sh, len, &got, s.data());
    s.resize(size_t(std::clamp(got, 0, len)));
    return s;
}

struct Copy {
    int32_t game, mine;
    uint32_t type;
    int32_t size;
};
struct Program {
    bool ok = false;
    uint32_t id = 0, game = 0;
    uint32_t shaders[2] = {}; // the game program's shaders when the copy was made
    int32_t base = -1, palette = -1, matrices = -1, sampler = -1, light = -1, run[3] = {-1, -1, -1};
    std::vector<Copy> copies; // every other active uniform: copied from the game's program at a flush
};
std::unordered_map<uint32_t, Program> g_programs; // by the game's program id
uint32_t g_buffer = 0, g_texture = 0, g_unit = 0;
int64_t g_max_texels = 0;

bool fail_program(Program& p, const char* why, uint32_t game)
{
    swlog("mesh instancing: the game's program %u stays the game's way: %s", game, why);
    p.ok = false;
    return false;
}

bool make_program(U shader, Program& p)
{
    const uint32_t game = shader_program(shader);
    p.game = game;
    // the names this part relies on are the game's uniform slots
    for (int k = 0; k < 9; ++k)
        if (gl.uniform_location(game, kPerItem[k].name) != slot_location(shader, kPerItemField + 8 * k))
            return fail_program(p, "a per-item uniform's name isn't the slot the mesh draw sets", game);
    for (int k = 0; k < 3; ++k)
        if (gl.uniform_location(game, kRun[k].name) != slot_location(shader, kRunField + 8 * k))
            return fail_program(p, "a run uniform's name isn't the slot the set-up sets", game);
    if (gl.uniform_location(game, kLight) != slot_location(shader, kLightField))
        return fail_program(p, "the light factor isn't the slot the mesh draw sets", game);
    for (int k = 0; k < 3; ++k)
        if (gl.attrib_location(game, kAttributes[k]) != slot_location(shader, kAttributeField + 8 * k))
            return fail_program(p, "a vertex attribute's name isn't the slot the mesh draw points", game);
    int32_t n = 0;
    uint32_t sh[4] = {};
    gl.attached(game, 4, &n, sh);
    if (n != 2) return fail_program(p, "the game's program doesn't have exactly two shaders attached", game);
    uint32_t vs = 0, fs = 0;
    for (int i = 0; i < 2; ++i) {
        int32_t type = 0;
        gl.get_shaderiv(sh[i], GL_SHADER_TYPE, &type);
        if (uint32_t(type) == GL_VERTEX_SHADER) vs = sh[i];
        if (uint32_t(type) == GL_FRAGMENT_SHADER) fs = sh[i];
    }
    if (!vs || !fs) return fail_program(p, "the game's program isn't a vertex + fragment shader", game);
    p.shaders[0] = sh[0];
    p.shaders[1] = sh[1];
    const std::string vs_src = shader_source(vs), fs_src = shader_source(fs);
    if (vs_src.empty() || fs_src.empty()) return fail_program(p, "the game's shader source isn't readable", game);
    std::string inst;
    const char* why = "";
    if (!instanced_vs(vs_src, inst, &why)) return fail_program(p, why, game);

    const uint32_t mine_vs = gl.create_shader(GL_VERTEX_SHADER);
    const char* text = inst.c_str();
    gl.shader_source(mine_vs, 1, &text, nullptr);
    gl.compile_shader(mine_vs);
    int32_t status = 0;
    gl.get_shaderiv(mine_vs, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[1024] = {};
        gl.shader_log(mine_vs, sizeof log - 1, nullptr, log);
        swlog("mesh instancing: the instanced vertex shader doesn't compile: %.900s", log);
        gl.delete_shader(mine_vs);
        return fail_program(p, "the instanced vertex shader doesn't compile", game);
    }
    const uint32_t prog = gl.create_program();
    gl.attach(prog, mine_vs);
    gl.attach(prog, fs);
    for (const std::string& a : declared(vs_src, "in")) {
        const int32_t loc = gl.attrib_location(game, a.c_str());
        if (loc >= 0) gl.bind_attrib(prog, uint32_t(loc), a.c_str());
    }
    for (const std::string& o : declared(fs_src, "out")) {
        const int32_t loc = gl.frag_location(game, o.c_str());
        if (loc >= 0) gl.bind_frag(prog, uint32_t(loc), o.c_str());
    }
    gl.link(prog);
    gl.delete_shader(mine_vs); // stays while attached
    gl.get_programiv(prog, GL_LINK_STATUS, &status);
    if (!status) {
        char log[1024] = {};
        gl.program_log(prog, sizeof log - 1, nullptr, log);
        swlog("mesh instancing: the instanced program doesn't link: %.900s", log);
        return fail_program(p, "the instanced program doesn't link", game);
    }
    for (const std::string& a : declared(vs_src, "in"))
        if (gl.attrib_location(prog, a.c_str()) != gl.attrib_location(game, a.c_str()))
            return fail_program(p, "a vertex attribute isn't where the game's program has it", game);
    for (const std::string& o : declared(fs_src, "out"))
        if (gl.frag_location(prog, o.c_str()) != gl.frag_location(game, o.c_str()))
            return fail_program(p, "a fragment output isn't where the game's program has it", game);

    p.id = prog;
    p.base = gl.uniform_location(prog, "swml_base");
    p.palette = gl.uniform_location(prog, "swml_palette");
    p.matrices = gl.uniform_location(prog, "swml_matrices");
    p.sampler = gl.uniform_location(prog, "swml_instances");
    p.light = gl.uniform_location(prog, kLight);
    for (int k = 0; k < 3; ++k) p.run[k] = gl.uniform_location(prog, kRun[k].name);
    if (p.base < 0 || p.sampler < 0) return fail_program(p, "the instanced program lost its buffer texture", game);
    for (const Name& pi : kPerItem)
        if (gl.uniform_location(prog, pi.name) >= 0)
            return fail_program(p, "a per-item value is still a uniform of the instanced program (the fragment shader reads it)", game);
    // every other active uniform: copied from the game's program at each flush
    int32_t count = 0;
    gl.get_programiv(prog, GL_ACTIVE_UNIFORMS, &count);
    for (int32_t i = 0; i < count; ++i) {
        char name[256] = {};
        int32_t len = 0, size = 0;
        uint32_t type = 0;
        gl.active_uniform(prog, uint32_t(i), sizeof name - 1, &len, &size, &type, name);
        std::string s(name, size_t(std::clamp(len, 0, 255)));
        if (s.rfind("swml_", 0) == 0 || s == kLight || s == kRun[0].name || s == kRun[1].name || s == kRun[2].name) continue;
        if (size != 1) return fail_program(p, "the game's program has a uniform array", game);
        if (type != T_FLOAT && type != T_VEC2 && type != T_VEC3 && type != T_VEC4 && type != T_INT && type != T_IVEC2 &&
            type != T_IVEC3 && type != T_IVEC4 && type != T_BOOL && type != T_MAT4)
            return fail_program(p, "the game's program has a uniform of a type this part doesn't copy", game);
        const int32_t g = gl.uniform_location(game, s.c_str()), m = gl.uniform_location(prog, s.c_str());
        if (g < 0 || m < 0) return fail_program(p, "a uniform of the instanced program isn't in the game's program", game);
        p.copies.push_back(Copy{g, m, type, size});
    }
    p.ok = true;
    swlog("mesh instancing: instanced copy %u of the game's program %u (%zu uniforms copied per flush)", prog, game, p.copies.size());
    return true;
}

// the run
bool g_open = false;
U g_shader = 0;
Program* g_prog = nullptr;
float g_run_matrix[3][16];
float g_scale = 255.0f;
float g_offset = -1.0f; // the loop's polygon offset (factor and units), read from its code (set_offset)
int32_t g_attr[3] = {};
std::vector<Item> g_items;
std::vector<float> g_side;
Batch g_batch;
Item g_last{};

// The logic view cache's kept items: on a frame whose rebuild ran, the run's items from the rebuild's part of the scene
// ring are kept as instances; on the frames it replays, they are added to the run instead of being appended to the ring
// and walked again by the loop (logic_view_cache.cpp). Each one is checked against the kept item at its place (the same
// mesh, first index and count) and its mesh's recorded dependency (the geometry it was made from, that geometry's names
// and index count), so the dependency check before a replay vouches for every kept instance; the capture is usable only
// when it took every kept item the loop draws.
struct Capture {
    U base = 0;
    uint32_t cap = 0, start = 0, from = 0, to = 0;
    bool active = false, broken = false;
    uint64_t seen = 0;
    KeptSource src;
};
Capture g_capture;
std::vector<Item> g_kept;
std::vector<float> g_kept_side;
bool g_kept_ok = false;
uint64_t g_injected = 0, g_inject_runs = 0;
float g_last_prev[16], g_last_next[16];

// counters for the 10 s line
uint64_t g_flushes = 0, g_queued = 0, g_groups = 0, g_runs = 0, g_refused = 0;
double g_ms = 0, g_ms_worst = 0, g_ms_build = 0;
LARGE_INTEGER g_freq{};

bool ensure_objects()
{
    if (g_buffer) return true;
    int32_t units = 0, max = 0;
    gl.get_integerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
    gl.get_integerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max);
    if (units < 16 || max < 65536) return false;
    g_unit = uint32_t(units - 1);
    g_max_texels = max;
    gl.create_buffers(1, &g_buffer);
    gl.create_textures(GL_TEXTURE_BUFFER, 1, &g_texture);
    gl.named_buffer_data(g_buffer, 16, nullptr, GL_STREAM_DRAW);
    gl.texture_buffer(g_texture, GL_RGBA32F, g_buffer);
    QueryPerformanceFrequency(&g_freq);
    swlog("mesh instancing: buffer texture on unit %u (up to %lld texels a draw)", g_unit, (long long)g_max_texels);
    return true;
}

void copy_uniforms(const Program& p)
{
    for (const Copy& c : p.copies) {
        float f[16];
        int32_t i[4];
        switch (c.type) {
        case T_FLOAT: gl.get_uniformfv(p.game, c.game, f); gl.uniform1fv(c.mine, 1, f); break;
        case T_VEC2: gl.get_uniformfv(p.game, c.game, f); gl.uniform2fv(c.mine, 1, f); break;
        case T_VEC3: gl.get_uniformfv(p.game, c.game, f); gl.uniform3fv(c.mine, 1, f); break;
        case T_VEC4: gl.get_uniformfv(p.game, c.game, f); gl.uniform4fv(c.mine, 1, f); break;
        case T_MAT4: gl.get_uniformfv(p.game, c.game, f); gl.uniform_matrix4(c.mine, 1, 0, f); break;
        case T_INT:
        case T_BOOL: gl.get_uniformiv(p.game, c.game, i); gl.uniform1iv(c.mine, 1, i); break;
        case T_IVEC2: gl.get_uniformiv(p.game, c.game, i); gl.uniform2iv(c.mine, 1, i); break;
        case T_IVEC3: gl.get_uniformiv(p.game, c.game, i); gl.uniform3iv(c.mine, 1, i); break;
        case T_IVEC4: gl.get_uniformiv(p.game, c.game, i); gl.uniform4iv(c.mine, 1, i); break;
        }
    }
}

// the game's program as its own last draw would have left it: the last item's per-item uniforms
void leave_game_uniforms(U shader)
{
    const float* m[3] = {g_last.world, g_last_prev, g_last_next};
    for (int k = 0; k < 3; ++k) gl.uniform_matrix4(slot_location(shader, kPerItemField + 8 * k), 1, 0, m[k]);
    for (int k = 0; k < 3; ++k) {
        const uint32_t v = g_last.colour[k];
        gl.uniform4f(slot_location(shader, kPerItemField + 8 * (3 + k)), float(v & 0xff) / g_scale, float(v >> 8 & 0xff) / g_scale,
                     float(v >> 16 & 0xff) / g_scale, float(v >> 24 & 0xff) / g_scale);
    }
    for (int k = 0; k < 3; ++k) gl.uniform1i(slot_location(shader, kPerItemField + 8 * (6 + k)), int32_t(g_last.flags >> (8 * k) & 0xff));
    float light;
    std::memcpy(&light, &g_last.light, 4);
    gl.uniform1f(slot_location(shader, kLightField), light);
}
} // namespace

bool begin(U shader, const float* vp, const float* vp_prev, const float* vp_next, float scale)
{
    g_open = false;
    if (!load_gl() || !ensure_objects()) return false;
    const uint32_t game = shader_program(shader);
    auto [it, fresh] = g_programs.try_emplace(game);
    if (!fresh && it->second.ok) {
        // the game may have made a new program under the same name (GL reuses names): its shaders tell. The fragment
        // shader is attached to our copy too, and GL gives no other shader an attached shader's name
        int32_t n = 0;
        uint32_t sh[4] = {};
        gl.attached(game, 4, &n, sh);
        if (n != 2 || sh[0] != it->second.shaders[0] || sh[1] != it->second.shaders[1]) {
            it->second = Program{};
            fresh = true;
        }
    }
    if (fresh) make_program(shader, it->second);
    if (!it->second.ok) return false;
    // the loop's toggles restore polygon offset off and back-face culling: the run's base state must be that
    int32_t cull = 0;
    gl.get_integerv(GL_CULL_FACE_MODE, &cull);
    if (uint32_t(cull) != GL_BACK || gl.is_enabled(GL_POLYGON_OFFSET_FILL)) {
        ++g_refused;
        return false;
    }
    g_prog = &it->second;
    g_shader = shader;
    g_scale = scale;
    std::memcpy(g_run_matrix[0], vp, 64);
    std::memcpy(g_run_matrix[1], vp_prev, 64);
    std::memcpy(g_run_matrix[2], vp_next, 64);
    for (int k = 0; k < 3; ++k) g_attr[k] = slot_location(shader, kAttributeField + 8 * k);
    g_items.clear();
    g_side.clear();
    g_open = true;
    ++g_runs;
    return true;
}

bool open() { return g_open; }
bool pending() { return !g_items.empty(); }
U shader() { return g_shader; }

void flush();

void queue(U buffers, uint32_t first, uint32_t count, const float* world, const float* prev, const float* next, uint32_t light,
           const uint32_t colour[3], uint32_t flags, uint8_t offset, uint8_t front, const uint8_t* item)
{
    Item it;
    it.vbo = *reinterpret_cast<const uint32_t*>(buffers + 0x60);
    it.ibo = *reinterpret_cast<const uint32_t*>(buffers + 0x64);
    it.first = first;
    it.count = count ? count : *reinterpret_cast<const uint32_t*>(buffers + 0x5c);
    it.light = light;
    std::memcpy(it.colour, colour, 12);
    it.flags = flags;
    it.offset = offset;
    it.front = front;
    std::memcpy(it.world, world, 64);
    it.prev = it.next = -1;
    if (std::memcmp(prev, world, 64)) {
        it.prev = int32_t(g_side.size() / 16);
        g_side.insert(g_side.end(), prev, prev + 16);
    }
    if (!std::memcmp(next, prev, 64)) {
        it.next = it.prev;
    } else if (std::memcmp(next, world, 64)) {
        it.next = int32_t(g_side.size() / 16);
        g_side.insert(g_side.end(), next, next + 16);
    }
    g_items.push_back(it);
    g_last = it;
    if (g_capture.active && g_capture.cap) {
        const U a = reinterpret_cast<U>(item);
        if (a >= g_capture.base && a < g_capture.base + U(g_capture.cap) * 0xe8 && (a - g_capture.base) % 0xe8 == 0) {
            const uint32_t slot = uint32_t((a - g_capture.base) / 0xe8);
            const uint32_t logical = (slot + g_capture.cap - g_capture.start % g_capture.cap) % g_capture.cap;
            if (logical >= g_capture.from && logical < g_capture.to) {
                ++g_capture.seen;
                if (it.prev != it.next) g_capture.broken = true; // moving: its matrix depends on the frame's blend
                if (!capture_item_ok(g_capture.src, logical - g_capture.from, item, it, buffers, count)) g_capture.broken = true;
                Item k = it;
                if (k.prev >= 0) {
                    k.prev = k.next = int32_t(g_kept_side.size() / 16);
                    g_kept_side.insert(g_kept_side.end(), &g_side[size_t(it.prev) * 16], &g_side[size_t(it.prev) * 16] + 16);
                }
                g_kept.push_back(k);
            }
        }
    }
    std::memcpy(g_last_prev, prev, 64);
    std::memcpy(g_last_next, next, 64);
    // a bound: the texels of what's queued (palette at most 3 per item) stay under the buffer texture's size
    if (int64_t(g_items.size()) * (kTexelsPerInstance + 3) + int64_t(g_side.size() / 4) + 64 >= g_max_texels || g_items.size() >= 1000000)
        flush_within_item(offset, front);
}

// Draws the queue. Called with the game's program current and its attributes enabled (the run's set-up); leaves the
// game's program current, both buffers unbound, the run's base state (offset off, back faces culled).
void flush()
{
    if (g_items.empty()) return;
    if (g_capture.active && !g_open) g_capture.broken = true;
    gl_binds_touched();
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    const Program& p = *g_prog;
    build(g_items, g_side, g_scale, g_batch);
    QueryPerformanceCounter(&t1);
    gl.named_buffer_data(g_buffer, intptr_t(g_batch.texels.size() * sizeof(float)), g_batch.texels.data(), GL_STREAM_DRAW);
    gl.use_program(p.id);
    gl.bind_texture_unit(g_unit, g_texture);
    gl.uniform1i(p.sampler, int32_t(g_unit));
    gl.uniform1i(p.palette, g_batch.palette_at);
    gl.uniform1i(p.matrices, g_batch.matrices_at);
    for (int k = 0; k < 3; ++k)
        if (p.run[k] >= 0) gl.uniform_matrix4(p.run[k], 1, 0, g_run_matrix[k]);
    copy_uniforms(p);
    uint32_t vbo = ~0u, ibo = ~0u, light = 0;
    bool light_set = false;
    int cls = 0; // 0 = base (offset off, back faces)
    for (const Group& g : g_batch.groups) {
        const int want = g.offset | g.front << 1;
        if (want != cls) {
            if ((want ^ cls) & 1) {
                if (want & 1) {
                    // the loop's own values, as its per-item toggle sets them (on a replayed frame no item set them)
                    gl.polygon_offset(g_offset, g_offset);
                    gl.enable(GL_POLYGON_OFFSET_FILL);
                } else {
                    gl.disable(GL_POLYGON_OFFSET_FILL);
                }
            }
            if ((want ^ cls) & 2) gl.cull_face((want & 2) ? GL_FRONT : GL_BACK);
            cls = want;
        }
        if (p.light >= 0 && (!light_set || g.light != light)) {
            float f;
            std::memcpy(&f, &g.light, 4);
            gl.uniform1f(p.light, f);
            light = g.light;
            light_set = true;
        }
        if (g.vbo != vbo) {
            gl.bind_buffer(GL_ARRAY_BUFFER, g.vbo);
            gl.attrib_pointer(uint32_t(g_attr[0]), 3, 0x1406, 0, 0x1c, nullptr);
            gl.attrib_pointer(uint32_t(g_attr[1]), 4, 0x1401, 1, 0x1c, reinterpret_cast<const void*>(0xc));
            gl.attrib_pointer(uint32_t(g_attr[2]), 3, 0x1406, 0, 0x1c, reinterpret_cast<const void*>(0x10));
            vbo = g.vbo;
        }
        if (g.ibo != ibo) {
            gl.bind_buffer(GL_ELEMENT_ARRAY_BUFFER, g.ibo);
            ibo = g.ibo;
        }
        gl.uniform1i(p.base, int32_t(g.base));
        gl.draw_instanced(4, int32_t(g.count), 0x1403, reinterpret_cast<const void*>(uintptr_t(g.first) * 2), int32_t(g.n));
    }
    if (cls & 1) gl.disable(GL_POLYGON_OFFSET_FILL);
    if (cls & 2) gl.cull_face(GL_BACK);
    gl.bind_buffer(GL_ARRAY_BUFFER, 0);
    gl.bind_buffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    gl.bind_texture_unit(g_unit, 0);
    gl.use_program(p.game);
    leave_game_uniforms(g_shader);
    QueryPerformanceCounter(&t2);
    const double ms = double(t2.QuadPart - t0.QuadPart) * 1000.0 / double(g_freq.QuadPart);
    g_ms += ms;
    g_ms_build += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_freq.QuadPart);
    g_ms_worst = (std::max)(g_ms_worst, ms);
    ++g_flushes;
    g_queued += g_items.size();
    g_groups += g_batch.groups.size();
    g_items.clear();
    g_side.clear();
}

void end(bool normal)
{
    // the run that walked the captured items is over: kept only when it ended at its teardown and took every kept item
    // the loop draws (a run cut short, or a ring that moved after the rebuild, keeps only part of them)
    if (g_capture.active && g_capture.seen) {
        g_capture.active = false;
        g_kept_ok = capture_usable(normal, g_capture.broken, g_capture.seen, g_capture.src.drawn);
    }
    g_open = false;
}

void set_offset(float v) { g_offset = v; }

// a flush while an item's own toggles are applied (a wireframe item, the queue's bound): the run's base state for the
// flush, the item's state again after it
void flush_within_item(uint8_t offset, uint8_t front)
{
    if (!g_items.empty() && g_gl_state > 0) {
        if (offset) gl.disable(GL_POLYGON_OFFSET_FILL);
        if (front) gl.cull_face(GL_BACK);
        flush();
        if (offset) {
            gl.polygon_offset(g_offset, g_offset);
            gl.enable(GL_POLYGON_OFFSET_FILL);
        }
        if (front) gl.cull_face(GL_FRONT);
    }
}

void capture(U ring_base, uint32_t cap, uint32_t start, uint32_t from, uint32_t to, const KeptSource& src)
{
    g_capture = Capture{ring_base, cap, start, from, to, true, false, 0, src};
    g_kept.clear();
    g_kept_side.clear();
    g_kept_ok = false;
}

void forget_kept()
{
    g_capture.active = false;
    g_kept_ok = false;
}

bool capture_pending() { return g_capture.active; }

// A copy of game memory that may have been freed: a fault here (in this module, so the core counts it as a mod's guarded
// read, not a crash) is false. Byte by byte through a volatile pointer, so no library copy outside the module runs it.
bool read_memory(U address, void* out, size_t bytes)
{
    __try {
        const auto* from = reinterpret_cast<const volatile uint8_t*>(address);
        auto* to = static_cast<uint8_t*>(out);
        for (size_t i = 0; i < bytes; ++i) to[i] = from[i];
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

int64_t max_texels() { return g_max_texels; }

bool kept_ready() { return g_kept_ok && !g_capture.active && !g_kept.empty(); }

bool inject_kept()
{
    if (!g_open || !g_kept_ok || g_kept.empty()) return false;
    if (int64_t(g_items.size() + g_kept.size()) * (kTexelsPerInstance + 3) + int64_t((g_side.size() + g_kept_side.size()) / 4) + 64 >= g_max_texels)
        return false; // more than one buffer texture holds: the caller appends the raw items
    const int32_t shift = int32_t(g_side.size() / 16);
    g_side.insert(g_side.end(), g_kept_side.begin(), g_kept_side.end());
    for (Item it : g_kept) {
        if (it.prev >= 0) it.prev = it.next = it.prev + shift;
        g_items.push_back(it);
    }
    g_injected += g_kept.size();
    ++g_inject_runs;
    return true;
}

bool make_generic(uint32_t game, const Name* per_item, int n, const char* load, Generic& p)
{
    p.tried = true;
    p.game = game;
    if (!load_gl() || !ensure_objects()) return false;
    int32_t count = 0;
    uint32_t sh[4] = {};
    gl.attached(game, 4, &count, sh);
    if (count != 2) return false;
    uint32_t vs = 0, fs = 0;
    for (int i = 0; i < 2; ++i) {
        int32_t type = 0;
        gl.get_shaderiv(sh[i], GL_SHADER_TYPE, &type);
        if (uint32_t(type) == GL_VERTEX_SHADER) vs = sh[i];
        if (uint32_t(type) == GL_FRAGMENT_SHADER) fs = sh[i];
    }
    if (!vs || !fs) return false;
    p.shaders[0] = sh[0];
    p.shaders[1] = sh[1];
    const std::string vs_src = shader_source(vs), fs_src = shader_source(fs);
    std::string inst;
    const char* why = "";
    if (vs_src.empty() || fs_src.empty() || !instanced_vs_generic(vs_src, per_item, n, load, inst, &why)) {
        swlog("mesh instancing: the game's program %u stays the game's way: %s", game, why);
        return false;
    }
    const uint32_t mine_vs = gl.create_shader(GL_VERTEX_SHADER);
    const char* text = inst.c_str();
    gl.shader_source(mine_vs, 1, &text, nullptr);
    gl.compile_shader(mine_vs);
    int32_t status = 0;
    gl.get_shaderiv(mine_vs, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[1024] = {};
        gl.shader_log(mine_vs, sizeof log - 1, nullptr, log);
        swlog("mesh instancing: an instanced vertex shader doesn't compile: %.900s", log);
        gl.delete_shader(mine_vs);
        return false;
    }
    const uint32_t prog = gl.create_program();
    gl.attach(prog, mine_vs);
    gl.attach(prog, fs);
    for (const std::string& a : declared(vs_src, "in")) {
        const int32_t loc = gl.attrib_location(game, a.c_str());
        if (loc >= 0) gl.bind_attrib(prog, uint32_t(loc), a.c_str());
    }
    for (const std::string& o : declared(fs_src, "out")) {
        const int32_t loc = gl.frag_location(game, o.c_str());
        if (loc >= 0) gl.bind_frag(prog, uint32_t(loc), o.c_str());
    }
    gl.link(prog);
    gl.delete_shader(mine_vs);
    gl.get_programiv(prog, GL_LINK_STATUS, &status);
    if (!status) return false;
    for (const std::string& a : declared(vs_src, "in"))
        if (gl.attrib_location(prog, a.c_str()) != gl.attrib_location(game, a.c_str())) return false;
    for (const std::string& o : declared(fs_src, "out"))
        if (gl.frag_location(prog, o.c_str()) != gl.frag_location(game, o.c_str())) return false;
    p.id = prog;
    p.base = gl.uniform_location(prog, "swml_base");
    const int32_t sampler = gl.uniform_location(prog, "swml_instances");
    if (p.base < 0 || sampler < 0) return false;
    for (int k = 0; k < n; ++k)
        if (gl.uniform_location(prog, per_item[k].name) >= 0) return false; // still a uniform (the fragment shader reads it)
    gl.use_program(prog);
    gl.uniform1i(sampler, int32_t(g_unit));
    gl.use_program(game); // the caller made the game's program current (its set-up)
    int32_t active = 0;
    gl.get_programiv(prog, GL_ACTIVE_UNIFORMS, &active);
    for (int32_t i = 0; i < active; ++i) {
        char name[256] = {};
        int32_t len = 0, size = 0;
        uint32_t type = 0;
        gl.active_uniform(prog, uint32_t(i), sizeof name - 1, &len, &size, &type, name);
        const std::string u(name, size_t(std::clamp(len, 0, 255)));
        if (u.rfind("swml_", 0) == 0) continue;
        if (size != 1 || (type != T_FLOAT && type != T_VEC2 && type != T_VEC3 && type != T_VEC4 && type != T_INT && type != T_IVEC2 &&
                          type != T_IVEC3 && type != T_IVEC4 && type != T_BOOL && type != T_MAT4))
            return false;
        const int32_t g = gl.uniform_location(game, u.c_str()), m = gl.uniform_location(prog, u.c_str());
        if (g < 0 || m < 0) return false;
        p.copy_game.push_back(g);
        p.copy_mine.push_back(m);
        p.copy_type.push_back(type);
    }
    p.ok = true;
    swlog("mesh instancing: instanced copy %u of the game's program %u (%zu uniforms copied per use)", prog, game, p.copy_game.size());
    return true;
}

void use_generic(const Generic& p, const float* texels, size_t floats)
{
    gl.named_buffer_data(g_buffer, intptr_t(floats * sizeof(float)), texels, GL_STREAM_DRAW);
    gl.use_program(p.id);
    gl.bind_texture_unit(g_unit, g_texture);
    Program tmp;
    tmp.game = p.game;
    for (size_t i = 0; i < p.copy_game.size(); ++i) tmp.copies.push_back(Copy{p.copy_game[i], p.copy_mine[i], p.copy_type[i], 1});
    copy_uniforms(tmp);
}

void draw_generic(const Generic& p, uint32_t first_instance, int32_t index_count, const void* index_offset, int32_t instances)
{
    gl.uniform1i(p.base, int32_t(first_instance));
    gl.draw_instanced(4, index_count, 0x1403, index_offset, instances);
}

void done_generic(const Generic& p)
{
    gl.bind_texture_unit(g_unit, 0);
    gl.use_program(p.game);
}

bool still_valid(const Generic& p)
{
    int32_t n = 0;
    uint32_t sh[4] = {};
    gl.attached(p.game, 4, &n, sh);
    return n == 2 && sh[0] == p.shaders[0] && sh[1] == p.shaders[1];
}

int32_t gl_uniform_location(uint32_t program, const char* name) { return load_gl() ? gl.uniform_location(program, name) : -1; }
int32_t gl_attrib_location(uint32_t program, const char* name) { return load_gl() ? gl.attrib_location(program, name) : -1; }

void dump_program(uint32_t program, const char* tag)
{
    if (!load_gl()) return;
    int32_t n = 0;
    uint32_t sh[4] = {};
    gl.attached(program, 4, &n, sh);
    swlog("shader dump %s: program %u, %d shaders", tag, program, n);
    for (int i = 0; i < n && i < 4; ++i) {
        const std::string src = shader_source(sh[i]);
        int32_t type = 0;
        gl.get_shaderiv(sh[i], GL_SHADER_TYPE, &type);
        size_t at = 0;
        while (at < src.size()) {
            size_t end = src.find('\n', at);
            if (end == std::string::npos) end = src.size();
            swlog("shader dump %s %s| %.220s", tag, uint32_t(type) == GL_VERTEX_SHADER ? "vs" : "fs", src.substr(at, end - at).c_str());
            at = end + 1;
        }
    }
}

void log_10s()
{
    if (!g_flushes && !g_refused) return;
    swlog("mesh instancing 10s: %llu runs, %llu flushes, %.0f items a flush in %.0f instanced draws, flush %.2f ms avg "
          "(grouping %.2f) / %.2f worst; %llu runs refused (base state)",
          (unsigned long long)g_runs, (unsigned long long)g_flushes, g_flushes ? double(g_queued) / double(g_flushes) : 0.0,
          g_flushes ? double(g_groups) / double(g_flushes) : 0.0, g_flushes ? g_ms / double(g_flushes) : 0.0,
          g_flushes ? g_ms_build / double(g_flushes) : 0.0, g_ms_worst, (unsigned long long)g_refused);
    if (g_inject_runs)
        swlog("mesh instancing 10s: %llu kept logic view items added in %llu runs (the loop didn't walk them)",
              (unsigned long long)g_injected, (unsigned long long)g_inject_runs);
    g_injected = g_inject_runs = 0;
    g_flushes = g_queued = g_groups = g_runs = g_refused = 0;
    g_ms = g_ms_worst = g_ms_build = 0;
}

} // namespace mesh_instancing
