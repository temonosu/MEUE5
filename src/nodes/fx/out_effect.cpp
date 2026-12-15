// out.effect — writes FX_<name>.json: the layers of a complete effect (type, timing, blend, textures and
// meshes by the names the other out.* nodes export, sampled curves, material parameters) and records it
// in the export manifest, where the UE import script turns every layer into a material.
// Spec: docs/spec/19-effect-preview.md §5 (REQ-FX-030, 031)
#include "core/image_io.h"
#include "nodes/fx/fx_common.h"

#include <cctype>
#include <filesystem>
#include <map>

namespace vfx {
namespace {

std::string sanitize(const std::string& s) {
    std::string out;
    for (unsigned char c : s) out += (std::isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    return out.empty() ? std::string("Unnamed") : out;
}
json v2j(Vec2 v) { return json::array({v.x, v.y}); }
float r4(float v) { return std::isfinite(v) ? std::round(v * 10000.0f) / 10000.0f : 0.0f; }
json r4j(Vec3 v) { return json::array({r4(v.x), r4(v.y), r4(v.z)}); }
json r4j(Vec4 v) { return json::array({r4(v.x), r4(v.y), r4(v.z), r4(v.w)}); }
const char* blendName(SceneBlend b) {
    switch (b) {
        case SceneBlend::Opaque: return "opaque";
        case SceneBlend::Additive: return "additive";
        case SceneBlend::Premultiplied: return "premultiplied";
        default: return "alpha";
    }
}
const char* facingName(SpriteFacing f) { return f == SpriteFacing::Velocity ? "velocity" : f == SpriteFacing::Horizontal ? "horizontal" : "camera"; }

// Base asset name an out.* node uses: its `name` parameter or the node name, sanitised.
std::string outBase(const Node& n) {
    const ParamDef* pd = n.def->findParam("name");
    std::string s = pd ? n.param("name").s : std::string();
    return sanitize(s.empty() ? n.name : s);
}
int intParam(const Node& n, const char* name, int def) { return n.def->findParam(name) ? (int)n.param(name).v[0] : def; }
bool boolParam(const Node& n, const char* name) { return n.def->findParam(name) && n.param(name).v[0] != 0; }

// Finds the out.* node that exports the data a layer input came from (docs/spec/19 §5.2).
json resolveRef(const Graph& g, const std::string& srcName, const char* role, std::vector<std::string>& unresolved) {
    if (srcName.empty()) return nullptr;
    json r = json::object();
    r["source_node"] = srcName;
    r["exported"] = false;
    const Node* S = g.findByName(srcName);
    if (!S) return r;
    const Node* flipSrc = nullptr; // input of an img.flipbook source
    if (S->def->name == "img.flipbook" && !S->inputs.empty() && !S->inputs[0].empty()) flipSrc = g.find(S->inputs[0][0].node);
    const std::string want = role;
    for (const auto& up : g.nodes()) {
        const Node& N = *up;
        if (!N.def->exportFn || N.bypass || N.inputs.empty() || N.inputs[0].empty()) continue;
        const NodeId in = N.inputs[0][0].node;
        const std::string& t = N.def->name;
        bool match = false;
        if (want == "mesh") match = t == "out.mesh" && in == S->id;
        else if (want == "points") match = t == "out.pointcache" && in == S->id;
        else if (t == "out.texture" || t == "out.flipbook") match = in == S->id || (flipSrc && t == "out.flipbook" && in == flipSrc->id);
        if (!match) continue;
        r["out_node"] = N.name;
        r["out_type"] = t;
        r["exported"] = true;
        const std::string base = outBase(N);
        if (t == "out.flipbook") r["asset"] = "T_" + base + "_SubUV" + std::to_string(intParam(N, "columns", 8)) + "x" + std::to_string(intParam(N, "rows", 8));
        else if (t == "out.texture") r["asset"] = "T_" + base;
        else if (t == "out.mesh") r["asset"] = "SM_" + base;
        else if (t == "out.pointcache") r["asset"] = "PC_" + base;
        else r["asset"] = base;
        r["role"] = want == "motion_vectors" ? "motion_vector" : want;
        if (t == "out.flipbook") r["has_motion_vectors"] = boolParam(N, "motion_vectors");
        return r;
    }
    unresolved.push_back(srcName + " (" + role + ")");
    return r;
}

struct LayerAcc {
    std::string name, type;
    SceneItem first;        // the item the first time the layer was visible
    json frames = json::array(), life = json::array(), tint = json::array(), emissive = json::array(), particleColor = json::array(), frame = json::array(),
         erosion = json::array(), uvOffset = json::array(), position = json::array(), size = json::array(), count = json::array(),
         scale = json::array();
    int firstFrame = 1 << 30, lastFrame = -(1 << 30);
};
struct LightAcc {
    std::string name;
    SceneLight first;
    json frames = json::array(), intensity = json::array(), color = json::array(), position = json::array();
    int firstFrame = 1 << 30, lastFrame = -(1 << 30);
};

void sampleItem(LayerAcc& L, const SceneItem& it, int f) {
    L.frames.push_back(f);
    L.firstFrame = std::min(L.firstFrame, f);
    L.lastFrame = std::max(L.lastFrame, f);
    L.life.push_back(r4(it.life));
    L.tint.push_back(r4j(it.material.tint));
    L.emissive.push_back(r4(it.material.emissive));
    // The one carrier of tint and emissive in UE: the Niagara particle colour (the material's Tint and
    // Emissive parameters default to 1). RGB x emissive only where the preview applies it (unlit, not six-way).
    const SceneMaterial& mt = it.material;
    const bool emissiveOnColor = !mt.lit && !(mt.sixWayPositive && mt.sixWayNegative);
    const float e = emissiveOnColor ? mt.emissive : 1.0f;
    L.particleColor.push_back(r4j(Vec4(mt.tint.x * e, mt.tint.y * e, mt.tint.z * e, mt.tint.w)));
    L.erosion.push_back(r4(it.material.erosionThreshold));
    L.uvOffset.push_back(json::array({r4(it.material.uvOffset.x), r4(it.material.uvOffset.y)}));
    // Centroid (world, metres), mean sprite width, mean flipbook frame, point count, uniform scale.
    Vec3 c(0);
    double w = 0, fr = 0;
    size_t n = 0;
    if (it.geometry) {
        const Geometry& g = *it.geometry;
        const Attribute* ps = g.points.find("pscale");
        const Attribute* fa = g.points.find("frame");
        for (size_t i = 0; i < g.pointCount(); ++i) {
            const Vec3 p = it.transform.transformPoint(g.P(i));
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) continue;
            c += p;
            if (ps && ps->type == AttribType::Float && !ps->f.empty()) w += 2.0 * ps->getFloat(i) * it.sizeScale;
            if (fa && fa->type == AttribType::Float && !fa->f.empty()) fr += fa->getFloat(i);
            ++n;
        }
    }
    if (n) c = c / (float)n;
    L.position.push_back(r4j(c));
    L.size.push_back(r4(n ? (float)(w / (double)n) : 0.0f));
    L.frame.push_back(r4(it.kind == SceneItemKind::Sprites && n ? (float)(fr / (double)n) : it.material.frame));
    L.count.push_back(n);
    const Vec3 ax = it.transform.transformDir(Vec3(1, 0, 0)), ay = it.transform.transformDir(Vec3(0, 1, 0)), az = it.transform.transformDir(Vec3(0, 0, 1));
    L.scale.push_back(r4(std::cbrt(std::abs(dot(ax, cross(ay, az))))));
}

// Static part of the base UV offset (fx.mesh uv_offset; the scroll part is the material's Panner): the layer
// node's uv_offset parameter when it is a plain value, else the offset of the first sample.
Vec2 staticUvOffset(const Graph& g, const SceneItem& it) {
    const Node* n = g.findByName(it.name);
    if (n && n->def->findParam("uv_offset")) {
        const ParamValue& v = n->param("uv_offset");
        if (!v.hasExpr() && v.link.empty()) return Vec2((float)v.v[0], (float)v.v[1]);
    }
    return it.material.uvOffset;
}

json materialJson(const SceneItem& it, const std::string& matName, Vec2 uvOffset) {
    const SceneMaterial& m = it.material;
    json j = json::object();
    j["name"] = matName;
    j["blend"] = blendName(m.blend);
    j["lit"] = m.lit;
    j["two_sided"] = m.doubleSided;
    j["use_vertex_color"] = m.useVertexColor;
    j["tint"] = r4j(m.tint);
    j["emissive"] = r4(m.emissive);
    j["subuv"] = {{"columns", m.subUVColumns}, {"rows", m.subUVRows}, {"frame_blend", m.frameBlend}};
    j["motion_vectors"] = (bool)m.motionVectors;
    j["mv_strength"] = r4(m.motionVectorScale);
    j["uv_scale"] = v2j(m.uvScale);
    j["uv_scroll"] = v2j(m.uvScroll);
    j["uv_offset"] = json::array({r4(uvOffset.x), r4(uvOffset.y)});
    if (m.erosionTexture)
        j["erosion"] = {{"softness", r4(m.erosionSoftness)}, {"edge_color", r4j(m.edgeColor.xyz())}, {"edge_width", r4(m.edgeWidth)},
                        {"uv_scale", v2j(m.erosionUvScale)}, {"uv_scroll", v2j(m.erosionUvScroll)}};
    if (m.distortionTexture)
        j["distortion"] = {{"strength", r4(m.distortionStrength)}, {"uv_scale", v2j(m.distortionUvScale)}, {"uv_scroll", v2j(m.distortionUvScroll)}};
    if (m.fresnelPower > 0 && m.fresnelStrength != 0) j["fresnel"] = {{"power", r4(m.fresnelPower)}, {"strength", r4(m.fresnelStrength)}};
    j["depth_fade_m"] = r4(m.depthFade);
    j["refraction"] = r4(m.refraction);
    j["six_way"] = m.sixWayPositive && m.sixWayNegative;
    if (m.sixWayPositive && m.sixWayNegative) j["emission_color"] = r4j(m.emissionColor);
    return j;
}

std::vector<std::string> niagaraSteps(const std::string& fxName, const json& layers, const json& lights, double fps) {
    std::vector<std::string> s;
    s.push_back("Niagara system NS_" + fxName + " cannot be created by script; assemble it by hand (one emitter per layer):");
    s.push_back("1. Content Browser > Niagara System > New system from selected emitters / empty; name it NS_" + fxName + ". "
                "Set the system to non-looping with a duration covering the last layer (FX_" + fxName + ".json: duration_seconds).");
    int k = 2;
    for (const json& L : layers) {
        const std::string type = L.value("type", std::string());
        const json& mat = L["material"];
        std::string line = std::to_string(k++) + ". Emitter '" + L.value("name", std::string()) + "' (" + type + "): ";
        const double start = L.value("start_seconds", 0.0), dur = L.value("duration_seconds", 0.0);
        char buf[160];
        std::snprintf(buf, sizeof(buf), "Emitter State loop once, Loop Delay %.3f s; ", start);
        line += buf;
        if (type == "particles") {
            line += "spawn and move particles like the source simulation (" + (L.contains("points") && L["points"].is_object() ? L["points"].value("source_node", std::string("sim")) : std::string("sim")) +
                    "; or import its point cache with the Houdini Niagara plugin); ";
            line += L.value("render_mode", std::string("sprites")) == "mesh" ? "Mesh Renderer with the debris mesh; " : "Sprite Renderer";
            if (L.value("facing", std::string()) == "velocity") line += " (Facing Mode: Velocity Aligned, Alignment: Velocity Aligned)";
            line += "; ";
        } else if (type == "mesh") {
            std::snprintf(buf, sizeof(buf), "spawn burst 1 particle, lifetime %.3f s, Mesh Renderer with ", dur);
            line += buf;
            line += L.contains("mesh") && L["mesh"].is_object() ? L["mesh"].value("asset", std::string("the mesh")) : std::string("the mesh");
            line += ", Scale Mesh Size from curves.scale; ";
        } else {
            std::snprintf(buf, sizeof(buf), "spawn burst %d, lifetime %.3f s, Sprite Renderer", L.value("count_max", 1), dur);
            line += buf;
            if (L.value("facing", std::string()) == "horizontal") line += " (Facing Mode: Custom Facing Vector (0,0,1))";
            line += ", sprite size from curves.size (metres x 100 = cm); ";
        }
        line += "material " + mat.value("name", std::string()) + ". ";
        if (mat.value("subuv", json::object()).value("columns", 1) * mat.value("subuv", json::object()).value("rows", 1) > 1) {
            std::snprintf(buf, sizeof(buf), "Sub UV: %dx%d, SubUV Animation over life (frame curve in curves.frame). ",
                          mat["subuv"].value("columns", 1), mat["subuv"].value("rows", 1));
            line += buf;
        }
        line += mat.value("lit", false) || mat.value("six_way", false)
                    ? "Color = curves.particle_color (RGBA, = curves.tint; lit layers do not use emissive)"
                    : "Color = curves.particle_color (RGBA: RGB = curves.tint x curves.emissive, A = tint alpha)";
        line += " - the material's Tint and Emissive parameters default to 1, so the particle colour applies them once";
        if (mat.contains("erosion")) line += "; Dynamic Material Parameter Index 0 'Erode' = curves.erosion_threshold";
        line += ".";
        s.push_back(line);
    }
    for (const json& l : lights) {
        char buf[400];
        if (l.value("type", std::string("point")) == "directional") {
            // Direction the light travels, internal (x, y, z) Y-up -> Unreal (x, z, y) Z-up; a Directional Light
            // shines along its forward (X) axis: yaw = atan2(y, x), pitch = asin(z).
            const json d = l.value("direction", json::array({0, -1, 0}));
            double dx = d.size() > 0 ? d[0].get<double>() : 0, dy = d.size() > 2 ? d[2].get<double>() : 0, dz = d.size() > 1 ? d[1].get<double>() : -1;
            const double len = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (len > 1e-9) dx /= len, dy /= len, dz /= len;
            else dx = 0, dy = 0, dz = -1;
            const double yaw = std::atan2(dy, dx) * 180.0 / 3.14159265358979323846;
            const double pitch = std::asin(std::clamp(dz, -1.0, 1.0)) * 180.0 / 3.14159265358979323846;
            std::snprintf(buf, sizeof(buf), "%d. Light '%s' (directional): add a Directional Light actor (not a Light Renderer, no radius) shining along "
                          "Unreal direction (%.3f, %.3f, %.3f) = rotation pitch %.1f, yaw %.1f, roll 0; intensity from curves.intensity, colour "
                          "from curves.color, starting at %.3f s.", k++, l.value("name", std::string()).c_str(), dx, dy, dz, pitch, yaw,
                          l.value("start_seconds", 0.0));
        } else {
            std::snprintf(buf, sizeof(buf), "%d. Light '%s' (point): add a Light Renderer (or a Point Light actor) radius %.0f cm, intensity from curves.intensity, "
                          "colour from curves.color, position from curves.position (position_ue_cm in Unreal), starting at %.3f s.", k++,
                          l.value("name", std::string()).c_str(), l.value("radius_m", 1.0) * 100.0, l.value("start_seconds", 0.0));
        }
        s.push_back(buf);
    }
    char tail[160];
    std::snprintf(tail, sizeof(tail), "Curves in FX_%s.json are sampled once per exported frame at %.3g fps; positions are metres Y-up "
                  "(position_ue_cm gives Unreal centimetres Z-up).", fxName.c_str(), fps);
    s.push_back(tail);
    s.push_back("Post: the preview's bloom / exposure / tone mapping (FX json 'post') map to a Post Process Volume; enable "
                "translucency depth fade (soft particles) needs the scene depth (no extra setup).");
    return s;
}

void exportEffect(CookContext& ctx, ExportSink& sink) {
    const std::string fxName = sanitize(ctx.s("name").empty() ? ctx.node().name : ctx.s("name"));
    const double start = ctx.params().d("start_frame"), end = ctx.params().d("end_frame"), step = ctx.params().d("frame_step");
    if (!(step > 0)) ctx.fail("frame_step must be > 0");
    if (end < start) ctx.fail("end_frame is before start_frame");
    if ((end - start) / step > 20000) ctx.fail("too many frames to sample (more than 20000); raise frame_step");
    const double fps = ctx.fps();
    std::vector<LayerAcc> layers;
    std::map<std::string, size_t> layerIndex;
    std::vector<LightAcc> lights;
    std::map<std::string, size_t> lightIndex;
    ScenePtr firstScene;
    int nFrames = 0;
    std::map<std::string, bool> dupItems, dupLights; // names seen more than once in one frame (warned once)
    // Several items (or lights) with the same name in one frame are different layers: the n-th one is
    // "<name>_<n>", so every layer keeps one sample per frame (REQ-FX-030).
    auto occurrenceKey = [](std::map<std::string, int>& seen, const std::string& base, std::map<std::string, bool>& dup) {
        const int n = ++seen[base];
        if (n == 1) return base;
        dup[base] = true;
        return base + "_" + std::to_string(n);
    };
    for (double f = start; f <= end + 1e-6; f += step, ++nFrames) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        if (sink.progress) sink.progress(0.9f * (float)((f - start) / std::max(1e-9, end - start)), "effect " + fxName + ": frame " + std::to_string((int)f));
        ScenePtr s = ctx.sceneAt(0, f);
        if (!firstScene || (!firstScene->hasEnvironment && s->hasEnvironment)) firstScene = s;
        const int fi = (int)std::lround(f);
        std::map<std::string, int> seenItems, seenLights;
        for (const SceneItem& it : s->items) {
            const std::string key = occurrenceKey(seenItems, it.name.empty() ? std::string("layer") : it.name, dupItems);
            auto found = layerIndex.find(key);
            if (found == layerIndex.end()) {
                found = layerIndex.emplace(key, layers.size()).first;
                LayerAcc L;
                L.name = key;
                L.type = it.layerType.empty() ? (it.kind == SceneItemKind::Sprites ? "sprite" : "mesh") : it.layerType;
                L.first = it;
                layers.push_back(std::move(L));
            }
            sampleItem(layers[found->second], it, fi);
        }
        for (const SceneLight& l : s->lights) {
            const std::string key = occurrenceKey(seenLights, l.name.empty() ? std::string("light") : l.name, dupLights);
            auto found = lightIndex.find(key);
            if (found == lightIndex.end()) {
                found = lightIndex.emplace(key, lights.size()).first;
                LightAcc L;
                L.name = key;
                L.first = l;
                lights.push_back(std::move(L));
            }
            LightAcc& L = lights[found->second];
            L.frames.push_back(fi);
            L.firstFrame = std::min(L.firstFrame, fi);
            L.lastFrame = std::max(L.lastFrame, fi);
            L.intensity.push_back(r4(l.intensity));
            L.color.push_back(r4j(l.color));
            L.position.push_back(r4j(l.position));
        }
    }

