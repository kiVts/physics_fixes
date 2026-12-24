#include "mesh_cache.h"
#include "mesh_instancing.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_set>

#pragma intrinsic(_ReturnAddress)

namespace {
using namespace mesh_cache;
using U = uint64_t;

constexpr uintptr_t kMeshDraw = 0x14067de50; // (shader, buffers, first, count, mat*, mat*, mat*, float, rgba x3, flag x3, ?, wire)
constexpr uintptr_t kMeshSetup = 0x14067d540; // (shader, camera, mat*, mat*)
constexpr uintptr_t kTeardown = 0x1406760b0;  // (shader): attributes disabled, no program

using Mesh_t = void(__fastcall*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U, U, U);
using Setup_t = void(__fastcall*)(U, U, U, U);
using UniformMatrix_t = void(__stdcall*)(int32_t, int32_t, uint8_t, const float*);
using Uniform4_t = void(__stdcall*)(int32_t, float, float, float, float);
using Uniform1i_t = void(__stdcall*)(int32_t, int32_t);
using Uniform1f_t = void(__stdcall*)(int32_t, float);
using BindBuffer_t = void(__stdcall*)(uint32_t, uint32_t);
using AttribPointer_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void*);
using DrawElements_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, const void*);

Mesh_t g_orig_mesh = nullptr;
Setup_t g_orig_setup = nullptr;
using Teardown_t = void(__fastcall*)(U);
Teardown_t g_orig_teardown = nullptr;
int g_inst_mode = 0, g_inst_period_s = 30; // [render] mesh_instancing
uint64_t g_inst_off_draws = 0;
void* const* g_uniform_matrix = nullptr;
void* const* g_uniform4 = nullptr;
void* const* g_uniform1i = nullptr;
void* const* g_uniform1f = nullptr;
void* const* g_bind_buffer = nullptr;
void* const* g_attrib_pointer = nullptr;
void* const* g_draw_elements = nullptr;
float g_255 = 255.0f;
uintptr_t g_setup_ret = 0, g_mesh_ret = 0; // the loop's set-up call and its mesh draw call (return addresses)

int g_mode = 1, g_period_s = 30;
ULONGLONG g_t0 = 0;
// the run (main thread only: the scene is drawn there)
bool g_run = false;
U g_shader = 0;
uint32_t g_vbo = ~0u; // the buffer the attributes point at, ~0 = unknown
Uniforms g_uniforms;
int32_t g_loc[10] = {}; // matrix x3, colour x3, flag x3, float; attribute locations below
uint32_t g_attr[3] = {};

uint64_t g_draws = 0, g_cached = 0, g_vbo_kept = 0, g_set = 0, g_skipped = 0, g_wire = 0, g_off_draws = 0;
ULONGLONG g_log_at = 0;

bool g_stats = false, g_locs_logged = false;
std::unordered_set<U> g_keys, g_vbos;
U g_last_key = 0;
uint64_t g_runs = 0, g_run_draws = 0, g_distinct = 0, g_distinct_vbo = 0, g_same_as_last = 0, g_prev_eq_next = 0,
         g_world_eq_prev = 0, g_max_run = 0, g_flag_dd = 0, g_flag_dc = 0, g_not_item = 0;
