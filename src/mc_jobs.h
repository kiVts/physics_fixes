#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <immintrin.h>

namespace mc_jobs {

inline constexpr uint32_t kAudited[] = {0x6b21ad68, 0x6b21adec};

constexpr uintptr_t kCounters = 0x450;                   // two u32: the damaged controller's on / off rhythm
constexpr uintptr_t kWires = 0x270;                      // ring: the bridge blocks between slots and circuit
constexpr uintptr_t kSlots = 0x358, kSlotRing = 0x18;    // ten rings: bool, number, composite, video, sound; in, out
constexpr uintptr_t kCircuit = 0x1c0;                    // the outermost group
constexpr uintptr_t kGroupBlocks = 0x98, kGroupGroups = 0xc8, kGroupBridgesIn = 0xe0, kGroupBridgesOut = 0xf8;
constexpr uintptr_t kOutNodes = 0x20, kInNodes = 0x38;   // a block's rings of wire nodes
constexpr uintptr_t kOutValue = 0x20, kInValue = 0x38;   // a node's value
constexpr uintptr_t kSlotValue = 0x18;                   // a vehicle slot's value
constexpr uintptr_t kLuaText = 0x650, kLuaScript = 0x660; // Lua block: its text {char*, u32 length}, its script object
constexpr uintptr_t kScriptVm = 8, kHttpPending = 0x38, kHttpFlight = 0x50; // in the script object
constexpr uint32_t kValueSize[5] = {1, 4, 0x84, 0x220, 0}; // by kind; sound: samples behind a pointer
constexpr int kSound = 4;
constexpr uint32_t kMaxBlocks = 8192, kMaxNodes = 4096;
constexpr int kMaxGroups = 24; // nesting

// Every block class of the game and the end of what its tick touches in its own object.
struct Block {
    const char* name; // the class without "c_microprocessor_component_"
    uint32_t end;
};
inline constexpr Block kBlocks[] = {
    {"abs", 0xb4}, {"add", 0xf4}, {"advanced_pid", 0x201}, {"and", 0xf1}, {"audio_switchbox", 0x1ac}, {"base", 0x0},
    {"blinker", 0xc4}, {"bridge_audio_input", 0x0}, {"bridge_audio_output", 0x0}, {"bridge_bool_input", 0x0},
    {"bridge_bool_output", 0x0}, {"bridge_composite_input", 0x0}, {"bridge_composite_output", 0x0},
    {"bridge_f32_input", 0x0}, {"bridge_f32_output", 0x0}, {"bridge_video_input", 0x0}, {"bridge_video_output", 0x0},
    {"capacitor", 0xc9}, {"clamp", 0xe4}, {"composite_binary_to_number", 0x134}, {"composite_read_bool", 0x17c},
    {"composite_read_f32", 0x17c}, {"composite_switchbox", 0x2b4}, {"composite_write_bool", 0x1fc},
    {"composite_write_bool_large", 0xa00}, {"composite_write_f32", 0x1fc}, {"composite_write_f32_large", 0xa00},
    {"constant_bool", 0x71}, {"constant_number", 0x8c}, {"delta", 0xc0}, {"divide", 0x119}, {"equal", 0x10c},
    {"function", 0x174}, {"function_1_input", 0xd1}, {"function_8_inputs", 0x291}, {"function_bool_4_inputs", 0x191},
    {"function_bool_8_inputs", 0x291}, {"greater_than", 0xf1}, {"jk_flip_flop", 0x122}, {"less_than", 0xf1},
    {"memory", 0x154}, {"modulo", 0xf4}, {"multiply", 0xf4}, {"nand", 0xf1}, {"nor", 0xf1}, {"not", 0xb1},
    {"number_to_composite_binary", 0xb4}, {"numerical_junction", 0x11c}, {"numerical_switchbox", 0x134}, {"or", 0xf1},
    {"pid_controller", 0x189}, {"property_number", 0x9c}, {"property_output_bool", 0x0},
    {"property_output_number", 0x0}, {"property_selector", 0xa8}, {"property_slider", 0xe4}, {"property_text", 0x0},
    {"property_toggle", 0xa9}, {"pulse", 0xc1}, {"push_to_toggle", 0xb9}, {"rtf", 0x144}, {"rto", 0x144},
    {"sr_latch", 0x122}, {"subtract", 0xf4}, {"threshold", 0xe4}, {"tof", 0x104}, {"ton", 0x104}, {"up_down", 0x1a4},
    {"video_switchbox", 0x77e}, {"xor", 0xf1},
};
constexpr int kLuaBlock = -2, kUnknownBlock = -1;

// A block class by its name: an index into kBlocks, kLuaBlock or kUnknownBlock.
inline int block_of(const std::string& name)
{
    if (name == "lua_script") return kLuaBlock;
    for (size_t i = 0; i < sizeof kBlocks / sizeof kBlocks[0]; i++)
        if (name == kBlocks[i].name) return int(i);
    return kUnknownBlock;
}
// A wire node class ("input_bool" ...): kind * 2 + (output ? 1 : 0), or -1.
inline int node_of(const std::string& name)
{
    static const char* const kinds[5] = {"bool", "f32", "composite", "video", "audio"};
    for (int k = 0; k < 5; k++) {
        if (name == std::string("input_") + kinds[k]) return k * 2;
        if (name == std::string("output_") + kinds[k]) return k * 2 + 1;
    }
    return -1;
}

template <typename T>
T get(uintptr_t a)
{
    return *reinterpret_cast<const T*>(a);
}
// fn(element) for each pointer in a ring; false when the ring can't be one or fn says so
template <class Fn>
bool each(uintptr_t ring, uint32_t most, Fn fn)
{
    const uint32_t count = get<uint32_t>(ring + 0x10);
    if (!count) return true;
    const uintptr_t data = get<uintptr_t>(ring);
    const uint32_t cap = get<uint32_t>(ring + 8), head = get<uint32_t>(ring + 0xc);
    if (!data || count > cap || head >= cap || count > most) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uintptr_t p = get<uintptr_t>(data + size_t((head + i) % cap) * 8);
        if (!p || !fn(p)) return false;
    }
    return true;
}
// fn(group) for the outermost group and all in it
template <class Fn>
bool each_group(uintptr_t group, Fn fn, int depth = 0)
{
    return depth < kMaxGroups && fn(group) &&
           each(group + kGroupGroups, 1024, [&](uintptr_t g) { return each_group(g, fn, depth + 1); });
}

