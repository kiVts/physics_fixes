#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace wheel_feed {

constexpr uint32_t kMagic = 0x31464857; // "WHF1"
constexpr uint8_t kFull = 1;
constexpr uint16_t kSkidBit = 0x8000, kMaxIndex = 0x7fff;
constexpr uint32_t kChunkHeader = 10, kBlockHeader = 13, kEntryBytes = 16;
constexpr float kSkidSlip2 = 16.0f;   // the tick sounds and sprays a skid above a slip speed squared of 24: flagged from 16
constexpr uint64_t kFreshMs = 4000;   // a vehicle's wheels are used while its last full block is this recent (sent every ~2 s)
constexpr uint64_t kForgetMs = 30000; // a vehicle not heard of for this long is dropped
constexpr uint32_t kFullEvery = 30;   // gathers between full blocks of a vehicle (~2 s at one gather every 4 ticks)
constexpr uint32_t kGatherEvery = 4;  // ticks per gather (~15 a second)
constexpr uint32_t kRefreshEvery = 64; // a fed wheel's real tick (also its check) at least this often, staggered per wheel
constexpr float kMaxRate = 1000.0f, kMaxTravel = 4.0f, kPi = 3.1415927f; // a decoded value past these: chunk rejected
constexpr uint32_t kReorderTicks = 64; // a block up to this many gathers older than the vehicle's newest: late, ignored

// The wheel's fields on a build whose tick the settled-wheel rows audit (offsets from the wheel object; read from the
// two ticks' code: the 1.15.32 tick aligned instruction for instruction with the original one, 2208 of 2222 matched).
struct Fields {
    uint32_t build, rva;
    uint16_t angle, rate, steer; // floats: spin angle (rad, -pi..pi), spin rate (turns per second), steering (-1..1)
    uint16_t active;             // byte: the tick does its ray / contact work only when set
    uint16_t sound;              // int: the tyre skid sound's state (0 = idle)
    uint16_t slip;               // three floats: the slip velocity the last tick worked out (its square > 24: a skid)
    uint16_t contact;            // pointer: the body the wheel touched last (the next contact's anchor is kept against it)
    uint16_t travel;             // float: suspension travel (the renderer's and the sphere post's)
    uint16_t sphere;             // pointer: the sphere's scene object
};
constexpr Fields kFields[] = {
    {0x6a9a9e20, 0x3aa4a0, 0x454, 0x458, 0x45c, 0x462, 0x658, 0x700, 0x7d8, 0x738, 0x390},
    {0x6b1d3ac3, 0x40e240, 0x234, 0x238, 0x23c, 0x242, 0x408, 0x448, 0x520, 0x480, 0x170},
    {0x6b1d3b44, 0x30fca0, 0x234, 0x238, 0x23c, 0x242, 0x408, 0x448, 0x520, 0x480, 0x170},
                                                                                            // with the client's: 2201 of 2217)
};
inline const Fields* fields_for(uint32_t build, uint32_t rva)
{
    for (const Fields& f : kFields)
        if (f.build == build && f.rva == rva) return &f;
    return nullptr;
}

// --- one wheel's values ------------------------------------------------------------------------------------------
struct Rec {
    float rate = 0, step = 0, steer = 0, travel = 0;
    bool skid = false;
};
inline bool moved(float now, float sent, float band)
{
    if (!std::isfinite(now) || !std::isfinite(sent)) return std::memcmp(&now, &sent, sizeof now) != 0;
    return std::fabs(now - sent) > band;
}
// Whether a delta must carry this wheel: a skid flag change, spin past max(0.02, 2%) turns/s, the angle's step past
// max(0.002, 2%) rad, steering past 0.005, travel past 5 mm.
inline bool due(const Rec& now, const Rec& sent)
{
    return now.skid != sent.skid || moved(now.rate, sent.rate, std::fmax(0.02f, 0.02f * std::fabs(sent.rate))) ||
           moved(now.step, sent.step, std::fmax(0.002f, 0.02f * std::fabs(sent.step))) ||
           moved(now.steer, sent.steer, 0.005f) || moved(now.travel, sent.travel, 0.005f);
}
// The angle's change from prev to now, in -pi..pi (a wheel turning under half a turn per tick: ~30 turns a second).
inline float step_of(float prev, float now)
{
    float d = now - prev;
    if (d > kPi) d -= 6.2831855f;
    if (d < -kPi) d += 6.2831855f;
    return d;
}
inline int16_t steer_q(float s)
{
    if (!(s == s)) return 0;
    const float c = std::fmin(1.0f, std::fmax(-1.0f, s));
    return int16_t(std::lround(c * 32767.0f));
}
inline float steer_f(int16_t q) { return float(q) / 32767.0f; }
// The host's flag: the slip its last tick worked out would sound and spray (with margin).
inline bool skids(const float slip[3]) { return slip[0] * slip[0] + slip[1] * slip[1] + slip[2] * slip[2] > kSkidSlip2; }

// --- the vehicle's wheel list: sorted by (body, voxel) on both PCs; the fingerprint says both lists are the same -----
struct Key {
    uint32_t body;
    int32_t x, y, z;
    bool operator<(const Key& o) const
    {
        if (body != o.body) return body < o.body;
        if (x != o.x) return x < o.x;
        if (y != o.y) return y < o.y;
        return z < o.z;
    }
    bool operator==(const Key& o) const { return body == o.body && x == o.x && y == o.y && z == o.z; }
};
inline uint32_t fingerprint(const Key* k, size_t n)
{
    uint32_t h = 2166136261u;
    auto add = [&](uint32_t x) {
        for (int i = 0; i < 4; i++) h = (h ^ ((x >> (8 * i)) & 0xff)) * 16777619u;
    };
    add(uint32_t(n));
    for (size_t i = 0; i < n; i++) add(k[i].body), add(uint32_t(k[i].x)), add(uint32_t(k[i].y)), add(uint32_t(k[i].z));
    return h;
}
// Two wheels on one voxel of one body: the list can't name them apart (both PCs then send / use nothing for it).
inline bool unique_sorted(const Key* k, size_t n)
{
    for (size_t i = 1; i < n; i++)
        if (k[i] == k[i - 1]) return false;
    return true;
}

// --- writer --------------------------------------------------------------------------------------------------------
class ChunkWriter {
public:
    ChunkWriter(uint32_t cap, uint32_t tick) : cap_(cap), tick_(tick) {}
    bool begin(uint32_t id, uint8_t flags, uint16_t count, uint32_t fp)
    {
        if (buf_.empty()) put_header();
        if (buf_.size() + kBlockHeader > cap_) return false;
        block_at_ = buf_.size();
        put32(id), buf_.push_back(flags), put16(count), put32(fp), put16(0);
        blocks_++;
        entries_ = 0;
        patch16(8, blocks_);
        return true;
    }
    bool add(uint16_t index, const Rec& r)
    {
        if (index > kMaxIndex) return true; // can't be expressed: dropped
        if (buf_.size() + kEntryBytes > cap_) return false;
        put16(uint16_t(index | (r.skid ? kSkidBit : 0)));
        putf(r.rate);
        putf(r.step);
        put16(uint16_t(steer_q(r.steer)));
        putf(r.travel);
        entries_++;
        patch16(block_at_ + 11, entries_);
        return true;
    }
    void end(bool keep_empty)
    {
        if (!keep_empty && blocks_ && entries_ == 0) {
            buf_.resize(block_at_);
            blocks_--;
            patch16(8, blocks_);
        }
    }
    std::vector<uint8_t> take()
    {
        std::vector<uint8_t> out;
        if (blocks_) out.swap(buf_);
        buf_.clear(), blocks_ = 0, entries_ = 0;
        return out;
    }

private:
    void put_header() { put32(kMagic), put32(tick_), put16(0); }
    void put16(uint16_t x) { buf_.insert(buf_.end(), reinterpret_cast<uint8_t*>(&x), reinterpret_cast<uint8_t*>(&x) + 2); }
    void put32(uint32_t x) { buf_.insert(buf_.end(), reinterpret_cast<uint8_t*>(&x), reinterpret_cast<uint8_t*>(&x) + 4); }
    void putf(float x) { buf_.insert(buf_.end(), reinterpret_cast<uint8_t*>(&x), reinterpret_cast<uint8_t*>(&x) + 4); }
    void patch16(size_t at, uint16_t x) { std::memcpy(buf_.data() + at, &x, 2); }
    uint32_t cap_, tick_;
    std::vector<uint8_t> buf_;
    size_t block_at_ = 0;
    uint16_t blocks_ = 0, entries_ = 0;
};

// --- reader: the whole chunk is checked before anything is used ---------------------------------------------------
struct Entry {
    uint16_t index = 0;
    Rec r;
};
struct Block {
    uint32_t id = 0, fp = 0;
    uint8_t flags = 0;
    uint16_t count = 0;
    std::vector<Entry> entries;
};
inline bool decode(const uint8_t* d, uint32_t size, uint32_t& tick, std::vector<Block>& out)
{
    out.clear();
    if (!d || size < kChunkHeader) return false;
    uint32_t magic;
    uint16_t nb;
    std::memcpy(&magic, d, 4), std::memcpy(&tick, d + 4, 4), std::memcpy(&nb, d + 8, 2);
    if (magic != kMagic || nb == 0) return false;
    uint32_t at = kChunkHeader;
    for (uint16_t b = 0; b < nb; b++) {
        if (size - at < kBlockHeader) return false;
        Block blk;
        uint16_t ne;
        std::memcpy(&blk.id, d + at, 4), blk.flags = d[at + 4], std::memcpy(&blk.count, d + at + 5, 2);
        std::memcpy(&blk.fp, d + at + 7, 4), std::memcpy(&ne, d + at + 11, 2);
        at += kBlockHeader;
        if (blk.flags & ~kFull) return false;
        if (ne > (size - at) / kEntryBytes) return false;
        blk.entries.resize(ne);
        for (uint16_t e = 0; e < ne; e++) {
            uint16_t key;
            int16_t sq;
            Entry& en = blk.entries[e];
            std::memcpy(&key, d + at, 2), std::memcpy(&en.r.rate, d + at + 2, 4), std::memcpy(&en.r.step, d + at + 6, 4);
            std::memcpy(&sq, d + at + 10, 2), std::memcpy(&en.r.travel, d + at + 12, 4);
            at += kEntryBytes;
            en.index = key & kMaxIndex;
            en.r.skid = (key & kSkidBit) != 0;
            en.r.steer = steer_f(sq);
            // NaN fails every comparison: rejected too
            if (en.index >= blk.count || !(std::fabs(en.r.rate) <= kMaxRate) || !(std::fabs(en.r.step) <= kPi) ||
                !(std::fabs(en.r.travel) <= kMaxTravel))
                return false;
        }
        out.push_back(std::move(blk));
    }
    return at == size;
}

// --- client store: the host's wheels by vehicle id and list index --------------------------------------------------
struct Vehicle {
    uint32_t fp = 0, full_tick = 0;
    uint32_t tick = 0; // the newest host gather applied (a late block from a few gathers before is ignored)
    uint16_t count = 0;
    bool full = false; // a full block arrived since the list last changed
    uint64_t full_ms = 0, seen_ms = 0;
    std::vector<Rec> recs;
    std::vector<uint8_t> have; // a value arrived for this wheel since the list last changed (a full vehicle can span
                               // chunks: a wheel whose entry is in a lost or later one runs for real until it arrives)
    const Rec* at(size_t i) const { return i < recs.size() && have[i] ? &recs[i] : nullptr; }
};
class Store {
public:
    void merge(const std::vector<Block>& blocks, uint32_t tick, uint64_t now_ms)
    {
        for (const Block& b : blocks) {
            Vehicle& v = vehicles_[b.id];
            if (v.count != b.count || v.fp != b.fp || v.recs.size() != b.count) {
                v = Vehicle{};
                v.count = b.count, v.fp = b.fp, v.tick = tick;
                v.recs.assign(b.count, Rec{}), v.have.assign(b.count, 0);
            }
            // unreliable chunks can arrive late: one from a few gathers before the newest would roll values back (a
            // gather counter far behind is a restarted host: taken)
            const uint32_t behind = v.tick - tick;
            if (behind != 0 && behind < kReorderTicks) continue;
            v.tick = tick;
            if (b.flags & kFull) v.full = true, v.full_tick = tick, v.full_ms = now_ms;
            v.seen_ms = now_ms;
            for (const Entry& e : b.entries) v.recs[e.index] = e.r, v.have[e.index] = 1;
        }
        if (++merges_ % 256 == 0)
            for (auto it = vehicles_.begin(); it != vehicles_.end();)
                it = now_ms - it->second.seen_ms > kForgetMs ? vehicles_.erase(it) : std::next(it);
    }
    // The vehicle's wheels when its list matches and a full block is recent; else nullptr (its wheels run for real).
    // Each wheel is used only once a value for it arrived (Vehicle::at).
    const Vehicle* fresh(uint32_t id, uint32_t fp, uint16_t count, uint64_t now_ms) const
    {
        auto it = vehicles_.find(id);
        if (it == vehicles_.end()) return nullptr;
        const Vehicle& v = it->second;
        if (v.fp != fp || v.count != count || !v.full || now_ms - v.full_ms > kFreshMs) return nullptr;
        return &v;
    }
    size_t size() const { return vehicles_.size(); }
    void clear() { vehicles_.clear(); }

private:
    std::unordered_map<uint32_t, Vehicle> vehicles_;
    uint64_t merges_ = 0;
};

inline void world_of(const double* m, const double l[3], double o[3])
{
    for (int c = 0; c < 3; c++) o[c] = l[0] * m[c] + l[1] * m[4 + c] + l[2] * m[8 + c] + m[12 + c];
}
// The inverse for a rigid hull matrix (orthonormal axes): the wheel's origin on the hull from a posted one.
inline void local_of(const double* m, const double o[3], double l[3])
{
    const double d[3] = {o[0] - m[12], o[1] - m[13], o[2] - m[14]};
    for (int k = 0; k < 3; k++) l[k] = d[0] * m[4 * k] + d[1] * m[4 * k + 1] + d[2] * m[4 * k + 2];
}
// Where the tick would post the sphere with travel t, from the origin l it posted at travel t0 on the hull.
inline void predict(const double* m, const double l[3], float t0, float t, double o[3])
{
    const double lt[3] = {l[0], l[1] + double(t0) - double(t), l[2]};
    world_of(m, lt, o);
}
// The axes are unit length and at right angles (within 1e-6): local_of may invert by transposing.
inline bool rigid(const double* m)
{
    for (int a = 0; a < 3; a++)
        for (int b = a; b < 3; b++) {
            const double dot = m[4 * a] * m[4 * b] + m[4 * a + 1] * m[4 * b + 1] + m[4 * a + 2] * m[4 * b + 2];
            if (std::fabs(dot - (a == b ? 1.0 : 0.0)) > 1e-6 || !std::isfinite(dot)) return false;
        }
    return std::isfinite(m[12]) && std::isfinite(m[13]) && std::isfinite(m[14]);
}

// The tick's tail: the angle advances by the spin rate (turns per second) over one 60th of a second, kept in -pi..pi.
inline float advance(float angle, float rate)
{
    float a = (rate / 60.0f) * 3.1415927f;
    a = a + a + angle;
    if (3.1415927f < a) a -= 6.2831855f;
    if (a < -3.1415927f) a += 6.2831855f;
    return a;
}
inline float advance_by(float angle, float step)
{
    float a = angle + step;
    if (3.1415927f < a) a -= 6.2831855f;
    if (a < -3.1415927f) a += 6.2831855f;
    return a;
}
// A fed wheel's real tick (its check and its new reference) comes at least every kRefreshEvery ticks, spread by wheel.
inline bool refresh_due(uint64_t tick, uintptr_t wheel) { return (tick + (wheel >> 4)) % kRefreshEvery == 0; }

// --- one wheel on the client between real ticks ----------------------------------------------------------------------
struct State {
    double local[3] = {}; // the wheel's origin on the hull, from its last real tick's post
    float travel0 = 0;    // that tick's travel
    uintptr_t sphere = 0, scene = 0;
    uintptr_t hull = 0;   // the hull matrix it was taken against (the wheel's hull: another one, another wheel)
    float arg6[3] = {};   // the body's centre offset the tick took the wheel's place from (a rebuilt body moves it)
    int32_t voxel[3] = {}; // the wheel's voxel (a reused wheel object at the same address is another wheel)
    bool have = false;    // a real tick posted exactly once, with the sphere's own rotation, on a rigid hull
    bool fed_last = false; // the last tick was fed (the next real one starts a fresh contact)
};

// Whether this tick may be fed: a reference from a real tick against this same sphere, scene, hull, body centre and
// voxel; the host's record not a skid; the wheel not sounding or inactive; the hull rigid.
inline bool may_feed(const State& s, const Rec& r, bool busy, uintptr_t sphere, uintptr_t scene, uintptr_t hull,
                     const float arg6[3], const int32_t voxel[3], bool rigid_hull)
{
    return s.have && !r.skid && !busy && rigid_hull && s.sphere == sphere && s.scene == scene && s.hull == hull &&
           std::memcmp(s.arg6, arg6, sizeof s.arg6) == 0 && std::memcmp(s.voxel, voxel, sizeof s.voxel) == 0;
}

} // namespace wheel_feed
