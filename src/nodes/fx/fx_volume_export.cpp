// out.effect export of fx.volume layers (docs/spec/26-fx-volume.md §5).
#include "nodes/fx/fx_volume_export.h"

#include "core/image_io.h"
#include "export/export.h"
#include "export/vdb.h"
#include "gpu/volume_shared.h"
#include "nodes/imgfx/flipbook_post.h"
#include "render/render.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <regex>

namespace vfx::fxvol {
namespace {

namespace fs = std::filesystem;

std::string sanitize(const std::string& s) {
    std::string out;
    for (unsigned char c : s) out += (std::isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    return out.empty() ? std::string("Unnamed") : out;
}
float r4(float v) { return std::isfinite(v) ? std::round(v * 10000.0f) / 10000.0f : 0.0f; }
json r4j(Vec3 v) { return json::array({r4(v.x), r4(v.y), r4(v.z)}); }
std::string fmt(const char* f, double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, f, v);
    return buf;
}
bool sameGrid(const Volume& a, const Volume& b) {
    return a.nx == b.nx && a.ny == b.ny && a.nz == b.nz && length(a.bmin - b.bmin) < 1e-5f && length(a.bmax - b.bmax) < 1e-5f;
}
bool scalarOk(const VolumePtr& v) { return v && !v->empty() && v->components == 1 && v->data.size() >= v->voxelCount(); }

// Unreal rotator of the rotation with these X / Y / Z axes (same as out_effect.cpp ueRotatorFromAxes, TMatrix::Rotator).
struct Rot {
    double pitch = 0, yaw = 0, roll = 0;
};
Rot rotatorFromAxes(Vec3 X, Vec3 Y, Vec3 Z) {
    constexpr double kDeg = 180.0 / 3.14159265358979323846;
    auto clean = [](Vec3 v) {
        for (int i = 0; i < 3; ++i)
            if (std::abs(v[i]) < 1e-6f) v[i] = 0.0f;
        return v;
    };
    X = clean(X);
    Y = clean(Y);
    Z = clean(Z);
    Rot r;
    r.pitch = std::atan2((double)X.z, std::sqrt((double)X.x * X.x + (double)X.y * X.y)) * kDeg;
    r.yaw = std::atan2((double)X.y, (double)X.x) * kDeg;
    const double sy = std::sin(r.yaw / kDeg), cy = std::cos(r.yaw / kDeg);
    r.roll = std::atan2(Z.x * -sy + Z.y * cy, Y.x * -sy + Y.y * cy) * kDeg;
    auto snap = [](double v) { return std::abs(v) < 1e-6 ? 0.0 : std::round(v * 10000.0) / 10000.0; };
    r.pitch = snap(r.pitch);
    r.yaw = snap(r.yaw);
    r.roll = snap(r.roll);
    return r;
}

// Heterogeneous Volume actor transform of a layer transform M (local metres Y-up -> world): Unreal location (cm),
// rotator and scale. The SVT's own frame is the local space in Unreal axes (x, z, y) and centimetres, so the actor
// carries M conjugated by that axis swap.
struct Placement {
    Vec3 posCm;
    Rot rot;
    Vec3 scale{1, 1, 1};
};
Placement placementOf(const Mat4& M) {
    Placement p;
    const Vec3 t = M.transformPoint(Vec3(0));
    p.posCm = toUnrealPosition(t);
    const Vec3 ax = M.transformDir(Vec3(1, 0, 0)), ay = M.transformDir(Vec3(0, 1, 0)), az = M.transformDir(Vec3(0, 0, 1));
    const float sx = length(ax), sy = length(ay), sz = length(az);
    auto S = [](Vec3 v) { return Vec3(v.x, v.z, v.y); };
    // Unreal local X = internal local x, Y = internal z, Z = internal y.
    const Vec3 X = sx > 0 ? S(ax / sx) : Vec3(1, 0, 0), Y = sz > 0 ? S(az / sz) : Vec3(0, 1, 0), Z = sy > 0 ? S(ay / sy) : Vec3(0, 0, 1);
    p.rot = rotatorFromAxes(X, Y, Z);
    p.scale = Vec3(r4(sx), r4(sz), r4(sy));
    return p;
}

struct Sample {
    double f = 0;
    int si = 0, fi = 0;
    float life = 0, age = 0, densityMul = 1, emissiveMul = 1;
    Vec3 albedo{1, 1, 1};
    double inputFrame = 0;
    Mat4 M;
    BBox world;
};

const char* kGridDensity = "density_float";

} // namespace

struct VolumeLayerExporter::Layer {
    std::string name, safe;
    SceneItem first;
    SceneVolumeExport ex;
    std::vector<Sample> samples;
    BBox world;    // union over the samples of the visible content (voxels above the clip threshold)
    BBox boxWorld; // union over the samples of the whole density boxes (fallback framing)
    // VDB sequence
    bool vdb = false, flip = false;
    std::string asset, folder;
    int firstSi = -1, written = 0;
    bool hasTemp = false, hasFlame = false;
    json sequence = json::array();
    std::string firstPath;
    double voxelCm[3] = {0, 0, 0};
    int resolution[3] = {0, 0, 0};
    double boundsMin[3] = {1e30, 1e30, 1e30}, boundsMax[3] = {-1e30, -1e30, -1e30};
    size_t totalBytes = 0, activeMax = 0;
    bool warnedTemp = false, warnedFlame = false, warnedShear = false;
    int lastDims[3] = {1, 1, 1};
    vdb::Transform lastXf;
    // finish
    std::string material, lutAsset, flipAsset, flipLayer, translucency = "behind_translucency";
    double lutMin = 0, lutRange = 1; // temperature range of the emission LUT
    int flipCells = 0;
    float flipEmissive = 1;
};

VolumeLayerExporter::VolumeLayerExporter(CookContext& ctx, ExportSink& sink, std::string fxName, double start, double step)
    : ctx_(ctx), sink_(sink), fx_(std::move(fxName)), start_(start), step_(step) {}
VolumeLayerExporter::~VolumeLayerExporter() = default;

void VolumeLayerExporter::sample(const std::string& key, const SceneItem& it, double f, int si, int fi) {
    if (!it.volume || !it.volume->density || it.volume->density->empty()) return;
    const SceneVolume& v = *it.volume;
    auto found = index_.find(key);
    if (found == index_.end()) {
        found = index_.emplace(key, layers_.size()).first;
        auto L = std::make_unique<Layer>();
        L->name = key;
        L->safe = sanitize(key);
        L->first = it;
        L->ex = v.exportSettings;
        L->vdb = L->ex.ueOutput == 0 || L->ex.ueOutput == 2;
        L->flip = L->ex.ueOutput == 1 || L->ex.ueOutput == 2;
        L->asset = "VDB_FX_" + fx_ + "_" + L->safe;
        L->material = "M_VDB_FX_" + fx_ + "_" + L->safe;
        L->hasTemp = scalarOk(v.temperature);
        L->hasFlame = scalarOk(v.flame);
        layers_.push_back(std::move(L));
    }
    Layer& L = *layers_[found->second];
    if (!L.warnedShear && L.vdb) { // the actor carries location + rotator + scale: no shear, no mirroring (§5.1)
        const Vec3 ax = it.transform.transformDir(Vec3(1, 0, 0)), ay = it.transform.transformDir(Vec3(0, 1, 0)),
                   az = it.transform.transformDir(Vec3(0, 0, 1));
        const float lx = length(ax), ly = length(ay), lz = length(az);
        if (lx > 0 && ly > 0 && lz > 0) {
            const float skew = std::max({std::abs(dot(ax, ay)) / (lx * ly), std::abs(dot(ay, az)) / (ly * lz), std::abs(dot(az, ax)) / (lz * lx)});
            const bool mirrored = dot(cross(ax, ay), az) < 0;
            if (skew > 1e-3f || mirrored) {
                L.warnedShear = true;
                ctx_.warn("volume layer '" + key + "': its transform " +
                          (mirrored ? std::string("mirrors the volume (a negative scale)")
                                    : "is sheared (a non-uniform scale applied after a rotation, e.g. fx.transform scale over a rotated "
                                      "fx.volume)") +
                          " at frame " + fmt("%g", f) +
                          "; the Heterogeneous Volume placement (location, rotator, positive scale) cannot represent that, so the VDB "
                          "is placed without it in UE (the flipbook fallback is unaffected)");
            }
        }
    }
    Sample s;
    s.f = f;
    s.si = si;
    s.fi = fi;
    s.life = it.life;
    s.age = it.age;
    s.densityMul = v.densityMul;
    s.emissiveMul = v.emissiveMul;
    s.albedo = v.shading.albedo;
    s.inputFrame = v.inputFrame;
    s.M = it.transform;
    const Volume& d = *v.density;
    auto expandCorners = [&](Vec3 lo, Vec3 hi, BBox& a, BBox* b) {
        for (int i = 0; i < 8; ++i) {
            const Vec3 c((i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z);
            const Vec3 w = it.transform.transformPoint(c);
            if (std::isfinite(w.x) && std::isfinite(w.y) && std::isfinite(w.z)) {
                a.expand(w);
                if (b) b->expand(w);
            }
        }
    };
    expandCorners(d.bmin, d.bmax, s.world, &L.boxWorld);
    if (d.components == 1 && d.data.size() >= d.voxelCount()) { // visible content: voxels above the clip threshold (flipbook framing)
        const float thr = std::max(1e-3f, std::isfinite(L.ex.clip) ? L.ex.clip : 0.0f);
        int lo[3] = {d.nx, d.ny, d.nz}, hi[3] = {-1, -1, -1};
        for (int z = 0; z < d.nz; ++z)
            for (int y = 0; y < d.ny; ++y)
                for (int x = 0; x < d.nx; ++x)
                    if (d.scalar(x, y, z) > thr) {
                        lo[0] = std::min(lo[0], x), hi[0] = std::max(hi[0], x);
                        lo[1] = std::min(lo[1], y), hi[1] = std::max(hi[1], y);
                        lo[2] = std::min(lo[2], z), hi[2] = std::max(hi[2], z);
                    }
        if (hi[0] >= 0) {
            const Vec3 cs = d.cellSize();
            expandCorners(d.bmin + Vec3(lo[0] * cs.x, lo[1] * cs.y, lo[2] * cs.z), d.bmin + Vec3((hi[0] + 1) * cs.x, (hi[1] + 1) * cs.y, (hi[2] + 1) * cs.z),
                          L.world, nullptr);
        }
    }
    L.samples.push_back(s);
    if (!L.vdb) return;
    if (d.components != 1) return; // fx.volume already refuses vector densities

    // ---- VDB frame (local space, Unreal axes (I, J, K) = (x, z, y), centimetres, corner origin at bmin)
    if (L.firstSi < 0) {
        L.firstSi = si;
        L.folder = (fs::path(sink_.directory) / L.asset).string();
        std::error_code ec;
        fs::create_directories(L.folder, ec);
        if (ec) ctx_.fail("cannot create '" + L.folder + "': " + ec.message());
        const std::regex stale("^" + L.asset + "(_[0-9]+)?\\.vdb$");
        for (const auto& e : fs::directory_iterator(L.folder, ec))
            if (e.is_regular_file() && std::regex_match(e.path().filename().string(), stale)) fs::remove(e.path(), ec);
    }
    const int idx = si - L.firstSi;
    vdb::EncodeOptions opt;
    opt.precision = L.ex.halfPrecision ? vdb::Precision::Half : vdb::Precision::Float;
    opt.compression = vdb::Compression::Zip;
    std::vector<std::pair<std::string, int>> mapping{{kGridDensity, 1}};
    if (L.hasTemp) mapping.push_back({"temperature", 1});
    if (L.hasFlame) mapping.push_back({"flame", 1});
    auto write = [&](int frameIndex, const int dims[3], const std::vector<uint8_t>& active, std::vector<vdb::GridData>& grids,
                     const vdb::Transform& xf) {
        opt.uuidSeed = ctx_.node().name + "|" + L.name + "|" + std::to_string(frameIndex) + "|" + std::to_string(dims[0]) + "x" +
                       std::to_string(dims[1]) + "x" + std::to_string(dims[2]);
        std::vector<uint8_t> bytes;
        try {
            bytes = vdb::encode(dims, active, grids, xf, opt);
        } catch (const std::exception& e) {
            ctx_.fail("volume layer '" + L.name + "': cannot encode VDB frame " + std::to_string(frameIndex) + ": " + e.what());
        }
        char num[24];
        std::snprintf(num, sizeof num, "_%04d.vdb", frameIndex);
        const std::string file = L.asset + num;
        const std::string path = (fs::path(L.folder) / file).string();
        std::string err;
        if (!writeFileBytes(path, bytes.data(), bytes.size(), &err)) ctx_.fail("cannot write '" + path + "': " + err);
        if (frameIndex == 0) L.firstPath = path;
        L.sequence.push_back(L.asset + "/" + file);
        L.totalBytes += bytes.size();
    };
    // Gaps (the layer was absent for some sampled frames): empty frames keep the sequence in step with the clock.
    while (L.written < idx) {
        const size_t n = (size_t)L.lastDims[0] * L.lastDims[1] * L.lastDims[2];
        std::vector<uint8_t> none(n, 0);
        std::vector<vdb::GridData> grids;
        for (const auto& [name, c] : mapping) {
            vdb::GridData g;
            g.name = name;
            g.value = [](int, int, int, float* out) { out[0] = 0; };
            grids.push_back(std::move(g));
        }
        write(L.written, L.lastDims, none, grids, L.lastXf);
        ++L.written;
    }
    // Temperature / flame on the density grid (resampled when their grids differ).
    auto onGrid = [&](const VolumePtr& src, bool& warned, const char* what) -> VolumePtr {
        if (!scalarOk(src)) return nullptr;
        if (sameGrid(*src, d)) return src;
        if (!warned) {
            ctx_.warn("volume layer '" + L.name + "': " + what + " grid differs from the density grid; resampled onto it for the VDB");
            warned = true;
        }
        auto r = std::make_shared<Volume>(d.nx, d.ny, d.nz, 1, d.bmin, d.bmax);
        for (int z = 0; z < d.nz; ++z)
            for (int y = 0; y < d.ny; ++y)
                for (int x = 0; x < d.nx; ++x) r->setVector(x, y, z, Vec3(src->sampleScalar(d.cellCenter(x, y, z))));
        return r;
    };
    const VolumePtr temp = L.hasTemp ? onGrid(v.temperature, L.warnedTemp, "temperature") : nullptr;
    const VolumePtr flame = L.hasFlame ? onGrid(v.flame, L.warnedFlame, "flame") : nullptr;
    const int dims[3] = {d.nx, d.nz, d.ny};
    const double clip = std::max(0.0f, std::isfinite(L.ex.clip) ? L.ex.clip : 0.0f);
    std::vector<uint8_t> active((size_t)dims[0] * dims[1] * dims[2], 0);
    size_t activeCount = 0;
    auto val = [](const Volume* vol, int x, int y, int z) {
        const float f = vol->scalar(x, y, z);
        return std::isfinite(f) ? f : 0.0f;
    };
    for (int k = 0; k < dims[2]; ++k)
        for (int j = 0; j < dims[1]; ++j)
            for (int i = 0; i < dims[0]; ++i) {
                const int x = i, y = k, z = j;
                bool on = std::abs(val(&d, x, y, z)) > clip;
                if (!on && temp) on = std::abs(val(temp.get(), x, y, z)) > clip;
                if (!on && flame) on = std::abs(val(flame.get(), x, y, z)) > clip;
                if (on) {
                    active[((size_t)k * dims[1] + j) * dims[0] + i] = 1;
                    ++activeCount;
                }
            }
    L.activeMax = std::max(L.activeMax, activeCount);
    std::vector<vdb::GridData> grids;
    auto grid = [&](const std::string& name, const Volume* vol) {
        vdb::GridData g;
        g.name = name;
        g.value = [vol, val](int i, int j, int k, float* out) { out[0] = vol ? val(vol, i, k, j) : 0.0f; };
        grids.push_back(std::move(g));
    };
    grid(kGridDensity, &d);
    if (L.hasTemp) grid("temperature", temp.get());
    if (L.hasFlame) grid("flame", flame.get());
    vdb::Transform xf;
    const Vec3 cs = toUnrealPosition(d.cellSize()), t = toUnrealPosition(d.bmin);
    xf.voxel[0] = cs.x;
    xf.voxel[1] = cs.y;
    xf.voxel[2] = cs.z;
    xf.translation[0] = t.x;
    xf.translation[1] = t.y;
    xf.translation[2] = t.z;
    write(idx, dims, active, grids, xf);
    L.written = idx + 1;
    const Vec3 lo = toUnrealPosition(d.bmin), hi = toUnrealPosition(d.bmax);
    for (int c = 0; c < 3; ++c) {
        if (L.voxelCm[c] == 0) L.voxelCm[c] = xf.voxel[c];
        L.resolution[c] = std::max(L.resolution[c], dims[c]);
        L.boundsMin[c] = std::min(L.boundsMin[c], (double)lo[c]);
        L.boundsMax[c] = std::max(L.boundsMax[c], (double)hi[c]);
        L.lastDims[c] = dims[c];
    }
    L.lastXf = xf;
}

json buildVolumeMaterialPlan(const VolumeMaterialOptions& o) {
    json nodes = json::array(), links = json::array(), outputs = json::array();
    auto node = [&](const std::string& cls, json props, int x, int y) {
        const std::string id = "n" + std::to_string(nodes.size());
        nodes.push_back(json{{"id", id}, {"class", cls}, {"x", x}, {"y", y}, {"props", std::move(props)}});
        return id;
    };
    auto link = [&](const std::string& from, const std::string& out, const std::string& to, const std::string& in) {
        links.push_back(json{{"from", from}, {"out", out}, {"to", to}, {"in", in}});
    };
    auto mask = [&](const std::string& svt, const std::string& grid, int y) {
        const std::string ch = o.svtChannels.value(grid, std::string("A.r"));
        const std::string pin = ch.rfind("B.", 0) == 0 ? "Attributes B" : "Attributes A";
        const char c = ch.empty() ? 'r' : ch.back();
        const std::string m = node("MaterialExpressionComponentMask", json{{"r", c == 'r'}, {"g", c == 'g'}, {"b", c == 'b'}, {"a", c == 'a'}}, -900, y);
        link(svt, pin, m, "");
        return m;
    };
    auto mul = [&](const std::string& a, const std::string& aOut, const std::string& b, const std::string& bOut, int x, int y) {
        const std::string id = node("MaterialExpressionMultiply", json::object(), x, y);
        link(a, aOut, id, "A");
        link(b, bOut, id, "B");
        return id;
    };
    auto scalar = [&](const std::string& name, double v, int x, int y) {
        return node("MaterialExpressionScalarParameter", json{{"parameter_name", name}, {"default_value", (float)v}}, x, y);
    };
    auto vec = [&](const std::string& name, Vec3 c, int x, int y) {
        return node("MaterialExpressionVectorParameter",
                    json{{"parameter_name", name}, {"default_value", json{{"linear_color", json::array({c.x, c.y, c.z, 1.0f})}}}}, x, y);
    };
    const std::string svt = node("MaterialExpressionSparseVolumeTextureSampleParameter", json{{"parameter_name", "SparseVolumeTexture"}}, -1200, 0);
    nodes.back()["texture"] = json{{"asset", o.svtAsset}, {"out_node", o.outNode}, {"role", "sparse_volume"}, {"exported", true}};
    nodes.back()["texture_property"] = "sparse_volume_texture";
    // Extinction per voxel = density x DensityScale (default: extinction per metre x voxel edge in metres).
    const std::string dm = mask(svt, kGridDensity, 0);
    const std::string ext = mul(dm, "", scalar("DensityScale", o.densityScaleM * o.voxelM, -900, 120), "", -500, 40);
    outputs.push_back(json{{"from", ext}, {"out", ""}, {"property", "MP_SUBSURFACE_COLOR"}});
    const Vec3 alb(saturate(o.albedo.x), saturate(o.albedo.y), saturate(o.albedo.z));
    outputs.push_back(json{{"from", vec("SmokeAlbedo", alb, -500, 220)}, {"out", ""}, {"property", "MP_BASE_COLOR"}});
    json features = json::array({"extinction", "albedo"});
    std::string emissive;
    if (o.temperature && !o.lutAsset.empty()) {
        // LUT(u) with u = (T - min) / range (clamped by the texture address), x EmissionScale (x T^4 in blackbody mode).
        const std::string tm = mask(svt, "temperature", 400);
        const std::string sub = node("MaterialExpressionSubtract", json{{"const_b", (float)o.lutMin}}, -750, 400);
        link(tm, "", sub, "A");
        const std::string u = node("MaterialExpressionMultiply", json{{"const_b", (float)(1.0 / std::max(1e-6, o.lutRange))}}, -600, 400);
        link(sub, "", u, "A");
        const std::string half = node("MaterialExpressionConstant", json{{"r", 0.5f}}, -600, 500);
        const std::string uv = node("MaterialExpressionAppendVector", json::object(), -450, 420);
        link(u, "", uv, "A");
        link(half, "", uv, "B");
        const std::string lut = node("MaterialExpressionTextureSampleParameter2D", json{{"parameter_name", "EmissionLUT"}}, -300, 420);
        nodes.back()["texture"] = json{{"asset", o.lutAsset}, {"out_node", o.outNode}, {"role", "volume_emission"}, {"exported", true}};
        link(uv, "", lut, "UVs");
        std::string col = mul(lut, "RGB", scalar("EmissionScale", o.emissionScale * o.densityScaleM * o.voxelM, -300, 560), "", -100, 460);
        if (o.blackbody) {
            const std::string t2 = mul(tm, "", tm, "", -600, 640);
            const std::string t4 = mul(t2, "", t2, "", -450, 640);
            col = mul(col, "", t4, "", 50, 500);
            features.push_back("emission:temperature_blackbody");
        } else {
            features.push_back("emission:temperature_ramp");
        }
        emissive = col;
    }
    if (o.flame) {
        const std::string fm = mask(svt, "flame", 800);
        const std::string fc = mul(fm, "", vec("FlameColor", o.flameColor, -750, 880), "", -450, 820);
        const std::string fl = mul(fc, "", scalar("FlameIntensity", o.flameIntensity * o.voxelM, -450, 940), "", -200, 840);
        if (emissive.empty()) {
            emissive = fl;
        } else {
            const std::string add = node("MaterialExpressionAdd", json::object(), 150, 600);
            link(emissive, "", add, "A");
            link(fl, "", add, "B");
            emissive = add;
        }
        features.push_back("emission:flame");
    }
    if (!emissive.empty()) outputs.push_back(json{{"from", emissive}, {"out", ""}, {"property", "MP_EMISSIVE_COLOR"}});
    json plan = json::object();
    plan["name"] = o.material;
    plan["target"] = "heterogeneous_volume";
    plan["blend_mode"] = json{{"enum", "BlendMode"}, {"members", json::array({"BLEND_ADDITIVE"})}};
    plan["shading_model"] = json{{"enum", "MaterialShadingModel"}, {"members", json::array({"MSM_DEFAULT_LIT"})}};
    plan["material_props"] = json{{"material_domain", json{{"enum", "MaterialDomain"}, {"members", json::array({"MD_VOLUME"})}}},
                                  {"used_with_heterogeneous_volumes", true}};
    plan["nodes"] = std::move(nodes);
    plan["links"] = std::move(links);
    plan["outputs"] = std::move(outputs);
    plan["features"] = features;
    json notes = json::array();
    notes.push_back("Units are per voxel (UE marches Heterogeneous Volumes in the SVT's voxel space): DensityScale = density_scale x voxel edge (" +
                    fmt("%.4g", o.voxelM) + " m), EmissionScale = emission_scale x density_scale x voxel edge, FlameIntensity = flame_intensity x "
                    "voxel edge (docs/spec/26-fx-volume.md §2.4)");
    notes.push_back("Drive DensityScale / EmissionScale / FlameIntensity from the layer's curves.density_mul / curves.emissive_mul with a Dynamic "
                    "Material Instance when they change over the layer's life");
    if (o.albedo.x > 1 || o.albedo.y > 1 || o.albedo.z > 1) notes.push_back("albedo above 1 is clamped to 1 (UE saturates the Albedo input)");
    if (!o.previewOnly.empty()) {
        std::string s = "preview-only shading options (no Heterogeneous Volume equivalent): ";
        for (size_t i = 0; i < o.previewOnly.size(); ++i) s += (i ? ", " : "") + o.previewOnly[i];
        notes.push_back(s);
    }
    if (o.toon) notes.push_back("toon shading cannot be represented by a Volume material: use the flipbook fallback (ue_output flipbook / both)");
    notes.push_back("The Unreal Editor on macOS cannot import .vdb files: import on Windows or Linux and assign the texture to the "
                    "SparseVolumeTexture parameter");
    plan["notes"] = notes;
    return plan;
}

std::vector<FlipbookSample> VolumeLayerExporter::finish(const Scene* firstScene) {
    std::vector<FlipbookSample> out;
    const double fps = ctx_.fps();
    const bool perPixel = firstScene && firstScene->hasEnvironment && !firstScene->environment.volumeBehindTranslucency;
    for (auto& Lp : layers_) {
        Layer& L = *Lp;
        L.translucency = perPixel ? "per_pixel" : "behind_translucency";
        const SceneVolume& v0 = *L.first.volume;
        const SceneVolumeShading& sh = v0.shading;
        // ---- VDB: emission LUT, material, manifest entry
        if (L.vdb && L.written > 0) {
            if (L.hasTemp) {
                constexpr int kLutN = 256;
                Image lut(kLutN, 1);
                double lo = 0, range = 4;
                const Ramp ramp = sh.emissionRamp.keys.empty() ? volq::defaultEmissionRamp() : sh.emissionRamp;
                if (!sh.blackbody) {
                    float a = ramp.keys.empty() ? 0.0f : ramp.keys.front().pos, b = ramp.keys.empty() ? 1.0f : ramp.keys.back().pos;
                    for (const Ramp::Key& k : ramp.keys) {
                        a = std::min(a, k.pos);
                        b = std::max(b, k.pos);
                    }
                    if (!(b > a)) b = a + 1.0f;
                    lo = a;
                    range = b - a;
                }
                for (int i = 0; i < kLutN; ++i) {
                    const float t = (float)(lo + (i + 0.5) / kLutN * range);
                    Vec3 c = sh.blackbody ? volq::blackbodyChroma(t * std::max(0.0f, sh.blackbodyKelvin)) * std::max(0.0f, sh.blackbodyIntensity)
                                          : ramp.eval(t).xyz();
                    if (!std::isfinite(c.x + c.y + c.z)) c = Vec3(0);
                    float* p = lut.px(i, 0);
                    p[0] = c.x;
                    p[1] = c.y;
                    p[2] = c.z;
                    p[3] = 1.0f;
                }
                L.lutAsset = "T_FX_" + fx_ + "_" + L.safe + "_EmissionLUT";
                const std::string path = (fs::path(sink_.directory) / (L.lutAsset + ".exr")).string();
                ImageWriteOptions wo;
                wo.format = ImageFileFormat::EXR16;
                wo.channels = 4;
                std::string err;
                if (!writeImageFile(path, lut, wo, &err)) ctx_.fail("cannot write '" + path + "': " + err);
                json tm = json::object();
                tm["name"] = L.lutAsset;
                tm["node"] = ctx_.node().name;
                tm["width"] = kLutN;
                tm["height"] = 1;
                tm["format"] = "exr16";
                tm["channels"] = 4;
                tm["srgb"] = false;
                tm["compression"] = "hdr";
                tm["address"] = "clamp";
                tm["mipmaps"] = false;
                tm["role"] = "volume_emission";
                tm["layer"] = L.name;
                tm["temperature_range"] = json::array({lo, lo + range});
                sink_.add(path, "texture", tm);
                L.lutMin = lo;
                L.lutRange = range;
            }
            const std::vector<std::pair<std::string, int>> mapping = [&] {
                std::vector<std::pair<std::string, int>> m{{kGridDensity, 1}};
                if (L.hasTemp) m.push_back({"temperature", 1});
                if (L.hasFlame) m.push_back({"flame", 1});
                return m;
            }();
            const json svt = vdb::svtChannelMapping(mapping);
            const double voxelM = std::cbrt(std::abs(L.voxelCm[0] * L.voxelCm[1] * L.voxelCm[2])) * 0.01;
            VolumeMaterialOptions mo;
            mo.material = L.material;
            mo.svtAsset = L.asset;
            mo.outNode = ctx_.node().name;
            mo.svtChannels = svt["channels"];
            mo.voxelM = voxelM;
            mo.densityScaleM = std::max(0.0f, sh.densityScale);
            mo.albedo = sh.albedo;
            mo.temperature = L.hasTemp;
            mo.flame = L.hasFlame;
            mo.blackbody = sh.blackbody;
            mo.emissionScale = sh.emissionScale;
            mo.lutAsset = L.lutAsset;
            mo.lutMin = L.lutMin;
            mo.lutRange = L.lutRange;
            mo.flameColor = sh.flameColor;
            mo.flameIntensity = sh.flameIntensity;
            mo.toon = sh.toon.enabled;
            if (sh.ambientScale != 0) mo.previewOnly.push_back("ambient_scale");
            if (sh.multiScatter > 0) mo.previewOnly.push_back("multi_scatter");
            if (sh.anisotropy != 0) mo.previewOnly.push_back("anisotropy");
            if (sh.fireLight > 0) mo.previewOnly.push_back("fire_light");
            if (sh.skyAmbient) mo.previewOnly.push_back("ambient_mode sky_ground");
            if (sh.detailAmount > 0) mo.previewOnly.push_back("detail_amount");
            if (sh.shadowTint.x != 1 || sh.shadowTint.y != 1 || sh.shadowTint.z != 1) mo.previewOnly.push_back("shadow_tint");
            if (sh.albedoDense.x != 1 || sh.albedoDense.y != 1 || sh.albedoDense.z != 1) mo.previewOnly.push_back("albedo_dense");
            if (sh.shadowDensity != 1) mo.previewOnly.push_back("shadow_density");
            json meta = json::object();
            meta["name"] = L.asset;
            meta["node"] = ctx_.node().name;
            meta["format"] = "vdb";
            meta["frames"] = L.written;
            meta["start_frame"] = L.samples.empty() ? start_ : L.samples.front().f;
            meta["frame_step"] = step_;
            meta["fps"] = fps / step_;
            meta["loop"] = false;
            meta["sequence"] = L.sequence;
            json grids = json::array();
            for (const auto& [n, c] : mapping)
                grids.push_back(json{{"name", n}, {"type", "float"}, {"storage", L.ex.halfPrecision ? "half" : "float"}});
            meta["grids"] = grids;
            meta["density_grid"] = kGridDensity;
            meta["precision"] = L.ex.halfPrecision ? "half" : "float";
            meta["compression"] = "zip";
            meta["space"] = "unreal";
            meta["units"] = "cm";
            meta["pivot"] = "local";
            meta["voxel_origin"] = "corner";
            meta["voxel_size"] = json::array({L.voxelCm[0], L.voxelCm[1], L.voxelCm[2]});
            meta["voxel_size_cm"] = meta["voxel_size"];
            meta["resolution"] = json::array({L.resolution[0], L.resolution[1], L.resolution[2]});
            meta["bounds_min"] = json::array({L.boundsMin[0], L.boundsMin[1], L.boundsMin[2]});
            meta["bounds_max"] = json::array({L.boundsMax[0], L.boundsMax[1], L.boundsMax[2]});
            meta["density_scale"] = 1.0;
            meta["clip_threshold"] = L.ex.clip;
            meta["active_voxels_max"] = L.activeMax;
            meta["total_bytes"] = L.totalBytes;
            meta["svt_channels"] = svt["channels"];
            meta["svt_formats"] = svt["formats"];
            meta["effect"] = fx_;
            meta["effect_layer"] = L.name;
            meta["material"] = buildVolumeMaterialPlan(mo);
            const Placement pl = placementOf(L.samples.front().M);
            json steps = json::array();
            steps.push_back("Effect '" + fx_ + "', volume layer '" + L.name + "': place Actors > Volumes > Heterogeneous Volume at (" +
                            fmt("%.1f", pl.posCm.x) + ", " + fmt("%.1f", pl.posCm.y) + ", " + fmt("%.1f", pl.posCm.z) + ") cm, rotation pitch " +
                            fmt("%.2f", pl.rot.pitch) + ", yaw " + fmt("%.2f", pl.rot.yaw) + ", roll " + fmt("%.2f", pl.rot.roll) + ", scale (" +
                            fmt("%g", pl.scale.x) + ", " + fmt("%g", pl.scale.y) + ", " + fmt("%g", pl.scale.z) +
                            ") (FX_" + fx_ + ".json volume.placement; animated placement in curves.position_ue_cm / rotation_ue / scale)");
            steps.push_back("Details > Materials: element 0 = " + L.material + " (its SparseVolumeTexture parameter reads " + L.asset + ")");
            steps.push_back("Details > Animation: Playing off, Looping off, Frame Rate " + fmt("%g", fps / step_) + " (" + std::to_string(L.written) +
                            " frames); call Play() on the component when the effect reaches the layer's start_seconds");
            steps.push_back("Translucent layers in front of / behind the volume: Project Settings > Rendering > Heterogeneous Volumes > Composite "
                            "with Translucency (r.Translucency.HeterogeneousVolumes 1, restart) gives the preview's per_pixel ordering; without it "
                            "translucency draws over the volume (behind_translucency)");
            steps.push_back("Quality / cost: StepFactor, ShadowStepFactor, LightingDownsampleFactor on the component");
            meta["heterogeneous_volume_steps"] = steps;
            sink_.add(L.firstPath, "sparse_volume", meta);
        }
        // ---- flipbook fallback
        if (!L.flip || L.samples.empty()) continue;
        const int cols = clampT(L.ex.columns, 1, 64), rows = clampT(L.ex.rows, 1, 64);
        const int n = cols * rows;
        const int cell = clampT(L.ex.cell, 16, 1024), ss = clampT(L.ex.supersample, 1, 4);
        const double first = L.samples.front().f, last = L.samples.back().f;
        const double fstep = n > 1 ? (last - first) / (double)(n - 1) : 0.0;
        // Camera: the effect camera's orientation, framed on the union of the sampled boxes (square cells).
        Camera base;
        if (firstScene && firstScene->camera.valid) {
            base.target = firstScene->camera.target;
            base.yaw = firstScene->camera.yaw;
            base.pitch = clampT(firstScene->camera.pitch, -89.0f, 89.0f);
            base.distance = std::max(firstScene->camera.distance, 1e-3f);
            base.fovY = clampT(firstScene->camera.fovY, 1.0f, 170.0f);
        }
        const Camera cam = Camera::framing(L.world.valid() ? L.world : L.boxWorld, base, 1.0f, 1.1f);
        const float spriteSize = cam.ortho ? cam.orthoHeight : 2.0f * cam.distance * std::tan(cam.fovY * 0.5f * 3.14159265f / 180.0f);
        const Vec3 spritePos = cam.target;
        auto fetch = [&](double f) -> ImagePtr {
            ScenePtr s = ctx_.sceneAt(0, f);
            std::map<std::string, int> seen;
            const SceneItem* found = nullptr;
            for (const SceneItem& it : s->items) {
                const std::string base = it.name.empty() ? std::string("layer") : it.name;
                const int k = ++seen[base];
                const std::string key = k == 1 ? base : base + "_" + std::to_string(k);
                if (key == L.name && it.kind == SceneItemKind::Volume) found = &it;
            }
            Scene sc;
            sc.hasEnvironment = true;
            sc.environment = s->environment;
            sc.environment.background = Vec4(0, 0, 0, 0);
            sc.environment.backgroundGradient = false;
            sc.environment.ground = false;
            sc.lights = s->lights;
            if (found) sc.items.push_back(*found);
            SceneRenderOptions ro;
            ro.width = ro.height = cell * ss;
            ro.camera = cam;
            ro.autoFrame = false;
            ro.applyPost = false;
            ro.overrideBackground = true;
            ro.background = Vec4(0, 0, 0, 0);
            ro.supersample = 1;
            auto img = renderScene(sc, ro);
            if (!img) ctx_.fail("volume layer '" + L.name + "': flipbook render failed at frame " + fmt("%g", f));
            return img;
        };
        flipbook::Post post;
        post.supersample = ss;
        post.pad = true;
        post.premultiply = true;
        flipbook::Bake bake = flipbook::bakeCells(
            post, n, first, fstep, 0, cell, cell, fetch, [&] { return ctx_.cancelled(); }, [&](const std::string& m) { ctx_.fail(m); });
        flipbook::finishCells(post, bake.cells);
        Image atlas(cols * cell, rows * cell);
        for (int i = 0; i < n && i < (int)bake.cells.size(); ++i) flipbook::blit(atlas, bake.cells[(size_t)i], i % cols, i / cols);
        // HDR: as out.flipbook (emissive_scale 0 = automatic), RGB is divided by the brightest value (at least 1) and
        // the manifest's emissive_scale carries it; the import script multiplies the sprite material's Emissive
        // default by it, so the synthetic sprite layer keeps emissive 1 (docs/spec/26 §5.4).
        float maxV = 1.0f;
        for (size_t i = 0; i < atlas.data.size(); i += 4)
            for (int c = 0; c < 3; ++c)
                if (std::isfinite(atlas.data[i + c])) maxV = std::max(maxV, atlas.data[i + c]);
        maxV = std::max(1.0f, r4(maxV)); // the value written to the manifest
        if (maxV != 1.0f)
            for (size_t i = 0; i < atlas.data.size(); i += 4)
                for (int c = 0; c < 3; ++c) atlas.data[i + c] /= maxV;
        L.flipEmissive = maxV;
        L.flipCells = n;
        L.flipAsset = "T_FX_" + fx_ + "_" + L.safe + "_SubUV" + std::to_string(cols) + "x" + std::to_string(rows);
        L.flipLayer = L.name + "_Flipbook";
        const std::string path = (fs::path(sink_.directory) / (L.flipAsset + ".exr")).string();
        ImageWriteOptions wo;
        wo.format = ImageFileFormat::EXR16;
        wo.channels = 4;
        std::string err;
        if (!writeImageFile(path, atlas, wo, &err)) ctx_.fail("cannot write '" + path + "': " + err);
        json fm = json::object();
        fm["name"] = L.flipAsset;
        fm["node"] = ctx_.node().name;
        fm["width"] = atlas.width;
        fm["height"] = atlas.height;
        fm["format"] = "exr16";
        fm["channels"] = 4;
        fm["srgb"] = false;
        fm["compression"] = "hdr";
        fm["address"] = "clamp";
        fm["mipmaps"] = true;
        fm["role"] = "color";
        fm["sub_uv"] = json{{"columns", cols}, {"rows", rows}, {"frames", n}, {"fps", n > 1 && last > first ? (n - 1) / ((last - first) / fps) : fps},
                            {"loop", false}, {"premultiplied", true}};
        fm["emissive_scale"] = maxV;
        fm["effect_layer"] = L.name;
        fm["material_target"] = "particles"; // the effect builds the sprite material
        sink_.add(path, "flipbook", fm);
        flipbookRefs_[L.flipLayer] = json{{"asset", L.flipAsset}, {"out_node", ctx_.node().name}, {"out_type", "out.effect"}, {"role", "color"},
                                          {"exported", true}, {"source_node", L.name}};
        // Synthetic sprite samples: one camera-facing sprite at the framed target showing cell round(t (N - 1)).
        for (const Sample& s : L.samples) {
            FlipbookSample fs;
            fs.layer = L.flipLayer;
            fs.frame = s.fi;
            fs.f = s.f;
            fs.si = s.si;
            SceneItem& it = fs.item;
            it.name = L.flipLayer;
            it.layerType = "sprite";
            it.kind = SceneItemKind::Sprites;
            it.life = s.life;
            it.age = s.age;
            it.facing = SpriteFacing::Camera;
            it.sortPriority = L.first.sortPriority;
            auto g = std::make_shared<Geometry>();
            g->addPoint(spritePos);
            const float t = last > first ? (float)((s.f - first) / (last - first)) : 0.0f;
            g->points.addFloat("pscale", 1, 0.5f * spriteSize).f[0] = 0.5f * spriteSize;
            g->points.addFloat("frame", 1, 0.0f).f[0] = std::round(t * (float)(n - 1));
            it.geometry = g;
            SceneMaterial& m = it.material;
            m.blend = SceneBlend::Premultiplied;
            m.lit = false;
            m.doubleSided = true;
            m.subUVColumns = cols;
            m.subUVRows = rows;
            m.frameBlend = true;
            m.tint = Vec4(1, 1, 1, 1);
            m.emissive = 1.0f; // the brightness comes back through emissive_scale (Emissive default)
            out.push_back(std::move(fs));
        }
    }
    return out;
}

void VolumeLayerExporter::patchTextures(const std::string& layer, json& textures) const {
    auto it = flipbookRefs_.find(layer);
    if (it != flipbookRefs_.end()) textures["color"] = it->second;
}

std::vector<json> VolumeLayerExporter::layerJson() const {
    std::vector<json> out;
    const double fps = ctx_.fps();
    for (const auto& Lp : layers_) {
        const Layer& L = *Lp;
        if (L.samples.empty()) continue;
        const SceneVolume& v0 = *L.first.volume;
        const SceneVolumeShading& sh = v0.shading;
        const int firstFrame = L.samples.front().fi, lastFrame = L.samples.back().fi;
        json j = json::object();
        j["name"] = L.name;
        j["type"] = "volume";
        j["kind"] = "volume";
        j["first_frame"] = firstFrame;
        j["last_frame"] = lastFrame;
        j["start_seconds"] = r4((float)((firstFrame - start_) / fps));
        j["duration_seconds"] = r4((float)((lastFrame - firstFrame + step_) / fps));
        j["sort_priority"] = L.first.sortPriority;
        j["material"] = json{{"name", L.vdb ? L.material : std::string()}, {"blend", "additive"}, {"domain", "volume"}};
        const char* outName = L.ex.ueOutput == 0 ? "vdb" : L.ex.ueOutput == 1 ? "flipbook" : "both";
        json vol = json::object();
        vol["ue_output"] = outName;
        vol["translucency_mode"] = L.translucency;
        if (L.vdb && L.written > 0) {
            const double voxelM = std::cbrt(std::abs(L.voxelCm[0] * L.voxelCm[1] * L.voxelCm[2])) * 0.01;
            vol["vdb"] = json{{"asset", L.asset}, {"folder", L.asset}, {"frames", L.written}, {"fps", fps / step_}, {"material", L.material},
                              {"density_grid", kGridDensity}, {"voxel_size_cm", json::array({L.voxelCm[0], L.voxelCm[1], L.voxelCm[2]})},
                              {"density_scale_default", r4((float)(std::max(0.0f, sh.densityScale) * voxelM))}};
            if (!L.lutAsset.empty()) vol["vdb"]["emission_lut"] = L.lutAsset;
        }
        const Placement pl = placementOf(L.samples.front().M);
        bool animated = false;
        for (const Sample& s : L.samples)
            for (int k = 0; k < 16; ++k) animated = animated || std::abs(s.M.m[k] - L.samples.front().M.m[k]) > 1e-6f;
        vol["placement"] = json{{"position_ue_cm", r4j(pl.posCm)},
                                {"rotation_ue", {{"pitch", pl.rot.pitch}, {"yaw", pl.rot.yaw}, {"roll", pl.rot.roll}}},
                                {"scale", r4j(pl.scale)},
                                {"animated", animated}};
        vol["hv"] = json{{"frame_rate", fps / step_}, {"start_frame", 0}, {"end_frame", std::max(0, L.written - 1)}, {"looping", false},
                         {"step_factor", 1}, {"shadow_step_factor", 2}, {"lighting_downsample_factor", 2}};
        json prev = json::array();
        if (sh.ambientScale != 0) prev.push_back("ambient_scale");
        if (sh.multiScatter > 0) prev.push_back("multi_scatter");
        if (sh.anisotropy != 0) prev.push_back("anisotropy");
        if (sh.fireLight > 0) prev.push_back("fire_light");
        if (sh.skyAmbient) prev.push_back("ambient_mode");
        if (sh.detailAmount > 0) prev.push_back("detail_amount");
        if (sh.toon.enabled) prev.push_back("shading toon");
        vol["shading"] = json{{"density_scale_m", r4(sh.densityScale)},
                              {"albedo", r4j(sh.albedo)},
                              {"emission_mode", sh.blackbody ? "blackbody" : "ramp"},
                              {"emission_scale", r4(sh.emissionScale)},
                              {"flame_color", r4j(sh.flameColor)},
                              {"flame_intensity", r4(sh.flameIntensity)},
                              {"temperature", L.hasTemp},
                              {"flame", L.hasFlame},
                              {"preview_only", prev}};
        if (!L.flipLayer.empty()) vol["flipbook_layer"] = L.flipLayer;
        vol["sources"] = json{{"density", v0.densitySource}, {"temperature", v0.temperatureSource}, {"flame", v0.flameSource}};
        j["volume"] = vol;
        json frames = json::array(), life = json::array(), dm = json::array(), em = json::array(), alb = json::array(), inf = json::array(),
             pos = json::array(), rot = json::array(), scl = json::array();
        for (const Sample& s : L.samples) {
            frames.push_back(s.fi);
            life.push_back(r4(s.life));
            dm.push_back(r4(s.densityMul));
            em.push_back(r4(s.emissiveMul));
            alb.push_back(r4j(s.albedo));
            inf.push_back(r4((float)s.inputFrame));
            const Placement p = placementOf(s.M);
            pos.push_back(r4j(p.posCm));
            rot.push_back(json{{"pitch", p.rot.pitch}, {"yaw", p.rot.yaw}, {"roll", p.rot.roll}});
            scl.push_back(r4j(p.scale));
        }
        j["curves"] = json{{"frames", frames}, {"life", life}, {"density_mul", dm}, {"emissive_mul", em}, {"albedo", alb}, {"input_frame", inf},
                           {"position_ue_cm", pos}, {"rotation_ue", rot}, {"scale", scl}};
        out.push_back(std::move(j));
    }
    return out;
}

std::string volumeNiagaraStep(const json& L, int k) {
    const json v = L.value("volume", json::object());
    const json pl = v.value("placement", json::object());
    const json pos = pl.value("position_ue_cm", json::array({0, 0, 0})), rot = pl.value("rotation_ue", json::object()),
               sc = pl.value("scale", json::array({1, 1, 1}));
    const std::string name = L.value("name", std::string());
    std::string s = std::to_string(k) + ". Volume '" + name + "' (Heterogeneous Volume actor, not a Niagara emitter): ";
    if (v.contains("vdb")) {
        const json d = v["vdb"];
        char buf[900];
        std::snprintf(buf, sizeof buf,
                      "Place Actors > Volumes > Heterogeneous Volume at (%.1f, %.1f, %.1f) cm, rotation pitch %.2f, yaw %.2f, roll %.2f, scale "
                      "(%g, %g, %g)%s; material %s (SparseVolumeTexture = %s, %d frames - import the folder %s in a Windows / Linux editor); "
                      "Animation: Playing off, Looping off, Frame Rate %g; at %.3f s call Play() on the component (Level Blueprint / Blueprint "
                      "actor). Animate DensityScale / EmissionScale from curves.density_mul / curves.emissive_mul with a Dynamic Material "
                      "Instance if they change. ",
                      pos.size() > 0 ? pos[0].get<double>() : 0.0, pos.size() > 1 ? pos[1].get<double>() : 0.0, pos.size() > 2 ? pos[2].get<double>() : 0.0,
                      rot.value("pitch", 0.0), rot.value("yaw", 0.0), rot.value("roll", 0.0), sc.size() > 0 ? sc[0].get<double>() : 1.0,
                      sc.size() > 1 ? sc[1].get<double>() : 1.0, sc.size() > 2 ? sc[2].get<double>() : 1.0,
                      pl.value("animated", false) ? " (animated: key the actor from curves.position_ue_cm / rotation_ue / scale)" : "",
                      d.value("material", std::string()).c_str(), d.value("asset", std::string()).c_str(), d.value("frames", 0),
                      d.value("folder", std::string()).c_str(), d.value("fps", 30.0), L.value("start_seconds", 0.0));
        s += buf;
    } else {
        s += "no VDB written (ue_output flipbook). ";
    }
    if (v.value("translucency_mode", std::string()) == "per_pixel")
        s += "For the preview's per-pixel ordering with translucent layers, enable Project Settings > Rendering > Heterogeneous Volumes > "
             "Composite with Translucency (restart the editor); otherwise translucent layers draw over the volume. ";
    else
        s += "Translucent layers draw over the volume (UE default, as in the preview's behind_translucency; Composite with Translucency "
             "gives per-pixel ordering). ";
    if (v.contains("flipbook_layer"))
        s += "Use either this actor or the flipbook emitter '" + v["flipbook_layer"].get<std::string>() + "', not both.";
    return s;
}

} // namespace vfx::fxvol