// --- may this one tick apart? -----------------------------------------------------------------------------------------
// Words that keep a script in its place, wherever they stand in its text. A script that gets at the functions without
// the word is caught when it calls one (Watch below).
inline bool order_words(const char* text, size_t n)
{
    static const char* const words[] = {"random", "httpGet"};
    for (const char* w : words) {
        const size_t len = std::strlen(w);
        for (const char* p = text; p && n >= len;) {
            const auto* hit = static_cast<const char*>(std::memchr(p, w[0], size_t(text + n - p)));
            if (!hit || size_t(text + n - hit) < len) break;
            if (!std::memcmp(hit, w, len)) return true;
            p = hit + 1;
        }
    }
    return false;
}

enum Why : uint8_t { kMay, kUnread, kUnknown, kOrderWord, kOrderCall, kLuaLocked, kHttp, kNew, kWhys };
inline constexpr const char* kWhyNames[kWhys] = {"may", "unreadable", "an unknown block", "random or httpGet in the script",
                                                 "a call that depends on the order", "Lua runs locked", "a web request under way",
                                                 "not watched long enough yet"};

struct Script {
    uintptr_t block, text, vm;
    uint32_t length;
    uint64_t called = 0; // the last call on this VM that depends on the order, when the script was new here: an earlier script's
    bool same() const
    {
        return get<uintptr_t>(block + kLuaText) == text && get<uint32_t>(block + kLuaText + 8) == length &&
               get<uintptr_t>(block + kLuaScript + kScriptVm) == vm;
    }
    bool http() const { return get<uint32_t>(block + kLuaScript + kHttpPending) || get<uint32_t>(block + kLuaScript + kHttpFlight); }
};

