#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace unseen {

struct V3 {
    double x = 0, y = 0, z = 0;
};
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double len(V3 a) { return std::sqrt(dot(a, a)); }
inline bool finite(V3 a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }
inline V3 v3(const double* p) { return {p[0], p[1], p[2]}; }

constexpr double kPi = 3.14159265358979323846;

// max that turns a NaN into +infinity (a NaN never makes a margin smaller)
inline double maxn(double a, double b) { return std::isnan(a) || std::isnan(b) ? INFINITY : std::max(a, b); }

// angle between two directions (rad); 10 when either is nonsense (build_view refuses it)
inline double angle_between(const double* a, const double* b)
{
    const V3 x = v3(a), y = v3(b);
    const double la = len(x), lb = len(y);
    if (!(la > 0.5 && lb > 0.5) || !std::isfinite(la) || !std::isfinite(lb)) return 10;
    return std::acos(std::clamp(dot(x, y) / (la * lb), -1.0, 1.0));
}

// the frustum's circumscribed cone half-angle (any roll): vertical FOV and aspect (width / height)
inline double half_diag(double fov_v, double aspect)
{
    return std::atan(std::tan(fov_v * 0.5) * std::sqrt(1 + aspect * aspect));
}

// The largest value added in the last `window` seconds (up to one bucket more: never less), in constant memory. Times
// non-decreasing; a NaN counts as +infinity; empty: 0.
struct WindowMax {
    static constexpr int kN = 16;
    double width = 1;
    int64_t idx[kN];
    double val[kN];
    explicit WindowMax(double window_s = 1) { reset(window_s); }
    void reset(double window_s)
    {
        width = window_s / (kN - 1);
        for (int i = 0; i < kN; i++) idx[i] = INT64_MIN, val[i] = 0;
    }
    int64_t bucket(double t) const { return int64_t(std::floor(t / width)); }
    void add(double t, double v)
    {
        if (std::isnan(v)) v = INFINITY;
        const int64_t b = bucket(t);
        const int s = int(((b % kN) + kN) % kN);
        if (idx[s] < b) idx[s] = b, val[s] = v;
        else if (idx[s] == b) val[s] = std::max(val[s], v);
    }
    double max(double t) const
    {
        const int64_t b = bucket(t);
        double m = 0;
        for (int s = 0; s < kN; s++)
            if (idx[s] <= b && idx[s] > b - kN) m = std::max(m, val[s]);
        return m;
    }
};

struct Box {
    double lo[3], hi[3];
};
inline bool box_sane(const Box& b, double lim = 1e7)
{
    for (int i = 0; i < 3; i++)
        if (!std::isfinite(b.lo[i]) || !std::isfinite(b.hi[i]) || b.lo[i] > b.hi[i] || std::fabs(b.lo[i]) > lim ||
            std::fabs(b.hi[i]) > lim)
            return false;
    return true;
}
inline void box_grow(Box& u, const double* b) // b: lo xyz, hi xyz
{
    for (int i = 0; i < 3; i++) u.lo[i] = std::min(u.lo[i], b[i]), u.hi[i] = std::max(u.hi[i], b[3 + i]);
}
inline Box box_empty() { return Box{{INFINITY, INFINITY, INFINITY}, {-INFINITY, -INFINITY, -INFINITY}}; }

// The game's 4x4 doubles: rows x, y, z axes, then the translation; a point maps to x*row0 + y*row1 + z*row2 + row3.
// The box of a local box through it (the same box as the 8 corners' bounds).
inline bool transform_box(const double m[16], const Box& local, Box& out)
{
    double c[3], e[3];
    for (int i = 0; i < 3; i++) c[i] = (local.lo[i] + local.hi[i]) * 0.5, e[i] = (local.hi[i] - local.lo[i]) * 0.5;
    for (int j = 0; j < 3; j++) {
        const double cj = c[0] * m[j] + c[1] * m[4 + j] + c[2] * m[8 + j] + m[12 + j];
        const double ej = e[0] * std::fabs(m[j]) + e[1] * std::fabs(m[4 + j]) + e[2] * std::fabs(m[8 + j]);
        out.lo[j] = cj - ej, out.hi[j] = cj + ej;
    }
    return box_sane(out);
}