using GetAttached_t = void(__stdcall*)(uint32_t, int32_t, int32_t*, uint32_t*);
using GetShaderiv_t = void(__stdcall*)(uint32_t, uint32_t, int32_t*);
using GetShaderSource_t = void(__stdcall*)(uint32_t, int32_t, int32_t*, char*);
void stats_program(uint32_t program)
{
    auto attached = reinterpret_cast<GetAttached_t>(wglGetProcAddress("glGetAttachedShaders"));
    auto shaderiv = reinterpret_cast<GetShaderiv_t>(wglGetProcAddress("glGetShaderiv"));
    auto source = reinterpret_cast<GetShaderSource_t>(wglGetProcAddress("glGetShaderSource"));
    if (!attached || !shaderiv || !source) { swlog("mesh cache stats: GL 2.0 queries missing"); return; }
    int32_t n = 0;
    uint32_t shaders[8] = {};
    attached(program, 8, &n, shaders);
    swlog("mesh cache stats: program %u has %d attached shaders", program, n);
    for (int i = 0; i < n && i < 8; ++i) {
        int32_t type = 0, len = 0, deleted = 0;
        shaderiv(shaders[i], 0x8B4F, &type);  // GL_SHADER_TYPE
        shaderiv(shaders[i], 0x8B88, &len);   // GL_SHADER_SOURCE_LENGTH
        shaderiv(shaders[i], 0x8B80, &deleted); // GL_DELETE_STATUS
        std::string s(size_t(len > 0 ? len : 1), '\0');
        int32_t got = 0;
        if (len > 0) source(shaders[i], len, &got, s.data());
        s.resize(size_t(got));
        swlog("mesh cache stats: shader %u type 0x%x, %d chars, delete flagged %d", shaders[i], type, got, deleted);
        // the head (the game's defines) and every uniform / in / out line
        size_t at = 0;
        int lines = 0;
        while (at < s.size() && lines < 400) {
            size_t end = s.find('\n', at);
            if (end == std::string::npos) end = s.size();
            std::string line = s.substr(at, end - at);
            if (lines < 12 || line.find("uniform") != std::string::npos || line.rfind("in ", 0) == 0 || line.rfind("out ", 0) == 0 ||
                line.find("#version") != std::string::npos || line.find("#define") != std::string::npos)
                swlog("mesh cache stats:   %u| %.200s", shaders[i], line.c_str());
            at = end + 1;
            ++lines;
        }
    }
}
void stats_run_end()
{
    if (!g_stats || !g_run_draws) return;
    ++g_runs;
    g_distinct += g_keys.size();
    g_distinct_vbo += g_vbos.size();
    g_max_run = (std::max)(g_max_run, g_run_draws);
    g_keys.clear();
    g_vbos.clear();
    g_run_draws = 0;
    g_last_key = 0;
}
void stats_draw(U buffers, U first, U count, U m1, U m2, U m3)
{
    const uint32_t vbo = *reinterpret_cast<const uint32_t*>(buffers + 0x60);
    const uint32_t ibo = *reinterpret_cast<const uint32_t*>(buffers + 0x64);
    const U key = (U(vbo) << 40) ^ (U(ibo) << 20) ^ (U(uint32_t(first)) << 8) ^ (U(uint32_t(count)) * 0x9e3779b97f4a7c15ull);
    ++g_run_draws;
    g_keys.insert(key);
    g_vbos.insert(vbo);
    if (key == g_last_key) ++g_same_as_last;
    g_last_key = key;
    if (!std::memcmp(reinterpret_cast<const void*>(m2), reinterpret_cast<const void*>(m3), 64)) ++g_prev_eq_next;
    if (!std::memcmp(reinterpret_cast<const void*>(m1), reinterpret_cast<const void*>(m2), 64)) ++g_world_eq_prev;
    if (m2 != m3 + 0x40) { ++g_not_item; return; }
    const auto* item = reinterpret_cast<const uint8_t*>(m3 - 0x10);
    if (item[0xdd]) ++g_flag_dd;
    if (item[0xdc]) ++g_flag_dc;
}

template <class F> F fn(void* const* slot) { return reinterpret_cast<F>(*slot); }
int32_t location(U shader, int field) { return *reinterpret_cast<const int32_t*>(*reinterpret_cast<const U*>(shader + field) + 8); }

