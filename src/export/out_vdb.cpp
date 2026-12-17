// out.vdb — writes smoke / fire volumes as an OpenVDB frame sequence for UE5 Sparse Volume Textures and
// Heterogeneous Volumes (and any other OpenVDB reader). Spec: docs/spec/22-vdb.md REQ-VDB-010..014.
#include "export/export_internal.h"
#include "export/vdb.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <regex>

namespace vfx {
namespace {

using namespace exportutil;
namespace fs = std::filesystem;

enum Port { kDensity = 0, kTemperature = 1, kFlame = 2, kVelocity = 3 };
const char* const kPortNames[4] = {"density", "temperature", "flame", "velocity"};

std::string fmt(const char* f, double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, f, v);
    return buf;
}
std::string dimsText(const Volume& v) { return std::to_string(v.nx) + "x" + std::to_string(v.ny) + "x" + std::to_string(v.nz); }
bool sameGrid(const Volume& a, const Volume& b) {
    return a.nx == b.nx && a.ny == b.ny && a.nz == b.nz && length(a.bmin - b.bmin) < 1e-5f && length(a.bmax - b.bmax) < 1e-5f;
}

// The input volumes of one frame, every one on the density grid.
struct FrameVolumes {
    VolumePtr v[4];
};

// UE channel label -> (output pin of the SVT sample, component mask).
std::pair<std::string, json> maskFor(const std::string& channel) {
    const std::string pin = channel.rfind("B.", 0) == 0 ? "Attributes B" : "Attributes A";
    const char c = channel.empty() ? 'r' : channel.back();
    return {pin, json{{"r", c == 'r'}, {"g", c == 'g'}, {"b", c == 'b'}, {"a", c == 'a'}}};
}

json enumRef(const char* enumName, const char* member) { return json{{"enum", enumName}, {"members", json::array({member})}}; }

// Edge of one voxel in metres (geometric mean of the three sizes; meta voxel_size is in cm in Unreal space).
double voxelMetres(const json& meta) {
    const json& v = meta["voxel_size"];
    double p = 1;
    for (int c = 0; c < 3; ++c) p *= std::abs(v[c].get<double>());
    const double edge = std::cbrt(p);
    return meta.value("units", std::string("cm")) == "cm" ? edge * 0.01 : edge;
}

// Volume-domain material for a Heterogeneous Volume actor (docs/spec/22-vdb.md §3.4), in the plan format the
// import script executes (create_effect_material).
json buildVdbMaterialPlan(const json& meta, float extinction) {
    const std::string asset = meta["name"].get<std::string>();
    const std::string base = asset.rfind("VDB_", 0) == 0 ? asset.substr(4) : asset;
    const json& channels = meta["svt_channels"];
    const std::string densityGrid = meta.value("density_grid", std::string("density"));
    const double k = meta.value("density_scale", 1.0);
    json nodes = json::array(), links = json::array(), outputs = json::array();
    auto node = [&](const std::string& cls, json props, int x, int y) {
        const std::string id = "n" + std::to_string(nodes.size());
        nodes.push_back(json{{"id", id}, {"class", cls}, {"x", x}, {"y", y}, {"props", std::move(props)}});
        return id;
    };
    auto link = [&](const std::string& from, const std::string& out, const std::string& to, const std::string& in) {
        links.push_back(json{{"from", from}, {"out", out}, {"to", to}, {"in", in}});
    };
    auto output = [&](const std::string& from, const std::string& property) { outputs.push_back(json{{"from", from}, {"out", ""}, {"property", property}}); };

    const std::string svt = node("MaterialExpressionSparseVolumeTextureSampleParameter", json{{"parameter_name", "SparseVolumeTexture"}}, -900, 0);
    nodes.back()["texture"] = json{{"asset", asset}, {"out_node", meta["node"]}, {"role", "sparse_volume"}, {"exported", true}};
    nodes.back()["texture_property"] = "sparse_volume_texture";
    // Extinction = stored density x DensityScale, per voxel: the Heterogeneous Volume renderer marches in the
    // instance space of the frame transform, one unit per voxel (docs/spec/22-vdb.md §3.4, docs/spec/26-fx-volume.md §2.4).
    const auto [dPin, dMask] = maskFor(channels.value(densityGrid, std::string("A.r")));
    const std::string dm = node("MaterialExpressionComponentMask", dMask, -600, 0);
    link(svt, dPin, dm, "");
    const float densityScale = (float)(extinction * voxelMetres(meta) / (k > 0 ? k : 1.0));
    const std::string ds = node("MaterialExpressionScalarParameter", json{{"parameter_name", "DensityScale"}, {"default_value", densityScale}}, -600, 120);
    const std::string ext = node("MaterialExpressionMultiply", json::object(), -350, 40);
    link(dm, "", ext, "A");
    link(ds, "", ext, "B");
    output(ext, "MP_SUBSURFACE_COLOR"); // "Extinction" in the Volume domain
    const std::string albedo = node("MaterialExpressionVectorParameter",
                                    json{{"parameter_name", "SmokeAlbedo"}, {"default_value", json{{"linear_color", json::array({0.6, 0.6, 0.6, 1.0})}}}}, -350, 220);
    output(albedo, "MP_BASE_COLOR"); // "Albedo"
    json features = json::array({"extinction", "albedo"});
    // Emission from flame (preferred) or temperature.
    const std::string fire = channels.contains("flame") ? "flame" : channels.contains("temperature") ? "temperature" : "";
    if (!fire.empty()) {
        const auto [fPin, fMask] = maskFor(channels[fire].get<std::string>());
        const std::string fm = node("MaterialExpressionComponentMask", fMask, -600, 360);
        link(svt, fPin, fm, "");
        const std::string color = node("MaterialExpressionVectorParameter",
                                       json{{"parameter_name", "FireColor"}, {"default_value", json{{"linear_color", json::array({1.0, 0.35, 0.08, 1.0})}}}}, -600, 480);
        const std::string intensity = node("MaterialExpressionScalarParameter", json{{"parameter_name", "FireIntensity"}, {"default_value", 10.0}}, -600, 600);
        const std::string m1 = node("MaterialExpressionMultiply", json::object(), -350, 400);
        link(fm, "", m1, "A");
        link(color, "", m1, "B");
        const std::string m2 = node("MaterialExpressionMultiply", json::object(), -150, 420);
        link(m1, "", m2, "A");
        link(intensity, "", m2, "B");
        output(m2, "MP_EMISSIVE_COLOR");
        features.push_back("emission:" + fire);
    }
    json plan = json::object();
    plan["name"] = "M_VDB_" + base;
    plan["target"] = "heterogeneous_volume";
    plan["blend_mode"] = enumRef("BlendMode", "BLEND_ADDITIVE"); // the only blend mode the Volume domain accepts
    plan["shading_model"] = enumRef("MaterialShadingModel", "MSM_DEFAULT_LIT");
    plan["material_props"] = json{{"material_domain", enumRef("MaterialDomain", "MD_VOLUME")}, {"used_with_heterogeneous_volumes", true}};
    plan["nodes"] = std::move(nodes);
    plan["links"] = std::move(links);
    plan["outputs"] = std::move(outputs);
    plan["features"] = features;
    json notes = json::array();
    notes.push_back("Tune DensityScale (extinction per voxel for a stored density of 1 = extinction per metre x voxel size in metres; UE "
                    "marches Heterogeneous Volumes in voxel units), SmokeAlbedo, FireColor and FireIntensity in a Material Instance; the "
                    "defaults are not verified visually");
    const std::string fmtA = meta["svt_formats"].value("A", std::string());
    if (channels.value(densityGrid, std::string()) == "A.r" && fmtA == "unorm8")
        notes.push_back("UE stores the grid named density as 8-bit 0-1 values: it was written multiplied by " + fmt("%.6g", k) +
                        " (density_scale) so the maximum is 1; DensityScale undoes that");
    notes.push_back("The Unreal Editor on macOS cannot import .vdb files: import on Windows or Linux and assign the texture to the "
                    "SparseVolumeTexture parameter");
    plan["notes"] = notes;
    return plan;
}

json heterogeneousVolumeSteps(const json& meta) {
    const std::string name = meta["name"].get<std::string>();
    const std::string base = name.rfind("VDB_", 0) == 0 ? name.substr(4) : name;
    const std::string pivot = meta["pivot"].get<std::string>();
    const int frames = meta["frames"].get<int>();
    json s = json::array();
    s.push_back("Place Actors > Volumes > Heterogeneous Volume (r.HeterogeneousVolumes 1, the default; needs SM5 and deferred shading)");
    if (pivot == "world")
        s.push_back("Put the actor at location (0, 0, 0), rotation 0, scale 1: the files carry the position the volume had in VFXTool");
    else
        s.push_back("Put the actor where the volume's " + std::string(pivot == "center" ? "centre" : "bottom centre") +
                    " should be (rotation 0, scale 1): the files are written relative to it");
    s.push_back("Details > Materials: set element 0 to M_VDB_" + base + " (or a Material Instance of it); the component reads " + name +
                " from its SparseVolumeTexture parameter");
    if (frames > 1) {
        s.push_back("Details > Animation: Playing on, Looping " + std::string(meta.value("loop", false) ? "on" : "off") + ", Frame Rate " +
                    fmt("%g", meta["fps"].get<double>()) + " (" + std::to_string(frames) + " frames; the component takes the start and end frames from the texture)");
        s.push_back("Sequencer: key the component's Frame to scrub the simulation instead of Playing");
    }
    s.push_back("Quality / cost: StepFactor and ShadowStepFactor (smaller = finer marching), LightingDownsampleFactor (bigger = cheaper lighting)");
    s.push_back("Look: tune DensityScale, SmokeAlbedo, FireColor and FireIntensity in a Material Instance of M_VDB_" + base);
    return s;
}

void exportVdb(CookContext& ctx, ExportSink& sink) {
    const std::string base = baseName(ctx);
    const std::string asset = "VDB_" + base;
    const std::vector<double> frames = frameRange(ctx, ctx.params().d("start_frame"), ctx.params().d("end_frame"), ctx.params().d("frame_step"));
    const bool unreal = ctx.menuIs("space", "unreal");
    const std::string pivot = ctx.s("pivot");
    const double clip = std::max(0.0, ctx.params().d("clip_threshold"));
    const double fixedScale = ctx.params().d("density_scale");
    if (fixedScale < 0) ctx.fail("density_scale must be >= 0 (0 = automatic)");
    const float extinction = std::max(0.0f, ctx.f("extinction"));
    std::string densityName = ctx.s("density_name");
    if (densityName.empty()) densityName = "density";
    vdb::EncodeOptions opt;
    opt.precision = ctx.menuIs("precision", "float") ? vdb::Precision::Float : vdb::Precision::Half;
    opt.compression = ctx.menuIs("compression", "none") ? vdb::Compression::None : vdb::Compression::Zip;

    bool use[4] = {true, ctx.hasInput(kTemperature), ctx.hasInput(kFlame), ctx.hasInput(kVelocity)};
    std::string gridName[4] = {densityName, "temperature", "flame", "vel"};
    for (int p = 1; p < 4; ++p)
        if (use[p] && gridName[p] == densityName) ctx.fail("density_name '" + densityName + "' is also the name of the " + kPortNames[p] + " grid: pick another name");

    // ---- inputs of one frame, validated and aligned to the density grid
    bool warned[4] = {false, false, false, false};
    auto fetch = [&](double frame, bool densityOnly) {
        FrameVolumes fv;
        const std::string at = " at frame " + fmt("%g", frame);
        VolumePtr d = ctx.volumeAt(kDensity, frame);
        if (!d || d->empty()) ctx.fail("density input is empty" + at + " (connect a scalar volume such as sim.smoke3d density)");
        if (d->components != 1) ctx.fail("density must be a scalar volume (got " + std::to_string(d->components) + " components)" + at);
        if (d->nx > 4096 || d->ny > 4096 || d->nz > 4096) ctx.fail("density grid " + dimsText(*d) + " is too large");
        fv.v[kDensity] = d;
        if (densityOnly) return fv;
        for (int p = 1; p < 4; ++p) {
            if (!use[p]) continue;
            VolumePtr v = ctx.volumeAt(p, frame);
            if (!v || v->empty()) ctx.fail(std::string(kPortNames[p]) + " input is empty" + at + " (disconnect it to leave the grid out)");
            if (p == kVelocity && v->components < 3)
                ctx.fail("velocity must be a vector volume (got a scalar volume)" + at + ": connect sim.smoke3d velocity");
            if (p != kVelocity && v->components != 1)
                ctx.fail(std::string(kPortNames[p]) + " must be a scalar volume (got " + std::to_string(v->components) + " components)" + at);
            if (!sameGrid(*v, *d)) {
                if (!warned[p]) {
                    ctx.warn(std::string(kPortNames[p]) + " grid (" + dimsText(*v) + ") differs from the density grid (" + dimsText(*d) +
                             "): resampled onto the density grid");
                    warned[p] = true;
                }
                auto r = std::make_shared<Volume>(d->nx, d->ny, d->nz, v->components >= 3 ? 3 : 1, d->bmin, d->bmax);
                r->name = v->name;
                for (int z = 0; z < d->nz; ++z)
                    for (int y = 0; y < d->ny; ++y)
                        for (int x = 0; x < d->nx; ++x) r->setVector(x, y, z, v->sampleVector(d->cellCenter(x, y, z)));
                v = r;
            }
            fv.v[p] = v;
        }
        return fv;
    };

    // ---- pass 1 (automatic density scale): the largest density over the exported frames
    double densityMax = 0;
    const bool autoScale = !(fixedScale > 0);
    if (autoScale) {
        for (size_t f = 0; f < frames.size(); ++f) {
            if (ctx.cancelled()) ctx.fail("cancelled");
            reportProgress(sink, 0.3f * (float)f / (float)frames.size(), asset + ": density range, frame " + fmt("%g", frames[f]));
            const VolumePtr d = fetch(frames[f], true).v[kDensity];
            for (float x : d->data) densityMax = std::max(densityMax, (double)std::abs(x));
        }
    }
    const double k = autoScale ? (densityMax > 0 ? 1.0 / densityMax : 1.0) : fixedScale;

    // ---- output folder: one per node, stale frames removed (UE gathers every numbered file of the prefix)
    const std::string folder = joinPath(sink.directory, asset);
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec) ctx.fail("cannot create '" + folder + "': " + ec.message());
    {
        const std::regex stale("^" + asset + "(_[0-9]+)?\\.vdb$");
        for (const auto& e : fs::directory_iterator(folder, ec))
            if (e.is_regular_file() && std::regex_match(e.path().filename().string(), stale)) fs::remove(e.path(), ec);
    }

