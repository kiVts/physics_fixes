#include "logic_batch.h"
#include "mesh_instancing.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <unordered_map>
#include <vector>

#pragma intrinsic(_ReturnAddress)

namespace logic_batch {
namespace {
using U = uint64_t;
constexpr uintptr_t kItemDraw = 0x14080e000;  // box draw: (editor, ?, camera, mesh**, double[16]*, rgba*, flag, near, far)
constexpr uintptr_t kItemSetup = 0x140682260; // its shader set-up: (shader, camera, flag, near, far)
constexpr uintptr_t kPieceDraw = 0x140682360; // its per-piece draw: (shader, buffers, float[16]*, float[4]*)
constexpr uintptr_t kToFloat = 0x140179ec0;   // its double matrix to float, element by element

using ItemDraw_t = void(__fastcall*)(U, U, U, U, U, U, U, U, U);
using Setup_t = void(__fastcall*)(U shader, U camera, uint8_t flag, float near_v, float far_v);
using UseProgram_t = void(__stdcall*)(uint32_t);
using DisableAttrib_t = void(__stdcall*)(uint32_t);
using UniformMatrix_t = void(__stdcall*)(int32_t, int32_t, uint8_t, const float*);
using Uniform4_t = void(__stdcall*)(int32_t, float, float, float, float);
using BindBuffer_t = void(__stdcall*)(uint32_t, uint32_t);
using AttribPointer_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void*);
using DrawElements_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, const void*);

ItemDraw_t g_orig = nullptr;
Setup_t g_setup = nullptr;
// The game's own GL entry points: its function-pointer slots, read from its draw code at install.
void* const* g_use_program = nullptr;
void* const* g_disable_attrib = nullptr;
void* const* g_uniform_matrix = nullptr;
void* const* g_uniform4 = nullptr;
void* const* g_bind_buffer = nullptr;
void* const* g_attrib_pointer = nullptr;
void* const* g_draw_elements = nullptr;
int32_t g_shader_off = 0, g_program_off = 0; // editor -> its shader object; shader -> its program object
uintptr_t g_sites[3] = {};                   // return addresses of the loop's three box draws

int g_mode = 1, g_period_s = 30;
bool g_dump = false;
ULONGLONG g_t0 = 0;

struct Box {
    Key key;
    U mesh = 0;
    float matrix[16];
    float colour[4];
};
std::vector<Box> g_queue; // main thread only (the editor draws there)
ULONGLONG g_last_call_ms = 0;
bool g_batch_frame = true;

// counters for the 10 s line
uint64_t g_frames = 0, g_boxes = 0, g_runs = 0, g_draws = 0, g_immediate = 0;
uint64_t g_inst_boxes = 0, g_inst_draws = 0;
float g_scale = 255.0f;
double g_flush_ms = 0, g_flush_worst = 0;
ULONGLONG g_log_at = 0;
LARGE_INTEGER g_freq{};

template <class F> F fn(void* const* slot) { return reinterpret_cast<F>(*slot); }

bool from_loop(uintptr_t ret) { return ret == g_sites[0] || ret == g_sites[1] || ret == g_sites[2]; }
// the links region: open from the node loop's flush to its own (main thread)
uintptr_t g_link_ret = 0, g_highlight_ret[2] = {};
bool g_links_open = false;   // the highlighted links region after the node loop
bool g_stretch_open = false; // from the depth clear to the node loop's flush: the links, then the nodes
uint64_t g_link_boxes = 0;
bool from_links(uintptr_t ret) { return ret == g_link_ret || ret == g_highlight_ret[0] || ret == g_highlight_ret[1]; }

void log_10s(ULONGLONG now)
{
    if (!g_log_at) g_log_at = now;
    if (now - g_log_at < 10000) return;
    if (g_frames || g_immediate)
        swlog("logic batch 10s: %llu frames, %.0f boxes a frame in %.1f runs (%.0f draws), flush %.2f ms avg / %.2f worst%s; "
              "%llu boxes drawn the game's way (A/B), %llu of them link region boxes; %llu boxes instanced in %llu draws",
              (unsigned long long)g_frames, g_frames ? double(g_boxes) / g_frames : 0.0,
              g_frames ? double(g_runs) / g_frames : 0.0, g_frames ? double(g_draws) / g_frames : 0.0,
              g_frames ? g_flush_ms / g_frames : 0.0, g_flush_worst, g_mode == 2 ? " (A/B)" : "",
              (unsigned long long)g_immediate, (unsigned long long)g_link_boxes, (unsigned long long)g_inst_boxes,
              (unsigned long long)g_inst_draws);
    g_inst_boxes = g_inst_draws = 0;
    g_frames = g_boxes = g_runs = g_draws = g_immediate = g_link_boxes = 0;
    g_flush_ms = g_flush_worst = 0;
    g_log_at = now;
}

