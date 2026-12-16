// out.effect helpers for ribbon / beam layers. Spec: docs/spec/23-ribbons.md §5 (REQ-RIB-020, 021)
#include "nodes/fx/fx_ribbon_export.h"

#include "core/node.h"
#include "core/ribbon.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace vfx {
namespace {

float r4(float v) { return std::isfinite(v) ? std::round(v * 10000.0f) / 10000.0f : 0.0f; }
json r4j(Vec3 v) { return json::array({r4(v.x), r4(v.y), r4(v.z)}); }
// Internal metres Y-up -> Unreal centimetres Z-up (x, z, y) x 100.
json ueCm(Vec3 v) { return json::array({r4(v.x * 100.0f), r4(v.z * 100.0f), r4(v.y * 100.0f)}); }

float uniformScale(const Mat4& M) {
    const Vec3 ax = M.transformDir(Vec3(1, 0, 0)), ay = M.transformDir(Vec3(0, 1, 0)), az = M.transformDir(Vec3(0, 0, 1));
    const float det = std::abs(dot(ax, cross(ay, az)));
    return std::isfinite(det) ? std::cbrt(det) : 1.0f;
}

const Attribute* pointFloat(const Geometry& g, const char* name) {
    const Attribute* a = g.points.find(name);
    return a && a->type == AttribType::Float && !a->f.empty() ? a : nullptr;
}

std::string sanitize(const std::string& s) {
    std::string out;
    for (unsigned char c : s) out += (std::isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    return out.empty() ? std::string("Unnamed") : out;
}

} // namespace

const char* ribbonFacingName(RibbonFacing f) { return f == RibbonFacing::Side ? "side" : f == RibbonFacing::Normal ? "normal" : "camera"; }

float ribbonMeanWidth(const SceneItem& it) {
    if (!it.geometry) return 0.0f;
    const Geometry& g = *it.geometry;
    const Attribute* w = pointFloat(g, "width");
    if (g.pointCount() == 0) return 0.0f;
    double sum = 0;
    for (size_t i = 0; i < g.pointCount(); ++i) {
        const float v = w ? w->getFloat(i) : kDefaultRibbonWidth;
        if (std::isfinite(v)) sum += v;
    }
    return (float)(sum / (double)g.pointCount()) * it.sizeScale * uniformScale(it.transform);
}

void sampleRibbon(RibbonAcc& acc, const SceneItem& it) {
    const Mat4& M = it.transform;
    const SceneRibbonInfo& ri = it.ribbon;
    const Vec3 head = ri.hasHead ? M.transformPoint(ri.head) : M.transformPoint(Vec3(0));
    acc.headPosition.push_back(r4j(head));
    acc.headPositionUe.push_back(ueCm(head));
    acc.sideUe.push_back(ueCm(M.transformDir(ri.side)));
    acc.width.push_back(r4(ribbonMeanWidth(it)));
    if (it.geometry) {
        if (const Attribute* w = pointFloat(*it.geometry, "width")) {
            const float k = it.sizeScale * uniformScale(M);
            for (float v : w->f)
                if (std::isfinite(v)) acc.widthMax = std::max(acc.widthMax, v * k);
        }
        acc.ribbonsMax = std::max(acc.ribbonsMax, (int)it.geometry->primCount());
        const Geometry& geo = *it.geometry;
        if (!acc.hasTwist && geo.primCount() > 0 && geo.primVertexCount(0) > 0)
            if (const Attribute* tw = pointFloat(geo, "twist")) {
                acc.hasTwist = true;
                acc.twistHead = tw->getFloat((size_t)geo.primPoint(0, 0));
                acc.twistTail = tw->getFloat((size_t)geo.primPoint(0, geo.primVertexCount(0) - 1));
            }
    }
    if (ri.source == "blade" && std::isfinite(ri.bladeLength))
        acc.bladeLengthMax = std::max(acc.bladeLengthMax, ri.bladeLength * it.sizeScale * uniformScale(M));
    if (ri.source == "beam") {
        acc.beam = true;
        const Vec3 s = M.transformPoint(ri.beamStart), e = M.transformPoint(ri.beamEnd);
        acc.beamStart.push_back(r4j(s));
        acc.beamEnd.push_back(r4j(e));
        acc.beamStartUe.push_back(ueCm(s));
        acc.beamEndUe.push_back(ueCm(e));
    }
}

json ribbonLayerJson(const Graph& g, const SceneItem& it, const RibbonAcc& acc) {
    const SceneRibbonInfo& ri = it.ribbon;
    json r = json::object();
    r["source"] = ri.source;
    r["uv_mode"] = ri.uvMode;
    r["tile_length_m"] = r4(ri.tileLength);
    r["max_age_s"] = r4(ri.maxAge);
    r["spawn_rate_hz"] = r4(ri.spawnRate);
    r["subdivisions"] = ri.subdivisions;
    r["max_length_m"] = r4(ri.maxLength);
    r["width_max_m"] = r4(acc.widthMax);
    r["ribbons_max"] = acc.ribbonsMax;
    if (ri.source == "blade") r["blade_length_m"] = r4(acc.bladeLengthMax); // largest over the sampled frames
    // Twist of the first drawn ribbon (degrees in the preview, radians for UE RibbonTwist).
    if (acc.hasTwist) {
        r["twist_rad"] = r4(acc.twistHead * kDegToRad);
        r["twist_over_length_rad"] = r4((acc.twistTail - acc.twistHead) * kDegToRad);
    }
    if (acc.beam && !acc.beamStart.empty()) {
        r["beam"] = {{"start", acc.beamStart[0]}, {"end", acc.beamEnd[0]}, {"start_ue_cm", acc.beamStartUe[0]}, {"end_ue_cm", acc.beamEndUe[0]}};
    }
    json ramps = json::object();
    if (const Node* n = g.findByName(it.name)) {
        for (const char* key : {"width_over_length", "width_over_age", "color_over_length", "alpha_over_length", "color_over_age", "alpha_over_age"}) {
            const ParamDef* pd = n->def->findParam(key);
            if (pd) ramps[key] = paramToJson(*pd, n->param(key));
        }
        if (ri.source == "particles") {
            for (const char* key : {"ribbon_id_attribute", "link_order_attribute"})
                if (n->def->findParam(key)) r[key] = n->param(key).s;
        }
    }
    r["ramps"] = ramps;
    return r;
}

json ribbonCurves(const RibbonAcc& acc) {
    json c = json::object();
    c["head_position"] = acc.headPosition;
    c["head_position_ue_cm"] = acc.headPositionUe;
    c["side_ue"] = acc.sideUe;
    c["width"] = acc.width;
    if (acc.beam) {
        c["beam_start"] = acc.beamStart;
        c["beam_end"] = acc.beamEnd;
        c["beam_start_ue_cm"] = acc.beamStartUe;
        c["beam_end_ue_cm"] = acc.beamEndUe;
    }
    return c;
}

std::string ribbonNiagaraStep(const json& L) {
    const json r = L.value("ribbon", json::object());
    const std::string type = L.value("type", std::string("ribbon"));
    const std::string source = r.value("source", std::string("trail"));
    const std::string facing = L.value("facing", std::string("camera"));
    const double maxAge = r.value("max_age_s", 0.0), rate = r.value("spawn_rate_hz", 0.0), dur = L.value("duration_seconds", 0.0);
    char buf[512];
    std::string line;
    if (type == "beam" || source == "beam") {
        const json b = r.value("beam", json::object());
        const json s = b.value("start_ue_cm", json::array({0, 0, 0})), e = b.value("end_ue_cm", json::array({0, 0, 0}));
        auto num = [](const json& a, size_t i) { return a.is_array() && a.size() > i && a[i].is_number() ? a[i].get<double>() : 0.0; };
        std::snprintf(buf, sizeof(buf),
                      "Dynamic Beam emitter (template DynamicBeam; Beam Emitter Setup / Spawn Beam): Beam Start (%.1f, %.1f, %.1f) cm, Beam End "
                      "(%.1f, %.1f, %.1f) cm (curves.beam_start_ue_cm / beam_end_ue_cm if they move), %d beam(s) (strands), lifetime %.3f s, "
                      "Beam Width %.1f cm; jitter: add noise to the beam points (Curl Noise Force / a scratch pad offset) with the endpoints "
                      "pinned; ",
                      num(s, 0), num(s, 1), num(s, 2), num(e, 0), num(e, 1), num(e, 2), std::max(1, r.value("ribbons_max", 1)), dur,
                      r.value("width_max_m", 0.0) * 100.0);
        line += buf;
    } else if (source == "blade") {
        std::snprintf(buf, sizeof(buf),
                      "spawn rate %.1f /s, lifetime %.3f s, each particle spawned at the blade midpoint (curves.head_position_ue_cm, or a "
                      "socket between the blade's base and tip) and left there; Particles.RibbonFacing = the blade direction (curves.side_ue) "
                      "for Facing Mode Custom Side Vector; RibbonWidth = %.1f cm (the blade length x blade_scale); ",
                      rate, maxAge, r.value("blade_length_m", 0.0) * 100.0);
        line += buf;
    } else if (source == "trail") {
        std::snprintf(buf, sizeof(buf),
                      "spawn rate %.1f /s (or Spawn Per Unit) from the moving source, each particle left where it spawned, lifetime "
                      "%.3f s (one ribbon per source point: Particles.RibbonID = the source id); ",
                      rate, maxAge);
        line += buf;
    } else if (source == "particles") {
        line += "spawn and move particles like the source (" +
                (L.contains("points") && L["points"].is_object() ? L["points"].value("source_node", std::string("points")) : std::string("points")) +
                "; or import its point cache); bind Ribbon ID to the '" + r.value("ribbon_id_attribute", std::string("ribbon_id")) +
                "' attribute (Particles.RibbonID) and Ribbon Link Order to '" + r.value("link_order_attribute", std::string("age")) +
                "' (float ascending, int descending; the newest particle is the head); ";
    } else {
        std::snprintf(buf, sizeof(buf),
                      "one ribbon per curve (%d): spawn each curve's points as particles with Particles.RibbonID = the curve index and "
                      "Particles.RibbonLinkOrder = the point index (point 0 = head), or start from the Location Based Ribbon template; ",
                      std::max(1, r.value("ribbons_max", 1)));
        line += buf;
    }
    line += "Ribbon Renderer";
    line += facing == "side" ? " (Facing Mode: Custom Side Vector, RibbonFacing = side vector"
                             : facing == "normal" ? " (Facing Mode: Custom, RibbonFacing = facing vector" : " (Facing Mode: Screen";
    const std::string uv = r.value("uv_mode", std::string("stretch"));
    if (uv == "tile") {
        std::snprintf(buf, sizeof(buf), "; UV0 Settings: Distribution Mode Tiled (By Segment Length), Tiling Length %.0f cm", r.value("tile_length_m", 1.0) * 100.0);
        line += buf;
    } else if (uv == "per_segment") {
        line += "; UV0 Settings: Distribution Mode Uniform Scale (By Segment)";
    } else {
        line += "; UV0 Settings: Distribution Mode Non-Uniform Scale (By Total Length)";
    }
    const int sub = r.value("subdivisions", 0);
    if (sub > 0) {
        std::snprintf(buf, sizeof(buf), "; Tessellation Mode Custom, Tessellation Factor %d", sub + 1);
        line += buf;
    }
    line += ")";
    if (source != "blade" && type != "beam")
        line += ", RibbonWidth = curves.width x 100 cm (shape it with ribbon.ramps.width_over_length / width_over_age)";
    const double tw = r.value("twist_rad", 0.0), twl = r.value("twist_over_length_rad", 0.0);
    if ((tw != 0.0 || twl != 0.0) && facing != "side") {
        std::snprintf(buf, sizeof(buf), ", RibbonTwist = %.3f rad (+ %.3f rad from head to tail)", tw, twl);
        line += buf;
    }
    line += "; ";
    if (L.contains("baked_mesh") && L["baked_mesh"].is_object()) {
        const std::string asset = L["baked_mesh"].value("asset", std::string());
        if (L["baked_mesh"].value("out_type", std::string()) == "out.vat")
            line += "without Niagara: the baked VAT mesh " + asset + " with a material that puts the out.vat HLSL snippet on World Position "
                    "Offset (the *_Standalone material has no VAT offset); ";
        else
            line += "without Niagara: the baked ribbon mesh " + asset + " with the *_Standalone material; ";
    }
    return line;
}

json bakedMeshRef(const Graph& g, const std::string& layerNode) {
    const Node* S = g.findByName(layerNode);
    if (!S) return nullptr;
    for (const auto& up : g.nodes()) {
        const Node& N = *up;
        if (!N.def->exportFn || N.bypass || N.inputs.empty() || N.inputs[0].empty()) continue;
        const std::string& t = N.def->name;
        if (t != "out.mesh" && t != "out.vat") continue;
        if (N.inputs[0][0].node != S->id) continue;
        json r = json::object();
        r["source_node"] = layerNode;
        r["source_output"] = N.inputs[0][0].output;
        r["out_node"] = N.name;
        r["out_type"] = t;
        r["exported"] = true;
        const ParamDef* pd = N.def->findParam("name");
        std::string base = pd ? N.param("name").s : std::string();
        base = sanitize(base.empty() ? N.name : base);
        r["asset"] = t == "out.vat" ? "SM_" + base + "_VAT" : "SM_" + base;
        return r;
    }
    return nullptr;
}

} // namespace vfx
