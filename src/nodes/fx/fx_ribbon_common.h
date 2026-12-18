// Shared by fx.ribbon and fx.beam: parameters, the path pipeline (clean -> per-point values -> polylines),
// the ribbon material and the baked "geometry" output. Spec: docs/spec/23-ribbons.md §3.4, §4.
#pragma once
#include "core/ribbon.h"
#include "nodes/fx/fx_common.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace vfx::fx {

using RibbonPoint = RibbonPathPoint;

// Width, facing, twist, colour / alpha along the length and over the age.
inline std::vector<ParamDef> ribbonShapeParams(const std::string& widthShowIf = {}, bool fadeTail = true) {
    ParamDef width = P::Float("width", 0.2).range(0, 2).minHard(0).tip("Full width of the ribbon in metres (UE RibbonWidth / 100).");
    if (!widthShowIf.empty()) width.showIf(widthShowIf);
    return {
        width,
        P::Ramp("width_over_length", Ramp::constant(1))
            .tip("Width multiplier along the ribbon: 0 = head (newest point), 1 = tail. A tapering trail: 1 -> 0."),
        P::Ramp("width_over_age", Ramp::constant(1)).tip("Width multiplier over each point's normalised age (age / max_age, or nage)."),
        P::Ramp("size_over_life", Ramp::constant(1)).tip("Width multiplier over the layer's normalised life."),
        P::Bool("use_point_width", true).tip("Multiply the width by the input's point attribute 'width' (geo.lightning thins its branches with it)."),
        P::Menu("facing", {"camera", "normal", "side", "horizontal"}, 0)
            .tip("camera: the strip turns to the camera (UE Screen); normal: it faces the points' N or facing_vector (UE Custom); side: "
                 "the points' 'side' attribute or facing_vector is the width direction (UE Custom Side Vector, no twist); horizontal: "
                 "lies flat, facing +Y."),
        P::Vec3("facing_vector", 0, 1, 0).range(-1, 1).tip("facing = normal / side: the facing (side) vector of points that have no N (side) attribute."),
        P::Float("twist", 0).range(-180, 180).tip("Rotation of the strip about its centre line in degrees (camera / normal facing; UE RibbonTwist)."),
        P::Float("twist_over_length", 0).range(-720, 720).tip("Extra twist in degrees added linearly from the head (0) to the tail (this value)."),
        P::ColorRamp("color_over_length", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}))
            .tip("Colour along the ribbon (0 = head, 1 = tail); its alpha multiplies the alpha. White-hot head -> orange -> red tail."),
        P::Ramp("alpha_over_length", fadeTail ? Ramp::floatKeys({{0.0f, 1.0f}, {1.0f, 0.0f}}) : Ramp::constant(1))
            .tip(fadeTail ? "Alpha along the ribbon (default: fades out to the tail)." : "Alpha along the beam from start (0) to end (1)."),
        P::ColorRamp("color_over_age", Ramp::colorKeys({{0.0f, Vec4(1, 1, 1, 1)}, {1.0f, Vec4(1, 1, 1, 1)}}))
            .tip("Colour over each point's normalised age (alpha multiplies the alpha)."),
        P::Ramp("alpha_over_age", Ramp::constant(1)).tip("Alpha over each point's normalised age."),
        P::Bool("use_point_color", true).tip("Multiply by the input's point Cd and Alpha."),
    };
}

// UV distribution along the ribbon and the base texture transform.
inline std::vector<ParamDef> ribbonUvParams() {
    return {
        P::Menu("uv_mode", {"stretch", "tile", "per_segment"}, 0)
            .tip("U along the ribbon: stretch = 0 at the head to 1 at the tail (UE Non-Uniform Scale (By Total Length)); tile = arc "
                 "length / tile_length (UE Tiled (By Segment Length)); per_segment = point index / (points - 1) (UE Uniform Scale (By "
                 "Segment)). V runs 0 -> 1 across the width."),
        P::Float("tile_length", 1).range(0.05, 10).minHard(0.0001).tip("uv_mode = tile: metres per texture repeat (UE Tiling Length = x 100 cm).").showIf("uv_mode==tile"),
        P::Vec2("uv_scale", 1, 1).range(0.1, 8).tip("Base texture tiling (uv x scale)."),
        P::Vec2("uv_offset", 0, 0).range(-1, 1).tip("Base texture UV offset."),
        P::Vec2("uv_scroll", 0, 0).range(-4, 4).tip("Base texture scroll speed in UV per second (UE Panner): (-2, 0) streams the texture toward the tail."),
    };
}

