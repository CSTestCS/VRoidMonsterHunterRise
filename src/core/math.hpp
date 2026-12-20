// Small self-contained math library (no external deps so the core can be unit tested on any OS).
// Conventions: right-handed, Y up. Matrices are column-major in memory (m[col*4+row]),
// vectors are column vectors: v' = M * v. This is the same memory layout as RE Engine's
// via.mat4 (translation in elements 12..14), so matrices read from the game can be used directly.
#pragma once

#include <cmath>
#include <cstring>
#include <algorithm>

namespace vam {

struct Vec3 {
    float x{0}, y{0}, z{0};
    Vec3() = default;
    constexpr Vec3(float x_, float y_, float z_) : x{x_}, y{y_}, z{z_} {}
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    Vec3 operator/(float s) const { return {x / s, y / s, z / s}; }
    Vec3 operator-() const { return {-x, -y, -z}; }
    Vec3& operator+=(const Vec3& o) { x += o.x; y += o.y; z += o.z; return *this; }
    Vec3& operator-=(const Vec3& o) { x -= o.x; y -= o.y; z -= o.z; return *this; }
    Vec3& operator*=(float s) { x *= s; y *= s; z *= s; return *this; }
    float operator[](int i) const { return i == 0 ? x : (i == 1 ? y : z); }
};

inline float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length(const Vec3& v) { return std::sqrt(dot(v, v)); }
inline Vec3 normalize(const Vec3& v) {
    const float l = length(v);
    return l > 1e-12f ? v / l : Vec3{0, 0, 0};
}
inline Vec3 lerp(const Vec3& a, const Vec3& b, float t) { return a + (b - a) * t; }

struct Quat {
    float x{0}, y{0}, z{0}, w{1}; // same memory order as via.Quaternion / glTF
    Quat() = default;
    constexpr Quat(float x_, float y_, float z_, float w_) : x{x_}, y{y_}, z{z_}, w{w_} {}

    static Quat identity() { return {0, 0, 0, 1}; }

    static Quat axis_angle(const Vec3& axis, float angle) {
        const Vec3 a = normalize(axis);
        const float s = std::sin(angle * 0.5f);
        return {a.x * s, a.y * s, a.z * s, std::cos(angle * 0.5f)};
    }

    Quat operator*(const Quat& b) const {
        const Quat& a = *this;
        return {
            a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
        };
    }

    Quat conjugate() const { return {-x, -y, -z, w}; }
    // valid for unit quaternions
    Quat inverse() const { return conjugate(); }