// --- the body's mesh boxes -------------------------------------------------------------------------------------------
// The game's ring header {T* data, u32 capacity, u32 head, u32 count}: element i at data[(head + i) % capacity].
struct WalkLayout {
    uint32_t l1 = 0, l1_loaded = 0, l1_box = 0;  // block 1: ring of entry*; entry +0 mesh*, mesh +loaded != 0 drawn
    uint32_t l2 = 0, l2_sub = 0, l2_box = 0;     // ring of E*; E +sub: ring of S*; S +box
    uint32_t l3 = 0, l3_sub = 0, l3_box = 0;     // ring of F*; F +sub: ring of S*; S +box (every F: a superset)
    uint32_t b2l1 = 0, b2l2 = 0, b2_box = 0;     // block 2: rings of G (ring headers, stride g), each of H (stride h)
    uint32_t g_stride = 0, h_stride = 0;         // from the block's own element helpers (read_strides); 0: unknown
};

constexpr uint32_t kMaxRing = 1u << 16, kMaxCap = 1u << 20, kMaxBoxes = 1u << 18;

// Mem: bool read(uint64_t address, void* out, size_t n) const. The union of every box this tick's blocks push, in the
// body's space. false: something unreadable or out of range (the body is kept).
template <class Mem> struct Walker {
    const Mem& m;
    const WalkLayout& L;
    Box u = box_empty();
    uint32_t boxes = 0;

    bool ring(uint64_t at, uint64_t& data, uint32_t& cap, uint32_t& head, uint32_t& count) const
    {
        uint8_t h[0x14];
        if (!m.read(at, h, sizeof h)) return false;
        std::memcpy(&data, h, 8), std::memcpy(&cap, h + 8, 4), std::memcpy(&head, h + 12, 4), std::memcpy(&count, h + 16, 4);
        if (count > kMaxRing || cap > kMaxCap || count > cap || (count && !data)) return false;
        return true;
    }
    bool add(uint64_t box_at)
    {
        double b[6];
        if (!m.read(box_at, b, sizeof b)) return false;
        Box x{{b[0], b[1], b[2]}, {b[3], b[4], b[5]}};
        if (!box_sane(x, 1e5) || ++boxes > kMaxBoxes) return false;
        box_grow(u, b);
        return true;
    }
    // ring of pointers to S, each with a box at +box
    bool ptr_boxes(uint64_t ring_at, uint32_t box)
    {
        uint64_t d;
        uint32_t cap, head, n;
        if (!ring(ring_at, d, cap, head, n)) return false;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t s;
            if (!m.read(d + uint64_t((head + i) % cap) * 8, &s, 8) || !s || !add(s + box)) return false;
        }
        return true;
    }
    // ring of pointers to X, each with a ring of pointers to S at +sub
    bool ptr_ptr_boxes(uint64_t ring_at, uint32_t sub, uint32_t box)
    {
        uint64_t d;
        uint32_t cap, head, n;
        if (!ring(ring_at, d, cap, head, n)) return false;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t x;
            if (!m.read(d + uint64_t((head + i) % cap) * 8, &x, 8) || !x || !ptr_boxes(x + sub, box)) return false;
        }
        return true;
    }
    // ring of inline G (each a ring header), each of inline H with a box at +box
    bool inline_boxes(uint64_t ring_at)
    {
        uint64_t d;
        uint32_t cap, head, n;
        if (!L.g_stride || !L.h_stride || !ring(ring_at, d, cap, head, n)) return false;
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t g = d + uint64_t((head + i) % cap) * L.g_stride;
            uint64_t hd;
            uint32_t hcap, hhead, hn;
            if (!ring(g, hd, hcap, hhead, hn)) return false;
            for (uint32_t k = 0; k < hn; k++)
                if (!add(hd + uint64_t((hhead + k) % hcap) * L.h_stride + L.b2_box)) return false;
        }
        return true;
    }
    bool run(uint64_t body, bool block1, bool block2)
    {
        if (block1) {
            uint64_t d;
            uint32_t cap, head, n;
            if (!ring(body + L.l1, d, cap, head, n)) return false;
            for (uint32_t i = 0; i < n; i++) {
                uint64_t e, mesh, loaded;
                if (!m.read(d + uint64_t((head + i) % cap) * 8, &e, 8) || !e || !m.read(e, &mesh, 8)) return false;
                if (!mesh) continue; // the game skips it
                if (!m.read(mesh + L.l1_loaded, &loaded, 8)) return false;
                if (loaded && !add(e + L.l1_box)) return false;
            }
            if (!ptr_ptr_boxes(body + L.l2, L.l2_sub, L.l2_box)) return false;
            if (!ptr_ptr_boxes(body + L.l3, L.l3_sub, L.l3_box)) return false;
        }
        if (block2 && (!inline_boxes(body + L.b2l1) || !inline_boxes(body + L.b2l2))) return false;
        return true;
    }
};

