// geo.particlesurface — particles -> smooth level set (Zhu-Bridson) -> marching cubes -> optional
// Taubin smoothing, with N and an optional velocity attribute. Spec: docs/spec/20-liquids.md §3 REQ-LIQUID-022
#include "core/node.h"
#include "core/parallel.h"
#include "nodes/liquid/liquid_common.h"

#include <algorithm>

namespace vfx {
namespace {

constexpr int kMaxAxis = 256;
constexpr size_t kMaxVoxels = 8u * 1024u * 1024u;

void cookParticleSurface(CookContext& ctx) {
    GeometryPtr geo = ctx.geo(0);
    VolumePtr velVol = ctx.volume(1);
    if (velVol && (velVol->empty() || velVol->components < 3)) velVol = nullptr;
    const bool wantVel = ctx.b("velocity");
    const size_t np = geo->pointCount();
    auto out = std::make_shared<Geometry>();
    if (np == 0) {
        ctx.setOutput(out);
        return;
    }
    const Attribute* pscale = geo->points.find("pscale");
    if (pscale && pscale->type != AttribType::Float) pscale = nullptr;
    const Attribute* vAttr = geo->points.find("v");
    if (vAttr && (vAttr->type != AttribType::Float || vAttr->tupleSize < 3)) vAttr = nullptr;
    const float baseRadius = std::max(1e-5f, ctx.f("radius"));
    const float rscale = std::max(1e-3f, ctx.f("radius_scale"));
    const float influence = clampT(ctx.f("influence"), 1.0f, 8.0f);
    const float offset = ctx.f("surface_offset");

    // Valid particles and their radii.
    std::vector<int> idx;
    std::vector<float> rad;
    idx.reserve(np);
    rad.reserve(np);
    BBox b;
    double rsum = 0;
    float rmax = 0;
    for (size_t i = 0; i < np; ++i) {
        const Vec3 p = geo->P(i);
        const float r = pscale ? pscale->getFloat(i) * rscale : baseRadius;
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || !std::isfinite(r) || r <= 0) continue;
        if (std::abs(p.x) > 1e6f || std::abs(p.y) > 1e6f || std::abs(p.z) > 1e6f) continue;
        idx.push_back((int)i);
        rad.push_back(std::max(r, 1e-5f));
        b.expand(p);
        rsum += r;
        rmax = std::max(rmax, r);
    }
    if (idx.empty()) {
        ctx.setOutput(out);
        return;
    }
    const float rmean = (float)(rsum / (double)idx.size());
    const float requested = ctx.f("voxel_size") > 0 && std::isfinite(ctx.f("voxel_size")) ? ctx.f("voxel_size") : rmean;
    const float R = influence * rmax; // largest kernel radius
    const float pad = R + std::max(0.0f, offset);
    // The grid spans the particle bounds + pad + 2 voxels per side. Cells per axis = ceil(extent / voxel)
    // (as cubicGridVoxel), i.e. (s + 2 pad) / voxel + 4 rounded up: solve for the smallest voxel that keeps
    // every axis <= kMaxAxis, then grow it until the total is <= kMaxVoxels (the count falls monotonically,
    // and at the per-axis bound it is at most 2x over, so a few 1.02x steps suffice).
    const Vec3 s0 = b.max - b.min + Vec3(2.0f * pad);
    const float ext0 = std::max(s0.x, std::max(s0.y, s0.z));
    if (!std::isfinite(ext0) || !std::isfinite(requested)) ctx.fail("particle bounds or radii are not finite; check P / pscale / radius");
    auto cells = [&](float v, double& nx, double& ny, double& nz) { // the same arithmetic as cubicGridVoxel
        const Vec3 m(pad + 2.0f * v), size = (b.max + m) - (b.min - m);
        const float h = std::max(v, 1e-6f);
        nx = std::max(1.0, (double)std::ceil(size.x / h - 1e-4f));
        ny = std::max(1.0, (double)std::ceil(size.y / h - 1e-4f));
        nz = std::max(1.0, (double)std::ceil(size.z / h - 1e-4f));
        return nx <= kMaxAxis && ny <= kMaxAxis && nz <= kMaxAxis && nx * ny * nz <= (double)kMaxVoxels;
    };
    float voxel = std::max({requested, 1e-5f, ext0 / (float)(kMaxAxis - 8)});
    double nx = 0, ny = 0, nz = 0;
    for (int guard = 0; guard < 400 && !cells(voxel, nx, ny, nz); ++guard) voxel *= 1.02f;
    if (!cells(voxel, nx, ny, nz))
        ctx.fail("the level-set grid for these particles would need " + std::to_string((long long)nx) + " x " + std::to_string((long long)ny) + " x " +
                 std::to_string((long long)nz) + " voxels (limit 256 per axis, 8M in total); raise voxel_size or reduce the particle spread");
    if (voxel > requested * 1.0001f)
        ctx.warn("particle bounds need more than 256 voxels per axis (or 8M voxels) at a voxel size of " + std::to_string(requested) +
                 ": the voxel size was increased to " + std::to_string(voxel) + "; raise voxel_size or reduce the particle spread");
    const float margin = pad + 2.0f * voxel;
    const Vec3 lo = b.min - Vec3(margin), hi = b.max + Vec3(margin);
    auto vol = liquid::cubicGridVoxel(lo, hi, voxel, 1);
    vol->name = "surface";
    const int n[3] = {vol->nx, vol->ny, vol->nz};
    const size_t nv = vol->voxelCount();
    const Vec3 cs = vol->cellSize();

