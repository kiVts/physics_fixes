// Render: the game's draws without the buffer binds that change nothing.
//
// Every mesh draw of the game (some 60 small functions: shadows, water, glass, people, props, ...) binds two buffers and
// unbinds them again after the draw. On a PC whose graphics driver has no processor to spare for a thread of its own each of
// these calls costs the render thread about 50 ns, thousands of times a frame. gl_binds.h has the rule for what can be left
// out and why nothing drawn changes.
//
// The game calls OpenGL through pointers it fetched from the driver at its start. This part puts its own functions into three
// of them (glBindBuffer, glVertexAttribPointer, glUseProgram), notes deleted buffers through a fourth (glDeleteBuffers), and
// into the game's import of glDrawElements. The places are read from the game's own mesh draw and mesh set-up, checked byte by
// byte; anything unexpected leaves all as it is. Only the thread that draws is served, all others go straight to the driver.
//
// Mods draw too, between the game's draws and with pointers of their own. All of SWML's put the buffers, the attributes' vertex array and
// the program back as OpenGL says they were, so what is known here stays true; gl_binds=3 asks OpenGL whether it is (at each end of a
// run and at some of the calls left out), says so when not, and switches this part off. The game binds its one vertex array at its start
// and never another.
//
// [render] gl_binds=1 (0 off, 2 = on and off in turns of gl_binds_period_s, for measuring).
#include "ab_turn.h"
#include "gl_binds.h"
#include "mesh_cache.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>

namespace {
using namespace mesh_cache;
using U = uint64_t;

constexpr uintptr_t kMeshDraw = 0x14067de50, kMeshSetup = 0x14067d540; // mesh_cache.cpp has the same two
constexpr const char* kGeometryClass = "mm_resource_geometry";
constexpr int kDeleteSlot = 2;
constexpr const char* kDeletes = "48 8D 51 60 B9 01 00 00 00 FF 15 ?? ?? ?? ?? 48 8D 56 64 B9 01 00 00 00 FF 15";
constexpr int kDeleteCall[2] = {9, 24};

using BindBuffer_t = void(__stdcall*)(uint32_t, uint32_t);
using AttribPointer_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void*);
using UseProgram_t = void(__stdcall*)(uint32_t);
using DrawElements_t = void(__stdcall*)(uint32_t, int32_t, uint32_t, const void*);
using DeleteBuffers_t = void(__stdcall*)(int32_t, const uint32_t*);

// One of the game's pointers: ours is in it while `real` is set.
template <class F> struct Slot {
    F* at = nullptr;
    F real = nullptr;
    F ours = nullptr;
    bool take()
    {
        const F now = *at;
        if (now == ours) return true;
        if (!now) return false; // the game hasn't fetched it yet
        real = now;
        DWORD old = 0;
        if (!VirtualProtect(at, sizeof(F), PAGE_READWRITE, &old)) return false;
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(at), reinterpret_cast<void*>(ours));
        VirtualProtect(at, sizeof(F), old, &old);
        return true;
    }
};
Slot<BindBuffer_t> g_bind;
Slot<AttribPointer_t> g_pointer;
Slot<UseProgram_t> g_use;
Slot<DrawElements_t> g_draw;
Slot<DeleteBuffers_t> g_delete;

struct Driver {
    void bind(uint32_t target, uint32_t buffer) const { g_bind.real(target, buffer); }
    void pointer(uint32_t i, int32_t size, uint32_t type, uint8_t norm, int32_t stride, const void* offset) const
    {
        g_pointer.real(i, size, type, norm, stride, offset);
    }
};
gl_binds::Run<Driver> g_run{Driver{}}; // the drawing thread's only
std::atomic<uint32_t> g_deleted{0};
DWORD g_thread = 0; // the thread that draws
bool g_on = false;  // changed between frames, by that thread
AbTurn g_turn{"gl_binds"};
ULONGLONG g_log_at = 0;
uint64_t g_frames = 0, g_deletes = 0;