    std::vector<vdb::GridData> grids;
    json gridsMeta = json::array();
    std::vector<std::pair<std::string, int>> mapping;
    for (int p = 0; p < 4; ++p) {
        if (!use[p]) continue;
        const int comps = p == kVelocity ? 3 : 1;
        mapping.push_back({gridName[p], comps});
        gridsMeta.push_back(json{{"name", gridName[p]}, {"input", kPortNames[p]}, {"type", comps == 1 ? "float" : "vec3s"},
                                 {"storage", opt.precision == vdb::Precision::Half ? "half" : "float"}});
    }

    json sequence = json::array();
    std::string firstPath;
    Vec3 pivotShift(0.0f);
    double boundsMin[3] = {1e30, 1e30, 1e30}, boundsMax[3] = {-1e30, -1e30, -1e30};
    double voxelSize[3] = {0, 0, 0};
    int resolution[3] = {0, 0, 0};
    size_t activeMax = 0, totalBytes = 0;
    bool sizeWarned = false;
    for (size_t f = 0; f < frames.size(); ++f) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        const double frame = frames[f];
        reportProgress(sink, (autoScale ? 0.3f : 0.0f) + (autoScale ? 0.7f : 1.0f) * (float)f / (float)frames.size(), asset + ": frame " + fmt("%g", frame));
        const FrameVolumes fv = fetch(frame, false);
        const Volume& d = *fv.v[kDensity];
        if (!autoScale)
            for (float x : d.data) densityMax = std::max(densityMax, (double)std::abs(x));
        const Vec3 cs = d.cellSize();
        if (f == 0) {
            if (pivot == "center") pivotShift = -0.5f * (d.bmin + d.bmax);
            else if (pivot == "bottom_center") pivotShift = Vec3(-0.5f * (d.bmin.x + d.bmax.x), -d.bmin.y, -0.5f * (d.bmin.z + d.bmax.z));
        }
        // Index space: unreal (I, J, K) = internal (x, z, y); internal = identity.
        const int dims[3] = {d.nx, unreal ? d.nz : d.ny, unreal ? d.ny : d.nz};
        auto toInternal = [&](int i, int j, int kk, int& x, int& y, int& z) {
            x = i;
            y = unreal ? kk : j;
            z = unreal ? j : kk;
        };
        // Active voxels: any exported scalar above the clip threshold (density after scaling).
        std::vector<uint8_t> active((size_t)dims[0] * dims[1] * dims[2], 0);
        size_t activeCount = 0;
        for (int kk = 0; kk < dims[2]; ++kk)
            for (int j = 0; j < dims[1]; ++j)
                for (int i = 0; i < dims[0]; ++i) {
                    int x, y, z;
                    toInternal(i, j, kk, x, y, z);
                    bool on = std::abs(k * d.scalar(x, y, z)) > clip;
                    for (int p = 1; p < 3 && !on; ++p)
                        if (use[p]) on = std::abs(fv.v[p]->scalar(x, y, z)) > clip;
                    if (on) {
                        active[((size_t)kk * dims[1] + j) * dims[0] + i] = 1;
                        ++activeCount;
                    }
                }
        activeMax = std::max(activeMax, activeCount);
        grids.clear();
        for (int p = 0; p < 4; ++p) {
            if (!use[p]) continue;
            vdb::GridData g;
            g.name = gridName[p];
            g.gridClass = p == kVelocity ? "unknown" : "fog volume";
            g.components = p == kVelocity ? 3 : 1;
            const Volume* vol = fv.v[p].get();
            const float scale = p == kDensity ? (float)k : 1.0f;
            if (p == kVelocity) {
                g.value = [vol, unreal, toInternal](int i, int j, int kk, float* out) {
                    int x, y, z;
                    toInternal(i, j, kk, x, y, z);
                    Vec3 v = vol->vector(x, y, z);
                    if (unreal) v = toUnrealPosition(v); // (vx, vz, vy) x 100: cm/s
                    out[0] = v.x; out[1] = v.y; out[2] = v.z;
                };
            } else {
                g.value = [vol, scale, toInternal](int i, int j, int kk, float* out) {
                    int x, y, z;
                    toInternal(i, j, kk, x, y, z);
                    out[0] = scale * vol->scalar(x, y, z);
                };
            }
            grids.push_back(std::move(g));
        }
        vdb::Transform xf;
        Vec3 lo = d.bmin + pivotShift, hi = d.bmax + pivotShift;
        if (unreal) {
            const Vec3 v = toUnrealPosition(cs), t = toUnrealPosition(lo); // voxel corner: UE's [i, i+1) cells line up
            xf.voxel[0] = v.x; xf.voxel[1] = v.y; xf.voxel[2] = v.z;
            xf.translation[0] = t.x; xf.translation[1] = t.y; xf.translation[2] = t.z;
            lo = toUnrealPosition(lo);
            hi = toUnrealPosition(hi);
        } else {
            const Vec3 t = lo + 0.5f * cs; // OpenVDB convention: index points are cell centres
            xf.voxel[0] = cs.x; xf.voxel[1] = cs.y; xf.voxel[2] = cs.z;
            xf.translation[0] = t.x; xf.translation[1] = t.y; xf.translation[2] = t.z;
        }
        const double l3[3] = {lo.x, lo.y, lo.z}, h3[3] = {hi.x, hi.y, hi.z};
        for (int c = 0; c < 3; ++c) {
            boundsMin[c] = std::min(boundsMin[c], l3[c]);
            boundsMax[c] = std::max(boundsMax[c], h3[c]);
            if (f == 0) voxelSize[c] = xf.voxel[c];
            resolution[c] = std::max(resolution[c], dims[c]);
        }
        std::string seed = ctx.node().name + "|" + std::to_string(f) + "|" + std::to_string(dims[0]) + "x" + std::to_string(dims[1]) + "x" + std::to_string(dims[2]);
        for (const auto& [n, c] : mapping) seed += "|" + n;
        opt.uuidSeed = seed;
        std::vector<uint8_t> bytes;
        try {
            bytes = vdb::encode(dims, active, grids, xf, opt);
        } catch (const std::exception& e) {
            ctx.fail(std::string("cannot encode frame ") + fmt("%g", frame) + ": " + e.what());
        }
        std::string file = asset; // no fixed buffer: long names must not truncate (every frame would overwrite one file)
        if (frames.size() == 1) {
            file += ".vdb";
        } else {
            char num[24];
            std::snprintf(num, sizeof num, "_%04d.vdb", (int)f);
            file += num;
        }
        const std::string path = joinPath(folder, file);
        writeBytesOrFail(ctx, path, bytes.data(), bytes.size());
        if (f == 0) firstPath = path;
        sequence.push_back(asset + "/" + file);
        totalBytes += bytes.size();
        if (!sizeWarned && (double)bytes.size() * (double)frames.size() > 2e9) {
            ctx.warn("the sequence will be about " + fmt("%.1f", (double)bytes.size() * (double)frames.size() / 1e9) +
                     " GB: lower the resolution (vol.resample), raise clip_threshold or frame_step");
            sizeWarned = true;
        }
    }

    const json svt = vdb::svtChannelMapping(mapping);
    json meta = json::object();
    meta["name"] = asset;
    meta["node"] = ctx.node().name;
    meta["format"] = "vdb";
    meta["frames"] = frames.size();
    meta["frame_numbers"] = frames;
    meta["start_frame"] = frames.front();
    meta["frame_step"] = ctx.params().d("frame_step");
    meta["fps"] = ctx.fps() / ctx.params().d("frame_step");
    meta["loop"] = ctx.b("loop");
    meta["sequence"] = sequence;
    meta["grids"] = gridsMeta;
    meta["density_grid"] = densityName;
    meta["precision"] = opt.precision == vdb::Precision::Half ? "half" : "float";
    meta["compression"] = opt.compression == vdb::Compression::Zip ? "zip" : "none";
    meta["space"] = unreal ? "unreal" : "internal";
    meta["units"] = unreal ? "cm" : "m";
    meta["pivot"] = pivot;
    meta["voxel_origin"] = unreal ? "corner" : "center";
    meta["voxel_size"] = json::array({voxelSize[0], voxelSize[1], voxelSize[2]});
    meta["resolution"] = json::array({resolution[0], resolution[1], resolution[2]});
    meta["bounds_min"] = json::array({boundsMin[0], boundsMin[1], boundsMin[2]});
    meta["bounds_max"] = json::array({boundsMax[0], boundsMax[1], boundsMax[2]});
    meta["density_scale"] = k;
    meta["density_scale_mode"] = autoScale ? "auto" : "fixed";
    meta["density_max"] = densityMax;
    meta["clip_threshold"] = clip;
    meta["extinction"] = extinction;
    meta["active_voxels_max"] = activeMax;
    meta["total_bytes"] = totalBytes;
    meta["svt_channels"] = svt["channels"];
    meta["svt_formats"] = svt["formats"];
    meta["material"] = buildVdbMaterialPlan(meta, extinction);
    meta["heterogeneous_volume_steps"] = heterogeneousVolumeSteps(meta);
    json notes = json::array();
    if (unreal)
        notes.push_back("UE space: index axes (I, J, K) = VFXTool (x, z, y), centimetres, translation = the domain's min corner (UE samples "
                        "voxel i over [i, i+1)); other OpenVDB readers see the volume shifted by half a voxel");
    else
        notes.push_back("internal space: Y-up metres, OpenVDB cell-centre convention (Houdini, Blender)");
    if (!autoScale && densityMax * k > 1.0 && svt["channels"].value(densityName, std::string()) == "A.r" && svt["formats"].value("A", std::string()) == "unorm8")
        notes.push_back("density x density_scale reaches " + fmt("%.3g", densityMax * k) + ": UE clamps the 8-bit density to 1 (use density_scale 0)");
    meta["notes"] = notes;
    sink.add(firstPath, "sparse_volume", meta);
    reportProgress(sink, 1.0f, asset + ": " + std::to_string(frames.size()) + " file(s) written");
}