void log_10s()
{
    const ULONGLONG now = GetTickCount64();
    if (!g_log_at) g_log_at = now;
    if (now - g_log_at < 10000) return;
    if (g_draws)
        swlog("mesh cache 10s: %llu scene loop draws (%llu cached, %llu the game's way%s), vertex buffer kept %.0f %%, "
              "%llu of %llu colour / flag / float uniforms skipped, %llu wireframe",
              (unsigned long long)g_draws, (unsigned long long)g_cached, (unsigned long long)g_off_draws,
              g_mode == 2 ? " in A/B off halves" : "", g_cached ? 100.0 * double(g_vbo_kept) / double(g_cached) : 0.0,
              (unsigned long long)g_skipped, (unsigned long long)(g_skipped + g_set), (unsigned long long)g_wire);
    mesh_instancing::log_10s();
    if (g_inst_off_draws) {
        swlog("mesh instancing 10s: %llu loop draws the game's way after a wireframe item or another draw", (unsigned long long)g_inst_off_draws);
        g_inst_off_draws = 0;
    }
    if (g_stats && g_runs)
        swlog("mesh cache stats 10s: %llu runs, %.0f draws a run (largest %llu), %.0f distinct meshes and %.0f distinct "
              "vertex buffers a run, %.1f %% of draws the same mesh as the draw before, prev == next matrix %.1f %%, "
              "world == prev %.1f %%; polygon offset items %llu, front cull items %llu, not item matrices %llu",
              (unsigned long long)g_runs, double(g_cached + g_off_draws) / double(g_runs), (unsigned long long)g_max_run,
              double(g_distinct) / double(g_runs), double(g_distinct_vbo) / double(g_runs),
              g_draws ? 100.0 * double(g_same_as_last) / double(g_draws) : 0.0,
              g_draws ? 100.0 * double(g_prev_eq_next) / double(g_draws) : 0.0,
              g_draws ? 100.0 * double(g_world_eq_prev) / double(g_draws) : 0.0, (unsigned long long)g_flag_dd,
              (unsigned long long)g_flag_dc, (unsigned long long)g_not_item);
    g_runs = g_distinct = g_distinct_vbo = g_same_as_last = g_prev_eq_next = g_world_eq_prev = g_max_run = 0;
    g_flag_dd = g_flag_dc = g_not_item = 0;
    g_draws = g_cached = g_vbo_kept = g_set = g_skipped = g_wire = g_off_draws = 0;
    g_log_at = now;
}

void __fastcall setup_detour(U a1, U a2, U a3, U a4)
{
    if (mesh_instancing::pending()) mesh_instancing::flush(); // never seen: a set-up inside a run
    mesh_instancing::end();
    g_orig_setup(a1, a2, a3, a4);
    stats_run_end();
    const bool loop = reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_setup_ret;
    if (loop && g_inst_mode && on_half(g_inst_mode, GetTickCount64() - g_t0, g_inst_period_s) &&
        mesh_instancing::begin(a1, reinterpret_cast<const float*>(a2 + setup_camera_matrix), reinterpret_cast<const float*>(a3),
                               reinterpret_cast<const float*>(a4), g_255)) {
        g_run = false; // the run is instanced: the state cache stays out of it
        g_shader = a1;
        return;
    }
    g_run = loop && g_mode && on_half(g_mode, GetTickCount64() - g_t0, g_period_s);
    g_shader = a1;
    g_vbo = ~0u;
    g_uniforms.forget();
    if (g_run) {
        for (int k = 0; k < 10; ++k) g_loc[k] = location(a1, 0x40 + 8 * k);
        for (int k = 0; k < 3; ++k) g_attr[k] = uint32_t(location(a1, 0x10 + 8 * k));
        if (g_stats && !g_locs_logged) {
            g_locs_logged = true;
            swlog("mesh cache stats: program %u, run uniforms %d %d %d, draw uniforms %d %d %d / %d %d %d / %d %d %d / %d, "
                  "attributes %u %u %u", *reinterpret_cast<const uint32_t*>(*reinterpret_cast<const U*>(a1 + 8) + 0x50),
                  location(a1, 0x28), location(a1, 0x30), location(a1, 0x38), g_loc[0], g_loc[1], g_loc[2], g_loc[3],
                  g_loc[4], g_loc[5], g_loc[6], g_loc[7], g_loc[8], g_loc[9], g_attr[0], g_attr[1], g_attr[2]);
            stats_program(*reinterpret_cast<const uint32_t*>(*reinterpret_cast<const U*>(a1 + 8) + 0x50));
        }
    }
}

void __fastcall teardown_detour(U shader)
{
    if (mesh_instancing::pending()) mesh_instancing::flush(); // the queue is drawn before the program goes
    mesh_instancing::end(true);
    g_orig_teardown(shader);
}