    Vec3 rotate(const Vec3& v) const {
        // v' = q * v * q^-1, optimized
        const Vec3 u{x, y, z};
        const Vec3 t = cross(u, v) * 2.0f;
        return v + t * w + cross(u, t);
    }
};

inline float dot(const Quat& a, const Quat& b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }

inline Quat normalize(const Quat& q) {
    const float l = std::sqrt(dot(q, q));
    if (l < 1e-12f) {
        return Quat::identity();
    }
    return {q.x / l, q.y / l, q.z / l, q.w / l};
}

// Shortest rotation taking direction a onto direction b.
inline Quat from_to(const Vec3& a_in, const Vec3& b_in) {
    const Vec3 a = normalize(a_in);
    const Vec3 b = normalize(b_in);
    const float d = dot(a, b);

    if (d >= 1.0f - 1e-6f) {
        return Quat::identity();
    }

    if (d <= -1.0f + 1e-6f) {
        // 180 degrees: pick any orthogonal axis
        Vec3 axis = cross(Vec3{1, 0, 0}, a);
        if (length(axis) < 1e-4f) {
            axis = cross(Vec3{0, 1, 0}, a);
        }
        return Quat::axis_angle(axis, 3.14159265358979f);
    }

    const Vec3 c = cross(a, b);
    return normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

inline Quat slerp(const Quat& a, Quat b, float t) {
    float c = dot(a, b);
    if (c < 0.0f) {
        b = {-b.x, -b.y, -b.z, -b.w};
        c = -c;
    }
    if (c > 0.9995f) {
        return normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
    }
    const float th = std::acos(c);
    const float s = std::sin(th);
    const float wa = std::sin((1.0f - t) * th) / s;
    const float wb = std::sin(t * th) / s;
    return {a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb};
}

struct Mat4 {
    float m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    float& at(int col, int row) { return m[col * 4 + row]; }
    float at(int col, int row) const { return m[col * 4 + row]; }

    static Mat4 identity() { return {}; }

    static Mat4 translation(const Vec3& t) {
        Mat4 r{};
        r.m[12] = t.x;
        r.m[13] = t.y;
        r.m[14] = t.z;
        return r;
    }

    static Mat4 scale(float s) {
        Mat4 r{};
        r.m[0] = r.m[5] = r.m[10] = s;
        return r;
    }

    static Mat4 scale(const Vec3& s) {
        Mat4 r{};
        r.m[0] = s.x;
        r.m[5] = s.y;
        r.m[10] = s.z;
        return r;
    }

    static Mat4 rotation(const Quat& q_in) {
        const Quat q = normalize(q_in);
        const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
        const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
        const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
        Mat4 r{};
        r.at(0, 0) = 1 - 2 * (yy + zz);
        r.at(0, 1) = 2 * (xy + wz);
        r.at(0, 2) = 2 * (xz - wy);
        r.at(1, 0) = 2 * (xy - wz);
        r.at(1, 1) = 1 - 2 * (xx + zz);
        r.at(1, 2) = 2 * (yz + wx);
        r.at(2, 0) = 2 * (xz + wy);
        r.at(2, 1) = 2 * (yz - wx);
        r.at(2, 2) = 1 - 2 * (xx + yy);
        return r;
    }

    // T * R * S
    static Mat4 trs(const Vec3& t, const Quat& r, const Vec3& s) {
        Mat4 m = rotation(r);
        for (int row = 0; row < 3; ++row) {
            m.at(0, row) *= s.x;
            m.at(1, row) *= s.y;
            m.at(2, row) *= s.z;
        }
        m.m[12] = t.x;
        m.m[13] = t.y;
        m.m[14] = t.z;
        return m;
    }

    Mat4 operator*(const Mat4& b) const {
        Mat4 r{};
        for (int c = 0; c < 4; ++c) {
            for (int rr = 0; rr < 4; ++rr) {
                float s = 0;
                for (int k = 0; k < 4; ++k) {
                    s += at(k, rr) * b.at(c, k);
                }
                r.at(c, rr) = s;
            }
        }
        return r;
    }

    Vec3 transform_point(const Vec3& v) const {
        return {
            at(0, 0) * v.x + at(1, 0) * v.y + at(2, 0) * v.z + at(3, 0),
            at(0, 1) * v.x + at(1, 1) * v.y + at(2, 1) * v.z + at(3, 1),
            at(0, 2) * v.x + at(1, 2) * v.y + at(2, 2) * v.z + at(3, 2),
        };
    }

    Vec3 transform_dir(const Vec3& v) const {
        return {
            at(0, 0) * v.x + at(1, 0) * v.y + at(2, 0) * v.z,
            at(0, 1) * v.x + at(1, 1) * v.y + at(2, 1) * v.z,
            at(0, 2) * v.x + at(1, 2) * v.y + at(2, 2) * v.z,
        };
    }

    // x,y,z,w of M * (v, 1)
    void transform4(const Vec3& v, float out[4]) const {
        for (int r = 0; r < 4; ++r) {
            out[r] = at(0, r) * v.x + at(1, r) * v.y + at(2, r) * v.z + at(3, r);
        }
    }

    Vec3 get_translation() const { return {m[12], m[13], m[14]}; }

    Mat4 inverse() const;
};

inline Mat4 Mat4::inverse() const {
    const float* a = m;
    float inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];

    float det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    Mat4 r{};
    if (std::fabs(det) < 1e-20f) {
        return r;
    }
    det = 1.0f / det;
    for (int i = 0; i < 16; ++i) {
        r.m[i] = inv[i] * det;
    }
    return r;
}

} // namespace vam
