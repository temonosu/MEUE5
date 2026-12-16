// Decal setup shared by the CPU and GPU scene renderers. Spec: docs/spec/24-decals.md §4.2
#include "render/scene_decal.h"

#include <algorithm>
#include <cmath>

namespace vfx {

void decalFootprint(const SceneItem& it, Vec3 out[4]) {
    const Mat4& M = it.transform;
    out[0] = M.transformPoint(Vec3(-0.5f, 0, -0.5f));
    out[1] = M.transformPoint(Vec3(0.5f, 0, -0.5f));
    out[2] = M.transformPoint(Vec3(0.5f, 0, 0.5f));
    out[3] = M.transformPoint(Vec3(-0.5f, 0, 0.5f));
}

namespace {

bool finiteMat(const Mat4& M) {
    for (float v : M.m)
        if (!std::isfinite(v)) return false;
    return true;
}

int lodFor(const ImagePtr& img, float pxArea, Vec2 scale) {
    if (!img || img->empty() || !(pxArea > 0)) return 0;
    const float texels = std::abs(scale.x * scale.y) * (float)img->width * (float)img->height;
    const float r = texels / pxArea;
    if (!(r > 1.0f) || !std::isfinite(r)) return 0;
    return clampT((int)std::floor(0.5f * std::log2(r)), 0, 13);
}

} // namespace

std::vector<DecalSetup> setupDecals(const Scene& scene, const Mat4& vp, int W, int H) {
    std::vector<DecalSetup> out;
    for (size_t i = 0; i < scene.items.size(); ++i) {
        const SceneItem& it = scene.items[i];
        if (!isDecal(it)) continue;
        const Mat4& M = it.transform;
        if (!finiteMat(M)) continue;
        const Vec3 ax = M.transformDir(Vec3(1, 0, 0)), ay = M.transformDir(Vec3(0, 1, 0)), az = M.transformDir(Vec3(0, 0, 1));
        const float det = dot(cross(ax, ay), az);
        if (!(std::abs(det) > 1e-12f) || !std::isfinite(det)) continue;
        DecalSetup d;
        d.item = &it;
        d.index = (int)i;
        d.worldToBox = M.inverse();
        if (!finiteMat(d.worldToBox)) continue;
        d.U = normalize(ax);
        d.V = normalize(az);
        d.D = -normalize(ay);
        decalFootprint(it, d.footprint);
        // Screen area of the projected footprint (all corners in front of the camera), else LOD 0.
        float sx[4], sy[4];
        bool front = true;
        for (int k = 0; k < 4; ++k) {
            const Vec4 c = vp.transform(Vec4(d.footprint[k], 1.0f));
            if (!(c.w > 1e-6f)) {
                front = false;
                break;
            }
            sx[k] = (c.x / c.w * 0.5f + 0.5f) * (float)W;
            sy[k] = (0.5f - c.y / c.w * 0.5f) * (float)H;
        }
        float pxArea = 0;
        if (front) {
            for (int k = 0; k < 4; ++k) {
                const int j = (k + 1) & 3;
                pxArea += sx[k] * sy[j] - sx[j] * sy[k];
            }
            pxArea = 0.5f * std::abs(pxArea);
        }
        const SceneMaterial& m = it.material;
        d.lod[0] = front ? lodFor(m.texture, pxArea, Vec2(1, 1)) : 0;
        d.lod[1] = front ? lodFor(it.decal.normal, pxArea, Vec2(1, 1)) : 0;
        d.lod[2] = front ? lodFor(it.decal.emissive, pxArea, Vec2(1, 1)) : 0;
        d.lod[3] = front ? lodFor(m.erosionTexture, pxArea, m.erosionUvScale) : 0;
        out.push_back(d);
    }
    std::stable_sort(out.begin(), out.end(), [](const DecalSetup& a, const DecalSetup& b) {
        if (a.item->sortPriority != b.item->sortPriority) return a.item->sortPriority < b.item->sortPriority;
        return a.index < b.index;
    });
    return out;
}

} // namespace vfx