// What looking through a microcontroller found. Its shape: enough to notice that the circuit was exchanged.
struct Facts {
    Why why = kUnread;
    bool sound = false; // has wires that carry sound (their samples move when it ticks: compare() leaves those out)
    std::vector<Script> scripts;
    uintptr_t blocks = 0;
    uint32_t block_count = 0, group_count = 0;
    bool same_shape(uintptr_t mc) const
    {
        const uintptr_t g = mc + kCircuit;
        return get<uintptr_t>(g + kGroupBlocks) == blocks && get<uint32_t>(g + kGroupBlocks + 0x10) == block_count &&
               get<uint32_t>(g + kGroupGroups + 0x10) == group_count;
    }
};

template <class BlockKind, class NodeKind>
Facts look(uintptr_t mc, BlockKind block_kind, NodeKind node_kind)
{
    Facts f;
    const uintptr_t top = mc + kCircuit;
    f.blocks = get<uintptr_t>(top + kGroupBlocks);
    f.block_count = get<uint32_t>(top + kGroupBlocks + 0x10);
    f.group_count = get<uint32_t>(top + kGroupGroups + 0x10);
    bool unknown = false, word = false;
    const auto nodes = [&](uintptr_t block) {
        for (uintptr_t ring : {kInNodes, kOutNodes})
            if (!each(block + ring, kMaxNodes, [&](uintptr_t n) {
                    const int k = node_kind(get<uintptr_t>(n));
                    unknown = unknown || k < 0 || (k & 1) != (ring == kOutNodes);
                    f.sound = f.sound || k / 2 == kSound;
                    return true;
                }))
                return false;
        return true;
    };
    const auto bridge = [&](uintptr_t b) { return nodes(b); };
    const bool read =
        each(mc + kWires, kMaxNodes, bridge) && each_group(top, [&](uintptr_t g) {
            return each(g + kGroupBridgesIn, kMaxNodes, bridge) && each(g + kGroupBridgesOut, kMaxNodes, bridge) &&
                   each(g + kGroupBlocks, kMaxBlocks, [&](uintptr_t b) {
                       const int k = block_kind(get<uintptr_t>(b));
                       if (k == kUnknownBlock) unknown = true;
                       if (k == kLuaBlock) {
                           const Script s{b, get<uintptr_t>(b + kLuaText), get<uintptr_t>(b + kLuaScript + kScriptVm),
                                          get<uint32_t>(b + kLuaText + 8)};
                           word = word || (s.length && (!s.text || s.length > (1u << 24))) ||
                                  order_words(reinterpret_cast<const char*>(s.text), s.length);
                           f.scripts.push_back(s);
                       }
                       return nodes(b);
                   });
        });
    f.why = !read ? kUnread : unknown ? kUnknown : word ? kOrderWord : kMay;
    return f;
}

// How long each microcontroller took and whether it may tick apart: by its address, on the update thread. Only those in long
// units are kept.
class Watch {
public:
    static constexpr uint32_t kSettle = 120; // ticks in its place, watched for calls that depend on the order, before it may
    static constexpr uint64_t kLookAgain = 64;
    // Looks in one tick: each goes through all blocks and wires, and a vehicle's would all come in the same tick. Half of them for new
    // ones only: with many microcontrollers those looked at again would leave them none.
    static constexpr int kLooks = 4;

    struct Entry {
        uint64_t cycles = 0, seen = 0, looked = 0;
        uint32_t vehicle = 0, ran = 0; // ran: ticks in its place since it was looked at anew
        Facts facts;
    };

