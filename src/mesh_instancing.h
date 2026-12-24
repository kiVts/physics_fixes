#pragma once
// Scene mesh instancing (render part, mesh_instancing.cpp): pure parts, separate for mesh_instancing_test.
//
// The scene draw's first mesh loop draws every item with the game's "opaque" program one by one: per item three world
// matrices, three override colours, three flags and the light factor as uniforms, then glDrawElements. A big vehicle is
// a few hundred distinct meshes drawn tens of thousands of times. Here the loop's items are queued and drawn per mesh
// with glDrawElementsInstanced through a copy of the game's own program whose vertex shader reads those per-item values
// from a buffer texture instead of uniforms (the rest of its source unchanged; the game's fragment shader object
// itself is attached).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace mesh_instancing {

struct Name {
    const char* name;
    const char* type;
};
inline constexpr Name kPerItem[] = {
    {"mat_world", "mat4"},           {"mat_world_prev", "mat4"},   {"mat_world_next", "mat4"},
    {"override_color_1", "vec4"},    {"override_color_2", "vec4"}, {"override_color_3", "vec4"},
    {"is_preview", "int"},           {"is_force_color", "int"},    {"is_disable_color_replace", "int"},
};
inline constexpr int kPerItemField = 0x40; // shader object field of the first one, 8 bytes apart
// The run's uniforms (set once by the set-up) and the per-item fragment uniform (the light factor).
inline constexpr Name kRun[] = {{"mat_view_proj", "mat4"}, {"mat_view_proj_prev", "mat4"}, {"mat_view_proj_next", "mat4"}};
inline constexpr int kRunField = 0x28;
inline constexpr const char* kLight = "light_factor";
inline constexpr int kLightField = 0x88;
inline constexpr const char* kAttributes[] = {"vertex_position_in", "vertex_color_in", "vertex_normal_in"};
inline constexpr int kAttributeField = 0x10;

inline constexpr int kTexelsPerInstance = 5; // world matrix (4 columns) + (palette entry, flags, prev, next)

