// out.vectorfield — writes a vector volume as a UE VectorFieldStatic source (.fga).
// Spec: docs/spec/10-export-ue5.md REQ-EXPORT-014.
#include "export/export_internal.h"

#include <stdexcept>

namespace vfx {
namespace {

using namespace exportutil;

void exportVectorField(CookContext& ctx, ExportSink& sink) {
    VolumePtr vol = ctx.volume(0);
    if (!vol || vol->empty()) ctx.fail("input volume is empty");
    if (vol->components < 3) ctx.fail("input volume is scalar: a vector field needs a vector (3-component) volume such as a velocity field");
    std::string text;
    try {
        text = encodeFga(*vol);
    } catch (const std::exception& e) {
        ctx.fail(e.what());
    }
    if (vol->nx > 128 || vol->ny > 128 || vol->nz > 128) ctx.warn("volume larger than 128 cells on an axis was resampled down (UE limit)");
    const std::string asset = "VF_" + baseName(ctx);
    const std::string path = joinPath(sink.directory, asset + ".fga");
    writeBytesOrFail(ctx, path, text.data(), text.size());

    json meta = json::object();
    meta["name"] = asset;
    meta["node"] = ctx.node().name;
    meta["resolution"] = json::array({std::min(vol->nx, 128), std::min(vol->nz, 128), std::min(vol->ny, 128)}); // UE X, Y, Z
    meta["bounds_min"] = vec3Json(toUnrealPosition(vol->bmin));
    meta["bounds_max"] = vec3Json(toUnrealPosition(vol->bmax));
    sink.add(path, "vector_field", meta);
}

NodeTypeDef makeOutVectorField() {
    NodeTypeDef d;
    d.name = "out.vectorfield";
    d.label = "Vector Field Output";
    d.category = "Output";
    d.description =
        "Writes a vector volume as an Unreal Engine VectorFieldStatic source file VF_<name>.fga (UE axes and centimetre bounds; "
        "grids above 128 cells per axis are resampled). Use it with Niagara vector field modules.";
    d.inputs = {volumeIn()};
    d.outputs = {volumeOut()};
    d.params = {P::String("name", "").tip("Asset name without prefix (VF_<name>). Empty = node name.")};
    d.cook = [](CookContext& ctx) { ctx.setOutput(ctx.input(0)); };
    d.exportFn = exportVectorField;
    return d;
}
VFX_REGISTER_NODE(makeOutVectorField);

} // namespace
} // namespace vfx
