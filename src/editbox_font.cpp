
#include "editbox_font.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "resolve.h"

namespace {

size_t image_size()
{
    const uintptr_t base = game_base();
    if (!base) return 0;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

void** stub_for(uintptr_t target, int32_t font, bool float_result, uint8_t** code)
{
    uint8_t* p = swml4::patch::allocate_near(target, editbox_font::kStubSize);
    if (!p) return nullptr;
    editbox_font::write_stub(p, font, float_result);
    FlushInstructionCache(GetCurrentProcess(), p, editbox_font::kStubSize);
    *code = p;
    return reinterpret_cast<void**>(p + editbox_font::kSlotAt);
}

bool install()
{
    const uintptr_t table = native_find_vtable("mm_ui_element_editbox");
    if (!table) {
        game_code_missing("text box vtable (mm_ui_element_editbox)");
        return false;
    }
    const editbox_font::Sites s = editbox_font::find(table, game_base(), image_size());
    if (!s.measures) {
        swlog("text box font guard: not needed on this build (the text box init calls nothing, so it measures no text)");
        return true;
    }
    if (s.game_checks) {
        swlog("text box font guard: not needed on this build (the game checks the text box font itself)");
        return true;
    }
    if (!s.update) {
        game_code_missing(s.missing);
        return false;
    }
    // Another mod or tool may already have changed these functions (its own fix, or anything else): then this one
    // stays out of the way. Patched outside SWML: the live code differs from the exe on disk. Through SWML: the
    // loader's yielding hooks below step aside, now or when that mod hooks later.
    if (!game_code_unpatched(s.update, 16) || !game_code_unpatched(s.helper, 16)) {
        swlog("text box font guard: off, something else already changed the text box code it would guard");
        return true;
    }
    uint8_t *update_stub = nullptr, *helper_stub = nullptr;
    void** update_next = stub_for(s.update, s.font, false, &update_stub);
    void** helper_next = stub_for(s.helper, s.font, true, &helper_stub);
    if (!update_next || !helper_next) {
        swlog("text box font guard: no memory for its stubs");
        return false;
    }
    // each trampoline goes into its stub's slot; hooks are enabled only after every mod initialised
    const HookYield u = hook_address_yielding(s.update, update_stub, update_next);
    if (u != HookYield::hooked) {
        if (u == HookYield::stepped_aside) swlog("text box font guard: off, another mod already changes the text box code");
        return u == HookYield::stepped_aside;
    }
    const HookYield h = hook_address_yielding(s.helper, helper_stub, helper_next);
    if (h != HookYield::hooked) {
        unhook_address(s.update); // both or neither
        if (h == HookYield::stepped_aside) swlog("text box font guard: off, another mod already changes the text box code");
        return h == HookYield::stepped_aside;
    }
    swlog("text box font guard: on (update +%llx, width helper +%llx, font at +%x): text boxes without a font skip "
          "measuring text; it steps aside if another mod changes the same code", static_cast<unsigned long long>(s.update - game_base()),
          static_cast<unsigned long long>(s.helper - game_base()), s.font);
    return true;
}

// Only a dedicated server has text boxes without a font; the client is left exactly as the game made it.
HookRegistrar reg{{"text box font guard (dedicated server)", /*needs_known_build=*/false, &install, HookSide::server}};

} // namespace
