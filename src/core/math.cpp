#include "core/math.h"

namespace vfx {

Mat4 operator*(const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a.at(row, k) * b.at(k, c);
            r.at(row, c) = s;
        }
    return r;
}

Mat4 Mat4::rotateAxis(Vec3 axis, float a) {
    Vec3 n = normalize(axis);
    float c = std::cos(a), s = std::sin(a), t = 1 - c;
    Mat4 r;
    r.at(0, 0) = t * n.x * n.x + c;
    r.at(0, 1) = t * n.x * n.y - s * n.z;
    r.at(0, 2) = t * n.x * n.z + s * n.y;
    r.at(1, 0) = t * n.x * n.y + s * n.z;
    r.at(1, 1) = t * n.y * n.y + c;
    r.at(1, 2) = t * n.y * n.z - s * n.x;
    r.at(2, 0) = t * n.x * n.z - s * n.y;
    r.at(2, 1) = t * n.y * n.z + s * n.x;
    r.at(2, 2) = t * n.z * n.z + c;
    return r;
}

Mat4 Mat4::rotateEulerXYZ(Vec3 d) {
    Mat4 rx = rotateAxis({1, 0, 0}, d.x * kDegToRad);
    Mat4 ry = rotateAxis({0, 1, 0}, d.y * kDegToRad);
    Mat4 rz = rotateAxis({0, 0, 1}, d.z * kDegToRad);
    return rz * ry * rx; // X applied first
}

Mat4 Mat4::trs(Vec3 t, Vec3 eulerDeg, Vec3 s, Vec3 pivot) {
    return translate(t + pivot) * rotateEulerXYZ(eulerDeg) * scale(s) * translate(-pivot);
}

Mat4 Mat4::lookAt(Vec3 eye, Vec3 target, Vec3 up) {
    Vec3 f = normalize(target - eye);
    Vec3 s = normalize(cross(f, up));
    if (length(s) < 1e-6f) s = normalize(cross(f, Vec3(0, 0, 1)));
    Vec3 u = cross(s, f);
    Mat4 r;
    r.at(0, 0) = s.x; r.at(0, 1) = s.y; r.at(0, 2) = s.z; r.at(0, 3) = -dot(s, eye);
    r.at(1, 0) = u.x; r.at(1, 1) = u.y; r.at(1, 2) = u.z; r.at(1, 3) = -dot(u, eye);
    r.at(2, 0) = -f.x; r.at(2, 1) = -f.y; r.at(2, 2) = -f.z; r.at(2, 3) = dot(f, eye);
    return r;
}

Mat4 Mat4::perspective(float fovY, float aspect, float zn, float zf) {
    float f = 1.0f / std::tan(fovY * 0.5f);
    Mat4 r;
    for (float& v : r.m) v = 0;
    r.at(0, 0) = f / aspect;
    r.at(1, 1) = f;
    r.at(2, 2) = (zf + zn) / (zn - zf);
    r.at(2, 3) = (2 * zf * zn) / (zn - zf);
    r.at(3, 2) = -1;
    return r;
}

Mat4 Mat4::ortho(float hw, float hh, float zn, float zf) {
    Mat4 r;
    r.at(0, 0) = 1.0f / hw;
    r.at(1, 1) = 1.0f / hh;
    r.at(2, 2) = -2.0f / (zf - zn);
    r.at(2, 3) = -(zf + zn) / (zf - zn);
    return r;
}

Mat4 Mat4::transposed() const {
    Mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.at(i, j) = at(j, i);
    return r;
}

Mat4 Mat4::inverse() const {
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
    Mat4 r;
    if (std::abs(det) < 1e-30f) return r;
    det = 1.0f / det;
    for (int i = 0; i < 16; ++i) r.m[i] = inv[i] * det;
    return r;
}

void orthoFrame(Vec3 n, Vec3 upHint, Vec3& outX, Vec3& outY, Vec3& outZ) {
    outZ = normalize(n);
    if (length(outZ) < 1e-6f) outZ = Vec3(0, 0, 1);
    Vec3 up = upHint;
    if (std::abs(dot(normalize(up), outZ)) > 0.999f || length(up) < 1e-6f)
        up = std::abs(outZ.y) < 0.99f ? Vec3(0, 1, 0) : Vec3(1, 0, 0);
    outX = normalize(cross(up, outZ));
    outY = cross(outZ, outX);
}

Vec3 rotateAround(Vec3 v, Vec3 k, float a) {
    float c = std::cos(a), s = std::sin(a);
    return v * c + cross(k, v) * s + k * (dot(k, v) * (1 - c));
}

Vec3 hsvToRgb(Vec3 hsv) {
    float h = fract(hsv.x) * 6.0f, s = hsv.y, v = hsv.z;
    int i = (int)std::floor(h);
    float f = h - i;
    float p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    switch (i % 6) {
        case 0: return {v, t, p};
        case 1: return {q, v, p};
        case 2: return {p, v, t};
        case 3: return {p, q, v};
        case 4: return {t, p, v};
        default: return {v, p, q};
    }
}

Vec3 rgbToHsv(Vec3 c) {
    float mx = std::max({c.x, c.y, c.z}), mn = std::min({c.x, c.y, c.z});
    float d = mx - mn, h = 0;
    if (d > 1e-12f) {
        if (mx == c.x) h = std::fmod((c.y - c.z) / d, 6.0f);
        else if (mx == c.y) h = (c.z - c.x) / d + 2.0f;
        else h = (c.x - c.y) / d + 4.0f;
        h /= 6.0f;
        if (h < 0) h += 1.0f;
    }
    return {h, mx > 1e-12f ? d / mx : 0.0f, mx};
}

float srgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float linearToSrgb(float c) {
    c = std::max(c, 0.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

} // namespace vfx