// The game's vertex shader source -> the instanced one. Every per-item uniform must be declared exactly once as
// "uniform TYPE NAME;", the source must start with a #version line, have one "void main()" and no "swml_" names.
// Each declaration loses its "uniform " (a plain global), swml_load() assigns them from the buffer texture at the top
// of main(). Nothing else in the source changes.
inline bool instanced_vs(const std::string& src, std::string& out, const char** why)
{
    auto fail = [&](const char* w) {
        if (why) *why = w;
        return false;
    };
    if (src.find("swml_") != std::string::npos) return fail("the game's vertex shader already names swml_");
    if (src.rfind("#version ", 0) != 0) return fail("the game's vertex shader doesn't start with #version");
    std::string s = src;
    for (const Name& n : kPerItem) {
        const std::string decl = std::string("uniform ") + n.type + " " + n.name + ";";
        const size_t at = s.find(decl);
        if (at == std::string::npos || s.find(decl, at + 1) != std::string::npos)
            return fail("a per-item uniform isn't declared exactly once as the supported version declares it");
        if (at && s[at - 1] != '\n') return fail("a per-item uniform declaration doesn't start its line");
        s.erase(at, 8); // "uniform "
    }
    const char* main_sig = "void main()";
    const size_t m = s.find(main_sig);
    if (m == std::string::npos || s.find(main_sig, m + 1) != std::string::npos) return fail("the vertex shader's main() isn't found once");
    const size_t brace = s.find('{', m);
    if (brace == std::string::npos) return fail("the vertex shader's main() has no body");
    for (size_t k = m + std::strlen(main_sig); k < brace; ++k)
        if (s[k] != ' ' && s[k] != '\t' && s[k] != '\r' && s[k] != '\n') return fail("unexpected text between main() and its body");
    s.insert(brace + 1, "\n\tswml_load();");
    s.insert(m,
             "void swml_load()\n"
             "{\n"
             "\tint i = (swml_base + gl_InstanceID) * 5;\n"
             "\tmat_world = mat4(texelFetch(swml_instances, i), texelFetch(swml_instances, i + 1), texelFetch(swml_instances, i + 2), texelFetch(swml_instances, i + 3));\n"
             "\tvec4 x = texelFetch(swml_instances, i + 4);\n"
             "\tint p = swml_palette + int(x.x) * 3;\n"
             "\toverride_color_1 = texelFetch(swml_instances, p);\n"
             "\toverride_color_2 = texelFetch(swml_instances, p + 1);\n"
             "\toverride_color_3 = texelFetch(swml_instances, p + 2);\n"
             "\tint f = int(x.y);\n"
             "\tis_preview = f & 255;\n"
             "\tis_force_color = (f >> 8) & 255;\n"
             "\tis_disable_color_replace = (f >> 16) & 255;\n"
             "\tint a = swml_matrices + int(x.z) * 4;\n"
             "\tint b = swml_matrices + int(x.w) * 4;\n"
             "\tmat_world_prev = x.z < 0.0 ? mat_world : mat4(texelFetch(swml_instances, a), texelFetch(swml_instances, a + 1), texelFetch(swml_instances, a + 2), texelFetch(swml_instances, a + 3));\n"
             "\tmat_world_next = x.w < 0.0 ? mat_world : mat4(texelFetch(swml_instances, b), texelFetch(swml_instances, b + 1), texelFetch(swml_instances, b + 2), texelFetch(swml_instances, b + 3));\n"
             "}\n\n");
    const size_t eol = s.find('\n');
    if (eol == std::string::npos) return fail("the vertex shader is one line");
    s.insert(eol + 1, "uniform samplerBuffer swml_instances;\nuniform int swml_base;\nuniform int swml_palette;\nuniform int swml_matrices;\n");
    out = std::move(s);
    return true;
}

// The same for any program: `per_item` uniforms become globals that `load` (GLSL defining void swml_load(), reading
// swml_instances at (swml_base + gl_InstanceID) * texels) assigns at the top of main().
inline bool instanced_vs_generic(const std::string& src, const Name* per_item, int n, const char* load, std::string& out,
                                 const char** why)
{
    auto fail = [&](const char* w) {
        if (why) *why = w;
        return false;
    };
    if (src.find("swml_") != std::string::npos) return fail("the game's vertex shader already names swml_");
    if (src.rfind("#version ", 0) != 0) return fail("the game's vertex shader doesn't start with #version");
    std::string s = src;
    for (int k = 0; k < n; ++k) {
        const std::string decl = std::string("uniform ") + per_item[k].type + " " + per_item[k].name + ";";
        const size_t at = s.find(decl);
        if (at == std::string::npos || s.find(decl, at + 1) != std::string::npos)
            return fail("a per-item uniform isn't declared exactly once as the supported version declares it");
        if (at && s[at - 1] != '\n') return fail("a per-item uniform declaration doesn't start its line");
        s.erase(at, 8);
    }
    const char* main_sig = "void main()";
    const size_t m = s.find(main_sig);
    if (m == std::string::npos || s.find(main_sig, m + 1) != std::string::npos) return fail("the vertex shader's main() isn't found once");
    const size_t brace = s.find('{', m);
    if (brace == std::string::npos) return fail("the vertex shader's main() has no body");
    for (size_t k = m + std::strlen(main_sig); k < brace; ++k)
        if (s[k] != ' ' && s[k] != '\t' && s[k] != '\r' && s[k] != '\n') return fail("unexpected text between main() and its body");
    s.insert(brace + 1, "\n\tswml_load();");
    s.insert(m, std::string(load) + "\n");
    const size_t eol = s.find('\n');
    if (eol == std::string::npos) return fail("the vertex shader is one line");
    s.insert(eol + 1, "uniform samplerBuffer swml_instances;\nuniform int swml_base;\n");
    out = std::move(s);
    return true;
}

