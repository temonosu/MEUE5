// out.pointcache — writes animated points as a Houdini Niagara point cache (PC_<name>.hbjson/.hjson/.hcsv).
// Spec: docs/spec/10-export-ue5.md REQ-EXPORT-015.
#include "export/export_internal.h"

namespace vfx {
namespace {

using namespace exportutil;

std::vector<std::string> splitNames(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ' ' || c == ',' || c == '\t' || c == ';' || c == '\n') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

void exportPointCache(CookContext& ctx, ExportSink& sink) {
    const std::string format = ctx.s("format");
    PointCacheOptions opt;
    if (!parsePointCacheFormat(format, opt.format)) ctx.fail("unknown point cache format '" + format + "'");
    opt.fps = ctx.fps();
    opt.attributes = splitNames(ctx.s("attributes"));
    const std::vector<double> frames = frameRange(ctx, ctx.params().d("start_frame"), ctx.params().d("end_frame"), ctx.params().d("frame_step"));

    std::vector<GeometryPtr> geos;
    geos.reserve(frames.size());
    size_t maxPoints = 0;
    for (size_t k = 0; k < frames.size(); ++k) {
        if (ctx.cancelled()) ctx.fail("cancelled");
        reportProgress(sink, 0.9f * (float)k / (float)frames.size(), "point cache: frame " + std::to_string(frames[k]));
        GeometryPtr g = ctx.geoAt(0, frames[k]);
        if (!g) ctx.fail("input geometry missing at frame " + std::to_string(frames[k]));
        maxPoints = std::max(maxPoints, g->pointCount());
        geos.push_back(std::move(g));
    }
    for (const std::string& a : opt.attributes) {
        bool found = false;
        for (const GeometryPtr& g : geos) found = found || g->points.has(a);
        if (!found) ctx.warn("attribute '" + a + "' is not a point attribute of the input; skipped");
    }

    const std::vector<uint8_t> bytes = encodePointCacheFrames(geos, frames, opt);
    const std::string asset = "PC_" + baseName(ctx);
    const std::string path = joinPath(sink.directory, asset + "." + format);
    writeBytesOrFail(ctx, path, bytes.data(), bytes.size());

    json names = json::array();
    for (const CacheAttrib& a : pointCacheAttributes(geos, opt.attributes)) names.push_back(a.name);
    json meta = json::object();
    meta["name"] = asset;
    meta["node"] = ctx.node().name;
    meta["format"] = format;
    meta["frames"] = frames.size();
    meta["fps"] = opt.fps;
    meta["max_points"] = maxPoints;
    meta["attributes"] = names;
    meta["start_frame"] = frames.front();
    meta["frame_step"] = ctx.params().d("frame_step");
    sink.add(path, "point_cache", meta);
    reportProgress(sink, 1.0f, "point cache " + asset + " written");
}

NodeTypeDef makeOutPointCache() {
    NodeTypeDef d;
    d.name = "out.pointcache";
    d.label = "Point Cache Output";
    d.category = "Output";
    d.description =
        "Writes the input points over a frame range as a Houdini Niagara point cache PC_<name> (.hbjson binary, .hjson or .hcsv) "
        "for UE's Houdini Niagara plugin: P, v, age, life, id, pscale, Cd, Alpha plus extra attributes, in Houdini space.";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("name", "").tip("Asset name without prefix (PC_<name>). Empty = node name."),
        P::Menu("format", {"hbjson", "hjson", "hcsv"}, 0).tip("hbjson = binary (smallest, fastest), hjson = JSON text, hcsv = CSV text."),
        P::Float("start_frame", 0).range(0, 240).expr("$FSTART").tip("First frame written."),
        P::Float("end_frame", 63).range(0, 240).expr("$FEND").tip("Last frame written (inclusive)."),
        P::Float("frame_step", 1).range(0.25, 8).tip("Frames between samples."),
        P::String("attributes", "").tip("Extra point attributes to write besides the built-in set, separated by spaces or commas."),
    };
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportPointCache;
    return d;
}
VFX_REGISTER_NODE(makeOutPointCache);

} // namespace
} // namespace vfx