void teardown(U shader)
{
    // as the box draw ends: both buffers unbound (the piece draw's last calls), every attribute disabled, no program
    fn<BindBuffer_t>(g_bind_buffer)(0x8892, 0);
    fn<BindBuffer_t>(g_bind_buffer)(0x8893, 0);
    const U program = *reinterpret_cast<const U*>(shader + 8);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(program + 0x4e0);
    for (uint32_t i = 0; i < count; ++i)
        fn<DisableAttrib_t>(g_disable_attrib)(*reinterpret_cast<const uint32_t*>(program + 0x468 + U(i) * 0x10));
    fn<UseProgram_t>(g_use_program)(0);
}

int32_t location(U shader, int field) { return *reinterpret_cast<const int32_t*>(*reinterpret_cast<const U*>(shader + field) + 8); }

// Instanced boxes (region A only: links and nodes, depth-tested): an instanced copy of the box program (the game's
// opaque_solid_color: per box only mat_world and object_color), boxes grouped per mesh in first-appearance order within
// a run of one set-up (so a node's ring still comes before its fill).
const mesh_instancing::Name kBoxPerItem[] = {{"mat_world", "mat4"}, {"object_color", "vec4"}};
const char* kBoxLoad =
    "void swml_load()\n"
    "{\n"
    "\tint i = (swml_base + gl_InstanceID) * 5;\n"
    "\tmat_world = mat4(texelFetch(swml_instances, i), texelFetch(swml_instances, i + 1), texelFetch(swml_instances, i + 2), texelFetch(swml_instances, i + 3));\n"
    "\tobject_color = texelFetch(swml_instances, i + 4);\n"
    "}\n";
bool g_instanced = false; // [render] logic_batch_instanced
std::unordered_map<uint32_t, mesh_instancing::Generic> g_box_programs;
std::vector<float> g_texels;
std::vector<U> g_group_mesh;
std::vector<uint32_t> g_group_count, g_group_base, g_group_fill, g_box_group;

const mesh_instancing::Generic* box_program(U shader)
{
    const uint32_t game = *reinterpret_cast<const uint32_t*>(*reinterpret_cast<const U*>(shader + 8) + 0x50);
    mesh_instancing::Generic& p = g_box_programs[game];
    if (p.ok && !mesh_instancing::still_valid(p)) p = mesh_instancing::Generic{}; // a new program under the same name
    if (!p.tried) {
        p.tried = true;
        if (mesh_instancing::gl_uniform_location(game, "mat_world") == location(shader, 0x28) &&
            mesh_instancing::gl_uniform_location(game, "object_color") == location(shader, 0x30) &&
            mesh_instancing::gl_attrib_location(game, "vertexPosition_in") == location(shader, 0x10) &&
            mesh_instancing::gl_attrib_location(game, "color_in") == location(shader, 0x18))
            mesh_instancing::make_generic(game, kBoxPerItem, 2, kBoxLoad, p);
        else
            swlog("logic batch: the box program's names aren't its draw's slots: boxes one by one");
    }
    return p.ok ? &p : nullptr;
}