    // After the loop: it ran, in its place or apart.
    void note(uintptr_t mc, uint32_t vehicle, uint64_t cycles, bool in_place)
    {
        Entry& e = all_[mc];
        if (e.vehicle != vehicle || e.seen + 2 < tick_) e = Entry{}; // another one at this address, or one that rested
        e.vehicle = vehicle;
        e.cycles = e.seen ? uint64_t(int64_t(e.cycles) + (int64_t(cycles) - int64_t(e.cycles)) / 4) : cycles;
        e.seen = tick_;
        if (in_place) e.ran = std::min(e.ran + 1, 1u << 30);
    }
    void end_tick()
    {
        looks_ = 0;
        if (++tick_ % 256 == 0) std::erase_if(all_, [&](const auto& e) { return tick_ - e.second.seen > 256; });
    }
    // What it will take this tick (0: not known, it stays in its place).
    uint64_t expected(uintptr_t mc, uint32_t vehicle) const
    {
        const auto it = all_.find(mc);
        return it != all_.end() && it->second.vehicle == vehicle && it->second.seen + 1 == tick_ ? it->second.cycles : 0;
    }
    // Before the loop: may it tick apart in this tick? `look_at(mc)` -> Facts, `ordered(vm)`: when a script on that VM last made a
    // call that depends on the order (a number that only grows; 0: never). VMs come and go, and a new one gets an old one's memory: what was
    // called there before a script was seen first isn't its own. Reads the game's memory: the caller guards faults.
    template <class LookAt, class Ordered>
    Why may(uintptr_t mc, bool lua_unlocked, LookAt look_at, Ordered ordered)
    {
        const auto it = all_.find(mc);
        if (it == all_.end()) return kNew;
        Entry& e = it->second;
        bool again = !e.looked || !e.facts.same_shape(mc);
        for (const Script& s : e.facts.scripts) again = again || !s.same();
        if (again) e.ran = 0; // another circuit or script: watched anew
        const uint64_t look_again = std::max<uint64_t>(kLookAgain, all_.size() / (kLooks / 2)); // so that each one gets its turn
        if (again ? looks_ < kLooks : looks_ < kLooks / 2 && tick_ - e.looked >= look_again) {
            const std::vector<Script> known = std::move(e.facts.scripts);
            looks_++, e.facts = look_at(mc), e.looked = tick_;
            for (Script& s : e.facts.scripts) {
                const auto was = std::find_if(known.begin(), known.end(), [&](const Script& k) { return k.vm == s.vm; });
                s.called = again || was == known.end() ? ordered(s.vm) : was->called;
            }
        } else if (again) return kNew; // in one of the next ticks
        if (e.facts.why != kMay) return e.facts.why;
        for (const Script& s : e.facts.scripts) {
            if (!lua_unlocked) return kLuaLocked;
            if (ordered(s.vm) > s.called) return kOrderCall;
            if (s.http()) return kHttp;
        }
        return e.facts.scripts.empty() || e.ran >= kSettle ? kMay : kNew;
    }
    const Entry* find(uintptr_t mc) const
    {
        const auto it = all_.find(mc);
        return it != all_.end() ? &it->second : nullptr;
    }
    size_t size() const { return all_.size(); }

private:
    std::unordered_map<uintptr_t, Entry> all_;
    uint64_t tick_ = 1;
    int looks_ = 0;
};

