#include "game.h"
#include "hooks.h"
#include "log.h"
#include "seabed_query_select.h"
#include <windows.h>
#include <cstdint>

namespace seabed_query {
using Ptr = uintptr_t;
using Query = float(*)(double, double, Ptr);
using Cleanup = void(*)(Ptr);
using Destroy = void*(*)(Ptr, unsigned);
Query original_query = nullptr;
Cleanup original_cleanup = nullptr;
thread_local unsigned query_depth = 0;

template<class T> T& field(Ptr p, size_t off = 0) {
    return *reinterpret_cast<T*>(p + off);
}

float query_hook(double x, double z, Ptr modifiers) {
    ++query_depth;
    float result;
    __try { result = original_query(x, z, modifiers); }
    __finally { --query_depth; }
    return result;
}

void cleanup_hook(Ptr tile) {
    if (query_depth) {
        const auto data = field<Ptr>(tile);
        const auto count = field<uint32_t>(tile, 8);
        for (uint32_t i = 0; i < count; ++i) {
            auto& object = field<Ptr>(data + size_t(i) * 0x48, 0x40);
            if (object) {
                const auto owned = object;
                object = 0;
                const auto destroy = field<Destroy>(field<Ptr>(owned));
                destroy(owned, 1);
            }
        }
    }
    original_cleanup(tile);
}

// The audited build whose rows hold on the running game (seabed_query_select.h), 0 if none or reading faulted.
uint32_t matching_build() {
    __try {
        const auto* image = reinterpret_cast<const uint8_t*>(game_base());
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        if (!image || dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        return native::matching_build(image, nt->OptionalHeader.SizeOfImage, game_build());
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

bool install_hooks(uint32_t build, Ptr base) {
    const Ptr query = base + native::rva_of(build, native::Kind::query);
    const Ptr cleanup = base + native::rva_of(build, native::Kind::cleanup);
    // The cleanup hook is inert until a query enters its thread-local scope.
    return hook_address(cleanup, reinterpret_cast<void*>(&cleanup_hook), reinterpret_cast<void**>(&original_cleanup)) &&
        hook_address(query, reinterpret_cast<void*>(&query_hook), reinterpret_cast<void**>(&original_query));
}

bool install() {
    const uint32_t rows = matching_build();
    if (!rows) {
        swlog("seabed query: unavailable, the game's code differs from every audited version (build %08x)", game_build());
        game_code_missing("the seabed query's audited functions (seabed_query_bindings.h)");
        return false;
    }
    if (!install_hooks(rows, game_base())) return false;
    if (rows == game_build()) swlog("seabed query: temporary collision meshes released after height sampling");
    else swlog("seabed query: temporary collision meshes released after height sampling (build %08x runs the code audited on %08x)", game_build(), rows);
    return true;
}
HookRegistrar registration{{"seabed query memory", false, &install}};
}