// One run [from, to) of a set-up drawn instanced; false = not possible (the caller draws it box by box)
bool draw_run_instanced(size_t from, size_t to, U shader)
{
    const mesh_instancing::Generic* p = box_program(shader);
    if (!p || int64_t(to - from) * 5 + 64 >= mesh_instancing::max_texels()) return false;
    g_group_mesh.clear();
    g_group_count.clear();
    g_box_group.resize(to - from);
    for (size_t i = from; i < to; ++i) {
        const U mesh = g_queue[i].mesh;
        size_t g = 0;
        // few distinct meshes (ring, fill, link, marker): a linear search
        while (g < g_group_mesh.size() && g_group_mesh[g] != mesh) ++g;
        if (g == g_group_mesh.size()) {
            g_group_mesh.push_back(mesh);
            g_group_count.push_back(0);
            if (g_group_mesh.size() > 64) return false;
        }
        ++g_group_count[g];
        g_box_group[i - from] = uint32_t(g);
    }
    g_group_base.assign(g_group_mesh.size(), 0);
    uint32_t base = 0;
    for (size_t g = 0; g < g_group_mesh.size(); ++g) {
        g_group_base[g] = base;
        base += g_group_count[g];
    }
    g_group_fill.assign(g_group_mesh.size(), 0);
    g_texels.resize(size_t(to - from) * 20);
    for (size_t i = from; i < to; ++i) {
        const uint32_t g = g_box_group[i - from];
        float* t = &g_texels[size_t(g_group_base[g] + g_group_fill[g]++) * 20];
        std::memcpy(t, g_queue[i].matrix, 64);
        std::memcpy(t + 16, g_queue[i].colour, 16);
    }
    const int32_t attr_pos = location(shader, 0x10), attr_col = location(shader, 0x18);
    mesh_instancing::use_generic(*p, g_texels.data(), g_texels.size());
    uint32_t vbo = ~0u, ibo = ~0u;
    for (size_t g = 0; g < g_group_mesh.size(); ++g) {
        const U mesh = g_group_mesh[g];
        const uint32_t pieces = *reinterpret_cast<const uint32_t*>(mesh + 0x10);
        const U list = *reinterpret_cast<const U*>(mesh + 8);
        for (uint32_t k = 0; k < pieces; ++k) {
            const U entry = list + U(k) * 0x48;
            if (*reinterpret_cast<const uint16_t*>(entry + 0x40)) continue;
            const U buffers = *reinterpret_cast<const U*>(*reinterpret_cast<const U*>(entry) + 8);
            const uint32_t v = *reinterpret_cast<const uint32_t*>(buffers + 0x60);
            const uint32_t x = *reinterpret_cast<const uint32_t*>(buffers + 0x64);
            if (v != vbo) {
                fn<BindBuffer_t>(g_bind_buffer)(0x8892, v);
                fn<AttribPointer_t>(g_attrib_pointer)(uint32_t(attr_pos), 3, 0x1406, 0, 0x1c, nullptr);
                fn<AttribPointer_t>(g_attrib_pointer)(uint32_t(attr_col), 4, 0x1401, 1, 0x1c, reinterpret_cast<const void*>(0xc));
                vbo = v;
            }
            if (x != ibo) {
                fn<BindBuffer_t>(g_bind_buffer)(0x8893, x);
                ibo = x;
            }
            mesh_instancing::draw_generic(*p, g_group_base[g], *reinterpret_cast<const int32_t*>(buffers + 0x5c), nullptr,
                                          int32_t(g_group_count[g]));
            ++g_inst_draws;
        }
    }
    mesh_instancing::done_generic(*p);
    g_inst_boxes += to - from;
    return true;
}

