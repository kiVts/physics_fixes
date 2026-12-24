#include "mesh_pairs.h"
#include "bullet_rtti.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"

#include <windows.h>

namespace {

constexpr uintptr_t kIntegrate = 0x140136210;
constexpr int kLookEvery = 30, kMostPerStep = 2000;

using Integrate_t = void(__fastcall*)(void* world, double dt);
Integrate_t g_integrate = nullptr;
mesh_pairs::Filter g_filter;
enum class State { looking, on, off };
State g_state = State::looking;
bool g_installed = false;
const void* g_cleaning = nullptr; // the list pairs are still being taken out of
int g_wait = 0, g_out = 0;

// Physics thread, in each sub-step after the collisions.
void step_raw(uint8_t* world)
{
    using namespace mesh_pairs;
    uint8_t* cache = cache_of(world, g_filter.classes);
    if (!cache) return;
    auto& slot = *reinterpret_cast<const void**>(cache + kCacheFilter);
    if (slot != &g_filter) {
        if (g_state == State::looking) {
            if (g_wait-- > 0) return;
            g_wait = kLookEvery;
            const Seen seen = look(cache, at<const uint8_t*>(world, kWorldDispatcher), g_filter.classes);
            if (seen == Seen::no_pair) return;
            g_state = seen == Seen::nothing ? State::on : State::off;
            if (g_state == State::off) {
                swlog("mesh pairs: this game's Bullet doesn't say that it does nothing with two triangle meshes; their pairs stay");
                return;
            }
        }
        if (slot && slot != g_filter.next.load(std::memory_order_relaxed)) {
            swlog("mesh pairs: the pair cache has another overlap filter (%p); off", slot);
            g_state = State::off;
            return;
        }
        slot = &g_filter;
        g_cleaning = cache;
        g_out = 0;
    }
    if (g_cleaning != cache) return;
    const int before = at<int>(cache, kCacheCount);
    const int out = take_out(cache, at<void*>(world, kWorldDispatcher), g_filter.classes, kMostPerStep);
    if (out > 0) {
        g_out += out;
        return;
    }
    g_cleaning = nullptr;
    if (out < 0)
        swlog("mesh pairs: a pair wasn't taken out as expected; the ones left stay, new ones aren't made");
    else
        swlog("mesh pairs: %d pairs of two triangle meshes taken out of the collision list, %d pairs left; no new ones are made", g_out, before);
}

void __fastcall integrate_detour(void* world, double dt)
{
    if (g_state != State::off) {
        __try {
            step_raw(static_cast<uint8_t*>(world));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_state = State::off;
            swlog("mesh pairs: the collision list couldn't be read; off");
        }
    }
    g_integrate(world, dt);
}

bool install()
{
    if (!GetPrivateProfileIntW(L"broadphase", L"skip_mesh_pairs", 1, settings_ini())) {
        swlog("mesh pairs: off in settings.ini");
        return true;
    }
    mesh_pairs::Classes& c = g_filter.classes;
    c.broadphase = native_find_vtable("btDbvtBroadphase");
    c.cache = native_find_vtable("btHashedOverlappingPairCache");
    c.mesh_shape = native_find_vtable("btBvhTriangleMeshShape");
    c.dispatcher = native_find_vtable("btCollisionDispatcher");
    c.makes_nothing = native_find_vtable("CreateFunc@btEmptyAlgorithm");
    if (!c.all()) {
        game_code_missing("Bullet's pair cache, mesh shape, dispatcher or empty algorithm (mesh pairs)");
        return true;
    }
    if (!hook_bullet(kIntegrate, "btDiscreteDynamicsWorld", 35, reinterpret_cast<void*>(&integrate_detour), reinterpret_cast<void**>(&g_integrate)))
        return false;
    g_installed = true;
    swlog("mesh pairs: ready; pairs of two triangle meshes are left out once the running game's table of algorithms has nothing for them");
    return true;
}

HookRegistrar reg{{"mesh pairs", /*needs_known_build=*/false, &install}};

} // namespace

mesh_pairs::Filter* mesh_pairs::filter() { return g_installed ? &g_filter : nullptr; }