    for (const auto& [name, _] : dupItems)
        ctx.warn("several scene items are named '" + name + "' in one frame (e.g. one layer through two fx.transform into an fx.merge); "
                 "they are exported as separate layers '" + name + "', '" + name + "_2', ... - rename the layer nodes for clearer names");
    for (const auto& [name, _] : dupLights)
        ctx.warn("several lights are named '" + name + "' in one frame; they are exported as '" + name + "', '" + name + "_2', ...");

    const Graph& g = ctx.graph();
    std::vector<std::string> unresolved;
    json jl = json::array(), metaLayers = json::array();
    double lastSeconds = 0;
    for (LayerAcc& L : layers) {
        const SceneItem& it = L.first;
        const SceneMaterial& m = it.material;
        json j = json::object();
        j["name"] = L.name;
        j["type"] = L.type;
        j["kind"] = it.kind == SceneItemKind::Sprites ? "sprites" : "mesh";
        j["render_mode"] = L.type == "particles" ? (it.kind == SceneItemKind::Mesh ? "mesh" : "sprites") : L.type;
        j["facing"] = facingName(it.facing);
        j["stretch"] = r4(it.stretch);
        j["aspect"] = r4(it.aspect);
        j["sort_priority"] = it.sortPriority;
        j["first_frame"] = L.firstFrame;
        j["last_frame"] = L.lastFrame;
        j["start_seconds"] = r4((float)((L.firstFrame - start) / fps));
        j["duration_seconds"] = r4((float)((L.lastFrame - L.firstFrame + step) / fps));
        lastSeconds = std::max(lastSeconds, (L.lastFrame - start + step) / fps);
        int countMax = 0;
        for (const json& c : L.count) countMax = std::max(countMax, c.get<int>());
        j["count_max"] = countMax;
        const std::string matName = "M_FX_" + fxName + "_" + sanitize(L.name);
        j["material"] = materialJson(it, matName, staticUvOffset(g, it));
        json tex = json::object();
        auto ref = [&](const char* key, const std::string& src, bool present) {
            if (!present || src.empty()) return;
            tex[key] = resolveRef(g, src, key, unresolved);
        };
        ref("color", m.sources.texture, (bool)m.texture);
        if (m.motionVectors) {
            // Motion vectors written by the out.flipbook that exports the colour atlas (motion_vectors = on).
            if (tex.contains("color") && tex["color"].value("has_motion_vectors", false)) {
                json r = tex["color"];
                r["role"] = "motion_vector";
                r["asset"] = "T_" + outBase(*g.findByName(r["out_node"].get<std::string>())) + "_MV";
                r["source_node"] = m.sources.motionVectors;
                tex["motion_vectors"] = r;
            } else {
                ref("motion_vectors", m.sources.motionVectors, true);
            }
        }
        ref("erosion", m.sources.erosion, (bool)m.erosionTexture);
        ref("distortion", m.sources.distortion, (bool)m.distortionTexture);
        ref("sixway_positive", m.sources.sixWayPositive, (bool)m.sixWayPositive);
        ref("sixway_negative", m.sources.sixWayNegative, (bool)m.sixWayNegative);
        j["textures"] = tex;
        if (L.type == "mesh" && !m.sources.geometry.empty()) j["mesh"] = resolveRef(g, m.sources.geometry, "mesh", unresolved);
        if (L.type == "particles") {
            if (!m.sources.geometry.empty()) j["points"] = resolveRef(g, m.sources.geometry, "points", unresolved);
            if (!m.sources.instanceMesh.empty()) j["mesh"] = resolveRef(g, m.sources.instanceMesh, "mesh", unresolved);
        }
        json meta = j; // the manifest copy has no curves
        json pos_ue = json::array();
        for (const json& p : L.position) pos_ue.push_back(json::array({r4(p[0].get<float>() * 100.0f), r4(p[2].get<float>() * 100.0f), r4(p[1].get<float>() * 100.0f)}));
        j["curves"] = {{"frames", L.frames}, {"life", L.life}, {"tint", L.tint}, {"emissive", L.emissive}, {"particle_color", L.particleColor}, {"frame", L.frame},
                       {"erosion_threshold", L.erosion}, {"uv_offset", L.uvOffset}, {"position", L.position}, {"position_ue_cm", pos_ue},
                       {"size", L.size}, {"count", L.count}, {"scale", L.scale}};
        jl.push_back(std::move(j));
        metaLayers.push_back(std::move(meta));
    }
    json jlights = json::array(), metaLights = json::array();
    for (LightAcc& L : lights) {
        json j = json::object();
        j["name"] = L.name;
        j["type"] = L.first.type == SceneLight::Type::Point ? "point" : "directional";
        j["radius_m"] = r4(L.first.radius);
        j["direction"] = r4j(L.first.direction);
        j["first_frame"] = L.firstFrame;
        j["last_frame"] = L.lastFrame;
        j["start_seconds"] = r4((float)((L.firstFrame - start) / fps));
        metaLights.push_back(j);
        j["curves"] = {{"frames", L.frames}, {"intensity", L.intensity}, {"color", L.color}, {"position", L.position}};
        jlights.push_back(std::move(j));
    }
    for (const std::string& u : unresolved)
        ctx.warn("layer input from '" + u + "' is not written by any out.* node; add out.texture / out.flipbook / out.mesh for it so the "
                 "UE material can reference it");