void flush(bool instanced = false)
{
    if (g_queue.empty()) return;
    const ULONGLONG now = GetTickCount64();
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    Key current{};
    bool open = false;
    U shader = 0;
    int32_t loc_matrix = 0, loc_colour = 0, attr_pos = 0, attr_col = 0;
    uint32_t vbo = ~0u, ibo = ~0u;
    for (size_t bi = 0; bi < g_queue.size(); ++bi) {
        const Box& b = g_queue[bi];
        if (instanced && g_instanced && (!open || b.key != current)) {
            // a whole run of this set-up at once
            size_t end = bi + 1;
            while (end < g_queue.size() && g_queue[end].key == b.key) ++end;
            if (open) teardown(shader);
            shader = b.key.editor + U(g_shader_off);
            float near_v, far_v;
            std::memcpy(&near_v, &b.key.near_bits, 4);
            std::memcpy(&far_v, &b.key.far_bits, 4);
            g_setup(shader, b.key.camera, uint8_t(b.key.flag), near_v, far_v);
            current = b.key;
            open = true;
            ++g_runs;
            vbo = ibo = ~0u;
            loc_matrix = location(shader, 0x28);
            loc_colour = location(shader, 0x30);
            attr_pos = location(shader, 0x10);
            attr_col = location(shader, 0x18);
            if (draw_run_instanced(bi, end, shader)) {
                bi = end - 1;
                continue;
            }
        }
        if (!open || b.key != current) {
            if (open) teardown(shader);
            shader = b.key.editor + U(g_shader_off);
            float near_v, far_v;
            std::memcpy(&near_v, &b.key.near_bits, 4);
            std::memcpy(&far_v, &b.key.far_bits, 4);
            g_setup(shader, b.key.camera, uint8_t(b.key.flag), near_v, far_v);
            if (g_dump) {
                g_dump = false;
                mesh_instancing::dump_program(*reinterpret_cast<const uint32_t*>(*reinterpret_cast<const U*>(shader + 8) + 0x50), "box");
            }
            loc_matrix = location(shader, 0x28);
            loc_colour = location(shader, 0x30);
            attr_pos = location(shader, 0x10);
            attr_col = location(shader, 0x18);
            vbo = ibo = ~0u;
            current = b.key;
            open = true;
            ++g_runs;
        }
        fn<UniformMatrix_t>(g_uniform_matrix)(loc_matrix, 1, 0, b.matrix);
        fn<Uniform4_t>(g_uniform4)(loc_colour, b.colour[0], b.colour[1], b.colour[2], b.colour[3]);
        const uint32_t pieces = *reinterpret_cast<const uint32_t*>(b.mesh + 0x10);
        const U list = *reinterpret_cast<const U*>(b.mesh + 8);
        for (uint32_t i = 0; i < pieces; ++i) {
            const U entry = list + U(i) * 0x48;
            if (*reinterpret_cast<const uint16_t*>(entry + 0x40)) continue;
            const U buffers = *reinterpret_cast<const U*>(*reinterpret_cast<const U*>(entry) + 8);
            const uint32_t v = *reinterpret_cast<const uint32_t*>(buffers + 0x60);
            const uint32_t x = *reinterpret_cast<const uint32_t*>(buffers + 0x64);
            if (v != vbo) {
                fn<BindBuffer_t>(g_bind_buffer)(0x8892, v);
                fn<AttribPointer_t>(g_attrib_pointer)(uint32_t(attr_pos), 3, 0x1406, 0, 0x1c, nullptr);
                fn<AttribPointer_t>(g_attrib_pointer)(uint32_t(attr_col), 4, 0x1401, 1, 0x1c, reinterpret_cast<const void*>(0xc));
                vbo = v;
            }
            if (x != ibo) {
                fn<BindBuffer_t>(g_bind_buffer)(0x8893, x);
                ibo = x;
            }
            fn<DrawElements_t>(g_draw_elements)(4, *reinterpret_cast<const int32_t*>(buffers + 0x5c), 0x1403, nullptr);
            ++g_draws;
        }
    }
    if (open) teardown(shader);
    QueryPerformanceCounter(&t1);
    const double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_freq.QuadPart);
    g_flush_ms += ms;
    g_flush_worst = std::max(g_flush_worst, ms);
    ++g_frames;
    g_boxes += g_queue.size();
    g_queue.clear();
    log_10s(now);
}

void stretch_hook(swml4::patch::Registers&)
{
    if (!g_queue.empty()) flush(); // never seen: anything queued is drawn before the depth clear
    const ULONGLONG now = GetTickCount64();
    g_stretch_open = batch_half(g_mode, now - g_t0, g_period_s);
    g_batch_frame = g_stretch_open; // the node loop follows in the same frame: the same half
    g_last_call_ms = now;
}
void flush_hook(swml4::patch::Registers&)
{
    flush(true); // the links and nodes: depth-tested, instanced when on
    g_stretch_open = false;
    g_links_open = g_link_ret && batch_half(g_mode, GetTickCount64() - g_t0, g_period_s);
}
void links_flush_hook(swml4::patch::Registers&)
{
    flush();
    g_links_open = false;
}

void push(U a1, U a3, U a4, U a5, U a6, U a7, U a8, U a9)
{
    Box b;
    b.key.editor = a1;
    b.key.camera = a3;
    b.key.flag = uint32_t(a7 & 0xff);
    b.key.near_bits = uint32_t(a8);
    b.key.far_bits = uint32_t(a9);
    b.mesh = **reinterpret_cast<const U* const*>(a4); // the box draw reads it the same way: **arg4
    to_float(reinterpret_cast<const double*>(a5), b.matrix);
    colour_floats(reinterpret_cast<const uint8_t*>(a6), b.colour, g_scale);
    g_queue.push_back(b);
    if (g_queue.size() >= 400000) flush(); // a bound; drawing early keeps the order
}

