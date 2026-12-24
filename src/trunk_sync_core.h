#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace trunk_sync {

struct Key {
    int32_t group[2];
    uint32_t index;
    bool operator==(const Key& o) const { return group[0] == o.group[0] && group[1] == o.group[1] && index == o.index; }
};
struct Pose {
    double pos[3];
    float rot[4]; // quaternion x y z w
};
struct Entry {
    Key key;
    Pose pose;
};

// Wire: u8 version, u8 count, then count x {i32 group[2], u32 index, f64 pos[3], f32 rot[4]} (52 bytes).
constexpr uint8_t kVersion = 1;
constexpr size_t kEntryBytes = 52, kHeader = 2;
constexpr size_t kMaxPayload = 896; // SWML_NET_MAX_PAYLOAD
constexpr size_t kPerMessage = (kMaxPayload - kHeader) / kEntryBytes; // 17

inline size_t pack(const Entry* e, size_t n, uint8_t* out, size_t cap)
{
    if (n > kPerMessage) n = kPerMessage;
    if (cap < kHeader + n * kEntryBytes) return 0;
    out[0] = kVersion;
    out[1] = uint8_t(n);
    uint8_t* p = out + kHeader;
    for (size_t i = 0; i < n; i++) {
        memcpy(p, e[i].key.group, 8);
        memcpy(p + 8, &e[i].key.index, 4);
        memcpy(p + 12, e[i].pose.pos, 24);
        memcpy(p + 36, e[i].pose.rot, 16);
        p += kEntryBytes;
    }
    return kHeader + n * kEntryBytes;
}

// Returns how many entries were read (0 for a message of another version or the wrong size, or with a non-finite pose).
inline size_t unpack(const uint8_t* in, size_t size, Entry* out, size_t cap)
{
    if (size < kHeader || in[0] != kVersion) return 0;
    const size_t n = in[1];
    if (n > cap || size != kHeader + n * kEntryBytes) return 0;
    const uint8_t* p = in + kHeader;
    for (size_t i = 0; i < n; i++) {
        memcpy(out[i].key.group, p, 8);
        memcpy(&out[i].key.index, p + 8, 4);
        memcpy(out[i].pose.pos, p + 12, 24);
        memcpy(out[i].pose.rot, p + 36, 16);
        for (double v : out[i].pose.pos)
            if (!std::isfinite(v) || std::fabs(v) > 1e6) return 0;
        double q2 = 0;
        for (float v : out[i].pose.rot) {
            if (!std::isfinite(v)) return 0;
            q2 += double(v) * v;
        }
        if (q2 < 0.5 || q2 > 1.5) return 0;
        p += kEntryBytes;
    }
    return n;
}

// Bullet's btMatrix3x3 in double precision: three rows of four doubles (the fourth unused).
inline void quat_from_basis(const double* m, float* q)
{
    const double r00 = m[0], r01 = m[1], r02 = m[2], r10 = m[4], r11 = m[5], r12 = m[6], r20 = m[8], r21 = m[9], r22 = m[10];
    const double tr = r00 + r11 + r22;
    double x, y, z, w;
    if (tr > 0) {
        const double s = std::sqrt(tr + 1.0) * 2;
        w = 0.25 * s, x = (r21 - r12) / s, y = (r02 - r20) / s, z = (r10 - r01) / s;
    } else if (r00 > r11 && r00 > r22) {
        const double s = std::sqrt(1.0 + r00 - r11 - r22) * 2;
        w = (r21 - r12) / s, x = 0.25 * s, y = (r01 + r10) / s, z = (r02 + r20) / s;
    } else if (r11 > r22) {
        const double s = std::sqrt(1.0 + r11 - r00 - r22) * 2;
        w = (r02 - r20) / s, x = (r01 + r10) / s, y = 0.25 * s, z = (r12 + r21) / s;
    } else {
        const double s = std::sqrt(1.0 + r22 - r00 - r11) * 2;
        w = (r10 - r01) / s, x = (r02 + r20) / s, y = (r12 + r21) / s, z = 0.25 * s;
    }
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    q[0] = float(x / n), q[1] = float(y / n), q[2] = float(z / n), q[3] = float(w / n);
}

inline void basis_from_quat(const float* qf, double* m)
{
    double x = qf[0], y = qf[1], z = qf[2], w = qf[3];
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    x /= n, y /= n, z /= n, w /= n;
    m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y - z * w), m[2] = 2 * (x * z + y * w), m[3] = 0;
    m[4] = 2 * (x * y + z * w), m[5] = 1 - 2 * (x * x + z * z), m[6] = 2 * (y * z - x * w), m[7] = 0;
    m[8] = 2 * (x * z - y * w), m[9] = 2 * (y * z + x * w), m[10] = 1 - 2 * (x * x + y * y), m[11] = 0;
}

// The angle between two rotations, radians.
inline double angle_between(const float* a, const float* b)
{
    double d = std::fabs(double(a[0]) * b[0] + double(a[1]) * b[1] + double(a[2]) * b[2] + double(a[3]) * b[3]);
    if (d > 1) d = 1;
    return 2 * std::acos(d);
}

inline double distance(const Pose& a, const Pose& b)
{
    const double dx = a.pos[0] - b.pos[0], dy = a.pos[1] - b.pos[1], dz = a.pos[2] - b.pos[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// At rest: what the host sends, and when a client's trunk may be moved (never while it is still falling its own way).
constexpr double kRestLinear = 0.05, kRestAngular = 0.05; // m/s, rad/s
inline bool at_rest(const double* v, const double* w)
{
    const double v2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2], w2 = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    return std::isfinite(v2) && std::isfinite(w2) && v2 <= kRestLinear * kRestLinear && w2 <= kRestAngular * kRestAngular;
}

// Different enough to send again (host) or to move the client's trunk (client).
constexpr double kSendMoveM = 0.05, kSendTurn = 0.02;  // the host resends a trunk that moved this much
constexpr double kApplyMoveM = 0.25, kApplyTurn = 0.05; // a client trunk this far from the host's is moved
inline bool differs(const Pose& a, const Pose& b, double metres, double radians)
{
    return distance(a, b) > metres || angle_between(a.rot, b.rot) > radians;
}

// A pose sent by the host that is no use: off the map, or not a rotation.
inline bool plausible(const Pose& p)
{
    for (double v : p.pos)
        if (!std::isfinite(v) || std::fabs(v) > 1e6) return false;
    double q2 = 0;
    for (float v : p.rot) q2 += double(v) * v;
    return std::isfinite(q2) && q2 > 0.5 && q2 < 1.5;
}

// The client's trunk and the host's lie this far apart at most to be the same trunk: farther and it is another tree's
// (a ring that dropped a different oldest trunk, a tree that grew back and fell again).
constexpr double kSameTrunkM = 60.0;

// A host pose counts this long. The host sends every resting trunk again every 10 s, so an older one is from another
// server or of a trunk that is gone (its tree can grow back and fall again).
constexpr uint64_t kHostPoseMs = 25000;

} // namespace trunk_sync