    json fx = json::object();
    fx["vfxtool"] = "effect";
    fx["version"] = 1;
    fx["name"] = fxName;
    fx["fps"] = fps;
    fx["frame_range"] = json::array({start, end});
    fx["frame_step"] = step;
    fx["frames_sampled"] = nFrames;
    fx["duration_seconds"] = r4((float)lastSeconds);
    fx["coordinates"] = "metres, right-handed, Y up (Unreal: x, z, y x 100 cm)";
    if (firstScene && firstScene->hasEnvironment) {
        const SceneEnvironment& e = firstScene->environment;
        const ScenePost& p = firstScene->post;
        fx["environment"] = {{"background", r4j(e.background)}, {"ambient", r4j(e.ambient)}, {"ground", e.ground}, {"ground_height", r4(e.groundHeight)},
                             {"ground_color", r4j(e.groundColor)}};
        fx["post"] = {{"exposure", r4(p.exposure)}, {"bloom_intensity", r4(p.bloomIntensity)}, {"bloom_threshold", r4(p.bloomThreshold)},
                      {"bloom_radius", r4(p.bloomRadius)},
                      {"tonemap", p.tonemap == ScenePost::Tonemap::Aces ? "aces" : p.tonemap == ScenePost::Tonemap::Reinhard ? "reinhard" : "none"}};
        if (firstScene->camera.valid) {
            const SceneCamera& c = firstScene->camera;
            fx["camera"] = {{"target", r4j(c.target)}, {"yaw", r4(c.yaw)}, {"pitch", r4(c.pitch)}, {"distance", r4(c.distance)}, {"fov", r4(c.fovY)}};
        }
    }
    fx["layers"] = jl;
    fx["lights"] = jlights;
    const std::vector<std::string> steps = niagaraSteps(fxName, metaLayers, metaLights, fps);
    fx["niagara_steps"] = steps;

    const std::string file = "FX_" + fxName + ".json";
    const std::string path = (std::filesystem::path(sink.directory) / file).string();
    const std::string text = fx.dump(2) + "\n";
    std::string err;
    if (!writeFileBytes(path, text.data(), text.size(), &err)) ctx.fail("cannot write '" + path + "': " + err + " (check the export directory permissions)");
    json meta = json::object();
    meta["name"] = "FX_" + fxName;
    meta["node"] = ctx.node().name;
    meta["effect"] = fxName;
    meta["duration_seconds"] = fx["duration_seconds"];
    meta["layers"] = metaLayers;
    meta["lights"] = metaLights;
    meta["niagara_steps"] = steps;
    sink.add(path, "effect", meta);
    if (sink.progress) sink.progress(1.0f, "effect " + fxName + " written");
}

NodeTypeDef makeOutEffect() {
    NodeTypeDef d;
    d.name = "out.effect";
    d.label = "Effect Export";
    d.category = "Export";
    d.description =
        "Writes FX_<name>.json describing a complete effect (every layer's type, timing, blend mode, the textures / meshes it uses by "
        "the asset names the other out.* nodes export, curves sampled per frame and material parameters) and adds it to the export "
        "manifest; the generated Unreal import script builds one material per layer and prints how to assemble the Niagara system.";
    d.inputs = {sceneIn()};
    d.outputs = {sceneOut()};
    d.params = {
        P::String("name", "").tip("Effect name (FX_<name>.json, M_FX_<name>_<layer> materials). Empty = node name."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("First sampled frame (default: project start)."),
        P::Float("end_frame", 63).range(0, 240).expr("$FEND").tip("Last sampled frame (default: project end)."),
        P::Float("frame_step", 1).range(0.25, 8).minHard(0.001).tip("Frames between samples of the curves."),
    };
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportEffect;
    return d;
}
VFX_REGISTER_NODE(makeOutEffect);

} // namespace
} // namespace vfx
