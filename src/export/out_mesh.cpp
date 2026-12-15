// out.mesh — writes the input geometry as a UE static mesh source file (GLB / FBX / OBJ).
// Spec: docs/spec/10-export-ue5.md REQ-EXPORT-012.
#include "export/export_internal.h"

namespace vfx {
namespace {

using namespace exportutil;

void exportMesh(CookContext& ctx, ExportSink& sink) {
    GeometryPtr geo = ctx.geo(0);
    const std::string format = ctx.s("format");
    if (!geo || geo->pointCount() == 0) ctx.fail("input geometry is empty: nothing to export");
    if (geo->triangleCount() == 0 && !(format == "obj" && geo->polylineCount() > 0))
        ctx.fail("input geometry has no polygons: a static mesh needs at least one triangle");

    const std::string asset = "SM_" + baseName(ctx);
    MeshWriteOptions opt;
    opt.name = asset;
    opt.vertexColors = ctx.b("vertex_colors");
    opt.computeNormals = ctx.b("compute_normals");
    const std::string path = joinPath(sink.directory, asset + "." + format);
    if (format == "glb") {
        const std::vector<uint8_t> bytes = encodeGlb(*geo, opt);
        writeBytesOrFail(ctx, path, bytes.data(), bytes.size());
    } else {
        const std::string text = format == "fbx" ? encodeFbxAscii(*geo, opt) : encodeObj(*geo, opt);
        writeBytesOrFail(ctx, path, text.data(), text.size());
    }

    const bool hasColor = format != "obj" && opt.vertexColors && (geo->findPointOrVertex("Cd") || geo->findPointOrVertex("Alpha"));
    int uvSets = geo->findPointOrVertex("uv") ? 1 : 0;
    if (format != "obj" && geo->findPointOrVertex("uv2")) ++uvSets;
    const BBox b = geo->bounds();
    json meta = json::object();
    meta["name"] = asset;
    meta["node"] = ctx.node().name;
    meta["format"] = format;
    meta["vertices"] = geo->pointCount();
    meta["triangles"] = geo->triangleCount();
    meta["has_vertex_colors"] = hasColor;
    meta["uv_sets"] = uvSets;
    meta["bounds_min"] = vec3Json(toUnrealPosition(b.min)); // the UE axis swap keeps min/max per axis
    meta["bounds_max"] = vec3Json(toUnrealPosition(b.max));
    sink.add(path, "mesh", meta);
}

NodeTypeDef makeOutMesh() {
    NodeTypeDef d;
    d.name = "out.mesh";
    d.label = "Mesh Output";
    d.category = "Output";
    d.description =
        "Writes the current frame's geometry as an Unreal Engine StaticMesh source file SM_<name> (.glb glTF binary, ASCII .fbx in "
        "UE's Z-up centimetre convention, or .obj) with normals, UVs (uv, uv2) and vertex colours (Cd, Alpha).";
    d.inputs = {geoIn()};
    d.outputs = {geoOut()};
    d.params = {
        P::String("name", "").tip("Asset name without prefix (SM_<name>). Empty = node name."),
        P::Menu("format", {"glb", "fbx", "obj"}, 0).tip("glb = glTF binary (recommended), fbx = ASCII FBX 7.4 (Z-up, cm), obj = Wavefront (no colours, one UV set)."),
        P::Bool("vertex_colors", true).tip("Write Cd / Alpha as vertex colours (glb, fbx)."),
        P::Bool("compute_normals", true).tip("Compute point normals when the geometry has no N attribute."),
    };
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportMesh;
    return d;
}
VFX_REGISTER_NODE(makeOutMesh);

} // namespace
} // namespace vfx