void __fastcall item_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U a8, U a9)
{
    const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if ((g_links_open && from_links(ret)) || (g_stretch_open && ret == g_link_ret && g_link_ret)) {
        ++g_link_boxes;
        push(a1, a3, a4, a5, a6, a7, a8, a9);
        return;
    }
    if (!from_loop(ret)) {
        if (!g_queue.empty()) flush(); // never happens with the code as checked; keeps the order if it does
        g_orig(a1, a2, a3, a4, a5, a6, a7, a8, a9);
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (g_queue.empty() && now - g_last_call_ms > 3) g_batch_frame = batch_half(g_mode, now - g_t0, g_period_s); // a new frame
    g_last_call_ms = now;
    if (!g_batch_frame) {
        ++g_immediate;
        g_orig(a1, a2, a3, a4, a5, a6, a7, a8, a9);
        log_10s(now);
        return;
    }
    push(a1, a3, a4, a5, a6, a7, a8, a9);
}

bool off(const char* why)
{
    swlog("logic batch: off, %s", why);
    return false;
}
} // namespace

bool install(int mode, int period_s)
{
    g_mode = std::clamp(mode, 0, 2);
    g_period_s = std::clamp(period_s, 5, 3600);
    if (!g_mode) {
        swlog("logic batch: off ([render] logic_batch=0)");
        return true;
    }
    const auto* item = game_ptr<const uint8_t*>(kItemDraw);
    const auto* piece = game_ptr<const uint8_t*>(kPieceDraw);
    g_setup = game_ptr<Setup_t>(kItemSetup);
    if (!item || !piece || !g_setup) return off("the box draw isn't known on this build");
    if (!all_bytes(item, 0x1c0, item_checks, sizeof item_checks / sizeof *item_checks) ||
        !all_bytes(piece, 0x108, piece_checks, sizeof piece_checks / sizeof *piece_checks))
        return off("the box draw differs from the supported version");
    const U item_va = reinterpret_cast<U>(item), piece_va = reinterpret_cast<U>(piece);
    if (call_target(item + item_setup_call, item_va + item_setup_call) != reinterpret_cast<U>(g_setup) ||
        call_target(item + item_piece_call, item_va + item_piece_call) != piece_va)
        return off("the box draw calls other functions than the supported version");
    if (call_target(item + item_convert_call, item_va + item_convert_call) != reinterpret_cast<U>(game_ptr<void*>(kToFloat)))
        return off("the box draw converts its matrix with another function than the supported version");
    std::memcpy(&g_scale, reinterpret_cast<const void*>(rip_slot_disp(item + item_scale, item_va + item_scale, 4)), 4);
    if (g_scale != 255.0f) return off("the box draw's colour scale isn't 255");
    std::memcpy(&g_shader_off, item + item_shader, 4);
    std::memcpy(&g_program_off, item + item_program, 4);
    if (g_program_off != g_shader_off + 8 || g_shader_off <= 0 || g_shader_off > 0x100000)
        return off("the editor's shader fields differ from the supported version");
    auto slot = [](const uint8_t* code, U va, int at) { return reinterpret_cast<void* const*>(rip_slot(code + at, va + at)); };
    g_disable_attrib = slot(item, item_va, item_disable_attrib);
    g_use_program = slot(item, item_va, item_use_program);
    g_uniform_matrix = slot(piece, piece_va, piece_matrix);
    g_uniform4 = slot(piece, piece_va, piece_colour);
    g_bind_buffer = slot(piece, piece_va, piece_bind);
    g_attrib_pointer = slot(piece, piece_va, piece_pointer);
    g_draw_elements = slot(piece, piece_va, piece_draw);
    for (void* const* s : {g_disable_attrib, g_use_program, g_uniform_matrix, g_uniform4, g_bind_buffer, g_attrib_pointer, g_draw_elements})
        if (!s) return off("the box draw's GL calls differ from the supported version");

    // the node loop: its tail (fill draw .. glDisable(GL_DEPTH_TEST)), and the other two box draws before it
    const uintptr_t tail = native_find_pattern(tail_pattern);
    if (!tail) return off("the logic view's node loop differs from the supported version");
    const auto* t = reinterpret_cast<const uint8_t*>(tail);
    const auto* ring = t + ring_site;
    const auto* third = t + third_site;
    if (call_target(t, tail) != item_va || call_target(ring, tail + ring_site) != item_va ||
        call_target(third, tail + third_site) != item_va)
        return off("the logic view's node loop calls other functions than the supported version");
    g_sites[0] = tail + 5;
    g_sites[1] = tail + ring_site + 5;
    g_sites[2] = tail + third_site + 5;
    QueryPerformanceFrequency(&g_freq);
    g_t0 = GetTickCount64();
    g_queue.reserve(32768);
    if (!hook_game(kItemDraw, reinterpret_cast<void*>(&item_detour), reinterpret_cast<void**>(&g_orig)))
        return off("could not hook the box draw");
    // the links region (optional: without it only the node boxes are batched)
    const uint8_t* region = t + tail_flush;
    const U region_va = tail + tail_flush;
    const char* links_off = nullptr;
    if (!pattern_at_through_hooks(region, link_region_pattern, link_region_size, nullptr)) {
        links_off = "the links region differs from the supported version";
    } else {
        const U link_va = call_target(region + link_call, region_va + link_call);
        const auto* link = reinterpret_cast<const uint8_t*>(link_va);
        if (!link_va || !pattern_at_through_hooks(link, link_draw_pattern, link_draw_size, nullptr) ||
            call_target(link + link_box_call, link_va + link_box_call) != item_va ||
            call_target(region + highlight_sites[0], region_va + highlight_sites[0]) != item_va ||
            call_target(region + highlight_sites[1], region_va + highlight_sites[1]) != item_va)
            links_off = "the link draw differs from the supported version";
        else {
            g_link_ret = link_va + link_box_call + 5;
            g_highlight_ret[0] = region_va + highlight_sites[0] + 5;
            g_highlight_ret[1] = region_va + highlight_sites[1] + 5;
        }
    }
    const uint8_t* stretch = region - logic_stretch_size;
    const char* stretch_off = nullptr;
    int seen_through = 0;
    if (links_off) stretch_off = "the link draw isn't verified";
    else if (!pattern_at_through_hooks(stretch, logic_stretch_pattern, logic_stretch_size, &seen_through) ||
             call_target(stretch + stretch_link_call, region_va - logic_stretch_size + stretch_link_call) + link_box_call + 5 != g_link_ret)
        stretch_off = "the links loop differs from the supported version";
    if (!swml4::patch::mid_hook(const_cast<uint8_t*>(t + tail_flush), flush_expected, sizeof flush_expected, &flush_hook)) {
        g_sites[0] = g_sites[1] = g_sites[2] = 0; // every box drawn the game's way again
        return off("could not patch the end of the node loop");
    }
    if (!links_off && !swml4::patch::mid_hook(const_cast<uint8_t*>(region + link_region_end), flush_expected, sizeof flush_expected, &links_flush_hook))
        links_off = "could not patch the end of the links region";
    if (!stretch_off && !swml4::patch::mid_hook(const_cast<uint8_t*>(stretch), stretch_expected, sizeof stretch_expected, &stretch_hook))
        stretch_off = "could not patch the depth clear before the links loop";
    if (stretch_off) swlog("logic batch: the links loop one by one, %s", stretch_off);
    else swlog("logic batch: the links loop queued from %p (%d other mods' mid-hooks in it)", reinterpret_cast<const void*>(stretch), seen_through);
    if (links_off) {
        g_link_ret = g_highlight_ret[0] = g_highlight_ret[1] = 0;
        swlog("logic batch: links one by one, %s", links_off);
    } else {
        swlog("logic batch: links and highlights queued too, drawn at %p", reinterpret_cast<const void*>(region + link_region_end));
    }
    swlog("logic batch: %s (node boxes queued at %p / %p / %p, drawn at %p; shader +0x%x)",
          g_mode == 2 ? "A/B" : "on", reinterpret_cast<void*>(tail + third_site), reinterpret_cast<void*>(tail + ring_site),
          reinterpret_cast<void*>(tail), reinterpret_cast<const void*>(t + tail_flush), g_shader_off);
    return true;
}

namespace {
bool install_part()
{
    g_dump = GetPrivateProfileIntW(L"render", L"logic_batch_dump", 0, settings_ini()) != 0;
    g_instanced = GetPrivateProfileIntW(L"render", L"logic_batch_instanced", GetPrivateProfileIntW(L"render", L"logic_view_speedups", 1, settings_ini()) != 0, settings_ini()) != 0;
    return install(int(GetPrivateProfileIntW(L"render", L"logic_batch", GetPrivateProfileIntW(L"render", L"logic_view_speedups", 1, settings_ini()) != 0, settings_ini())),
                   int(GetPrivateProfileIntW(L"render", L"logic_batch_period_s", 30, settings_ini())));
}
HookRegistrar reg{{"logic batch", /*needs_known_build=*/true, &install_part, HookSide::client}};
} // namespace

} // namespace logic_batch