// Path cleanup and the bake output.
inline std::vector<ParamDef> ribbonPathParams() {
    return {
        P::Int("subdivisions", 0).hardRange(0, 16).tip("Catmull-Rom points inserted per segment (smooth curves from few samples)."),
        P::Float("min_segment", 0.001).range(0, 0.1).minHard(0).tip("Points closer than this (m) to the previous one are merged (a still source collapses)."),
        P::Float("max_length", 0).range(0, 20).minHard(0).tip("> 0: the ribbon is cut at this arc length from the head (metres)."),
        P::Int("resample_count", 0).hardRange(0, 4096)
            .tip("> 0: every ribbon is resampled to exactly this many points at equal arc length (fixed topology for out.vat / out.mesh "
                 "of the 'geometry' output)."),
        P::Int("max_ribbons", 2000).hardRange(1, 100000).tip("At most this many ribbons are drawn (warning above it)."),
        P::Vec3("bake_view", 0, 0, 1).range(-1, 1).tip("'geometry' output: camera-facing ribbons are baked facing this direction (toward the viewer)."),
    };
}

// Material: blend, look, erosion, distortion and flow-map parameters (fx.mesh vocabulary, no fresnel / flipbook).
inline std::vector<ParamDef> ribbonMaterialParams() {
    std::vector<ParamDef> v{
        blendParam(2),
        P::Float("distortion_strength", 0.05).range(0, 0.3).hardRange(-10, 10).tip("UV offset at full distortion (RG = 0 or 1)."),
        P::Vec2("distortion_uv_scale", 1, 1).range(0.1, 8).tip("Distortion texture tiling."),
        P::Vec2("distortion_uv_scroll", 0, 0.5).range(-4, 4).tip("Distortion scroll speed in UV per second."),
        P::Float("refraction", 0).range(0, 0.5).hardRange(0, 10)
            .tip("Heat haze behind the ribbon (camera-facing ribbons need a distortion texture: its RG is the offset direction)."),
    };
    for (ParamDef& p : lookParams()) v.push_back(std::move(p));
    for (ParamDef& p : erosionParams()) v.push_back(std::move(p));
    for (ParamDef& p : flowParams()) v.push_back(std::move(p));
    return v;
}

struct RibbonSourceInfo {
    std::string source;          // curves | trail | blade | particles | beam
    bool ageFromMaxAge = false;  // trail / blade: t_age = age / max_age
    float maxAge = 0;            // seconds
    float spawnRate = 0;         // history samples per second (trail / blade)
    bool forceSide = false;      // blade: Custom Side Vector
    bool widthFromPoints = false;// blade: the path width already is the blade width (width parameter unused)
    Vec3 beamStart{0}, beamEnd{0};
};