// --- which ones, and in what order --------------------------------------------------------------------------------------
struct Candidate {
    int unit, mc; // the unit's number, the microcontroller's (the caller's)
    uint64_t expected;
};
// Takes microcontrollers out of units that are longer than their share of the loop, the longest first, until what is left of
// the unit is half a share. `rest`: every unit's expected time, less what was taken out. `may(mc)` is asked only for those
// that would be taken.
template <class May>
std::vector<Candidate> choose(std::vector<uint64_t>& rest, std::vector<Candidate> all, int threads, uint64_t least, May may)
{
    std::vector<Candidate> out;
    uint64_t total = 0;
    for (uint64_t r : rest) total += r;
    const uint64_t share = total / uint64_t(std::max(threads, 1));
    std::erase_if(all, [&](const Candidate& c) { return c.expected < least || rest[size_t(c.unit)] <= share; });
    std::stable_sort(all.begin(), all.end(), [](const Candidate& a, const Candidate& b) { return a.expected > b.expected; });
    for (const Candidate& c : all) {
        uint64_t& r = rest[size_t(c.unit)];
        if (r <= share / 2 || !may(c.mc)) continue;
        r -= std::min(r, c.expected);
        out.push_back(c);
    }
    return out;
}
// Units (their number) and jobs (~ their number), the longest first; equal ones stay in their order.
inline void merge(std::vector<int>& order, const std::vector<uint64_t>& rest, const std::vector<Candidate>& jobs)
{
    for (size_t j = 0; j < jobs.size(); j++) order.push_back(~int(j));
    const auto time = [&](int i) { return i >= 0 ? rest[size_t(i)] : jobs[size_t(~i)].expected; };
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return time(a) > time(b); });
}

struct Region {
    uintptr_t at;
    uint32_t size;
    char what;      // 'c'ounters, 'b'lock, 'n'ode, 'o'utput slot, 'i'nput slot
    uint32_t index; // block or slot number
};
struct Difference {
    const char* stage = nullptr;
    char what = 0;
    uint32_t index = 0, offset = 0;
    uint64_t was = 0, is = 0;
    explicit operator bool() const { return stage != nullptr; }
};

class Regions {
public:
    void clear() { all_.clear(), bytes_ = 0; }
    void add(uintptr_t at, uint32_t size, char what, uint32_t index)
    {
        if (size) all_.push_back({at, size, what, index}), bytes_ += size;
    }
    void save(std::vector<uint8_t>& to) const
    {
        to.resize(bytes_);
        size_t p = 0;
        for (const Region& r : all_) std::memcpy(to.data() + p, reinterpret_cast<const void*>(r.at), r.size), p += r.size;
    }
    void restore(const std::vector<uint8_t>& from) const
    {
        size_t p = 0;
        for (const Region& r : all_) std::memcpy(reinterpret_cast<void*>(r.at), from.data() + p, r.size), p += r.size;
    }
    Difference compare(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, const char* stage) const
    {
        size_t p = 0;
        for (const Region& r : all_) {
            if (std::memcmp(a.data() + p, b.data() + p, r.size)) {
                uint32_t o = 0;
                while (a[p + o] == b[p + o]) o++;
                Difference d{stage, r.what, r.index, o & ~3u, 0, 0};
                const uint32_t n = std::min(8u, r.size - d.offset);
                std::memcpy(&d.was, a.data() + p + d.offset, n), std::memcpy(&d.is, b.data() + p + d.offset, n);
                return d;
            }
            p += r.size;
        }
        return {};
    }
    size_t bytes() const { return bytes_; }

private:
    std::vector<Region> all_;
    size_t bytes_ = 0;
};

class Compare;
inline thread_local Compare* tl_compare = nullptr; // the compared tick this thread is in (script_tick)

