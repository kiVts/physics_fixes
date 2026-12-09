#pragma once

#include "overlay_build_shapes.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace overlay_build {

struct Image {
    const uint8_t* at = nullptr;
    uintptr_t pref = 0;
    uint32_t size = 0;
    uint32_t text_rva = 0, text_size = 0, rdata_rva = 0, rdata_size = 0;
};

inline uint32_t rd32(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
inline uint64_t rd64(const uint8_t* p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

// From the PE headers at `at` (a loaded or mapped image).
inline bool image_of(const uint8_t* at, uintptr_t pref, Image& img)
{
    if (!at || at[0] != 'M' || at[1] != 'Z') return false;
    const uint32_t pe = rd32(at + 0x3c);
    if (pe > 0x1000 || rd32(at + pe) != 0x4550) return false;
    const uint16_t nsec = static_cast<uint16_t>(at[pe + 6] | at[pe + 7] << 8);
    const uint16_t opt_size = static_cast<uint16_t>(at[pe + 20] | at[pe + 21] << 8);
    const uint8_t* opt = at + pe + 24;
    img.at = at;
    img.pref = pref;
    img.size = rd32(opt + 56);
    const uint8_t* sec = opt + opt_size;
    for (uint16_t i = 0; i < nsec; i++, sec += 40) {
        char name[9] = {};
        memcpy(name, sec, 8);
        const uint32_t vsize = rd32(sec + 8), va = rd32(sec + 12);
        if (!strcmp(name, ".text")) img.text_rva = va, img.text_size = vsize;
        if (!strcmp(name, ".rdata")) img.rdata_rva = va, img.rdata_size = vsize;
    }
    return img.size && img.text_size && img.rdata_size;
}

inline bool in_text(const Image& img, uint64_t rva, uint64_t len)
{
    return rva >= img.text_rva && rva + len <= uint64_t(img.text_rva) + img.text_size;
}

// --- shapes -----------------------------------------------------------------------------------------------------
inline uint64_t masked_hash(const uint8_t* p, const Fn& f)
{
    const uint32_t head = f.size >= kHeadMin ? kHead : 0;
    uint64_t h = 14695981039346656037ull;
    size_t k = 0;
    for (uint32_t i = 0; i < f.size; i++) {
        while (k < f.num_fields && f.fields[k] + 4u <= i) k++;
        const bool masked = i < head || (k < f.num_fields && i >= f.fields[k]);
        h = (h ^ (masked ? 0 : p[i])) * 1099511628211ull;
    }
    return h;
}

inline std::vector<uint32_t> component_vtables(const Image& img)
{
    static const char kBase[] = "c_scene_vehicle_component_base@@";
    std::vector<uint32_t> out;
    const uint8_t* rdata = img.at + img.rdata_rva;
    const uint64_t lo = img.pref + img.rdata_rva, hi = lo + img.rdata_size;
    auto rva_ok = [&](uint64_t rva, uint64_t len) { return rva + len <= img.size; };
    for (uint32_t i = 0; i + 16 <= img.rdata_size; i += 8) {
        const uint64_t col = rd64(rdata + i);
        if (col < lo || col > hi - 24) continue;
        const uint8_t* c = img.at + (col - img.pref);
        if (rd32(c) != 1 || rd32(c + 4) != 0 || img.pref + rd32(c + 20) != col) continue;
        const uint32_t chd = rd32(c + 16);
        if (!rva_ok(chd, 16)) continue;
        const uint32_t count = rd32(img.at + chd + 8), arr = rd32(img.at + chd + 12);
        if (!count || count > 64 || !rva_ok(arr, uint64_t(count) * 4)) continue;
        bool component = false;
        for (uint32_t k = 0; k < count && !component; k++) {
            const uint32_t bcd = rd32(img.at + arr + 4 * k);
            if (!rva_ok(bcd, 4)) break;
            const uint32_t td = rd32(img.at + bcd);
            if (!rva_ok(td, 16 + 4 + sizeof(kBase))) break;
            const char* name = reinterpret_cast<const char*>(img.at + td + 16);
            component = name[0] == '.' && name[1] == '?' && name[2] == 'A' && (name[3] == 'V' || name[3] == 'U') &&
                        !memcmp(name + 4, kBase, sizeof(kBase));
        }
        if (component) out.push_back(img.rdata_rva + i + 8);
    }
    return out;
}

struct Result {
    bool ok = false;
    size_t functions = 0, vtables = 0;
    const char* failed = nullptr; // the function (original-build name) whose code differs, or what else went wrong
    uint32_t failed_rva = 0;
};

class Checker {
public:
    explicit Checker(const Image& img) : img_(img) {}

    // The code at rva is one of the group's variants, and so is everything it calls.
    bool group(uint16_t g, uint32_t rva)
    {
        for (const auto& s : seen_)
            if (s.first == g && s.second == rva) return true;
        seen_.push_back({g, rva});
        for (uint16_t v = kGroupStart[g]; v < kGroupStart[g + 1]; v++) {
            const Fn& f = kFns[v];
            if (!in_text(img_, rva, f.size) || masked_hash(img_.at + rva, f) != f.hash) continue;
            for (uint16_t e = 0; e < f.num_edges; e++) {
                const Edge& ed = f.edges[e];
                int64_t target;
                if (ed.kind == 0) {
                    int32_t rel;
                    memcpy(&rel, img_.at + rva + ed.at, 4);
                    target = int64_t(rva) + ed.at + 4 + rel;
                } else {
                    target = int64_t(rva) + ed.at;
                }
                if (target < 0 || !group(ed.callee, static_cast<uint32_t>(target))) return false;
            }
            return true;
        }
        if (!r_.failed) {
            r_.failed = kFns[kGroupStart[g]].name;
            r_.failed_rva = rva;
        }
        return false;
    }

    // Some group of the slot's list matches the code at rva.
    bool slot(int s, uint32_t rva)
    {
        for (const SlotGroups& sg : kSlotGroups) {
            if (sg.slot != s) continue;
            const char* failed = r_.failed;
            for (size_t i = 0; i < sg.n; i++) {
                const size_t mark = seen_.size();
                if (group(sg.groups[i], rva)) {
                    r_.failed = failed;
                    return true;
                }
                seen_.resize(mark);
                r_.failed = failed;
            }
        }
        if (!r_.failed) {
            r_.failed = "a component vtable slot";
            r_.failed_rva = rva;
        }
        return false;
    }

    Result run(uint32_t root_rva)
    {
        r_ = Result{};
        seen_.clear();
        if (!group(kRoot, root_rva)) return r_;
        const std::vector<uint32_t> tables = component_vtables(img_);
        r_.vtables = tables.size();
        if (tables.empty()) {
            r_.failed = "the component vtables (none found)";
            return r_;
        }
        for (uint32_t t : tables)
            for (const SlotGroups& sg : kSlotGroups) {
                if (uint64_t(t) + 8u * (sg.slot + 1) > img_.size) return r_;
                const uint64_t fn = rd64(img_.at + t + 8u * sg.slot);
                if (fn < img_.pref || fn - img_.pref >= img_.size || !slot(sg.slot, static_cast<uint32_t>(fn - img_.pref))) {
                    if (!r_.failed) r_.failed = "a component vtable slot", r_.failed_rva = static_cast<uint32_t>(fn - img_.pref);
                    return r_;
                }
            }
        r_.ok = true;
        r_.functions = seen_.size();
        return r_;
    }

private:
    const Image& img_;
    std::vector<std::pair<uint16_t, uint32_t>> seen_;
    Result r_;
};

struct Ring {
    void* data;
    uint32_t cap, first, count, pad;
};
static_assert(sizeof(Ring) == 0x18, "ring");
constexpr size_t kScratchRing = 0x10;

inline bool ring_empty(const Ring& r) { return !r.data && !r.cap && !r.first && !r.count; }

inline void box_of(const int32_t cell[3], int32_t box[6])
{
    for (int i = 0; i < 3; i++) {
        box[i] = cell[i];
        box[3 + i] = cell[i] + 16;
    }
}

struct Prepared {
    int32_t box[6];
    Ring ring;       // the build's result (owned until handed over or freed)
    bool built = false;
    bool used = false;
};

// The build call the serial rebuild makes: true = take p's result (the caller's scratch ring is empty, the box is the
// one p was built for).
inline bool can_hand_over(const Prepared& p, const int32_t* box, const Ring& scratch)
{
    return p.built && !p.used && ring_empty(scratch) && !memcmp(p.box, box, sizeof(p.box));
}

} // namespace overlay_build