    // Zhu-Bridson accumulation per z slice (particles in input order -> deterministic sums).
    std::vector<std::vector<int>> slices((size_t)n[2]);
    for (size_t k = 0; k < idx.size(); ++k) {
        const float pz = geo->P((size_t)idx[k]).z, Rk = influence * rad[k];
        const int z0 = clampT((int)std::floor((pz - Rk - vol->bmin.z) / cs.z - 0.5f), 0, n[2] - 1);
        const int z1 = clampT((int)std::ceil((pz + Rk - vol->bmin.z) / cs.z - 0.5f), 0, n[2] - 1);
        for (int z = z0; z <= z1; ++z) slices[(size_t)z].push_back((int)k);
    }
    const bool accVel = wantVel && !velVol && vAttr;
    std::vector<float> sw(nv, 0.0f), sr(nv, 0.0f);
    std::vector<Vec3> sp(nv, Vec3(0)), sv(accVel ? nv : 0, Vec3(0));
    parallelFor(0, n[2], 1, [&](int64_t z0, int64_t z1) {
        for (int z = (int)z0; z < (int)z1; ++z)
            for (int k : slices[(size_t)z]) {
                const Vec3 p = geo->P((size_t)idx[(size_t)k]);
                const float r = rad[(size_t)k], Rk = influence * r, invR2 = 1.0f / (Rk * Rk);
                const Vec3 v = accVel ? vAttr->getVec3((size_t)idx[(size_t)k]) : Vec3(0);
                const int x0 = clampT((int)std::floor((p.x - Rk - vol->bmin.x) / cs.x - 0.5f), 0, n[0] - 1);
                const int x1 = clampT((int)std::ceil((p.x + Rk - vol->bmin.x) / cs.x - 0.5f), 0, n[0] - 1);
                const int y0 = clampT((int)std::floor((p.y - Rk - vol->bmin.y) / cs.y - 0.5f), 0, n[1] - 1);
                const int y1 = clampT((int)std::ceil((p.y + Rk - vol->bmin.y) / cs.y - 0.5f), 0, n[1] - 1);
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x) {
                        const float s2 = length2(vol->cellCenter(x, y, z) - p) * invR2;
                        if (s2 >= 1) continue;
                        const float t = 1 - s2;
                        const float w = t * t * t;
                        const size_t i = vol->index(x, y, z);
                        sw[i] += w;
                        sp[i] += p * w;
                        sr[i] += r * w;
                        if (accVel) sv[i] += v * w;
                    }
            }
    });
    const float far = R + 2.0f * voxel;
    parallelFor(0, (int64_t)nv, 4096, [&](int64_t a, int64_t e) {
        for (int64_t i = a; i < e; ++i) {
            if (sw[(size_t)i] <= 0) { vol->data[(size_t)i] = far; continue; }
            const int x = (int)(i % n[0]), y = (int)((i / n[0]) % n[1]), z = (int)(i / ((int64_t)n[0] * n[1]));
            const Vec3 xbar = sp[(size_t)i] / sw[(size_t)i];
            const float rbar = sr[(size_t)i] / sw[(size_t)i];
            vol->data[(size_t)i] = std::min(far, length(vol->cellCenter(x, y, z) - xbar) - rbar);
        }
    });