// --- the rule ----------------------------------------------------------------------------------------------------------
enum Verdict : uint8_t { kSkip, kNear, kView, kSun, kSpot, kEmpty, kBad, kVerdicts };
inline const char* verdict_name(int v)
{
    static const char* const n[] = {"skip", "near", "view", "sun", "spot", "empty", "bad"};
    return v >= 0 && v < kVerdicts ? n[v] : "?";
}

struct Params {
    double near_m = 250;          // nothing closer than this to the camera is ever skipped
    double margin_deg = 20;       // view cone widening, before the turn margin
    double turn_factor = 3;       // x the camera's turn since the last tick (and the frames' lead) added to the margin
    double move_factor = 3;       // x the camera's move since the last tick added to every radius
    double slack_m = 2;           // added to every radius
    double shadow_depth = 350;    // the cascades' last view depth (light.glslf: no shadow beyond far_distances.w)
    double shadow_margin = 15;    // filter, texel and cascade blend reach
    double spot_margin = 10;      // a spot cone moving / turning by the next frames
    double aux_margin = 10;       // the rain-direction ortho map's reach
    double max_cone_deg = 88;     // a wider receiver cone keeps every body (the sun clause gives up)
    double fov_window_s = 10;     // the view's FOV and aspect: the largest of the frames' over this long
    // how long a packet stays on screen (Pace) and how fast the frames' cameras move (FrameMotion)
    double hold_window_s = 2;     // the longest tick interval of this long ...
    double hold_factor = 2;       // ... this many times over is a packet's hold (the next prep starts and ends in it)
    double omega_window_s = 0.5;  // the frames' fastest turn and move over this long
    double frame_gap_s = 0.25;    // a longer gap between frames starts that measure over (unknown meanwhile)
    double hitch_min_s = 0.1;     // a tick interval past the last hold and this long is a hitch ...
    double cool_s = 3;            // ... after which nothing is skipped for this long
    double max_age_s = 0.25;      // the last tick's end (its spots kept) must be this recent
    double inactive_s = 10;       // bodies through the stubs with no tick begun this long: the loop entry isn't ours
};

// Installed but inert: the per-body stubs ran bodies (render prep is drawing vehicles) while no tick has begun at
// render_mt's loop entry for grace_s (it isn't running ours), so nothing can be armed or skipped.
inline bool prep_missing(bool bodies_ran, double now, double last_prep, double grace_s)
{
    return bodies_ran && !(now - last_prep < grace_s);
}

constexpr int kPolyMax = 40;
struct View {
    V3 eye, fwd;
    double cos_cone = 1, cone = 0;  // view cone half-angle (rad, widened)
    double slack = 0;               // added to every radius
    double near_m = 250;            // max(near_m, aux reach)
    bool sun_ok = false;            // receivers' projection along the light built
    V3 la, lb;                      // basis of the plane across the light axis
    double poly[kPolyMax][2] = {};  // convex, counter-clockwise
    int npoly = 0;
    double shadow_extra = 0;        // added to the radius for the sun clause
    const Box* spots = nullptr;
    int nspots = 0;
    double spot_margin = 0;
};