// Steps 2-4 of §3.4: clean every path, compute width / colour / alpha / U / twist per point and write the
// polylines and the layer description into `item`.
inline void finishRibbons(CookContext& ctx, std::vector<RibbonPath>& paths, const LayerTime& lt, const RibbonSourceInfo& src, SceneItem& item) {
    const int maxRibbons = std::clamp(ctx.i("max_ribbons"), 1, 100000);
    if ((int)paths.size() > maxRibbons) {
        ctx.warn("drawing only " + std::to_string(maxRibbons) + " of " + std::to_string(paths.size()) + " ribbons (max_ribbons)");
        paths.resize((size_t)maxRibbons);
    }
    const float minSeg = std::max(0.0f, ctx.f("min_segment"));
    const float maxLen = std::max(0.0f, ctx.f("max_length"));
    const int subdiv = std::clamp(ctx.i("subdivisions"), 0, 16);
    const int resample = std::clamp(ctx.i("resample_count"), 0, 4096);
    const float W = src.widthFromPoints ? 1.0f : std::max(0.0f, ctx.f("width"));
    const bool usePointWidth = src.widthFromPoints || ctx.b("use_point_width");
    const bool usePointColor = ctx.b("use_point_color");
    const Ramp &wol = ctx.ramp("width_over_length"), &woa = ctx.ramp("width_over_age"), &col = ctx.ramp("color_over_length"),
               &aol = ctx.ramp("alpha_over_length"), &coa = ctx.ramp("color_over_age"), &aoa = ctx.ramp("alpha_over_age");
    const float lifeW = ctx.ramp("size_over_life").evalFloat(lt.t);
    const int uvMode = ctx.menu("uv_mode"); // stretch, tile, per_segment
    const float tileLen = std::max(1e-4f, ctx.f("tile_length"));
    const float twist = ctx.f("twist"), twistLen = ctx.f("twist_over_length");
    const float maxAge = std::max(1e-6f, src.maxAge);

    auto g = std::make_shared<Geometry>();
    Attribute &aw = g->points.addFloat("width", 1, kDefaultRibbonWidth), &au = g->points.addFloat("ribbonu"), &acd = g->points.addFloat("Cd", 3, 1.0f),
              &aal = g->points.addFloat("Alpha", 1, 1.0f), &an = g->points.addFloat("N", 3), &as = g->points.addFloat("side", 3),
              &atw = g->points.addFloat("twist");
    // Head of the first ribbon for export (spawn position / side vector), also when its path collapses to nothing.
    for (const RibbonPath& path : paths) {
        if (path.empty()) continue;
        const RibbonPoint& h = path.front();
        item.ribbon.hasHead = true;
        item.ribbon.head = h.p;
        item.ribbon.side = h.side;
        if (src.forceSide) item.ribbon.bladeLength = W * lifeW * (usePointWidth ? h.width : 1.0f);
        break;
    }
    for (RibbonPath& path : paths) {
        mergeClosePoints(path, minSeg);
        if (maxLen > 0) trimToLength(path, maxLen);
        if (subdiv > 0) catmullRomSubdivide(path, subdiv);
        if (resample > 0) resampleByArcLength(path, resample);
        if (path.size() < 2 && !(resample > 0 && !path.empty())) continue;
        const std::vector<float> s = pathArcLengths(path);
        const float L = s.back();
        const size_t n = path.size();
        std::vector<int> ids(n);
        for (size_t i = 0; i < n; ++i) {
            const RibbonPoint& q = path[i];
            // A zero-length path (a blade that has not moved yet) uses the index fraction, so the length ramps
            // still run head -> tail (out.vat copies UV / Cd / Alpha from its first frame).
            const float tLen = L > 0 ? s[i] / L : (n > 1 ? (float)i / (float)(n - 1) : 0.0f);
            float tAge = src.ageFromMaxAge ? q.age / maxAge : (q.nage >= 0 ? q.nage : tLen);
            tAge = saturate(std::isfinite(tAge) ? tAge : 0.0f);
            float w = W * wol.evalFloat(tLen) * woa.evalFloat(tAge) * lifeW * (usePointWidth ? q.width : 1.0f);
            if (!std::isfinite(w) || w < 0) w = 0;
            const Vec4 cl = col.eval(tLen), ca = coa.eval(tAge);
            const Vec3 cd = cl.xyz() * ca.xyz() * (usePointColor ? q.cd : Vec3(1.0f));
            const float al = cl.w * aol.evalFloat(tLen) * ca.w * aoa.evalFloat(tAge) * (usePointColor ? q.alpha : 1.0f);
            float u = tLen;
            if (uvMode == 1) u = s[i] / tileLen;
            else if (uvMode == 2) u = n > 1 ? (float)i / (float)(n - 1) : 0.0f;
            const int p = g->addPoint(q.p);
            ids[i] = p;
            aw.setFloat((size_t)p, w);
            au.setFloat((size_t)p, u);
            acd.setVec3((size_t)p, cd);
            aal.setFloat((size_t)p, al);
            an.setVec3((size_t)p, q.n);
            as.setVec3((size_t)p, q.side);
            atw.setFloat((size_t)p, twist + twistLen * tLen);
        }
        g->addPrim(ids, false);
    }
    item.kind = SceneItemKind::Ribbons;
    item.geometry = g;
    item.life = lt.t;
    item.age = lt.age;
    item.sortPriority = ctx.i("sort_priority");
    if (src.forceSide || ctx.menuIs("facing", "side")) item.ribbonFacing = RibbonFacing::Side;
    else if (ctx.menuIs("facing", "normal") || ctx.menuIs("facing", "horizontal")) item.ribbonFacing = RibbonFacing::Normal;
    else item.ribbonFacing = RibbonFacing::Camera;
    SceneRibbonInfo& ri = item.ribbon;
    ri.source = src.source;
    ri.uvMode = uvMode == 1 ? "tile" : uvMode == 2 ? "per_segment" : "stretch";
    ri.tileLength = tileLen;
    ri.maxAge = src.maxAge;
    ri.spawnRate = src.spawnRate;
    ri.maxLength = maxLen;
    ri.subdivisions = subdiv;
    ri.ribbons = (int)g->primCount();
    ri.beamStart = src.beamStart;
    ri.beamEnd = src.beamEnd;
}

// Facing / side vectors a source writes into its path points: the point attributes when present, else
// facing_vector (horizontal: +Y).
struct RibbonFacingDefaults {
    Vec3 n{0, 1, 0}, side{0, 1, 0};
    bool horizontal = false;
};
inline RibbonFacingDefaults ribbonFacingDefaults(const CookContext& ctx) {
    RibbonFacingDefaults d;
    const Vec3 fv = ctx.v3("facing_vector");
    d.horizontal = ctx.menuIs("facing", "horizontal");
    d.n = d.horizontal ? Vec3(0, 1, 0) : fv;
    d.side = fv;
    return d;
}