void colour(int slot, U packed)
{
    const uint32_t v = uint32_t(packed);
    if (!g_uniforms.need(slot, v)) { ++g_skipped; return; }
    ++g_set;
    fn<Uniform4_t>(g_uniform4)(g_loc[3 + slot], float(v & 0xff) / g_255, float(v >> 8 & 0xff) / g_255,
                               float(v >> 16 & 0xff) / g_255, float(v >> 24 & 0xff) / g_255);
}
void flag(int slot, U value)
{
    const uint32_t v = uint32_t(value & 0xff);
    if (!g_uniforms.need(3 + slot, v)) { ++g_skipped; return; }
    ++g_set;
    fn<Uniform1i_t>(g_uniform1i)(g_loc[6 + slot], int32_t(v));
}

void __fastcall mesh_detour(U shader, U buffers, U first, U count, U m1, U m2, U m3, U f8, U c9, U c10, U c11, U i12,
                            U i13, U i14, U a15, U w16)
{
    const bool site = reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_mesh_ret;
    if (site) ++g_draws;
    if (site && g_stats) stats_draw(buffers, first, count, m1, m2, m3);
    if (mesh_instancing::open()) {
        if (site && shader == mesh_instancing::shader() && !(w16 & 0xff) && m2 == m3 + 0x40) {
            const auto* item = reinterpret_cast<const uint8_t*>(m3 - 0x10);
            const uint32_t colours[3] = {uint32_t(c9), uint32_t(c10), uint32_t(c11)};
            mesh_instancing::queue(buffers, uint32_t(first), uint32_t(count), reinterpret_cast<const float*>(m1),
                                   reinterpret_cast<const float*>(m2), reinterpret_cast<const float*>(m3), uint32_t(f8),
                                   colours, uint32_t(i12 & 0xff) | uint32_t(i13 & 0xff) << 8 | uint32_t(i14 & 0xff) << 16,
                                   uint8_t(item[0xdd] != 0), uint8_t(item[0xdc] != 0), item);
            ++g_cached;
            log_10s();
            return;
        }
        // a wireframe item, or a draw from elsewhere: everything queued first, then the rest of the run the game's way.
        // A loop item's own toggles are applied right now: the queue is drawn in the run's base state.
        if (site && m2 == m3 + 0x40) {
            const auto* item = reinterpret_cast<const uint8_t*>(m3 - 0x10);
            mesh_instancing::flush_within_item(uint8_t(item[0xdd] != 0), uint8_t(item[0xdc] != 0));
        } else {
            mesh_instancing::flush();
        }
        mesh_instancing::end();
        if (site) ++g_inst_off_draws;
        g_orig_mesh(shader, buffers, first, count, m1, m2, m3, f8, c9, c10, c11, i12, i13, i14, a15, w16);
        if (site) log_10s();
        return;
    }
    if (!site || !g_run || shader != g_shader || (w16 & 0xff)) {
        if (site && !g_run) ++g_off_draws;
        g_orig_mesh(shader, buffers, first, count, m1, m2, m3, f8, c9, c10, c11, i12, i13, i14, a15, w16);
        if (site && g_run && shader == g_shader) {
            // a wireframe item of the run: what the game's draw left (attributes on its buffer, two uniforms changed)
            ++g_wire;
            g_vbo = *reinterpret_cast<const uint32_t*>(buffers + 0x60);
            g_uniforms.forget();
        } else if (!site) {
            g_run = false; // a mesh draw from elsewhere: the run is over
        }
        if (site) log_10s();
        return;
    }
    ++g_cached;
    fn<UniformMatrix_t>(g_uniform_matrix)(g_loc[0], 1, 0, reinterpret_cast<const float*>(m1));
    fn<UniformMatrix_t>(g_uniform_matrix)(g_loc[1], 1, 0, reinterpret_cast<const float*>(m2));
    fn<UniformMatrix_t>(g_uniform_matrix)(g_loc[2], 1, 0, reinterpret_cast<const float*>(m3));
    colour(0, c9);
    colour(1, c10);
    colour(2, c11);
    flag(0, i12);
    flag(1, i13);
    flag(2, i14);
    if (g_uniforms.need(6, uint32_t(f8))) {
        ++g_set;
        float f;
        const uint32_t bits = uint32_t(f8);
        std::memcpy(&f, &bits, 4);
        fn<Uniform1f_t>(g_uniform1f)(g_loc[9], f);
    } else {
        ++g_skipped;
    }
    const uint32_t vbo = *reinterpret_cast<const uint32_t*>(buffers + 0x60);
    const bool point = vbo != g_vbo;
    if (point) {
        fn<BindBuffer_t>(g_bind_buffer)(0x8892, vbo);
        fn<AttribPointer_t>(g_attrib_pointer)(g_attr[0], 3, 0x1406, 0, 0x1c, nullptr);
        fn<AttribPointer_t>(g_attrib_pointer)(g_attr[1], 4, 0x1401, 1, 0x1c, reinterpret_cast<const void*>(0xc));
        fn<AttribPointer_t>(g_attrib_pointer)(g_attr[2], 3, 0x1406, 0, 0x1c, reinterpret_cast<const void*>(0x10));
        g_vbo = vbo;
    } else {
        ++g_vbo_kept;
    }
    fn<BindBuffer_t>(g_bind_buffer)(0x8893, *reinterpret_cast<const uint32_t*>(buffers + 0x64));
    const int32_t n = uint32_t(count) ? int32_t(uint32_t(count)) : *reinterpret_cast<const int32_t*>(buffers + 0x5c);
    fn<DrawElements_t>(g_draw_elements)(4, n, 0x1403, reinterpret_cast<const void*>(U(uint32_t(first)) * 2));
    if (point) fn<BindBuffer_t>(g_bind_buffer)(0x8892, 0);
    fn<BindBuffer_t>(g_bind_buffer)(0x8893, 0);
    log_10s();
}