// 2D convex hull (Andrew's monotone chain), counter-clockwise, no collinear points
inline int hull2(double (*in)[2], int n, double (*out)[2])
{
    struct P {
        double x, y;
    } p[kPolyMax], h[2 * kPolyMax];
    n = std::min(n, kPolyMax);
    for (int i = 0; i < n; i++) p[i] = {in[i][0], in[i][1]};
    std::sort(p, p + n, [](const P& a, const P& b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    auto crossz = [](const P& o, const P& a, const P& b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); };
    int k = 0;
    for (int i = 0; i < n; i++) {
        while (k >= 2 && crossz(h[k - 2], h[k - 1], p[i]) <= 0) k--;
        h[k++] = p[i];
    }
    for (int i = n - 2, t = k + 1; i >= 0; i--) {
        while (k >= t && crossz(h[k - 2], h[k - 1], p[i]) <= 0) k--;
        h[k++] = p[i];
    }
    const int m = std::min(k > 1 ? k - 1 : k, kPolyMax);
    for (int i = 0; i < m; i++) out[i][0] = h[i].x, out[i][1] = h[i].y;
    return m;
}

// distance from q to a convex counter-clockwise polygon (0 inside)
inline double poly_dist(const double (*p)[2], int n, double qx, double qy)
{
    if (n <= 0) return INFINITY;
    bool inside = n >= 3;
    double best = INFINITY;
    for (int i = 0; i < n; i++) {
        const double* a = p[i];
        const double* b = p[(i + 1) % n];
        const double ex = b[0] - a[0], ey = b[1] - a[1];
        const double wx = qx - a[0], wy = qy - a[1];
        if (ex * wy - ey * wx < 0) inside = false;
        const double l2 = ex * ex + ey * ey;
        const double t = l2 > 0 ? std::clamp((wx * ex + wy * ey) / l2, 0.0, 1.0) : 0.0;
        const double dx = wx - t * ex, dy = wy - t * ey;
        best = std::min(best, std::sqrt(dx * dx + dy * dy));
    }
    return inside ? 0.0 : best;
}

// Per tick: the main camera (rows right, up, forward, position), the largest vertical FOV of the frames, the aspect,
// this tick's camera turn (rad) and move (m) since the last tick, the frames' cameras' lead over it at prep (rad, m),
// the light axis (unit, either sign), the rain-direction ortho map's size, the spot boxes. false: no skipping this tick.
struct ViewInput {
    double cam[16];
    double fov_v = 0, aspect = 0;
    double turn = 0, move = 0;
    double lead_angle = 0, lead_move = 0;
    double hold = 0;             // how long this tick's packet may stay on screen (s; Pace)
    double omega = 0, speed = 0; // the frames' cameras' fastest recent turn (rad/s) and move (m/s; FrameMotion)
    V3 light;
    bool light_ok = false;
    double aux_size = 0;
    const Box* spots = nullptr;
    int nspots = 0;
};

inline bool orthonormal(const double* r0, const double* r1, const double* r2, double tol = 1e-3)
{
    const V3 a{r0[0], r0[1], r0[2]}, b{r1[0], r1[1], r1[2]}, c{r2[0], r2[1], r2[2]};
    if (!finite(a) || !finite(b) || !finite(c)) return false;
    return std::fabs(len(a) - 1) < tol && std::fabs(len(b) - 1) < tol && std::fabs(len(c) - 1) < tol &&
           std::fabs(dot(a, b)) < tol && std::fabs(dot(a, c)) < tol && std::fabs(dot(b, c)) < tol;
}

inline bool build_view(const ViewInput& in, const Params& p, View& v)
{
    const double* m = in.cam;
    if (!orthonormal(m, m + 4, m + 8)) return false;
    v.eye = {m[12], m[13], m[14]};
    v.fwd = {m[8], m[9], m[10]};
    const V3 right{m[0], m[1], m[2]}, up{m[4], m[5], m[6]};
    if (!finite(v.eye) || std::fabs(v.eye.x) > 1e7 || std::fabs(v.eye.y) > 1e7 || std::fabs(v.eye.z) > 1e7) return false;
    if (!(in.fov_v > 0.05 && in.fov_v < 3.1) || !(in.aspect > 0.2 && in.aspect < 8)) return false;
    if (!(in.turn >= 0 && in.turn < 10) || !(in.move >= 0 && in.move < 1e5)) return false;
    if (!(in.lead_angle >= 0 && in.lead_angle < 10) || !(in.lead_move >= 0 && in.lead_move < 1e5)) return false;
    if (!(in.hold >= 0 && in.hold < 60) || !(in.omega >= 0) || !(in.speed >= 0)) return false; // infinite: unknown
    if (!(in.aux_size >= 0 && in.aux_size < 1e4)) return false;
    // what the frames' cameras can turn and move while this packet is on screen
    const double hold_turn = in.hold > 0 ? std::min(kPi, in.omega * in.hold) : 0;
    const double hold_move = in.hold > 0 ? std::min(1e5, in.speed * in.hold) : 0;
    // every margin is in the cone and the slack before the receivers' region is built from them
    v.cone = half_diag(in.fov_v, in.aspect) + p.margin_deg * kPi / 180 + p.turn_factor * in.turn + in.lead_angle + hold_turn;
    v.cos_cone = std::cos(std::min(v.cone, kPi));
    v.slack = p.slack_m + p.move_factor * in.move + in.lead_move + hold_move;
    // the rain-direction ortho map: +-size/2 across, 0.1..150 m along from 100 m before / after the camera
    const double aux = std::sqrt(in.aux_size * in.aux_size * 0.5 + 250.0 * 250.0) + p.aux_margin;
    v.near_m = std::max(p.near_m, aux);
    v.spots = in.spots, v.nspots = in.nspots, v.spot_margin = p.spot_margin;
    v.shadow_extra = p.shadow_margin;
    // receivers: the view cone truncated at the cascades' last depth, as apex + a 16-gon round its far disk
    v.sun_ok = false;
    v.npoly = 0;
    if (in.light_ok && v.cone < p.max_cone_deg * kPi / 180) {
        V3 L = in.light;
        const double ll = len(L);
        if (finite(L) && ll > 0.5) {
            L = L * (1 / ll);
            V3 a = std::fabs(L.y) < 0.9 ? cross(L, V3{0, 1, 0}) : cross(L, V3{1, 0, 0});
            a = a * (1 / len(a));
            const V3 b = cross(L, a);
            const double D = p.shadow_depth + p.shadow_margin;
            const int N = 16;
            const double r = D * std::tan(v.cone) / std::cos(kPi / N);
            double pts[N + 1][2];
            pts[0][0] = dot(v.eye, a), pts[0][1] = dot(v.eye, b);
            const V3 c = v.eye + v.fwd * D;
            for (int k = 0; k < N; k++) {
                const double t = 2 * kPi * k / N;
                const V3 q = c + right * (r * std::cos(t)) + up * (r * std::sin(t));
                pts[k + 1][0] = dot(q, a), pts[k + 1][1] = dot(q, b);
            }
            v.la = a, v.lb = b;
            v.npoly = hull2(pts, N + 1, v.poly);
            v.sun_ok = v.npoly >= 3;
        }
    }
    return true;
}

// Before the walk: a body whose own origin is within reach is kept without reading its lists. Its bound can only be
// farther when its meshes lie away from its origin; it is then kept for nothing, never skipped wrongly.
inline bool origin_near(const double m[16], const View& v)
{
    const V3 t{m[12], m[13], m[14]};
    return !(len(t - v.eye) > v.near_m + v.slack);
}

inline Verdict decide(const Box& w, const View& v)
{
    if (!box_sane(w)) return kBad;
    const V3 c{(w.lo[0] + w.hi[0]) * 0.5, (w.lo[1] + w.hi[1]) * 0.5, (w.lo[2] + w.hi[2]) * 0.5};
    const V3 e{(w.hi[0] - w.lo[0]) * 0.5, (w.hi[1] - w.lo[1]) * 0.5, (w.hi[2] - w.lo[2]) * 0.5};
    const double r0 = len(e);
    if (!(r0 < 5000)) return kBad;
    const double r = r0 + v.slack;
    const V3 d = c - v.eye;
    const double dist = len(d);
    if (!(dist - r > v.near_m)) return kNear;
    // view: the sphere's angular radius seen from the eye, against the widened cone
    const double beta = std::asin(std::min(1.0, r / dist));
    const double reach = v.cone + beta;
    if (!(reach < 3.14159265358979323846) || !(dot(d, v.fwd) / dist < std::cos(reach))) return kView;
    // sun: the sphere swept along the light line (both ways) against the receivers' projection
    if (!v.sun_ok) return kSun;
    if (!(poly_dist(v.poly, v.npoly, dot(c, v.la), dot(c, v.lb)) > r + v.shadow_extra)) return kSun;
    // spot cones (boxes, world)
    for (int i = 0; i < v.nspots; i++) {
        const Box& s = v.spots[i];
        bool apart = false;
        for (int k = 0; k < 3 && !apart; k++)
            apart = w.lo[k] - v.slack > s.hi[k] + v.spot_margin || w.hi[k] + v.slack < s.lo[k] - v.spot_margin;
        if (!apart) return kSpot;
    }
    return kSkip;
}

// --- the tick's inputs (unseen_draw.cpp reads them from the game) ------------------------------------------------------
// Render list flags: the list builder ors bits 1 and 2 into the main view's list and bits 0, 1, 2 and 5 into the camera
// monitors' list; the vehicle editor's list has bit 1 and not bit 2.
inline bool main_view_flags(uint32_t flags) { return (flags & 0x26) == 0x06; }

// A camera of the frames (the camera controller's, captured on the main thread): forward row, position, vertical FOV.
struct FrameCam {
    double fwd[3], pos[3];
    float fov;
};
struct Lead {
    double angle = 0, move = 0; // the farthest of the frames' cameras off this tick's camera (rad, m)
    double fov = 0;             // the widest FOV of the frames (the controller's own included)
};
// The frames' cameras against this tick's camera (rows right, up, forward, position). false: none, or nonsense.
inline bool frames_lead(const FrameCam* c, int n, double fov_ctrl, const double cam[16], Lead& out)
{
    out = Lead{};
    if (n <= 0) return false;
    out.fov = maxn(0, fov_ctrl);
    for (int i = 0; i < n; i++) {
        out.fov = maxn(out.fov, c[i].fov);
        out.angle = maxn(out.angle, angle_between(c[i].fwd, cam + 8));
        out.move = maxn(out.move, len(v3(c[i].pos) - v3(cam + 12)));
    }
    return std::isfinite(out.fov) && std::isfinite(out.angle) && std::isfinite(out.move);
}

// This tick's camera against the last tick's: the larger turn of the forward and up rows (rad), and the move (m).
inline void camera_turn(const double prev[16], const double cam[16], double& turn, double& move)
{
    turn = std::max(angle_between(prev + 8, cam + 8), angle_between(prev + 4, cam + 4));
    move = len(v3(cam + 12) - v3(prev + 12));
    if (!std::isfinite(move)) move = INFINITY; // build_view refuses it
}

// A spot record's cone box as pushed (the render list's origin plus the box relative to it), back in the list's
// relative space, where the bodies' matrices and the camera are.
inline bool spot_box_rel(const double b[6], const double origin[3], Box& out)
{
    for (int i = 0; i < 3; i++) out.lo[i] = b[i] - origin[i], out.hi[i] = b[3 + i] - origin[i];
    return box_sane(out);
}

// The spot ring {data, capacity, head, count} at list + queue: each record's (rec bytes) cone box at + box, appended to
// out. Mem as for Walker. false: unreadable or out of range.
template <class Mem>
bool read_spot_ring(const Mem& m, uint64_t list, uint32_t queue, uint32_t rec, uint32_t box, std::vector<Box>& out)
{
    double origin[3];
    uint8_t h[0x14];
    if (!m.read(list, origin, sizeof origin) || !m.read(list + queue, h, sizeof h)) return false;
    uint64_t data;
    uint32_t cap, head, count;
    std::memcpy(&data, h, 8), std::memcpy(&cap, h + 8, 4), std::memcpy(&head, h + 12, 4), std::memcpy(&count, h + 16, 4);
    if (count > 512 || count > cap || (count && !data)) return false;
    for (uint32_t i = 0; i < count; i++) {
        double b[6];
        Box x;
        if (!m.read(data + uint64_t((head + i) % cap) * rec + box, b, sizeof b) || !spot_box_rel(b, origin, x)) return false;
        out.push_back(x);
    }
    return true;
}

// --- how long a packet stays on screen ------------------------------------------------------------------------------------
enum PaceVerdict : uint8_t { kPaceOk, kPaceFirst, kPacePrev, kPaceHitch, kPaceStale };

// Per main-view tick (update thread; times in s, from one monotonic clock). begin() at the tick's prep, end() when its
// spots are kept (render_mt's merge). The tick interval (begin to begin) is how long the last packet was on screen;
// this tick's packet holds for hold_factor x the longest interval of the window. An interval past the last packet's
// hold and past hitch_min_s (what the base margin absorbs) is a hitch: no skipping for cool_s, nor while the frames'
// own cool-down (frame_covered) runs. The last tick must have ended, max_age_s ago at most.
struct Pace {
    WindowMax iv;
    double last_begin = -1, last_end = -1;
    bool ended = false;
    double hold = 0, last_dt = 0;
    double cool_until = -1;
    explicit Pace(double window_s = 2) : iv(window_s) {}
    PaceVerdict begin(double t, const Params& p, double frames_cool_until)
    {
        const bool first = !(last_begin >= 0) || !(t > last_begin);
        const double prev_hold = hold, dt = first ? 0 : t - last_begin;
        const bool prev_ended = ended;
        last_begin = t, ended = false;
        if (first) {
            hold = 0;
            return kPaceFirst;
        }
        iv.add(t, dt);
        last_dt = dt;
        hold = p.hold_factor * iv.max(t);
        if (dt > std::max(p.hitch_min_s, prev_hold)) cool_until = std::max(cool_until, t + p.cool_s);
        if (!prev_ended) return kPacePrev;
        if (t < cool_until || t < frames_cool_until) return kPaceHitch;
        if (!(t - last_end <= p.max_age_s)) return kPaceStale;
        return kPaceOk;
    }
    void end(double t) { last_end = t, ended = true; }
};

// The frames' cameras' fastest turn (rad/s) and move (m/s) between consecutive frames, over omega_window_s (main
// thread, every frame). Infinite (unknown) until a whole window of frames was seen; a gap over frame_gap_s, another
// camera count or a clock step starts over.
struct FrameMotion {
    WindowMax omega, speed;
    double start = -1, last = -1;
    FrameCam prev[4] = {};
    int n = 0;
    explicit FrameMotion(double window_s = 0.5) : omega(window_s), speed(window_s) {}
    void add(double t, const FrameCam* c, int count, const Params& p)
    {
        count = std::min(count, 4);
        const double dt = t - last;
        if (count != n || !(last >= 0) || !(dt > 0) || dt > p.frame_gap_s) {
            omega.reset(p.omega_window_s), speed.reset(p.omega_window_s);
            start = t;
        } else {
            for (int i = 0; i < count; i++) {
                omega.add(t, angle_between(prev[i].fwd, c[i].fwd) / dt);
                speed.add(t, len(v3(c[i].pos) - v3(prev[i].pos)) / dt);
            }
        }
        for (int i = 0; i < count; i++) prev[i] = c[i];
        n = count, last = t;
    }
    bool known(double t, const Params& p) const { return start >= 0 && t - start >= p.omega_window_s; }
    double omega_max(double t, const Params& p) const { return known(t, p) ? omega.max(t) : INFINITY; }
    double speed_max(double t, const Params& p) const { return known(t, p) ? speed.max(t) : INFINITY; }
};

// What an armed packet's view covers for the frames drawn from it: a frame is covered while its own frustum's
// circumscribed cone, from its own eye, stays inside the packet's cone, its eye within the packet's camera slack.
struct Cover {
    double eye[3] = {}, fwd[3] = {};
    double cone = 0, move = 0;
};
inline Cover cover_of(const View& v, const Params& p)
{
    Cover k;
    k.eye[0] = v.eye.x, k.eye[1] = v.eye.y, k.eye[2] = v.eye.z;
    k.fwd[0] = v.fwd.x, k.fwd[1] = v.fwd.y, k.fwd[2] = v.fwd.z;
    k.cone = v.cone, k.move = v.slack - p.slack_m;
    return k;
}
inline bool frame_covered(const FrameCam& c, double aspect, const Cover& k)
{
    const double need = half_diag(c.fov, aspect) + angle_between(c.fwd, k.fwd);
    const double away = len(v3(c.pos) - v3(k.eye));
    return need <= k.cone && away <= k.move; // NaN: not covered
}

// --- code shapes ---------------------------------------------------------------------------------------------------------
// bytes (masked ones 0) and a bit mask (1 = must match), least significant bit first
inline bool shape_match(const uint8_t* p, const uint8_t* bytes, const uint8_t* mask, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if ((mask[i >> 3] >> (i & 7) & 1) && p[i] != bytes[i]) return false;
    return true;
}
inline uint32_t u32_at(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline int32_t i32_at(const uint8_t* p) { int32_t v; std::memcpy(&v, p, 4); return v; }

// What the matched code says (offsets into the shapes: unseen_draw_shapes.h; byte positions noted per shape).
struct CodeLayout {
    uint32_t mat = 0, flags = 0;                               // frame slot of the body's matrix; render list flags
    WalkLayout walk;
    uint32_t cam = 0, light = 0, aux_rot = 0, aux_size = 0;    // render list fields
    uint32_t spot_queue = 0, spot_rec = 0, spot_box = 0;       // spot ring in the render list; record size; cone box
    uint32_t fovc = 0, camfov = 0;                             // camera controller's FOV; a camera's FOV
    uint32_t app_aspect = 0;                                   // the renderer's aspect (what the main cull uses) ...
    uint32_t aspect_flag = 0, aspect_list = 0;                 // ... unless the list's flag byte is set: its own
};

// the per-body code (block shape matched at b); Disp* are the shapes' operand positions
template <class Sh> bool read_block(const uint8_t* b, CodeLayout& o)
{
    if (b[Sh::kDispL1Box - 3] != 0x4C || b[Sh::kDispL3Box - 3] != 0x4C || b[Sh::kDispB2L1Box - 3] != 0x4C) return false;
    o.mat = u32_at(b + Sh::kDispMat);
    o.flags = u32_at(b + Sh::kDispFlags);
    WalkLayout& w = o.walk;
    w.l1 = u32_at(b + Sh::kDispL1), w.l1_loaded = b[Sh::kDispL1Loaded], w.l1_box = b[Sh::kDispL1Box];
    w.l2 = u32_at(b + Sh::kDispL2), w.l2_sub = b[Sh::kDispL2SubA], w.l2_box = b[Sh::kDispL2BoxA];
    w.l3 = u32_at(b + Sh::kDispL3), w.l3_sub = u32_at(b + Sh::kDispL3Sub), w.l3_box = b[Sh::kDispL3Box];
    w.b2l1 = u32_at(b + Sh::kDispB2L1), w.b2l2 = u32_at(b + Sh::kDispB2L2), w.b2_box = b[Sh::kDispB2L1Box];
    // the second branch of list 2 and list 2 of block 2 read the same offsets
    if (b[Sh::kDispL2SubB] != w.l2_sub || b[Sh::kDispL2BoxB] != w.l2_box || b[Sh::kDispB2L2Box] != w.b2_box) return false;
    return o.mat && o.flags && w.l1 && w.l2 && w.l3 && w.b2l1 && w.b2l2;
}
// Every call of the block shape (C: {at, group}) still reaches one callee per group, as on the audited builds: block 2's
// second list must walk its rings through the same helpers as its first, and so on. The helpers' own code is compared
// at one call of each group (install); this extends that to every call of the group. b: the block's bytes at addr.
template <class C, size_t N> bool calls_consistent(const uint8_t* b, uint64_t addr, const C (&calls)[N])
{
    uint64_t callee[64] = {};
    for (const C& c : calls) {
        if (c.group >= 64 || b[c.at] != 0xE8) return false;
        const uint64_t t = addr + c.at + 5 + int64_t(i32_at(b + c.at + 1));
        if (!callee[c.group]) callee[c.group] = t;
        else if (callee[c.group] != t) return false;
    }
    return true;
}

inline bool read_strides(const uint8_t* g, const uint8_t* h, WalkLayout& w)
{
    static const uint8_t kG[] = {0x8B, 0xCA, 0x48, 0x6B, 0xC1}, kH[] = {0x48, 0x8D, 0x04, 0x52, 0x48, 0xC1, 0xE0};
    if (std::memcmp(g + 16, kG, sizeof kG) || std::memcmp(h + 16, kH, sizeof kH)) return false;
    if (g[22] != 0x49 || g[23] != 0x03 || g[24] != 0x00 || h[24] != 0x49 || h[25] != 0x03 || h[26] != 0x00) return false;
    if (h[23] > 12) return false;
    w.g_stride = g[21], w.h_stride = 3u << h[23];
    // an outer element starts with a ring header; an inner one holds its box
    return w.g_stride >= 0x14 && w.h_stride >= w.b2_box + 48;
}

inline void read_setup(const uint8_t* s, CodeLayout& o) { o.cam = u32_at(s + 3); }
inline void read_light(const uint8_t* s, CodeLayout& o)
{
    o.light = u32_at(s + 10), o.aux_rot = u32_at(s + 33), o.aux_size = u32_at(s + 55);
}
inline bool read_spot(const uint8_t* s, CodeLayout& o)
{
    o.spot_queue = u32_at(s + 0x56), o.spot_rec = u32_at(s + 0x99), o.spot_box = u32_at(s + 0x1d2);
    return o.spot_rec >= 0x100 && o.spot_rec <= 0x1000 && o.spot_box + 48 <= o.spot_rec;
}
inline void read_camsend(const uint8_t* s, CodeLayout& o) { o.fovc = u32_at(s + 2), o.camfov = u32_at(s + 12); }

inline bool read_send_aspect(const uint8_t* s, CodeLayout& o)
{
    static const uint8_t k[] = {0x49, 0x8B, 0x00, 0xF3, 0x0F, 0x10, 0x8A};
    if (std::memcmp(s + 16, k, sizeof k)) return false;
    o.app_aspect = u32_at(s + 23);
    return o.app_aspect && o.app_aspect < 0x10000 && !(o.app_aspect & 3);
}

inline constexpr const char* kCullAspectPattern =
    "41 80 B8 ?? ?? ?? ?? 00 49 8B F9 F3 0F 10 B2 ?? ?? ?? ?? 49 8B D8 74 09 F3 41 0F 10 B0 ?? ?? ?? ??";
// it must read the renderer's aspect where the camera build does (read_send_aspect first)
inline bool read_cull_aspect(const uint8_t* s, CodeLayout& o)
{
    o.aspect_flag = u32_at(s + 3), o.aspect_list = u32_at(s + 29);
    return o.app_aspect && u32_at(s + 15) == o.app_aspect && o.aspect_flag < 0x10000 && o.aspect_list < 0x10000 &&
           !(o.aspect_list & 3);
}

inline constexpr const char* kMainFlagsPattern = "83 C8 02 83 C8 04 89 86 ?? ?? ?? ??";
inline constexpr const char* kMonitorFlagsPattern =
    "48 8B 86 ?? ?? ?? ?? 83 88 ?? ?? ?? ?? 02 48 8B 86 ?? ?? ?? ?? 83 88 ?? ?? ?? ?? 04 "
    "48 8B 86 ?? ?? ?? ?? 83 88 ?? ?? ?? ?? 01 48 8B 86 ?? ?? ?? ?? 83 88 ?? ?? ?? ?? 20";
inline bool view_flag_writes(const uint8_t* main_w, const uint8_t* mon_w, uint32_t flags)
{
    if (!flags || u32_at(main_w + 8) != flags) return false;
    for (int k = 0; k < 4; k++)
        if (u32_at(mon_w + 14 * k + 9) != flags || u32_at(mon_w + 14 * k + 3) != u32_at(mon_w + 3)) return false;
    return true;
}

} // namespace unseen
