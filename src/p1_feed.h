#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <unordered_map>
#include <vector>

namespace p1_feed {

constexpr uint32_t kMagic = 0x31463150; // "P1F1"
constexpr uint8_t kBool = 0, kNumber = 1, kComposite = 2;
constexpr uint16_t kMaxIndex = 0x3fff;
constexpr uint8_t kFull = 1;
constexpr uint32_t kChunkHeader = 10, kBlockHeader = 13;

struct Value {
    uint8_t kind = kBool;
    uint32_t mask = 0; // bool: bit 0; composite: its 32 bools
    float v[32] = {};  // number: v[0]; composite: its 32 numbers
};

inline bool same(const Value& a, const Value& b)
{
    if (a.kind != b.kind || a.mask != b.mask) return false;
    const int n = a.kind == kNumber ? 1 : a.kind == kComposite ? 32 : 0;
    return n == 0 || std::memcmp(a.v, b.v, sizeof(float) * size_t(n)) == 0;
}

// A number moved past the deadband: max(0.001, 1% of the value last sent); NaN and infinities by bit pattern.
inline bool moved(float now, float sent)
{
    if (!std::isfinite(now) || !std::isfinite(sent)) return std::memcmp(&now, &sent, sizeof now) != 0;
    const float band = std::fmax(0.001f, 0.01f * std::fabs(sent));
    return std::fabs(now - sent) > band;
}

// The composite channels to send against what was sent (all set ones for a full block / a first send).
inline uint32_t channels_to_send(const Value& now, const Value* sent)
{
    uint32_t ch = 0;
    for (int k = 0; k < 32; k++)
        if (sent ? moved(now.v[k], sent->v[k]) : now.v[k] != 0.0f) ch |= 1u << k;
    return ch;
}

// Whether a delta must carry this output (deadband; bools and composite masks on any change).
inline bool delta_due(const Value& now, const Value& sent)
{
    if (now.kind != sent.kind) return true;
    if (now.kind == kBool) return (now.mask & 1) != (sent.mask & 1);
    if (now.kind == kNumber) return moved(now.v[0], sent.v[0]);
    return now.mask != sent.mask || channels_to_send(now, &sent) != 0;
}

inline uint32_t entry_bytes(const Value& v, uint32_t channels)
{
    if (v.kind == kBool) return 3;
    if (v.kind == kNumber) return 6;
    uint32_t n = 0;
    for (uint32_t c = channels; c; c &= c - 1) n++;
    return 2 + 8 + 4 * n;
}

// --- fingerprint: FNV-1a over the ring length and each slot's class code (0 bool, 1 number, 2 composite, 3 another
// slot, 4 none) and, for the three logic outputs, its owner's class name hash (0 when the owner isn't known).
struct Fingerprint {
    uint32_t h = 2166136261u;
    void add(uint32_t x)
    {
        for (int i = 0; i < 4; i++) h = (h ^ ((x >> (8 * i)) & 0xff)) * 16777619u;
    }
};
inline uint32_t name_hash(const char* s)
{
    uint32_t h = 2166136261u;
    for (; s && *s; ++s) h = (h ^ uint8_t(*s)) * 16777619u;
    return h;
}

// --- writer --------------------------------------------------------------------------------------------------------
class ChunkWriter {
public:
    ChunkWriter(uint32_t cap, uint32_t tick) : cap_(cap), tick_(tick) {}
    // Opens a block for a vehicle; false when not even an empty block fits (start another chunk).
    bool begin(uint32_t id, uint8_t flags, uint16_t ring, uint32_t fp)
    {
        if (buf_.empty()) put_header();
        if (buf_.size() + kBlockHeader > cap_) return false;
        block_at_ = buf_.size();
        put32(id), buf_.push_back(flags), put16(ring), put32(fp), put16(0);
        blocks_++;
        entries_ = 0;
        patch16(8, blocks_);
        return true;
    }
    // Adds one entry to the open block; false when it doesn't fit (the caller starts a new chunk and block).
    bool add(uint16_t index, const Value& v, uint32_t channels)
    {
        if (index > kMaxIndex || v.kind > kComposite) return true; // can't be expressed: dropped
        if (buf_.size() + entry_bytes(v, channels) > cap_) return false;
        put16(uint16_t(index | (uint16_t(v.kind) << 14)));
        if (v.kind == kBool) buf_.push_back(uint8_t(v.mask & 1));
        else if (v.kind == kNumber) putf(v.v[0]);
        else {
            put32(v.mask), put32(channels);
            for (int k = 0; k < 32; k++)
                if (channels & (1u << k)) putf(v.v[k]);
        }
        entries_++;
        patch16(block_at_ + 11, entries_);
        return true;
    }
    // Drops the open block if it got no entry (a delta with nothing to say); a full block is kept even when empty.
    void end(bool keep_empty)
    {
        if (!keep_empty && blocks_ && entries_ == 0) {
            buf_.resize(block_at_);
            blocks_--;
            patch16(8, blocks_);
        }
    }
    uint16_t blocks() const { return blocks_; }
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

// --- reader: the whole chunk is checked before anything is used; any inconsistency rejects all of it -------------
struct Entry {
    uint16_t index = 0;
    uint32_t channels = 0; // composite: the channels this entry carries (the others keep the values held)
    Value v;
};
struct Block {
    uint32_t id = 0, fp = 0;
    uint8_t flags = 0;
    uint16_t ring = 0;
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
        std::memcpy(&blk.id, d + at, 4), blk.flags = d[at + 4], std::memcpy(&blk.ring, d + at + 5, 2);
        std::memcpy(&blk.fp, d + at + 7, 4), std::memcpy(&ne, d + at + 11, 2);
        at += kBlockHeader;
        if (blk.flags & ~kFull) return false;
        if (ne > (size - at) / 3) return false; // each entry takes at least 3 bytes
        blk.entries.reserve(ne);
        for (uint16_t e = 0; e < ne; e++) {
            if (size - at < 2) return false;
            uint16_t key;
            std::memcpy(&key, d + at, 2);
            at += 2;
            Entry en;
            en.v.kind = uint8_t(key >> 14);
            en.index = key & kMaxIndex;
            if (en.index >= blk.ring) return false;
            if (en.v.kind == kBool) {
                if (size - at < 1 || d[at] > 1) return false;
                en.v.mask = d[at];
                at += 1;
            } else if (en.v.kind == kNumber) {
                if (size - at < 4) return false;
                std::memcpy(&en.v.v[0], d + at, 4);
                at += 4;
            } else if (en.v.kind == kComposite) {
                if (size - at < 8) return false;
                std::memcpy(&en.v.mask, d + at, 4), std::memcpy(&en.channels, d + at + 4, 4);
                at += 8;
                for (int k = 0; k < 32; k++) {
                    if (!(en.channels & (1u << k))) continue;
                    if (size - at < 4) return false;
                    std::memcpy(&en.v.v[k], d + at, 4);
                    at += 4;
                }
            } else {
                return false;
            }
            blk.entries.push_back(en);
        }
        out.push_back(std::move(blk));
    }
    return at == size;
}

// --- client store: the host's values by vehicle id and ring index ---------------------------------------------------
struct Vehicle {
    uint32_t fp = 0, fulls = 0, full_tick = 0;
    uint16_t ring = 0;
    uint64_t full_ms = 0, seen_ms = 0;
    std::map<uint16_t, Value> values;
};
constexpr uint64_t kFreshMs = 8000;  // a vehicle is fed while its last full block is this recent (every ~2-4 s)
constexpr uint64_t kForgetMs = 30000; // a vehicle not heard of for this long is dropped
constexpr uint32_t kFullsNeeded = 2;  // full blocks before its gates may stop (every output arrived at least once)

class Store {
public:
    // A decoded chunk. A block whose ring length or fingerprint differs from what is held starts the vehicle over (the
    // host's vehicle changed: every block carries both).
    void merge(const std::vector<Block>& blocks, uint32_t tick, uint64_t now_ms)
    {
        for (const Block& b : blocks) {
            Vehicle& v = vehicles_[b.id];
            if (v.ring != b.ring || v.fp != b.fp) {
                v = Vehicle{};
                v.ring = b.ring, v.fp = b.fp;
            }
            if (b.flags & kFull) {
                // one count per full cycle, not per chunk of it (a full vehicle can span chunks of the same tick)
                if (v.fulls == 0 || v.full_tick != tick) v.fulls++;
                v.full_tick = tick;
                v.full_ms = now_ms;
            }
            v.seen_ms = now_ms;
            for (const Entry& e : b.entries) {
                Value& held = v.values[e.index];
                if (e.v.kind == kComposite) {
                    if (held.kind != kComposite) held = Value{}, held.kind = kComposite;
                    held.mask = e.v.mask;
                    for (int k = 0; k < 32; k++)
                        if (e.channels & (1u << k)) held.v[k] = e.v.v[k];
                        else if (b.flags & kFull) held.v[k] = 0.0f; // a full block lists every non-zero channel
                } else {
                    held = e.v;
                }
            }
        }
    }
    // The vehicle's values when they may stand in for its gates: fingerprint and ring length as here, enough full
    // cycles, the last one fresh. Else null.
    const Vehicle* fed(uint32_t id, uint16_t ring, uint32_t fp, uint64_t now_ms) const
    {
        auto it = vehicles_.find(id);
        if (it == vehicles_.end()) return nullptr;
        const Vehicle& v = it->second;
        if (v.ring != ring || v.fp != fp || v.fulls < kFullsNeeded || now_ms - v.full_ms > kFreshMs) return nullptr;
        return &v;
    }
    const Vehicle* find(uint32_t id) const
    {
        auto it = vehicles_.find(id);
        return it == vehicles_.end() ? nullptr : &it->second;
    }
    void forget_old(uint64_t now_ms)
    {
        for (auto it = vehicles_.begin(); it != vehicles_.end();)
            it = now_ms - it->second.seen_ms > kForgetMs ? vehicles_.erase(it) : std::next(it);
    }
    void clear() { vehicles_.clear(); }
    size_t size() const { return vehicles_.size(); }

private:
    std::unordered_map<uint32_t, Vehicle> vehicles_;
};

} // namespace p1_feed