// "in TYPE NAME;" / "out TYPE NAME;" declarations at the start of a line (the shader's attributes or outputs).
inline std::vector<std::string> declared(const std::string& src, const char* storage)
{
    std::vector<std::string> names;
    const std::string head = std::string(storage) + " ";
    size_t at = 0;
    while (at < src.size()) {
        size_t end = src.find('\n', at);
        if (end == std::string::npos) end = src.size();
        std::string line = src.substr(at, end - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.rfind(head, 0) == 0 && !line.empty() && line.back() == ';') {
            const size_t sp = line.rfind(' ');
            if (sp != std::string::npos && sp > head.size()) names.push_back(line.substr(sp + 1, line.size() - sp - 2));
        }
        at = end + 1;
    }
    return names;
}

// One queued item: the mesh, its state class and the per-item values exactly as the game would set them.
struct Item {
    uint32_t vbo, ibo, first, count; // buffers + 0x60 / + 0x64, first index, index count (0 already replaced)
    uint32_t light;                  // the light factor's bits
    uint32_t colour[3];              // packed RGBA bytes
    uint32_t flags;                  // three flag bytes
    uint8_t offset, front;           // polygon offset on, front faces culled (the loop's item toggles)
    int32_t prev, next;              // side matrix index, -1 = the same as the world matrix
    float world[16];
};

struct Group {
    uint32_t vbo, ibo, first, count, light;
    uint8_t offset, front;
    uint32_t base, n; // first instance, instances
};

struct GroupKey {
    uint32_t vbo, ibo, first, count, light, cls;
    bool operator==(const GroupKey& o) const
    {
        return vbo == o.vbo && ibo == o.ibo && first == o.first && count == o.count && light == o.light && cls == o.cls;
    }
};
struct PaletteKey {
    uint32_t c[3];
    bool operator==(const PaletteKey& o) const { return c[0] == o.c[0] && c[1] == o.c[1] && c[2] == o.c[2]; }
};
inline uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull + (h >> 29); }
struct KeyHash {
    size_t operator()(const GroupKey& k) const
    {
        return size_t(mix(mix(mix(mix(mix(mix(0xcbf29ce484222325ull, k.vbo), k.ibo), k.first), k.count), k.light), k.cls));
    }
    size_t operator()(const PaletteKey& k) const { return size_t(mix(mix(mix(0x84222325cbf29ce4ull, k.c[0]), k.c[1]), k.c[2])); }
};

struct Batch {
    std::vector<float> texels; // RGBA32F texels: instances, then palette, then side matrices
    std::vector<Group> groups; // in draw order: state class (offset, front) 00, 10, 01, 11; first appearance within one
    int32_t palette_at = 0, matrices_at = 0;
    std::vector<uint32_t> fill, item_group, item_palette; // scratch
    std::unordered_map<GroupKey, uint32_t, KeyHash> group_of;
    std::unordered_map<PaletteKey, uint32_t, KeyHash> palette_of;
    std::vector<uint32_t> palette; // 3 packed colours per entry
};

// Groups the items (one group per mesh, light factor and state class) and packs the buffer texture. `side` holds the
// side matrices (16 floats each). `scale` is the game's colour divisor (255).
inline void build(const std::vector<Item>& items, const std::vector<float>& side, float scale, Batch& b)
{
    b.groups.clear();
    b.group_of.clear();
    b.palette_of.clear();
    b.palette.clear();
    const size_t n = items.size();
    b.item_group.resize(n);
    b.item_palette.resize(n);
    for (uint32_t cls = 0; cls < 4; ++cls) {
        const uint8_t off = uint8_t(cls & 1), front = uint8_t(cls >> 1);
        GroupKey last{};
        uint32_t last_group = ~0u;
        for (size_t i = 0; i < n; ++i) {
            const Item& it = items[i];
            if (it.offset != off || it.front != front) continue;
            const GroupKey key{it.vbo, it.ibo, it.first, it.count, it.light, cls};
            if (last_group == ~0u || !(key == last)) {
                auto [pos, fresh] = b.group_of.try_emplace(key, uint32_t(b.groups.size()));
                if (fresh) b.groups.push_back(Group{it.vbo, it.ibo, it.first, it.count, it.light, off, front, 0, 0});
                last = key;
                last_group = pos->second;
            }
            ++b.groups[last_group].n;
            b.item_group[i] = last_group;
        }
    }
    uint32_t base = 0;
    for (Group& g : b.groups) {
        g.base = base;
        base += g.n;
    }
    PaletteKey lc{};
    uint32_t lp = ~0u;
    for (size_t i = 0; i < n; ++i) {
        const PaletteKey key{{items[i].colour[0], items[i].colour[1], items[i].colour[2]}};
        if (lp == ~0u || !(key == lc)) {
            auto [pos, fresh] = b.palette_of.try_emplace(key, uint32_t(b.palette.size() / 3));
            if (fresh) b.palette.insert(b.palette.end(), {key.c[0], key.c[1], key.c[2]});
            lc = key;
            lp = pos->second;
        }
        b.item_palette[i] = lp;
    }
    const size_t entries = b.palette.size() / 3, matrices = side.size() / 16;
    b.palette_at = int32_t(n * kTexelsPerInstance);
    b.matrices_at = int32_t(n * kTexelsPerInstance + entries * 3);
    b.texels.resize((n * kTexelsPerInstance + entries * 3 + matrices * 4) * 4);
    b.fill.assign(b.groups.size(), 0);
    for (size_t i = 0; i < n; ++i) {
        const Item& it = items[i];
        const uint32_t gi = b.item_group[i];
        float* t = &b.texels[size_t(b.groups[gi].base + b.fill[gi]++) * kTexelsPerInstance * 4];
        std::memcpy(t, it.world, 64);
        t[16] = float(b.item_palette[i]);
        t[17] = float(it.flags);
        t[18] = float(it.prev);
        t[19] = float(it.next);
    }
    float* p = b.texels.data() + size_t(b.palette_at) * 4;
    for (size_t e = 0; e < entries * 3; ++e) {
        const uint32_t v = b.palette[e];
        p[e * 4 + 0] = float(v & 0xff) / scale;
        p[e * 4 + 1] = float(v >> 8 & 0xff) / scale;
        p[e * 4 + 2] = float(v >> 16 & 0xff) / scale;
        p[e * 4 + 3] = float(v >> 24 & 0xff) / scale;
    }
    if (!side.empty()) std::memcpy(b.texels.data() + size_t(b.matrices_at) * 4, side.data(), side.size() * sizeof(float));
}

inline constexpr int kMeshGeometry = 0x8;
inline constexpr int kGeoRefs = 0x8, kGeoStride = 0x54, kGeoVertices = 0x58, kGeoIndices = 0x5c, kGeoVbo = 0x60, kGeoIbo = 0x64;
static_assert(kGeoVertices == kGeoStride + 4 && kGeoIndices == kGeoStride + 8 && kGeoVbo == kGeoStride + 0xc && kGeoIbo == kGeoStride + 0x10,
              "read as one block from the stride on");

struct MeshDep {
    uint64_t mesh = 0, mesh_vt = 0, geometry = 0, geometry_vt = 0;
    uint32_t refs = 0, stride = 0, vertices = 0, indices = 0, vbo = 0, ibo = 0;
};
inline bool same_dep(const MeshDep& a, const MeshDep& b)
{
    return a.mesh == b.mesh && a.mesh_vt == b.mesh_vt && a.geometry == b.geometry && a.geometry_vt == b.geometry_vt &&
           a.refs == b.refs && a.stride == b.stride && a.vertices == b.vertices && a.indices == b.indices && a.vbo == b.vbo &&
           a.ibo == b.ibo;
}

// The mesh's dependency as it reads now. `read(address, out, bytes)` copies game memory, false when it can't (the
// production reader is read_memory: guarded). false = not readable.
template <class Read> bool read_mesh_dep(uint64_t mesh, Read&& read, MeshDep& d)
{
    d = MeshDep{};
    d.mesh = mesh;
    if (!mesh || !read(mesh, &d.mesh_vt, 8) || !read(mesh + kMeshGeometry, &d.geometry, 8)) return false;
    if (!d.geometry) return true; // no geometry yet: the loop skips the item (and must still find none)
    uint32_t tail[5];
    if (!read(d.geometry, &d.geometry_vt, 8) || !read(d.geometry + kGeoRefs, &d.refs, 4) || !read(d.geometry + kGeoStride, tail, sizeof tail))
        return false;
    d.stride = tail[0];
    d.vertices = tail[1];
    d.indices = tail[2];
    d.vbo = tail[3];
    d.ibo = tail[4];
    return true;
}

// The distinct meshes of a set of kept items (a few hundred for tens of thousands of items), each read once when first
// added; hold() reads them all again.
class MeshDeps {
public:
    void clear()
    {
        deps_.clear();
        std::fill(slots_.begin(), slots_.end(), -1);
        last_ = -1;
    }
    size_t size() const { return deps_.size(); }
    const MeshDep& operator[](size_t i) const { return deps_[i]; }
    // the mesh's index, its dependency read now if it is new; -1 = not readable
    template <class Read> int32_t add(uint64_t mesh, Read&& read)
    {
        if (last_ >= 0 && deps_[size_t(last_)].mesh == mesh) return last_; // runs of one mesh are common
        if (slots_.size() < 2 * (deps_.size() + 1)) grow();
        const size_t mask = slots_.size() - 1;
        size_t i = hash(mesh) & mask;
        for (; slots_[i] >= 0; i = (i + 1) & mask)
            if (deps_[size_t(slots_[i])].mesh == mesh) return last_ = slots_[i];
        MeshDep d;
        if (!read_mesh_dep(mesh, read, d)) return -1;
        slots_[i] = int32_t(deps_.size());
        deps_.push_back(d);
        return last_ = slots_[i];
    }
    // every mesh still reads as it did when it was added
    template <class Read> bool hold(Read&& read) const
    {
        for (const MeshDep& d : deps_) {
            MeshDep now;
            if (!read_mesh_dep(d.mesh, read, now) || !same_dep(now, d)) return false;
        }
        return true;
    }

private:
    static size_t hash(uint64_t p) { return size_t((p >> 4) * 0x9e3779b97f4a7c15ull >> 32); }
    void grow()
    {
        slots_.assign(slots_.empty() ? 1024 : slots_.size() * 2, -1);
        const size_t mask = slots_.size() - 1;
        for (size_t k = 0; k < deps_.size(); ++k) {
            size_t i = hash(deps_[k].mesh) & mask;
            while (slots_[i] >= 0) i = (i + 1) & mask;
            slots_[i] = int32_t(k);
        }
    }
    std::vector<MeshDep> deps_;
    std::vector<int32_t> slots_; // open addressing: index into deps_, -1 empty
    int32_t last_ = -1;
};

// A kept instance at capture: made from the geometry its mesh's dependency recorded (the loop passed that geometry), with
// that geometry's buffer names and, for an item count of 0, its index count. Otherwise it isn't the instance the
// dependency check vouches for.
inline bool instance_from(const Item& it, uint64_t buffers, uint32_t item_count, const MeshDep& d)
{
    return d.geometry && buffers == d.geometry && it.vbo == d.vbo && it.ibo == d.ibo && it.count == (item_count ? item_count : d.indices);
}

// A capture may stand for the kept items only when its run ended at the loop's teardown, nothing broke it, and it took
// every kept item the loop draws, each one once.
inline bool capture_usable(bool normal, bool broken, uint64_t seen, uint64_t drawn)
{
    return normal && !broken && drawn && seen == drawn;
}

// What a capture checks the run's items against: the caller's kept items, unchanged until forget_kept() or the next
// capture (logic_view_cache.cpp).
struct KeptSource {
    const uint8_t* items = nullptr;
    const uint32_t* dep_of = nullptr; // each item's dependency in deps
    const MeshDeps* deps = nullptr;
    uint32_t n = 0;                   // the kept items
    uint32_t drawn = 0;
};

inline bool capture_item_ok(const KeptSource& src, uint32_t at, const uint8_t* item, const Item& it, uint64_t buffers,
                            uint32_t item_count)
{
    return src.items && src.dep_of && src.deps && at < src.n && !std::memcmp(src.items + size_t(at) * 0xe8, item, 0x10) &&
           src.dep_of[at] < src.deps->size() && instance_from(it, buffers, item_count, (*src.deps)[src.dep_of[at]]);
}

// The GL side (mesh_instancing.cpp), called by the scene loop's hooks (mesh_cache.cpp) on the main thread.
bool begin(uint64_t shader, const float* vp, const float* vp_prev, const float* vp_next, float scale); // a run starts
bool open();
bool pending();
uint64_t shader();
void queue(uint64_t buffers, uint32_t first, uint32_t count, const float* world, const float* prev, const float* next,
           uint32_t light, const uint32_t colour[3], uint32_t flags, uint8_t offset, uint8_t front, const uint8_t* item);
// The logic view cache's kept items (logic_view_cache.cpp): the next run keeps the ring's items [from, to) as instances,
// each one checked against `src` (the same item, made from its mesh's recorded geometry); inject_kept adds them to the
// open run (false: none valid, the caller appends the raw items instead). The caller checks src.deps still hold before
// either.
void capture(uint64_t ring_base, uint32_t cap, uint32_t start, uint32_t from, uint32_t to, const KeptSource& src);
void forget_kept();
bool kept_ready(); // a complete, static capture is kept
bool inject_kept();
bool read_memory(uint64_t address, void* out, size_t bytes); // game memory, false when not readable (guarded)
void flush(); // draws the queue
void end(bool normal = false); // the run is over (normal: at its teardown)
void set_offset(float v);       // the loop's polygon offset (factor = units), from its code
void flush_within_item(uint8_t offset, uint8_t front); // a flush while the current item's toggles are applied
bool capture_pending();
int64_t max_texels();
void log_10s();
void dump_program(uint32_t program, const char* tag);

// A generic instanced copy of a game program (the box draw's, logic_batch.cpp): per-item uniforms from the buffer
// texture, every other active uniform copied from the game's program at use().
struct Generic {
    bool ok = false, tried = false;
    uint32_t id = 0, game = 0;
    uint32_t shaders[2] = {}; // the game program's shaders when the copy was made
    int32_t base = -1;
    std::vector<int32_t> copy_game, copy_mine;
    std::vector<uint32_t> copy_type;
};
bool make_generic(uint32_t game_program, const Name* per_item, int n, const char* load, Generic& p);
// uploads the texels, binds the copy (game program's other uniforms copied), draws, then the game's program again
void use_generic(const Generic& p, const float* texels, size_t floats);
void draw_generic(const Generic& p, uint32_t first_instance, int32_t index_count, const void* index_offset, int32_t instances);
void done_generic(const Generic& p);
bool still_valid(const Generic& p); // the game's program still has the shaders the copy was made from
int32_t gl_uniform_location(uint32_t program, const char* name); // -1 when GL isn't loaded
int32_t gl_attrib_location(uint32_t program, const char* name);

} // namespace mesh_instancing
