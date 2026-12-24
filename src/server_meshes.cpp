
#include "server_meshes.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstring>

namespace {
using namespace server_meshes;

constexpr uintptr_t kUpload = 0x140470b90; // (record, resource manager, mesh)
constexpr uintptr_t kCreate = 0x14020bec0; // (resource manager, geometry): nothing when it has its object already
constexpr uintptr_t kQuads[] = {0x140300ef0, 0x1402f9870}; // (owner, resource manager): a geometry object and its first content, nothing else
constexpr uint32_t kQuadsAt[] = {0x20, 0x18};              // the geometry in its owner
constexpr uint32_t kCompared = 64, kComparedVertices = 2048;

using Upload_t = void (*)(Record*, void*, const Mesh*);
using Create_t = void (*)(void*, Geometry*);
using Quads_t = void (*)(uint8_t*, void*);
Upload_t g_orig = nullptr;
Quads_t g_quads_orig[2] = {};
Create_t g_create = nullptr;
std::atomic<bool> g_on{true};
uint32_t g_compare = kCompared;
std::atomic<uint32_t> g_compared{0};
std::atomic<uint64_t> g_meshes{0}, g_quads{0}, g_bytes{0}, g_next_log{0};

void log_30s()
{
    const uint64_t now = GetTickCount64();
    uint64_t due = g_next_log.load(std::memory_order_relaxed);
    if (now < due || !g_next_log.compare_exchange_strong(due, now + 30000)) return;
    if (!due) return; // the first call: nothing counted yet
    swlog("server meshes 30s: %llu not copied for a renderer, %.1f MB, and %llu empty drawing buffers not made; %u compared equal with the game's",
          static_cast<unsigned long long>(g_meshes.exchange(0)), double(g_bytes.exchange(0)) / 1048576.0, static_cast<unsigned long long>(g_quads.exchange(0)), g_compared.load());
}

void upload_detour(Record* record, void* manager, const Mesh* mesh)
{
    if (!g_on.load(std::memory_order_relaxed)) return g_orig(record, manager, mesh);
    const uint64_t bytes = keep_record(*record, *mesh, [&](Geometry& g) { g_create(manager, &g); });
    g_meshes.fetch_add(1, std::memory_order_relaxed), g_bytes.fetch_add(bytes, std::memory_order_relaxed);
    log_30s();
    if (!bytes || g_compared.load(std::memory_order_relaxed) >= g_compare || (g_compare <= kCompared && mesh->vertices[0].count > kComparedVertices)) return;
    const Record ours = *record;
    g_orig(record, manager, mesh);
    if (!memcmp(&ours, record, sizeof ours)) return void(g_compared.fetch_add(1));
    g_on = false;
    swlog("server meshes: a mesh's record DIFFERS from the game's (%u vertices): off", mesh->vertices[0].count);
}

template <int K> void quads_detour(uint8_t* owner, void* manager)
{
    if (!g_on.load(std::memory_order_relaxed)) return g_quads_orig[K](owner, manager);
    g_create(manager, reinterpret_cast<Geometry*>(owner + kQuadsAt[K]));
    g_quads.fetch_add(1, std::memory_order_relaxed);
}

bool install()
{
    if (!GetPrivateProfileIntW(L"render", L"server_meshes", 1, settings_ini())) {
        swlog("server meshes: off in settings.ini (copied as the game does)");
        return true;
    }
    g_compare = GetPrivateProfileIntW(L"render", L"server_meshes_compare", kCompared, settings_ini());
    g_create = reinterpret_cast<Create_t>(game_live(kCreate));
    const uintptr_t upload = game_live(kUpload), quads[] = {game_live(kQuads[0]), game_live(kQuads[1])};
    if (!g_create || !upload || !quads[0] || !quads[1]) {
        game_code_missing("the hand-over of a body's mesh to the renderer (FUN_140470b90)");
        return false;
    }
    if (!hook_address(upload, reinterpret_cast<void*>(&upload_detour), reinterpret_cast<void**>(&g_orig))) return false;
    if (!hook_address(quads[0], reinterpret_cast<void*>(&quads_detour<0>), reinterpret_cast<void**>(&g_quads_orig[0])) ||
        !hook_address(quads[1], reinterpret_cast<void*>(&quads_detour<1>), reinterpret_cast<void**>(&g_quads_orig[1])))
        return false;
    swlog("server meshes: not copied (nothing on a server draws them)");
    return true;
}

HookRegistrar reg{{"meshes for no renderer (server)", /*needs_known_build=*/true, &install, HookSide::server}};

} // namespace