    // Level-set smoothing: separable [1 2 1] / 4 per axis, inside the narrow band only.
    const int smoothIt = clampT(ctx.i("smoothing"), 0, 20);
    if (smoothIt > 0) {
        std::vector<float> tmp(nv);
        const float bandW = 3.0f * voxel;
        for (int it = 0; it < smoothIt; ++it)
            for (int a = 0; a < 3; ++a) {
                if (n[a] < 3) continue;
                const size_t stride = a == 0 ? 1 : a == 1 ? (size_t)n[0] : (size_t)n[0] * n[1];
                parallelFor(0, (int64_t)nv, 8192, [&](int64_t s, int64_t e) {
                    for (int64_t i = s; i < e; ++i) {
                        const float c = vol->data[(size_t)i];
                        const int coord = a == 0 ? (int)(i % n[0]) : a == 1 ? (int)((i / n[0]) % n[1]) : (int)(i / ((int64_t)n[0] * n[1]));
                        if (std::abs(c) > bandW || coord == 0 || coord == n[a] - 1) { tmp[(size_t)i] = c; continue; }
                        tmp[(size_t)i] = 0.25f * vol->data[(size_t)i - stride] + 0.5f * c + 0.25f * vol->data[(size_t)i + stride];
                    }
                });
                vol->data.swap(tmp);
            }
    }
    if (offset != 0)
        for (float& v : vol->data) v -= offset;

    liquid::IsoOptions opt;
    opt.iso = 0;
    opt.insideAbove = false;
    opt.closeBoundary = true;
    opt.normals = 0;
    if (!liquid::isosurface(*vol, opt, *out, [&]() { return ctx.cancelled(); })) ctx.fail("cancelled");
    const int meshSmooth = clampT(ctx.i("mesh_smoothing"), 0, 100);
    if (meshSmooth > 0) {
        liquid::taubinSmooth(*out, meshSmooth);
        out->computePointNormals();
    }

