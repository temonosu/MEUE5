// Orbit camera and the string parsers of the render API. Spec: docs/spec/09-render-preview.md (REQ-RENDER-001)
#include "render/render.h"
#include "render/render_internal.h"

#include <cmath>

namespace vfx {

namespace {
// Direction from the target toward the camera.
Vec3 orbitDir(float yawDeg, float pitchDeg) {
    const float yaw = yawDeg * kDegToRad;
    const float pitch = clampT(pitchDeg, -89.0f, 89.0f) * kDegToRad;
    return {std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
}
} // namespace

Vec3 Camera::position() const {
    const float d = std::isfinite(distance) ? std::max(distance, 1e-4f) : 5.0f;
    return target + orbitDir(yaw, pitch) * d;
}

Mat4 Camera::view() const {
    if (!shaken()) return Mat4::lookAt(position(), target, Vec3(0, 1, 0));
    const CameraBasis b = cameraBasis(*this);
    Mat4 r;
    r.at(0, 0) = b.right.x; r.at(0, 1) = b.right.y; r.at(0, 2) = b.right.z; r.at(0, 3) = -dot(b.right, b.pos);
    r.at(1, 0) = b.up.x; r.at(1, 1) = b.up.y; r.at(1, 2) = b.up.z; r.at(1, 3) = -dot(b.up, b.pos);
    r.at(2, 0) = -b.fwd.x; r.at(2, 1) = -b.fwd.y; r.at(2, 2) = -b.fwd.z; r.at(2, 3) = dot(b.fwd, b.pos);
    return r;
}

Mat4 Camera::projection(float aspect) const {
    if (!(aspect > 0) || !std::isfinite(aspect)) aspect = 1.0f;
    const float zn = std::max(nearZ, 1e-5f);
    const float zf = std::max(farZ, zn * 2.0f);
    if (ortho) {
        const float hh = std::max(orthoHeight, 1e-6f) * 0.5f;
        return Mat4::ortho(hh * aspect, hh, zn, zf);
    }
    const float fov = clampT(fovY, 1.0f, 170.0f) * kDegToRad;
    return Mat4::perspective(fov, aspect, zn, zf);
}

CameraBasis cameraBasis(const Camera& cam) {
    CameraBasis b;
    b.pos = cam.position();
    b.fwd = normalize(cam.target - b.pos);
    b.right = normalize(cross(b.fwd, Vec3(0, 1, 0)));
    if (length(b.right) < 1e-6f) b.right = normalize(cross(b.fwd, Vec3(0, 0, 1)));
    b.up = cross(b.right, b.fwd);
    if (cam.shaken()) {
        // Unreal's rotator (pitch, yaw, roll about the camera's own forward / right / up axes), so a baked shake matches exactly.
        const Vec3 f = b.fwd, r = b.right, u = b.up;
        b.pos = b.pos + r * cam.shakeOffset.x + u * cam.shakeOffset.y - f * cam.shakeOffset.z;
        const Vec3 a = cam.shakeRotation * kDegToRad;
        const float sp = std::sin(a.x), cp = std::cos(a.x), sy = std::sin(a.y), cy = std::cos(a.y), sr = std::sin(a.z), cr = std::cos(a.z);
        b.fwd = normalize(f * (cp * cy) + r * (cp * sy) + u * sp);
        b.right = normalize(f * (sr * sp * cy - cr * sy) + r * (sr * sp * sy + cr * cy) - u * (sr * cp));
        b.up = cross(b.right, b.fwd);
    }
    return b;
}

Camera Camera::framing(const BBox& boundsIn, const Camera& base, float aspect, float margin) {
    if (!(aspect > 0) || !std::isfinite(aspect)) aspect = 1.0f;
    if (!(margin > 0) || !std::isfinite(margin)) margin = 1.15f;
    BBox bounds = boundsIn;
    const bool finite = std::isfinite(bounds.min.x) && std::isfinite(bounds.min.y) && std::isfinite(bounds.min.z) &&
                        std::isfinite(bounds.max.x) && std::isfinite(bounds.max.y) && std::isfinite(bounds.max.z);
    if (!bounds.valid() || !finite) {
        bounds.min = Vec3(-0.5f);
        bounds.max = Vec3(0.5f);
    }
    // A point (or a tiny box) still needs a visible extent.
    Vec3 size = bounds.size();
    const float maxExt = std::max(size.x, std::max(size.y, size.z));
    if (maxExt < 1e-5f) {
        bounds.min = bounds.min - Vec3(0.5f);
        bounds.max = bounds.max + Vec3(0.5f);
    }
    const Vec3 c = bounds.center();
    const float radius = std::max(length(bounds.size()) * 0.5f, 1e-4f);

    Camera cam = base;
    cam.target = c;
    cam.pitch = clampT(base.pitch, -89.0f, 89.0f);
    cam.distance = 1.0f; // only the orientation is needed for the basis
    const CameraBasis b = cameraBasis(cam);

    Vec3 corners[8];
    for (int i = 0; i < 8; ++i)
        corners[i] = Vec3((i & 1) ? bounds.max.x : bounds.min.x, (i & 2) ? bounds.max.y : bounds.min.y, (i & 4) ? bounds.max.z : bounds.min.z);

    float maxFwd = -1e30f;
    if (base.ortho) {
        float halfH = 0;
        for (const Vec3& p : corners) {
            const Vec3 r = p - c;
            halfH = std::max(halfH, std::max(std::abs(dot(r, b.up)), std::abs(dot(r, b.right)) / aspect));
            maxFwd = std::max(maxFwd, dot(r, b.fwd));
        }
        cam.orthoHeight = std::max(2.0f * halfH * margin, 1e-4f);
        cam.distance = 2.0f * radius + std::max(base.nearZ, 1e-5f) * 4.0f + 0.1f;
    } else {
        const float tanY = std::tan(clampT(base.fovY, 1.0f, 170.0f) * kDegToRad * 0.5f);
        const float tanX = tanY * aspect;
        float d = 0;
        for (const Vec3& p : corners) {
            const Vec3 r = p - c;
            const float fz = dot(r, b.fwd);
            // Depth of the corner (d - fz) must satisfy |x| / depth <= tan / margin on both axes.
            const float need = fz + margin * std::max(std::abs(dot(r, b.right)) / tanX, std::abs(dot(r, b.up)) / tanY);
            d = std::max(d, need);
            d = std::max(d, fz + std::max(base.nearZ, 1e-5f) * 4.0f);
            maxFwd = std::max(maxFwd, fz);
        }
        cam.distance = std::max(d, 1e-3f);
    }
    // Keep the whole box in front of the far plane.
    cam.farZ = std::max(base.farZ, cam.distance + 2.0f * radius * 1.1f + 1.0f);
    return cam;
}

bool parseShadeMode(std::string_view s, ShadeMode& out) {
    if (s == "lit") out = ShadeMode::Lit;
    else if (s == "unlit") out = ShadeMode::Unlit;
    else if (s == "uv") out = ShadeMode::UV;
    else if (s == "normals") out = ShadeMode::Normals;
    else return false;
    return true;
}

bool parseBlendMode(std::string_view s, BlendMode& out) {
    if (s == "opaque") out = BlendMode::Opaque;
    else if (s == "alpha") out = BlendMode::Alpha;
    else if (s == "additive") out = BlendMode::Additive;
    else return false;
    return true;
}

bool parseVolumeOutput(std::string_view s, VolumeOutput& out) {
    if (s == "beauty") out = VolumeOutput::Beauty;
    else if (s == "alpha") out = VolumeOutput::Alpha;
    else if (s == "sixway_positive") out = VolumeOutput::SixWayPositive;
    else if (s == "sixway_negative") out = VolumeOutput::SixWayNegative;
    else if (s == "toon_data") out = VolumeOutput::ToonData;
    else return false;
    return true;
}

bool parseChannelView(std::string_view s, ChannelView& out) {
    if (s == "rgba") out = ChannelView::RGBA;
    else if (s == "rgb") out = ChannelView::RGB;
    else if (s == "r") out = ChannelView::R;
    else if (s == "g") out = ChannelView::G;
    else if (s == "b") out = ChannelView::B;
    else if (s == "a") out = ChannelView::A;
    else return false;
    return true;
}

} // namespace vfx