NodeTypeDef makeOutVdb() {
    NodeTypeDef d;
    d.name = "out.vdb";
    d.label = "OpenVDB Output";
    d.category = "Output";
    d.description =
        "Writes smoke and fire volumes (density, temperature, flame, velocity) as an OpenVDB sequence VDB_<name>/VDB_<name>_0000.vdb ... "
        "for UE5 Sparse Volume Textures and Heterogeneous Volumes (or Houdini / Blender): half floats + zip, UE axes and centimetres, "
        "density normalised to 0-1. The import script builds a Volume material M_VDB_<name>.";
    d.inputs = {volumeIn("density"), volumeIn("temperature", true), volumeIn("flame", true), volumeIn("velocity", true)};
    d.inputs[0].help = "Scalar density (required); stored as the grid named density_name.";
    d.inputs[1].help = "Optional scalar temperature grid.";
    d.inputs[2].help = "Optional scalar flame / fuel-burn grid (drives the material's emission).";
    d.inputs[3].help = "Optional vector velocity grid (m/s; written as vel).";
    d.outputs = {volumeOut("density")};
    d.params = {
        P::String("name", "").tip("Asset name without prefix (VDB_<name>). Empty = node name. Files go to the folder VDB_<name>/ of the export directory."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("First frame written."),
        P::Float("end_frame", 63).range(0, 240).expr("$FEND").tip("Last frame written (inclusive). One frame gives a static texture VDB_<name>.vdb."),
        P::Float("frame_step", 1).range(0.25, 8).tip("Frames between written frames. Files are numbered 0000, 0001, ... without gaps."),
        P::Menu("precision", {"half", "float"}, 0).tip("half = 16-bit floats in the file (half the size; readers still get float grids), float = 32-bit."),
        P::Menu("compression", {"zip", "none"}, 0).tip("zip = zlib-compressed voxel blocks (smaller files), none = raw."),
        P::Float("clip_threshold", 0.001).range(0, 0.1).minHard(0).tip(
            "A voxel is stored when density (after density_scale), temperature or flame exceeds this in absolute value; everything else is empty space."),
        P::Float("density_scale", 0).range(0, 10).minHard(0).tip(
            "Multiplier for the stored density. 0 = automatic: 1 / (largest density over the exported frames), so the maximum is 1 (UE stores "
            "density as 8-bit 0-1)."),
        P::Float("extinction", 8).range(0, 100).minHard(0).tip(
            "Extinction per metre at a density of 1 before scaling (like img.rendervolume density_scale); sets the material's DensityScale default."),
        P::Menu("space", {"unreal", "internal"}, 0).tip(
            "unreal = UE axes (VFXTool x, z, y) in centimetres, velocity in cm/s; internal = VFXTool's Y-up metres (Houdini, Blender)."),
        P::Menu("pivot", {"world", "bottom_center", "center"}, 0).tip(
            "Origin of the file: world = the volume keeps its position; bottom_center / center = relative to the domain's bottom centre / centre "
            "(place the actor there)."),
        P::Bool("loop", false).tip("Recorded in the manifest and the Heterogeneous Volume steps (Looping on the component)."),
        P::String("density_name", "density").tip(
            "Name of the density grid. UE stores a grid named exactly density as 8-bit 0-1; another name keeps 16-bit floats (twice the memory)."),
    };
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportVdb;
    return d;
}
VFX_REGISTER_NODE(makeOutVdb);

} // namespace
} // namespace vfx
