// Neural Rendering VR - GPL-3.0-or-later
// Minimal quaternion / matrix helpers for head-motion vectors and gaze.
#pragma once
#include <cmath>

namespace nvr {

struct Quat { float x = 0, y = 0, z = 0, w = 1; };
struct Vec3 { float x = 0, y = 0, z = 0; };

inline Quat Conj(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

inline Quat Mul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

inline Quat Normalize(Quat q) {
    float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-8f) return {};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

inline Vec3 Rotate(const Quat& q, const Vec3& v) {
    // v' = q * v * q^-1
    Vec3 u{q.x, q.y, q.z};
    float s = q.w;
    float dot_uv = u.x * v.x + u.y * v.y + u.z * v.z;
    float dot_uu = u.x * u.x + u.y * u.y + u.z * u.z;
    Vec3 cross{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    return {2.f * dot_uv * u.x + (s * s - dot_uu) * v.x + 2.f * s * cross.x,
            2.f * dot_uv * u.y + (s * s - dot_uu) * v.y + 2.f * s * cross.y,
            2.f * dot_uv * u.z + (s * s - dot_uu) * v.z + 2.f * s * cross.z};
}

// Row-major 3x3 rotation matrix of q.
inline void ToMatrix(const Quat& q, float m[9]) {
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m[0] = 1 - 2 * (yy + zz); m[1] = 2 * (xy - wz);     m[2] = 2 * (xz + wy);
    m[3] = 2 * (xy + wz);     m[4] = 1 - 2 * (xx + zz); m[5] = 2 * (yz - wx);
    m[6] = 2 * (xz - wy);     m[7] = 2 * (yz + wx);     m[8] = 1 - 2 * (xx + yy);
}

// Quaternion from a row-major 3x3 rotation (e.g. OpenVR HmdMatrix34 upper 3x3).
inline Quat FromMatrix(const float m00, const float m01, const float m02,
                       const float m10, const float m11, const float m12,
                       const float m20, const float m21, const float m22) {
    Quat q;
    float tr = m00 + m11 + m22;
    if (tr > 0) {
        float s = std::sqrt(tr + 1.f) * 2.f;
        q.w = 0.25f * s; q.x = (m21 - m12) / s; q.y = (m02 - m20) / s; q.z = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        float s = std::sqrt(1.f + m00 - m11 - m22) * 2.f;
        q.w = (m21 - m12) / s; q.x = 0.25f * s; q.y = (m01 + m10) / s; q.z = (m02 + m20) / s;
    } else if (m11 > m22) {
        float s = std::sqrt(1.f + m11 - m00 - m22) * 2.f;
        q.w = (m02 - m20) / s; q.x = (m01 + m10) / s; q.y = 0.25f * s; q.z = (m12 + m21) / s;
    } else {
        float s = std::sqrt(1.f + m22 - m00 - m11) * 2.f;
        q.w = (m10 - m01) / s; q.x = (m02 + m20) / s; q.y = (m12 + m21) / s; q.z = 0.25f * s;
    }
    return Normalize(q);
}

// Field of view as signed tangents in a y-up, -z-forward eye space:
// left < 0 < right, down < 0 < up. Image row 0 is the top.
struct FovTan { float left = -1, right = 1, up = 1, down = -1; };
// (4.6.0) a usable field of view: also one given mirrored or upside down (an image stored that way round -
// OpenVR bounds the wrong way, LibOVR's bottom-left origin): left > right / down > up is then meant
inline bool FovUsable(const FovTan& f) {
    const float w = f.right - f.left, h = f.up - f.down;
    return std::fabs(w) > 1e-4f && std::fabs(h) > 1e-4f && std::fabs(w) < 1e4f && std::fabs(h) < 1e4f;
}

// Project an eye-space direction onto normalized image coordinates (0..1).
inline bool ProjectToUV(const FovTan& f, const Vec3& d, float& u, float& v) {
    if (d.z >= -1e-5f) return false;
    float tx = d.x / -d.z, ty = d.y / -d.z;
    u = (tx - f.left) / (f.right - f.left);
    v = (ty - f.up) / (f.down - f.up);
    return true;
}

} // namespace nvr