class Compare {
public:
    // tick() ticks the microcontroller. Reads and writes the game's memory: the caller guards faults.
    template <class BlockKind, class NodeKind, class Tick>
    bool first(uintptr_t mc, BlockKind block_kind, NodeKind node_kind, Tick tick)
    {
        state_.clear(), inputs_.clear(), scripts_.clear();
        if (!collect(mc, block_kind, node_kind)) return false;
        state_.save(before_), inputs_.save(in_);
        playing_ = false;
        run(tick);
        state_.save(job_);
        state_.restore(before_);
        return true;
    }
    // The game's way, always done to the end: what it comes to is what the vehicle goes on with. The first difference, if any.
    template <class Tick>
    Difference second(Tick tick)
    {
        state_.save(now_);
        Difference d = state_.compare(before_, now_, "something wrote into it during the pass");
        inputs_.save(now_);
        if (!d) d = inputs_.compare(in_, now_, "an input changed during the pass");
        playing_ = true, next_ = 0, heard_ = {};
        run(tick);
        if (!d) d = heard_;
        if (!d && next_ != scripts_.size()) d = {"a script didn't run in its place", 'b', uint32_t(next_), 0, scripts_.size(), next_};
        state_.save(now_);
        if (!d) d = state_.compare(job_, now_, "the job came to something else than the game's order");
        return d;
    }
    // Every script block's tick on a thread with tl_compare set comes here.
    template <class Tick>
    void script(uintptr_t block, Tick tick)
    {
        if (!playing_) {
            Heard& h = scripts_.emplace_back();
            h.block = block;
            nodes(block, h);
            h.in.save(h.got);
            tick();
            h.out.save(h.said);
            return;
        }
        if (next_ >= scripts_.size() || scripts_[next_].block != block) {
            if (!heard_) heard_ = {"another script ran in its place", 'b', uint32_t(next_), 0, next_ < scripts_.size() ? scripts_[next_].block : 0, block};
            return;
        }
        const Heard& h = scripts_[next_++];
        std::vector<uint8_t> now;
        h.in.save(now);
        if (!heard_) heard_ = h.in.compare(h.got, now, "a script got another input");
        h.out.restore(h.said);
    }
    size_t bytes() const { return state_.bytes(); }
    size_t scripts() const { return scripts_.size(); }

private:
    struct Heard { // one script block's tick in the job
        uintptr_t block = 0;
        Regions in, out;
        std::vector<uint8_t> got, said;
    };
    template <class Tick>
    void run(Tick tick)
    {
        struct Mark {
            Compare* was = tl_compare;
            explicit Mark(Compare* c) { tl_compare = c; }
            ~Mark() { tl_compare = was; }
        } mark(this);
        tick();
    }
    void nodes(uintptr_t block, Heard& h) const
    {
        const auto kind = [&](uintptr_t n) { const auto it = kinds_.find(get<uintptr_t>(n)); return it != kinds_.end() ? it->second : -1; };
        each(block + kInNodes, kMaxNodes, [&](uintptr_t n) { const int k = kind(n); if (k >= 0) h.in.add(n + kInValue, kValueSize[k / 2], 'n', 0); return true; });
        each(block + kOutNodes, kMaxNodes, [&](uintptr_t n) { const int k = kind(n); if (k >= 0) h.out.add(n + kOutValue, kValueSize[k / 2], 'n', 0); return true; });
    }
    template <class BlockKind, class NodeKind>
    bool collect(uintptr_t mc, BlockKind block_kind, NodeKind node_kind)
    {
        uint32_t index = 0;
        bool ok = true;
        const auto values = [&](uintptr_t block, uint32_t i) {
            for (uintptr_t ring : {kInNodes, kOutNodes})
                if (!each(block + ring, kMaxNodes, [&](uintptr_t n) {
                        const uintptr_t vt = get<uintptr_t>(n);
                        const int k = node_kind(vt);
                        ok = ok && k >= 0 && k / 2 != kSound;
                        if (ok) kinds_[vt] = k, state_.add(n + (ring == kInNodes ? kInValue : kOutValue), kValueSize[k / 2], 'n', i);
                        return true;
                    }))
                    return false;
            return true;
        };
        const auto bridge = [&](uintptr_t b) { return values(b, index++); };
        state_.add(mc + kCounters, 8, 'c', 0);
        ok = each(mc + kWires, kMaxNodes, bridge) && ok;
        ok = each_group(mc + kCircuit, [&](uintptr_t g) {
                 return each(g + kGroupBridgesIn, kMaxNodes, bridge) && each(g + kGroupBridgesOut, kMaxNodes, bridge) &&
                        each(g + kGroupBlocks, kMaxBlocks, [&](uintptr_t b) {
                            const int k = block_kind(get<uintptr_t>(b));
                            if (k == kUnknownBlock) return false;
                            if (k >= 0 && kBlocks[k].end > 8) state_.add(b + 8, kBlocks[k].end - 8, 'b', index);
                            return values(b, index++);
                        });
             }) && ok;
        for (int k = 0; k < 10; k++) {
            uint32_t i = 0;
            ok = each(mc + kSlots + uintptr_t(k) * kSlotRing, kMaxNodes, [&](uintptr_t s) {
                     if (k / 2 == kSound) return false;
                     (k & 1 ? state_ : inputs_).add(s + kSlotValue, kValueSize[k / 2], k & 1 ? 'o' : 'i', uint32_t(k) << 16 | i++);
                     return true;
                 }) && ok;
        }
        return ok;
    }

