// fx.ribbon — an effect layer of ribbons (trails, sword swings, streams) built from curves, the history of
// moving points, the history of a blade (2-point line) or Niagara-style ribbon-id particles.
// Spec: docs/spec/23-ribbons.md §3.4, §4.2 (REQ-RIB-010 .. 016)
#include "nodes/fx/fx_ribbon_common.h"

#include <map>
#include <unordered_map>

namespace vfx {
namespace {

using fx::RibbonPoint;

const Attribute* floatAttr(const Geometry& g, const char* name, int minTuple = 1) {
    const Attribute* a = g.points.find(name);
    return a && a->type == AttribType::Float && !a->f.empty() && a->tupleSize >= minTuple ? a : nullptr;
}

// The point attributes a ribbon point takes from its source.
struct PointAttrs {
    const Attribute *Cd, *Alpha, *width, *N, *side, *nage, *age, *life;
    explicit PointAttrs(const Geometry& g)
        : Cd(floatAttr(g, "Cd")), Alpha(floatAttr(g, "Alpha")), width(floatAttr(g, "width")), N(floatAttr(g, "N", 3)), side(floatAttr(g, "side", 3)),
          nage(floatAttr(g, "nage")), age(floatAttr(g, "age")), life(floatAttr(g, "life")) {}
    RibbonPoint point(const Geometry& g, size_t i, const fx::RibbonFacingDefaults& fd) const {
        RibbonPoint q;
        q.p = g.P(i);
        if (Cd) q.cd = Cd->tupleSize >= 3 ? Cd->getVec3(i) : Vec3(Cd->getFloat(i));
        if (Alpha) q.alpha = Alpha->getFloat(i);
        if (width) q.width = width->getFloat(i);
        q.n = N && !fd.horizontal ? N->getVec3(i) : fd.n;
        q.side = side ? side->getVec3(i) : fd.side;
        q.age = age ? age->getFloat(i) : 0.0f;
        if (nage) q.nage = nage->getFloat(i);
        else if (age && life) q.nage = age->getFloat(i) / std::max(1e-6f, life->getFloat(i));
        if (!std::isfinite(q.nage)) q.nage = 0.0f;
        return q;
    }
};

// History samples of the source for trail / blade: k = 0 is the current frame, k = K the oldest kept one.
struct History {
    std::vector<GeometryPtr> samples;
    std::vector<float> ages; // seconds
};
History history(CookContext& ctx, float maxAge, float step) {
    History h;
    const double fps = std::max(1e-6, ctx.fps());
    const int K = std::min(512, (int)std::floor(maxAge * fps / step + 1e-6));
    const double first = std::max((double)ctx.params().d("start_frame"), (double)ctx.frameStart());
    const double frame = ctx.frame();
    int kept = 0;
    for (int k = 0; k <= K; ++k) {
        if (frame - k * step < first - 1e-9) break;
        kept = k + 1;
    }
    if (kept == 0) kept = 1; // the current frame always exists
    h.samples.resize((size_t)kept);
    h.ages.resize((size_t)kept);
    // Oldest first, so simulations step forward instead of restarting for every earlier frame.
    for (int k = kept - 1; k >= 0; --k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        h.samples[(size_t)k] = ctx.geoAt(0, frame - k * step);
        h.ages[(size_t)k] = (float)(k * step / fps);
    }
    return h;
}

const Attribute* intAttr(const Geometry& g, const std::string& name) {
    const Attribute* a = name.empty() ? nullptr : g.points.find(name);
    return a && a->type == AttribType::Int && !a->i.empty() ? a : nullptr;
}

std::vector<RibbonPath> trailPaths(CookContext& ctx, const History& h, const fx::RibbonFacingDefaults& fd) {
    const std::string& idName = ctx.s("id_attribute");
    std::vector<std::unordered_map<int, int>> lookup(h.samples.size());
    std::vector<const Attribute*> ids(h.samples.size());
    for (size_t k = 0; k < h.samples.size(); ++k) {
        ids[k] = intAttr(*h.samples[k], idName);
        if (ids[k])
            for (size_t p = 0; p < h.samples[k]->pointCount(); ++p) lookup[k].emplace(ids[k]->i[p], (int)p);
    }
    const Geometry& cur = *h.samples[0];
    std::vector<PointAttrs> attrs;
    for (const GeometryPtr& g : h.samples) attrs.emplace_back(*g);
    std::vector<RibbonPath> paths;
    paths.reserve(cur.pointCount());
    for (size_t p = 0; p < cur.pointCount(); ++p) {
        RibbonPath path;
        for (size_t k = 0; k < h.samples.size(); ++k) {
            int src = (int)p;
            if (ids[0]) { // match by id; a point that did not exist yet ends its trail
                if (!ids[k]) break;
                auto it = lookup[k].find(ids[0]->i[p]);
                if (it == lookup[k].end()) break;
                src = it->second;
            } else if (p >= h.samples[k]->pointCount()) {
                break;
            }
            RibbonPoint q = attrs[k].point(*h.samples[k], (size_t)src, fd);
            q.age = h.ages[k];
            q.nage = -1.0f;
            path.push_back(q);
        }
        paths.push_back(std::move(path));
    }
    return paths;
}

std::vector<RibbonPath> bladePaths(CookContext& ctx, const History& h, const fx::RibbonFacingDefaults& fd, float bladeScale) {
    const Geometry& cur = *h.samples[0];
    std::vector<PointAttrs> attrs;
    for (const GeometryPtr& g : h.samples) attrs.emplace_back(*g);
    std::vector<RibbonPath> paths;
    for (size_t prim = 0; prim < cur.primCount(); ++prim) {
        if (cur.primVertexCount(prim) < 2) continue;
        RibbonPath path;
        for (size_t k = 0; k < h.samples.size(); ++k) {
            const Geometry& g = *h.samples[k];
            if (prim >= g.primCount() || g.primVertexCount(prim) < 2) break;
            const size_t ia = (size_t)g.primPoint(prim, 0), ib = (size_t)g.primPoint(prim, g.primVertexCount(prim) - 1);
            const RibbonPoint a = attrs[k].point(g, ia, fd), b = attrs[k].point(g, ib, fd);
            RibbonPoint q = fx::RibbonPoint();
            q.p = (a.p + b.p) * 0.5f;
            q.side = b.p - a.p;
            q.width = length(q.side) * bladeScale;
            q.cd = (a.cd + b.cd) * 0.5f;
            q.alpha = 0.5f * (a.alpha + b.alpha);
            q.n = a.n;
            q.age = h.ages[k];
            q.nage = -1.0f;
            path.push_back(q);
        }
        paths.push_back(std::move(path));
    }
    if (cur.primCount() > 0 && paths.empty()) ctx.warn("source = blade needs polylines with at least 2 points (the blade's base and tip)");
    if (cur.primCount() == 0) ctx.warn("source = blade needs a polyline (e.g. geo.line with 2 points) from the base to the tip of the blade");
    return paths;
}

std::vector<RibbonPath> particlePaths(CookContext& ctx, const Geometry& g, const fx::RibbonFacingDefaults& fd) {
    const std::string& idName = ctx.s("ribbon_id_attribute");
    const std::string& orderName = ctx.s("link_order_attribute");
    const Attribute* rid = g.points.find(idName);
    if (g.pointCount() > 0 && (!rid || rid->type != AttribType::Int || rid->i.empty()))
        ctx.fail("source = particles needs an int point attribute '" + idName + "' (ribbon id; e.g. geo.attribcreate or a wrangle: i@ribbon_id = ...)");
    const Attribute* ord = g.points.find(orderName);
    if (g.pointCount() > 0 && (!ord || ord->type == AttribType::String || (ord->type == AttribType::Float ? ord->f.empty() : ord->i.empty())))
        ctx.fail("source = particles needs a float or int point attribute '" + orderName + "' (link order; float sorts ascending, int descending)");
    std::map<int, std::vector<size_t>> groups;
    for (size_t i = 0; i < g.pointCount(); ++i) groups[rid->i[i]].push_back(i);
    const PointAttrs attrs(g);
    std::vector<RibbonPath> paths;
    for (auto& [id, pts] : groups) {
        if (ord->type == AttribType::Float)
            std::stable_sort(pts.begin(), pts.end(), [&](size_t a, size_t b) { return ord->getFloat(a) < ord->getFloat(b); });
        else
            std::stable_sort(pts.begin(), pts.end(), [&](size_t a, size_t b) { return ord->i[a] > ord->i[b]; });
        RibbonPath path;
        for (size_t i : pts) path.push_back(attrs.point(g, i, fd));
        paths.push_back(std::move(path));
    }
    return paths;
}

std::vector<RibbonPath> curvePaths(const Geometry& g, const fx::RibbonFacingDefaults& fd) {
    const PointAttrs attrs(g);
    std::vector<RibbonPath> paths;
    for (size_t prim = 0; prim < g.primCount(); ++prim) {
        const int nv = g.primVertexCount(prim);
        if (nv < 1) continue;
        RibbonPath path;
        for (int k = 0; k < nv; ++k) path.push_back(attrs.point(g, (size_t)g.primPoint(prim, k), fd));
        if (g.primClosed[prim] && nv > 1) path.push_back(path.front());
        paths.push_back(std::move(path));
    }
    return paths;
}

void cookRibbon(CookContext& ctx) {
    const fx::LayerTime lt = fx::layerTime(ctx);
    auto scene = fx::emptyScene();
    if (!lt.visible) {
        ctx.setOutput(0, scene);
        ctx.setOutput(1, std::make_shared<Geometry>());
        return;
    }
    const fx::RibbonFacingDefaults fd = fx::ribbonFacingDefaults(ctx);
    fx::RibbonSourceInfo src;
    std::vector<RibbonPath> paths;
    const float step = std::max(0.001f, ctx.f("step"));
    const float maxAge = std::max(0.0f, ctx.f("max_age"));
    if (ctx.menuIs("source", "trail") || ctx.menuIs("source", "blade")) {
        const bool blade = ctx.menuIs("source", "blade");
        const History h = history(ctx, maxAge, step);
        src.source = blade ? "blade" : "trail";
        src.ageFromMaxAge = true;
        src.maxAge = maxAge;
        src.spawnRate = (float)(ctx.fps() / step);
        if (blade) {
            src.forceSide = true;
            src.widthFromPoints = true;
            paths = bladePaths(ctx, h, fd, std::max(0.0f, ctx.f("blade_scale")));
        } else {
            paths = trailPaths(ctx, h, fd);
        }
    } else if (ctx.menuIs("source", "particles")) {
        src.source = "particles";
        paths = particlePaths(ctx, *ctx.geo(0), fd);
    } else {
        src.source = "curves";
        const GeometryPtr g = ctx.geo(0);
        if (g->pointCount() > 0 && g->primCount() == 0)
            ctx.warn("source = curves draws polylines; the input has only points (use source = trail for moving points or particles with a ribbon id)");
        paths = curvePaths(*g, fd);
    }

    SceneItem item;
    item.name = ctx.node().name;
    item.layerType = "ribbon";
    fx::finishRibbons(ctx, paths, lt, src, item);
    fx::applyRibbonMaterial(ctx, item, lt, 0, 1, 2, 3, 4);
    ctx.setOutput(1, fx::bakeRibbonGeometry(item, ctx.v3("bake_view")));
    scene->items.push_back(std::move(item));
    ctx.setOutput(0, scene);
}

NodeTypeDef makeRibbon() {
    NodeTypeDef d;
    d.name = "fx.ribbon";
    d.label = "FX Ribbon";
    d.category = "Effect/Layer";
    d.description =
        "Effect layer: ribbons (Niagara Ribbon Renderer) - trails behind moving points or particles, sword swing trails from a blade "
        "line, streams along curves (geo.curve / lightning / spiral) or ribbon-id particles - facing the camera, a normal or a side "
        "vector, with width / colour / alpha along the length and over the age, tiled or stretched scrolling texture, erosion, "
        "distortion and a flow map that moves the texture along the ribbon (fluid streams). Outputs a scene and the ribbons baked to quads (for out.mesh / out.vat without Niagara).";
    d.inputs = {geoIn("source"), imageIn("texture", true), imageIn("erosion", true), imageIn("distortion", true), imageIn("flowmap", true)};
    d.inputs[0].help = "curves: polylines; trail: moving points (matched by id_attribute); blade: a 2-point line base -> tip; particles: points with a ribbon id.";
    d.inputs[1].help = "Base colour (RGBA) texture; u runs along the ribbon, v across it. Unconnected = soft band (opaque centre, soft edges).";
    d.inputs[2].help = "Erosion (dissolve) texture; R is compared with erosion_over_life.";
    d.inputs[3].help = "Distortion texture: RG (0.5 = none) offsets the base and erosion UVs (and is the refraction direction).";
    d.inputs[4].help = "Flow map (RG = 0.5 + 0.5 v, +G = down; optional B = phase noise 0..1, img.flowmap): moves the base and / or erosion texture along the vectors (two-phase flow, flow_* parameters). Flipbooks and six-way maps are not flowed.";
    d.outputs = {sceneOut(), geoOut("geometry")};
    d.params = fx::timeParams(60);
    for (ParamDef p : {
             P::Menu("source", {"curves", "trail", "blade", "particles"}, 1)
                 .tip("curves: one ribbon per polyline of the input (point 0 = head); trail: the path of every input point over the last "
                      "max_age seconds; blade: the area swept by a 2-point line (sword swing, UE Custom Side Vector); particles: points "
                      "grouped by ribbon_id_attribute and ordered by link_order_attribute (as Niagara)."),
             P::String("id_attribute", "id").tip("source = trail: int point attribute matching points across frames (point number when missing).").showIf("source==trail"),
             P::Float("max_age", 0.25).range(0.02, 2).minHard(0).tip("source = trail / blade: seconds of history in the ribbon (UE particle lifetime).").showIf("source==trail|blade"),
             P::Float("step", 1).range(0.25, 4).minHard(0.001)
                 .tip("source = trail / blade: frames between history samples (UE spawn rate = fps / step). Simulations only change on whole "
                      "frames: use step >= 1 for them.")
                 .showIf("source==trail|blade"),
             P::Float("blade_scale", 1).range(0, 2).minHard(0).tip("source = blade: ribbon width = blade length (base -> tip) x blade_scale.").showIf("source==blade"),
             P::String("ribbon_id_attribute", "ribbon_id").tip("source = particles: int point attribute grouping the points into ribbons (UE RibbonID).").showIf("source==particles"),
             P::String("link_order_attribute", "age")
                 .tip("source = particles: attribute ordering the points of a ribbon; float sorts ascending, int descending (UE RibbonLinkOrder).")
                 .showIf("source==particles"),
         })
        d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonShapeParams("source!=blade")) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonUvParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonPathParams()) d.params.push_back(std::move(p));
    for (ParamDef& p : fx::ribbonMaterialParams()) d.params.push_back(std::move(p));
    d.time = TimeBehavior::Dependent; // visibility, history and every *_over_life ramp follow the current frame
    d.cook = cookRibbon;
    return d;
}
VFX_REGISTER_NODE(makeRibbon);

} // namespace
} // namespace vfx