    if (wantVel && (velVol || vAttr)) {
        Attribute& va = out->points.addFloat("v", 3);
        if (velVol) {
            for (size_t i = 0; i < out->pointCount(); ++i) va.setVec3(i, velVol->sampleVector(out->P(i)));
        } else {
            // Average velocity per voxel; voxels without particles take the mean of valid neighbours.
            auto vel = std::make_shared<Volume>(n[0], n[1], n[2], 3, vol->bmin, vol->bmax);
            std::vector<uint8_t> valid(nv, 0);
            for (size_t i = 0; i < nv; ++i)
                if (sw[i] > 0) {
                    const Vec3 v = sv[i] / sw[i];
                    vel->data[i * 3] = v.x;
                    vel->data[i * 3 + 1] = v.y;
                    vel->data[i * 3 + 2] = v.z;
                    valid[i] = 1;
                }
            for (int pass = 0; pass < 2; ++pass) {
                std::vector<uint8_t> nvalid = valid;
                std::vector<float> nd = vel->data;
                parallelFor(0, (int64_t)nv, 4096, [&](int64_t s, int64_t e) {
                    for (int64_t i = s; i < e; ++i) {
                        if (valid[(size_t)i]) continue;
                        const int x = (int)(i % n[0]), y = (int)((i / n[0]) % n[1]), z = (int)(i / ((int64_t)n[0] * n[1]));
                        Vec3 acc(0);
                        int cnt = 0;
                        const int off[6][3] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};
                        for (const auto& o : off) {
                            const int xx = x + o[0], yy = y + o[1], zz = z + o[2];
                            if (xx < 0 || yy < 0 || zz < 0 || xx >= n[0] || yy >= n[1] || zz >= n[2]) continue;
                            const size_t j = vol->index(xx, yy, zz);
                            if (!valid[j]) continue;
                            acc += Vec3(vel->data[j * 3], vel->data[j * 3 + 1], vel->data[j * 3 + 2]);
                            ++cnt;
                        }
                        if (cnt == 0) continue;
                        acc /= (float)cnt;
                        nd[(size_t)i * 3] = acc.x;
                        nd[(size_t)i * 3 + 1] = acc.y;
                        nd[(size_t)i * 3 + 2] = acc.z;
                        nvalid[(size_t)i] = 1;
                    }
                });
                valid.swap(nvalid);
                vel->data.swap(nd);
            }
            for (size_t i = 0; i < out->pointCount(); ++i) va.setVec3(i, vel->sampleVector(out->P(i)));
        }
    }
    ctx.setOutput(out);
}

NodeTypeDef makeParticleSurface() {
    NodeTypeDef d;
    d.name = "geo.particlesurface";
    d.label = "Particle Surface";
    d.category = "Geometry/Volume";
    d.description =
        "Mesh a liquid from particles (sim.liquid): a Zhu-Bridson level set (distance to the kernel-weighted mean particle "
        "position minus the mean radius), narrow-band smoothing, marching cubes and optional Taubin mesh smoothing. Output "
        "is a watertight triangle mesh with N and (optionally) the particle velocity v per vertex, ready for out.vat (fluid).";
    d.inputs = {geoIn("particles"), volumeIn("velocity", true)};
    d.inputs[1].help = "Optional vector volume sampled for the vertex velocity instead of the particles' v.";
    d.outputs = {geoOut()};
    d.params = {
        P::Float("radius", 0.05).range(0.001, 1).minHard(1e-5).tip("Particle radius (metres) when the points have no pscale attribute."),
        P::Float("radius_scale", 2).range(0.1, 5).minHard(1e-3).tip("Particle radius = pscale * radius_scale (sim.liquid's pscale is half the particle spacing)."),
        P::Float("influence", 2).hardRange(1, 8).tip("Neighbourhood radius / particle radius for the smooth level set; larger = smoother, blobs merge more."),
        P::Float("voxel_size", 0).range(0, 0.2).minHard(0).tip("Voxel size of the level set (metres). 0 = the mean particle radius. Raised (with a warning) so the grid stays within 256 voxels per axis and 8M voxels."),
        P::Int("smoothing", 2).hardRange(0, 20).tip("Level-set smoothing passes inside the narrow band (rounds off particle bumps)."),
        P::Float("surface_offset", 0).range(-0.1, 0.1).tip("Grow (> 0) or shrink (< 0) the surface by this distance (metres)."),
        P::Int("mesh_smoothing", 0).hardRange(0, 100).tip("Taubin smoothing iterations on the mesh (keeps the volume, removes stair steps)."),
        P::Bool("velocity", true).tip("Write the particle velocity v on the mesh points (motion blur, foam masks)."),
    };
    d.cook = cookParticleSurface;
    return d;
}
VFX_REGISTER_NODE(makeParticleSurface);

} // namespace
} // namespace vfx