    Regions state_, inputs_;
    std::vector<uint8_t> before_, in_, job_, now_;
    std::vector<Heard> scripts_;
    std::unordered_map<uintptr_t, int> kinds_;
    size_t next_ = 0;
    bool playing_ = false;
    Difference heard_;
};

// --- a job ---------------------------------------------------------------------------------------------------------------
// Taken by whichever thread comes to it first; on a compared tick that may be its own vehicle's, at its place.
struct Job {
    uintptr_t mc = 0, body = 0;
    int unit = -1, vehicle = -1;
    uint32_t body_index = 0;
    bool compared = false;         // this tick is compared with the game's way
    bool kept = false;             // ... and could be: what it came to is in `compare`, everything else as before
    std::atomic<uint8_t> state{0}; // 0 waiting, 1 running, 2 done
    uint64_t cycles = 0;           // the job's own
    Compare compare;

    bool take()
    {
        uint8_t waiting = 0;
        return state.compare_exchange_strong(waiting, 1, std::memory_order_acq_rel);
    }
    void done() { state.store(2, std::memory_order_release); }
    template <class Yield>
    void wait(Yield yield) const
    {
        for (uint32_t n = 0; state.load(std::memory_order_acquire) != 2; n++)
            if (n < 4096) _mm_pause();
            else yield();
    }
};

template <class Env>
void run(Job& j, Env& env)
{
    if (!j.take()) return;
    const uint64_t t0 = env.now();
    j.kept = j.compared && j.compare.first(j.mc, [&](uintptr_t vt) { return env.block_kind(vt); },
                                           [&](uintptr_t vt) { return env.node_kind(vt); }, [&] { env.tick(j); });
    if (!j.kept) env.tick(j);
    j.cycles = env.now() - t0;
    j.done();
}
// Its vehicle has come to its place. Nothing to do there but on a compared tick: then the game's way, against the job's.
template <class Env, class Yield>
Difference in_place(Job& j, Env& env, Yield yield)
{
    if (!j.compared) return {};
    run(j, env); // nobody took it yet: here, first
    j.wait(yield);
    return j.kept ? j.compare.second([&] { env.tick(j); }) : Difference{};
}

// This tick's jobs. Kept between ticks: a compare holds a lot of memory.
class Jobs {
public:
    void clear() { n_ = 0; }
    Job& add()
    {
        if (n_ == all_.size()) all_.push_back(std::make_unique<Job>());
        Job& j = *all_[n_++];
        j.state.store(0, std::memory_order_relaxed);
        j.cycles = 0;
        j.compared = j.kept = false;
        return j;
    }
    // After the last add(): find() looks them up by address.
    void ready()
    {
        by_mc_.clear();
        for (size_t i = 0; i < n_; i++) by_mc_.emplace_back(all_[i]->mc, int(i));
        std::sort(by_mc_.begin(), by_mc_.end());
    }
    Job* find(uintptr_t mc)
    {
        const auto it = std::lower_bound(by_mc_.begin(), by_mc_.end(), std::make_pair(mc, 0));
        return it != by_mc_.end() && it->first == mc ? all_[size_t(it->second)].get() : nullptr;
    }
    Job& operator[](size_t i) { return *all_[i]; }
    size_t size() const { return n_; }

private:
    std::vector<std::unique_ptr<Job>> all_;
    std::vector<std::pair<uintptr_t, int>> by_mc_;
    size_t n_ = 0;
};

} // namespace mc_jobs
