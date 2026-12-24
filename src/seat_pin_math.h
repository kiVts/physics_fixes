#pragma once
#include <cmath>
#include <cstring>

namespace seat_pin_math {

// 4x4 row-vector matrices, translation at 12..14
inline void mul(const double a[16], const double b[16], double out[16])
{
    double r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) r[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j] + a[4 * i + 3] * b[12 + j];
    std::memcpy(out, r, sizeof r);
}

// inverse of a rigid row-vector matrix
inline void inv_rigid(const double m[16], double out[16])
{
    double r[16] = {};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r[4 * i + j] = m[4 * j + i];
    for (int j = 0; j < 3; j++) r[12 + j] = -(m[12] * r[j] + m[13] * r[4 + j] + m[14] * r[8 + j]);
    r[15] = 1;
    std::memcpy(out, r, sizeof r);
}

// Rows 0, 1, 2 of the basis made orthonormal in that order (Gram-Schmidt); translation and the last column kept. False
// (m unchanged) when the rows are degenerate.
inline bool orthonormalize(double m[16])
{
    double r[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r[i][j] = m[4 * i + j];
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < i; k++) {
            const double d = r[i][0] * r[k][0] + r[i][1] * r[k][1] + r[i][2] * r[k][2];
            for (int j = 0; j < 3; j++) r[i][j] -= d * r[k][j];
        }
        const double len = std::sqrt(r[i][0] * r[i][0] + r[i][1] * r[i][1] + r[i][2] * r[i][2]);
        if (!(len > 1e-6)) return false;
        for (int j = 0; j < 3; j++) r[i][j] /= len;
    }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m[4 * i + j] = r[i][j];
    return true;
}

inline bool joint_target(const double wa[16], const double fa[16], const double fb[16], double out[16])
{
    double t[16], ifb[16];
    mul(fa, wa, t);
    if (!orthonormalize(t)) return false;
    inv_rigid(fb, ifb);
    mul(ifb, t, out);
    return true;
}

} // namespace seat_pin_math