// gl_binds=3: what OpenGL says.
struct Truth {
    void(__stdcall* get)(uint32_t, int32_t*) = nullptr;
    void(__stdcall* attribute_get)(uint32_t, uint32_t, int32_t*) = nullptr;
    void(__stdcall* attribute_pointer)(uint32_t, uint32_t, void**) = nullptr;
    bool find()
    {
        const HMODULE gl = GetModuleHandleW(L"opengl32.dll");
        if (!gl) return false;
        const auto proc = reinterpret_cast<PROC(__stdcall*)(const char*)>(GetProcAddress(gl, "wglGetProcAddress"));
        get = reinterpret_cast<decltype(get)>(GetProcAddress(gl, "glGetIntegerv"));
        if (!proc || !get) return false;
        attribute_get = reinterpret_cast<decltype(attribute_get)>(proc("glGetVertexAttribiv"));
        attribute_pointer = reinterpret_cast<decltype(attribute_pointer)>(proc("glGetVertexAttribPointerv"));
        return attribute_get && attribute_pointer;
    }
    uint32_t number(uint32_t what) const
    {
        int32_t v = 0;
        get(what, &v);
        return uint32_t(v);
    }
    uint32_t bound(int k) const { return number(k ? 0x8895 : 0x8894); } // the two buffers' ..._BINDING
    uint32_t vertex_array() const { return number(0x85B5); }
    gl_binds::Pointer attribute(uint32_t i) const
    {
        const auto of = [&](uint32_t what) {
            int32_t v = 0;
            attribute_get(i, what, &v);
            return v;
        };
        void* offset = nullptr;
        attribute_pointer(i, 0x8645, &offset);
        return {uint32_t(of(0x889F)), of(0x8623), uint32_t(of(0x8625)), of(0x8624), offset, uint8_t(of(0x886A))};
    }
};
bool g_check = false;
Truth g_truth;
uint32_t g_vertex_array = 0;
uint64_t g_checks = 0, g_checks_skipped = 0, g_wrong = 0;

bool mine() { return g_on && GetCurrentThreadId() == g_thread; }

void check_now()
{
    ++g_checks;
    const int wrong = g_run.wrong(g_truth, g_deleted.load(std::memory_order_acquire));
    const uint32_t array = g_truth.vertex_array();
    if (!wrong && array == g_vertex_array) return;
    if (!g_wrong++)
        swlog("gl binds: CHECK: after %llu checks %s %d isn't what it was thought to be (vertex array %u, first %u); off from the next frame on",
              static_cast<unsigned long long>(g_checks), wrong ? wrong < 3 ? "buffer" : "attribute" : "the vertex array", wrong < 3 ? wrong : wrong - 3,
              array, g_vertex_array);
    g_run.forget();
}
void check_some(uint64_t left_out) // of the calls left out
{
    if (left_out && ++g_checks_skipped % 61 == 0) check_now();
}

void __stdcall bind_ours(uint32_t target, uint32_t buffer)
{
    if (mine()) {
        const uint64_t before = g_run.n.binds_left_out;
        g_run.bind(target, buffer, g_deleted.load(std::memory_order_acquire));
        if (g_check) check_some(g_run.n.binds_left_out - before);
    }
    else g_bind.real(target, buffer);
}
void __stdcall pointer_ours(uint32_t i, int32_t size, uint32_t type, uint8_t norm, int32_t stride, const void* offset)
{
    if (mine()) {
        const uint64_t before = g_run.n.pointers_left_out;
        g_run.pointer(i, size, type, norm, stride, offset, g_deleted.load(std::memory_order_acquire));
        if (g_check) check_some(g_run.n.pointers_left_out - before);
    }
    else g_pointer.real(i, size, type, norm, stride, offset);
}
void __stdcall use_ours(uint32_t program)
{
    if (mine()) {
        if (g_check) check_now();
        g_run.end();
    }
    g_use.real(program);
}
void __stdcall draw_ours(uint32_t mode, int32_t count, uint32_t type, const void* first)
{
    if (mine()) g_run.before_indexed_draw();
    g_draw.real(mode, count, type, first);
}
void __stdcall delete_ours(int32_t n, const uint32_t* buffers)
{
    g_delete.real(n, buffers);
    g_deleted.fetch_add(1, std::memory_order_acq_rel); // from here on a name can come back
    InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&g_deletes));
}

void log_5s(ULONGLONG now)
{
    if (!g_log_at) g_log_at = now;
    if (now - g_log_at < 5000 || !g_frames) return;
    const auto& n = g_run.n;
    const double f = double(g_frames);
    if (g_turn.mode == 2 || g_check || now - g_log_at >= 60000) {
        swlog("gl binds 5s: a frame: %.0f indexed draws, %.0f binds (%.0f left out), %.0f unbinds (%.0f done), %.0f attribute "
              "pointers (%.0f left out), %.0f programs, %.1f buffers deleted",
              n.draws / f, n.binds / f, n.binds_left_out / f, n.unbinds / f,
              n.unbinds_done / f, n.pointers / f, n.pointers_left_out / f, n.runs / f, g_deletes / f);
        if (g_check)
            swlog("gl binds 5s: check: %llu times compared with OpenGL's own state, %llu times different", static_cast<unsigned long long>(g_checks),
                  static_cast<unsigned long long>(g_wrong));
        g_run.n = {};
        g_frames = g_deletes = 0;
        g_log_at = now;
    }
}

