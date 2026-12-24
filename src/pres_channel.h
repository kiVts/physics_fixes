#pragma once
#include <cstdint>
#include <cstring>
#include <deque>
#include <utility>
#include <vector>

namespace pres {

constexpr uint32_t kGates = 1u << 0;  // the far logic feed (p1_feed.h); never sent through this channel
constexpr uint32_t kWheels = 1u << 1; // far wheels (wheel_feed_core.h)
constexpr uint32_t kBody = 1u << 2;   // reserved: Tier P body passes / water parts
constexpr uint32_t kAll = kWheels | kBody;
constexpr uint64_t kTakenFreshMs = 3000; // network_fixes reports every loop; older than this: nobody takes anything
constexpr size_t kOutboxCap = 96;         // chunks waiting for network_fixes (~6 polls' worth); oldest dropped first

inline bool one_kind(uint32_t k) { return k && !(k & (k - 1)) && (k & kAll) == k; }

inline uint32_t magic_of(const uint8_t* d, uint32_t n)
{
    if (!d || n < 4) return 0;
    uint32_t m;
    std::memcpy(&m, d, 4);
    return m;
}

// Host: which kinds some fresh peer takes (network_fixes' report).
struct Taken {
    uint32_t mask = 0;
    uint64_t at = 0;
    void report(uint32_t m, uint64_t now) { mask = m & kAll, at = now ? now : 1; }
    bool wants(uint32_t kind, uint64_t now) const { return at && now >= at && now - at <= kTakenFreshMs && (mask & kind); }
};

// Host: chunks waiting for network_fixes, each with its kind.
struct Outbox {
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> q;
    uint64_t dropped = 0;
    bool push(uint32_t kind, std::vector<uint8_t> bytes)
    {
        if (!one_kind(kind) || bytes.size() < 4) return false;
        while (q.size() >= kOutboxCap) q.pop_front(), dropped++;
        q.emplace_back(kind, std::move(bytes));
        return true;
    }
    // Drops every waiting chunk of a kind (nobody takes it any more).
    void drop(uint32_t kind)
    {
        for (auto it = q.begin(); it != q.end();) it = it->first == kind ? (dropped++, q.erase(it)) : std::next(it);
    }
    // The next chunk that fits cap (larger ones dropped and counted); 0 when empty.
    uint32_t pop(uint8_t* out, uint32_t cap, uint32_t& kind)
    {
        while (!q.empty()) {
            auto c = std::move(q.front());
            q.pop_front();
            if (c.second.size() > cap) {
                dropped++;
                continue;
            }
            std::memcpy(out, c.second.data(), c.second.size());
            kind = c.first;
            return uint32_t(c.second.size());
        }
        kind = 0;
        return 0;
    }
};

// Client: one receiver per kind, found by the chunk's magic.
using Receive = bool (*)(const uint8_t* data, uint32_t size); // false: rejected (bad chunk)
using Wants = bool (*)();                                     // the client part of this kind is on
struct Receiver {
    uint32_t kind = 0, magic = 0;
    Receive receive = nullptr;
    Wants wants = nullptr;
};

struct Registry {
    Receiver r[8];
    int n = 0;
    bool add(uint32_t kind, uint32_t magic, Receive rx, Wants w)
    {
        if (!one_kind(kind) || !magic || !rx || !w || n >= 8) return false;
        for (int i = 0; i < n; i++)
            if (r[i].kind == kind || r[i].magic == magic) return false;
        r[n++] = Receiver{kind, magic, rx, w};
        return true;
    }
    uint32_t kinds() const
    {
        uint32_t m = 0;
        for (int i = 0; i < n; i++)
            if (r[i].wants()) m |= r[i].kind;
        return m;
    }
    // 1 taken, 0 rejected by its receiver or its kind is off here, -1 no receiver has this magic.
    int dispatch(const uint8_t* d, uint32_t size) const
    {
        const uint32_t m = magic_of(d, size);
        for (int i = 0; i < n; i++)
            if (r[i].magic == m) return r[i].wants() && r[i].receive(d, size) ? 1 : 0;
        return -1;
    }
};

} // namespace pres