bool off(const char* why)
{
    swlog("mesh cache: off, %s", why);
    return false;
}

bool install()
{
    g_mode = std::clamp(int(GetPrivateProfileIntW(L"render", L"mesh_cache", GetPrivateProfileIntW(L"render", L"logic_view_speedups", 1, settings_ini()) != 0, settings_ini())), 0, 2);
    g_period_s = std::clamp(int(GetPrivateProfileIntW(L"render", L"mesh_cache_period_s", 30, settings_ini())), 5, 3600);
    g_stats = GetPrivateProfileIntW(L"render", L"mesh_cache_stats", 0, settings_ini()) != 0;
    if (g_stats) g_keys.reserve(65536), g_vbos.reserve(16384);
    g_inst_mode = std::clamp(int(GetPrivateProfileIntW(L"render", L"mesh_instancing", GetPrivateProfileIntW(L"render", L"logic_view_speedups", 1, settings_ini()) != 0, settings_ini())), 0, 2);
    g_inst_period_s = std::clamp(int(GetPrivateProfileIntW(L"render", L"mesh_instancing_period_s", 30, settings_ini())), 5, 3600);
    if (!g_mode && !g_inst_mode) {
        swlog("mesh cache: off ([render] mesh_cache=0, mesh_instancing=0)");
        return true;
    }
    const auto* mesh = game_ptr<const uint8_t*>(kMeshDraw);
    const auto* setup = game_ptr<const uint8_t*>(kMeshSetup);
    if (!mesh || !setup) return off("the mesh draw isn't known on this build");
    if (!all_bytes(mesh, 0x362, mesh_checks, sizeof mesh_checks / sizeof *mesh_checks))
        return off("the mesh draw differs from the supported version");
    const U va = reinterpret_cast<U>(mesh);
    g_uniform_matrix = reinterpret_cast<void* const*>(rip_slot(mesh + mesh_matrix, va + mesh_matrix, 2));
    g_uniform4 = reinterpret_cast<void* const*>(rip_slot(mesh + mesh_colour, va + mesh_colour, 2));
    g_uniform1i = reinterpret_cast<void* const*>(rip_slot(mesh + mesh_int, va + mesh_int, 2));
    g_uniform1f = reinterpret_cast<void* const*>(rip_slot(mesh + mesh_float, va + mesh_float, 2));
    g_bind_buffer = reinterpret_cast<void* const*>(rip_slot(mesh + mesh_bind, va + mesh_bind, 2));
    g_attrib_pointer = reinterpret_cast<void* const*>(rip_slot(mesh + mesh_pointer, va + mesh_pointer, 2));
    g_draw_elements = reinterpret_cast<void* const*>(rip_slot(mesh + mesh_draw, va + mesh_draw, 2));
    std::memcpy(&g_255, reinterpret_cast<const void*>(rip_slot(mesh + mesh_255, va + mesh_255, 4)), 4);
    if (g_255 != 255.0f) return off("the mesh draw's colour scale isn't 255");

    // the loop: the game's .text, one match of the whole loop, its mesh draw and set-up calls checked
    const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    const uint8_t* text = nullptr;
    size_t text_size = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        if (!std::memcmp(sec[i].Name, ".text", 6)) text = image + sec[i].VirtualAddress, text_size = sec[i].Misc.VirtualSize;
    if (!text) return off("the game's code section wasn't found");
    size_t hits[4] = {};
    const int n = pattern_all(text, text_size, loop_pattern, hits, 4);
    if (n != 1) return off("the scene's mesh loop differs from the supported version");
    const U head = reinterpret_cast<U>(text + hits[0]);
    const auto* h = text + hits[0];
    if (call_target(h + loop_mesh_call, head + loop_mesh_call) != va ||
        call_target(h + loop_setup_call, head + loop_setup_call) != reinterpret_cast<U>(setup))
        return off("the scene's mesh loop calls other functions than the supported version");
    g_mesh_ret = head + loop_mesh_call + 5;
    g_setup_ret = head + loop_setup_call + 5;
    g_t0 = GetTickCount64();
    if (g_inst_mode) {
        // instancing: the set-up's run matrices and the loop's single exit into the teardown, where the queue is drawn
        const auto* teardown = game_ptr<const uint8_t*>(kTeardown);
        size_t at = 0;
        const char* why = nullptr;
        const uint8_t movss[] = {0xF3, 0x44, 0x0F, 0x10, 0x2D};
        float offset = 0;
        if (!std::memcmp(h + loop_offset_load, movss, sizeof movss)) {
            int32_t rel;
            std::memcpy(&rel, h + loop_offset_load + 5, 4);
            std::memcpy(&offset, h + loop_offset_load + 9 + rel, 4);
        }
        if (!teardown) why = "the shader teardown isn't known on this build";
        else if (std::memcmp(h + loop_offset_load, movss, sizeof movss) || !(offset == offset) || offset < -16 || offset > 16)
            why = "the scene loop's polygon offset isn't loaded as the supported version loads it";
        else if (pattern_all(setup, setup_size, setup_pattern, &at, 1) != 1) why = "the mesh set-up differs from the supported version";
        else if (pattern_all(h + loop_teardown_call - 3, 3, teardown_lead, &at, 1) != 1 ||
                 call_target(h + loop_teardown_call, head + loop_teardown_call) != reinterpret_cast<U>(teardown))
            why = "the scene's mesh loop doesn't end in the shader teardown";
        else if (!hook_game(kTeardown, reinterpret_cast<void*>(&teardown_detour), reinterpret_cast<void**>(&g_orig_teardown)))
            why = "could not hook the shader teardown";
        if (!why) mesh_instancing::set_offset(offset);
        if (why) {
            swlog("mesh instancing: off, %s", why);
            g_inst_mode = 0;
            if (!g_mode) return false;
        }
    }
    if (!hook_game(kMeshSetup, reinterpret_cast<void*>(&setup_detour), reinterpret_cast<void**>(&g_orig_setup)))
        return off("could not hook the mesh set-up");
    if (!hook_game(kMeshDraw, reinterpret_cast<void*>(&mesh_detour), reinterpret_cast<void**>(&g_orig_mesh))) {
        g_setup_ret = 0; // no run ever starts
        return off("could not hook the mesh draw");
    }
    if (g_inst_mode) swlog("mesh instancing: %s (the scene's mesh loop drawn per mesh at its teardown)", g_inst_mode == 2 ? "A/B" : "on");
    swlog("mesh cache: %s (scene mesh loop at %p: set-up %p, draw %p)", g_mode == 2 ? "A/B" : g_mode ? "on" : "off",
          reinterpret_cast<void*>(head), reinterpret_cast<void*>(head + loop_setup_call), reinterpret_cast<void*>(head + loop_mesh_call));
    return true;
}

HookRegistrar reg{{"mesh cache", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace
