// Head-orientation smoothing and output-FOV math for the stabilized view.
// Convention matches OpenXR: +X right, +Y up, -Z forward. Tangents are signed (left/down negative).
#pragma once
#include <algorithm>
#include <cmath>

namespace pox {

inline constexpr float kPi = 3.14159265358979f;
inline float Radians(float deg) { return deg * kPi / 180.0f; }

struct Quat {
    float x = 0, y = 0, z = 0, w = 1;
};

inline Quat Mul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
inline Quat Conj(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }
inline float Dot(const Quat& a, const Quat& b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
inline Quat Normalize(const Quat& q) {
    const float n = std::sqrt(Dot(q, q));
    if (n <= 1e-8f) return {};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}
inline Quat FromAxisAngle(float ax, float ay, float az, float angle) {
    const float s = std::sin(angle * 0.5f);
    return {ax * s, ay * s, az * s, std::cos(angle * 0.5f)};
}

// Moves `from` toward `to` by fraction t along the shortest arc.
inline Quat Slerp(const Quat& from, const Quat& to, float t) {
    Quat delta = Normalize(Mul(to, Conj(from)));
    if (delta.w < 0) delta = {-delta.x, -delta.y, -delta.z, -delta.w};
    const float vlen = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
    if (vlen <= 1e-7f) return Normalize(to);
    const float halfAngle = std::atan2(vlen, delta.w) * t;
    const float s = std::sin(halfAngle) / vlen;
    return Normalize(Mul(Quat{delta.x * s, delta.y * s, delta.z * s, std::cos(halfAngle)}, from));
}

// Keeps yaw and pitch and removes roll, so the horizon stays level.
inline Quat RemoveRoll(const Quat& q) {
    const float sinP = 2.0f * (q.w * q.x - q.y * q.z);
    float pitch, yaw = 0.0f;
    if (sinP <= -0.9999999f) {
        pitch = -kPi * 0.5f;
    } else if (sinP >= 0.9999999f) {
        pitch = kPi * 0.5f;
    } else {
        pitch = std::asin(sinP);
        yaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z), q.w * q.w + q.z * q.z - q.x * q.x - q.y * q.y);
    }
    return Mul(FromAxisAngle(0, 1, 0, yaw), FromAxisAngle(1, 0, 0, pitch));
}

struct Mat3 {
    float m[3][3];  // row-major
};
inline Mat3 ToMat3(const Quat& q) {
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    return {{{1 - 2 * (yy + zz), 2 * (xy - wz), 2 * (xz + wy)},
             {2 * (xy + wz), 1 - 2 * (xx + zz), 2 * (yz - wx)},
             {2 * (xz - wy), 2 * (yz + wx), 1 - 2 * (xx + yy)}}};
}

struct Params {
    float smoothOutside = 15.0f;   // follow speed gain outside the dead zone
    float smoothInsidePct = 2.0f;  // constant follow speed, percent per reference frame
    float deadZoneDeg = 4.0f;      // radius of the slow-follow zone
    float cropDeg = 10.0f;         // angle trimmed from each FOV edge to hide warp borders
};

enum class Preset { Off, Wide, Narrow, Mild, Strong };

// Wide, Narrow and Mild use the same values as OculusMirror's profiles. Strong is this project's own, holding
// steadier than any of them, at the cost of more crop and lag.
inline Params PresetParams(Preset p) {
    switch (p) {
        case Preset::Wide: return {15.0f, 2.0f, 4.0f, 10.0f};
        case Preset::Narrow: return {6.0f, 1.5f, 6.0f, 17.5f};
        case Preset::Mild: return {50.0f, 3.0f, 3.0f, 6.0f};
        case Preset::Strong: return {5.0f, 0.5f, 8.0f, 20.0f};
        default: return {0.0f, 100.0f, 0.0f, 0.0f};
    }
}
inline const char* PresetName(Preset p) {
    switch (p) {
        case Preset::Wide: return "Wide";
        case Preset::Narrow: return "Narrow";
        case Preset::Mild: return "Mild";
        case Preset::Strong: return "Strong";
        default: return "Off";
    }
}

class Stabilizer {
public:
    static constexpr float kReferenceHz = 90.0f;  // the presets were tuned per frame; this makes them rate-independent
    static constexpr double kMaxGapSeconds = 1.0;  // after a pause, snap instead of swinging across the scene

    void Reset() { hasPrev_ = false; }

    Quat Update(Quat target, double dtSeconds, const Params& params, bool keepUpright) {
        target = Normalize(target);
        if (keepUpright) target = RemoveRoll(target);
        if (!hasPrev_ || dtSeconds > kMaxGapSeconds || dtSeconds < 0.0) {
            prev_ = target;
            hasPrev_ = true;
            return prev_;
        }
        const float c = std::cos(Radians(params.deadZoneDeg) * 0.5f);
        const float d = std::fabs(Dot(target, prev_));  // q and -q are the same rotation
        float t = params.smoothInsidePct * 0.01f;
        if (c > d) t += (c - d) * params.smoothOutside;
        t = std::clamp(t, 0.0f, 1.0f);
        const float frames = static_cast<float>(dtSeconds) * kReferenceHz;
        const float scaled = t >= 1.0f ? 1.0f : 1.0f - std::pow(1.0f - t, frames);
        prev_ = Slerp(prev_, target, scaled);
        return prev_;
    }

private:
    Quat prev_{};
    bool hasPrev_ = false;
};

struct TanFov {
    float left = -1, right = 1, up = 1, down = -1;  // signed tangents
};

inline float CropTangent(float magnitude, float cropRad) {
    const float limit = std::atan(10.0f);
    return std::max(0.01f, std::tan(std::clamp(std::atan(magnitude) - cropRad, -limit, limit)));
}

// Trims the source FOV by the crop margin, then fits it to the window's shape.
inline TanFov ComputeOutputFov(const TanFov& src, float cropDeg, bool symmetric, float aspect) {
    float l = std::fabs(src.left), r = std::fabs(src.right), u = std::fabs(src.up), d = std::fabs(src.down);
    if (symmetric) {
        l = r = std::min(l, r);
        u = d = std::min(u, d);
    }
    const float crop = Radians(cropDeg);
    l = CropTangent(l, crop);
    r = CropTangent(r, crop);
    u = CropTangent(u, crop);
    d = CropTangent(d, crop);
    const float ratio = aspect / ((l + r) / (u + d));
    if (ratio > 1.0f) {
        u /= ratio;
        d /= ratio;
    } else {
        l *= ratio;
        r *= ratio;
    }
    return {-l, r, u, -d};
}

inline void Apply(const Mat3& m, const float v[3], float out[3]) {
    for (int r = 0; r < 3; ++r) out[r] = m.m[r][0] * v[0] + m.m[r][1] * v[1] + m.m[r][2] * v[2];
}

// The FOV covering both eyes, seen from eye `a`. `aFromB` turns eye b's rays into eye a's camera. The eyes' separation
// is ignored, which is right for distant things and only shifts the edges slightly.
inline TanFov UnionFov(const TanFov& a, const TanFov& b, const Mat3& aFromB) {
    TanFov u = a;
    const float edges[4][3] = {{b.left, 0, -1}, {b.right, 0, -1}, {0, b.up, -1}, {0, b.down, -1}};
    for (int i = 0; i < 4; ++i) {
        float d[3];
        Apply(aFromB, edges[i], d);
        if (d[2] > -1e-3f) continue;  // an edge pointing sideways or backward: leave this side alone
        const float tx = d[0] / -d[2], ty = d[1] / -d[2];
        if (i == 0) u.left = std::min(u.left, tx);
        if (i == 1) u.right = std::max(u.right, tx);
        if (i == 2) u.up = std::max(u.up, ty);
        if (i == 3) u.down = std::min(u.down, ty);
    }
    return u;
}

}  // namespace pox