// Between two frames, on the drawing thread.
void on_frame(double, void*)
{
    const ULONGLONG now = GetTickCount64();
    if (g_on) {
        if (g_check) check_now();
        g_run.end();
    }
    if (g_check && g_wrong) g_turn.mode = 0;
    const DWORD thread = GetCurrentThreadId();
    if (thread != g_thread) {
        g_on = false;
        g_thread = thread;
    }
    // delete first: binds are left out only while deleted buffers are noted. The game may fetch its pointers again.
    const bool ready = g_delete.take() && g_bind.take() && g_pointer.take() && g_use.take() && g_draw.take();
    if (g_check && ready && !g_truth.get) {
        if (g_truth.find()) g_vertex_array = g_truth.vertex_array();
        else g_check = false, swlog("gl binds: no check, OpenGL can't be asked");
    }
    const bool on = ready && g_turn.on(now);
    if (on != g_on) g_run.forget();
    g_on = on;
    ++g_frames;
    log_5s(now);
}

template <class F> void place(Slot<F>& s, const uint8_t* code, int call, F ours)
{
    s.at = reinterpret_cast<F*>(rip_slot(code + call, reinterpret_cast<U>(code) + call, 2));
    s.ours = ours;
}

bool off(const char* why)
{
    swlog("gl binds: off, %s", why);
    return true;
}

bool install()
{
    g_turn.read(L"render", L"gl_binds", L"gl_binds_period_s", 1);
    g_check = GetPrivateProfileIntW(L"render", L"gl_binds", 1, settings_ini()) == 3;
    if (g_check) g_turn.mode = 1;
    if (!g_turn.mode) return off("in settings.ini");
    const auto* mesh = game_ptr<const uint8_t*>(kMeshDraw);
    const auto* setup = game_ptr<const uint8_t*>(kMeshSetup);
    const auto* geometry = reinterpret_cast<const uint8_t* const*>(native_find_vtable(kGeometryClass));
    if (!mesh || !setup || !geometry) return off("the mesh draw, its set-up or the geometry class isn't known on this build");
    size_t at = 0;
    if (!all_bytes(mesh, 0x362, mesh_checks, sizeof mesh_checks / sizeof *mesh_checks)) return off("the mesh draw differs from the supported version");
    if (pattern_all(setup, setup_size, setup_pattern, &at, 1) != 1 || at) return off("the mesh set-up differs from the supported version");
    constexpr const char* use_program = "8B 4F 50 FF 15";
    if (pattern_all(setup, 64, use_program, &at, 1) != 1) return off("the mesh set-up doesn't set its program as expected");
    const int use_call = int(at) + 3;
    const uint8_t* deletes = geometry[kDeleteSlot];
    if (pattern_all(deletes, 0x60, kDeletes, &at, 1) != 1) return off("the geometry's end doesn't delete its two buffers as expected");
    deletes += at;
    place(g_bind, mesh, mesh_bind, &bind_ours);
    place(g_pointer, mesh, mesh_pointer, &pointer_ours);
    place(g_draw, mesh, mesh_draw, &draw_ours);
    place(g_use, setup, use_call, &use_ours);
    place(g_delete, deletes, kDeleteCall[0], &delete_ours);
    if (rip_slot(deletes + kDeleteCall[1], reinterpret_cast<U>(deletes) + kDeleteCall[1], 2) != reinterpret_cast<U>(g_delete.at))
        return off("the geometry's end calls two different functions for its two buffers");
    swml()->on_frame(swml_self(), &on_frame, nullptr);
    swlog("gl binds: %s; from the first frame on, binds and attribute pointers that change nothing stay with us", g_turn.state());
    return true;
}

HookRegistrar reg{{"gl binds", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

// Another part of this mod changed buffer binds through pointers of its own (mesh_instancing.cpp).
void gl_binds_touched()
{
    if (!mine()) return;
    if (g_check) check_now();
    g_run.end();
}