// Step 4 of §3.4: the material (fx.mesh semantics, always two-sided, vertex colour on).
inline void applyRibbonMaterial(CookContext& ctx, SceneItem& item, const LayerTime& lt, int portGeo, int portTex, int portEro, int portDist,
                                int portFlow = -1) {
    ImagePtr tex = optImage(ctx, portTex), ero = optImage(ctx, portEro), dist = optImage(ctx, portDist);
    SceneMaterial& m = item.material;
    m.blend = blendFromMenu(ctx);
    m.lit = ctx.b("lit");
    m.doubleSided = true;
    m.useVertexColor = true;
    const Vec4 c = ctx.ramp("color_over_life").eval(lt.t);
    m.tint = ctx.v4("tint") * c;
    m.tint.w *= ctx.ramp("alpha_over_life").evalFloat(lt.t);
    m.emissive = std::max(0.0f, ctx.f("emissive") * ctx.ramp("emissive_over_life").evalFloat(lt.t));
    m.texture = tex;
    m.uvScale = ctx.v2("uv_scale");
    m.uvScroll = ctx.v2("uv_scroll");
    m.uvOffset = ctx.v2("uv_offset") + m.uvScroll * lt.age;
    if (ero) {
        m.erosionTexture = ero;
        applyErosion(ctx, m, lt.t, lt.age);
    }
    if (dist) {
        m.distortionTexture = dist;
        m.distortionStrength = ctx.f("distortion_strength");
        m.distortionUvScale = ctx.v2("distortion_uv_scale");
        m.distortionUvScroll = ctx.v2("distortion_uv_scroll");
        m.distortionUvOffset = m.distortionUvScroll * lt.age;
    }
    m.depthFade = std::max(0.0f, ctx.f("depth_fade"));
    m.refraction = std::max(0.0f, ctx.f("refraction"));
    if (m.refraction > 0 && !dist && item.ribbonFacing == RibbonFacing::Camera)
        ctx.warn("refraction needs a distortion texture on camera-facing ribbons (their normal points at the camera, so nothing shifts)");
    m.sources.geometry = portGeo >= 0 ? upstreamName(ctx, portGeo) : std::string();
    m.sources.texture = tex ? upstreamName(ctx, portTex) : "";
    m.sources.erosion = ero ? upstreamName(ctx, portEro) : "";
    m.sources.distortion = dist ? upstreamName(ctx, portDist) : "";
    if (portFlow >= 0) applyFlow(ctx, m, lt, portFlow);
}

// Output 1 ("geometry"): the ribbons as quads facing a fixed view (bake_view for camera facing), in the
// node's space. Per ribbon 2n points (a_i, b_i) with N, uv, Cd, Alpha, curveu and n - 1 quads; coincident
// points are kept, so resample_count > 0 gives a fixed topology.
inline GeometryPtr bakeRibbonGeometry(const SceneItem& item, Vec3 bakeView) {
    auto g = std::make_shared<Geometry>();
    Attribute &N = g->points.addFloat("N", 3), &uv = g->points.addFloat("uv", 2), &cd = g->points.addFloat("Cd", 3, 1.0f),
              &al = g->points.addFloat("Alpha", 1, 1.0f), &cu = g->points.addFloat("curveu");
    if (!item.geometry) return g;
    Vec3 v = normalize(bakeView);
    if (length2(v) < 0.25f) v = Vec3(0, 0, 1);
    std::vector<RibbonStrip> strips;
    buildRibbonStrips(item, RibbonView{Vec3(0), -v, true}, strips, false);
    for (const RibbonStrip& s : strips) {
        const size_t n = s.a.size();
        const int first = g->addPoints(2 * n);
        for (size_t i = 0; i < n; ++i) {
            for (int side = 0; side < 2; ++side) {
                const RibbonVertex& rv = side == 0 ? s.a[i] : s.b[i];
                const size_t p = (size_t)first + 2 * i + (size_t)side;
                g->setP(p, rv.p);
                N.setVec3(p, rv.n);
                uv.setVec2(p, rv.uv);
                cd.setVec3(p, rv.col.xyz());
                al.setFloat(p, rv.col.w);
                cu.setFloat(p, n > 1 ? (float)i / (float)(n - 1) : 0.0f);
            }
        }
        for (size_t k = 0; k + 1 < n; ++k) {
            const int a0 = first + 2 * (int)k, b0 = a0 + 1, a1 = a0 + 2, b1 = a0 + 3;
            g->addQuad(a0, b0, b1, a1);
        }
    }
    return g;
}

} // namespace vfx::fx
