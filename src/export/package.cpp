// Export package: export_manifest.json + import_to_unreal.py. Spec: docs/spec/10-export-ue5.md §4-5
// (REQ-EXPORT-006/007); UE editor Python API: docs/research/ue5-formats.md §6-7.
#include "core/image_io.h"
#include "export/export.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <stdexcept>

namespace vfx {

namespace {

std::string relativePath(const std::string& directory, const std::string& file) {
    namespace fs = std::filesystem;
    const fs::path p(file);
    if (directory.empty() || p.is_relative()) return p.generic_string();
    fs::path rel = p.lexically_normal().lexically_relative(fs::path(directory).lexically_normal());
    if (rel.empty()) return p.filename().generic_string();
    return rel.generic_string();
}

// The Python program. The manifest is read from export_manifest.json next to the script; a copy is
// embedded (MANIFEST_FALLBACK) so the script also works when only the script is copied around.
const char* kScriptBody = R"PY(
import json
import os
import sys

try:
    import unreal
except ImportError:
    unreal = None


# ----------------------------------------------------------------------------- configuration

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__)) if "__file__" in globals() else os.getcwd()
MANIFEST_NAME = "export_manifest.json"
RESULT_NAME = "import_result.json"  # written next to the manifest: the outcome of the last run


def load_manifest():
    """Read export_manifest.json next to this script; fall back to the embedded copy."""
    path = os.path.join(SCRIPT_DIR, MANIFEST_NAME)
    if os.path.isfile(path):
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    return json.loads(MANIFEST_FALLBACK)


def log(msg):
    unreal.log("[VFXTool] " + msg)


def warn(msg):
    unreal.log_warning("[VFXTool] " + msg)


def error(msg):
    unreal.log_error("[VFXTool] " + msg)


def enum_value(enum_name, *members):
    """Return the first existing member of unreal.<enum_name> (names differ across UE versions)."""
    enum_cls = getattr(unreal, enum_name, None)
    if enum_cls is None:
        return None
    for m in members:
        if hasattr(enum_cls, m):
            return getattr(enum_cls, m)
    return None


def set_props(obj, props):
    """Set editor properties one by one so a single unknown property does not abort the rest."""
    for key, value in props.items():
        if value is None:
            continue
        try:
            obj.set_editor_property(key, value)
        except Exception as e:  # property missing in this engine version
            warn("cannot set %s on %s: %s" % (key, obj.get_name() if hasattr(obj, "get_name") else obj, e))


)PY"
    R"PY(# ----------------------------------------------------------------------------- import helpers

ASSET_TOOLS = None


def asset_tools():
    global ASSET_TOOLS
    if ASSET_TOOLS is None:
        ASSET_TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
    return ASSET_TOOLS


def import_file(filename, dest, name=None, factory=None, options=None):
    """Import one file with an automated AssetImportTask and return the imported objects."""
    task = unreal.AssetImportTask()
    set_props(task, {"filename": filename, "destination_path": dest, "automated": True,
                     "replace_existing": True, "save": False})
    if name:
        set_props(task, {"destination_name": name})  # ignored by Interchange; asset is named after the file
    if factory is not None:
        set_props(task, {"factory": factory})
    if options is not None:
        set_props(task, {"options": options})
    asset_tools().import_asset_tasks([task])
    objects = list(task.get_objects()) if hasattr(task, "get_objects") else []
    if not objects and hasattr(task, "get_editor_property"):
        for p in task.get_editor_property("imported_object_paths") or []:
            obj = unreal.load_asset(p)
            if obj is not None:
                objects.append(obj)
    if not objects:
        raise RuntimeError("import produced no asset for " + filename)
    return objects


def save_asset(obj):
    try:
        unreal.EditorAssetLibrary.save_loaded_asset(obj, False)
    except Exception as e:
        warn("could not save %s: %s" % (obj.get_name(), e))


COMPRESSION = {
    "default": ("TC_DEFAULT",),
    "masks": ("TC_MASKS",),
    "grayscale": ("TC_GRAYSCALE",),
    "normalmap": ("TC_NORMALMAP",),
    "hdr": ("TC_HDR",),
    "hdr_f32": ("TC_HDR_F32", "TC_HDR"),
    "alpha": ("TC_ALPHA",),
    "vector_displacement": ("TC_VECTOR_DISPLACEMENTMAP",),
    "bc7": ("TC_BC7",),
    "user_interface": ("TC_EDITOR_ICON",),
}

LOD_GROUPS = {
    "effects": ("TEXTUREGROUP_EFFECTS",),
    "8bit_data": ("TEXTUREGROUP_8_BIT_DATA", "TEXTUREGROUP_8BIT_DATA"),
    "16bit_data": ("TEXTUREGROUP_16_BIT_DATA", "TEXTUREGROUP_16BIT_DATA"),
    "ui": ("TEXTUREGROUP_UI",),
    "world": ("TEXTUREGROUP_WORLD",),
}


def configure_texture(tex, meta, kind):
    """Apply sRGB / compression / addressing / mips / LOD group / filter from the manifest meta."""
    address = enum_value("TextureAddress", "TA_CLAMP") if meta.get("address") == "clamp" \
        else enum_value("TextureAddress", "TA_WRAP")
    mips = enum_value("TextureMipGenSettings", "TMGS_FROM_TEXTURE_GROUP") if meta.get("mipmaps", True) \
        else enum_value("TextureMipGenSettings", "TMGS_NO_MIPMAPS", "TMGS_NO_MIP_MAPS", "TMGS_NOMIPMAPS")
    group_key = meta.get("lod_group") or ("effects" if kind == "flipbook" else None)
    # The LOD group goes first: assigning the 8/16 bit data groups makes the engine reset the
    # compression, filter and mip settings, so everything explicit has to be applied after it.
    if group_key:
        set_props(tex, {"lod_group": enum_value("TextureGroup", *LOD_GROUPS.get(group_key, ()))})
    props = {
        "srgb": bool(meta.get("srgb", True)),
        "compression_settings": enum_value("TextureCompressionSettings",
                                           *COMPRESSION.get(meta.get("compression", "default"), ("TC_DEFAULT",))),
        "address_x": address,
        "address_y": address,
        "mip_gen_settings": mips,
    }
    if meta.get("filter") == "nearest":
        props["filter"] = enum_value("TextureFilter", "TF_NEAREST")
    set_props(tex, props)
    save_asset(tex)


def import_texture(path, dest, meta, kind):
    factory = unreal.TextureFactory() if hasattr(unreal, "TextureFactory") else None
    objs = import_file(path, dest, meta.get("name"), factory)
    tex = objs[0]
    configure_texture(tex, meta, kind)
    return tex


def fbx_options(meta):
    """Static mesh FBX import options (vertex colours replaced, normals imported, nothing generated)."""
    if not hasattr(unreal, "FbxImportUI"):
        return None
    ui = unreal.FbxImportUI()
    set_props(ui, {"mesh_type_to_import": enum_value("FBXImportType", "FBXIT_STATIC_MESH"),
                   "import_mesh": True, "import_as_skeletal": False, "import_animations": False,
                   "import_materials": False, "import_textures": False,
                   "automated_import_should_detect_type": False})
    data = ui.get_editor_property("static_mesh_import_data") if hasattr(ui, "get_editor_property") else None
    if data is not None:
        set_props(data, {"combine_meshes": True,
                         "normal_import_method": enum_value("FBXNormalImportMethod",
                                                            "FBXNIM_IMPORT_NORMALS_AND_TANGENTS",
                                                            "FBXNIM_IMPORT_NORMALS"),
                         "vertex_color_import_option": enum_value("VertexColorImportOption", "REPLACE"),
                         "generate_lightmap_u_vs": False, "remove_degenerates": False,
                         "build_nanite": False, "auto_generate_collision": False})
    return ui


def static_mesh_tools():
    """Object exposing get/set_lod_build_settings: the editor subsystem, or the older library when
    the subsystem is unavailable (it is in commandlets)."""
    if hasattr(unreal, "StaticMeshEditorSubsystem"):
        try:
            sub = unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem)
            if sub is not None:
                return sub
        except Exception:
            pass
    return getattr(unreal, "EditorStaticMeshLibrary", None)


def configure_vat_mesh(mesh):
    """VAT meshes: keep the authored normals and full-precision UVs (the lookup UV must be exact)."""
    tools = static_mesh_tools()
    if tools is None:
        warn("no static mesh editing API; set 'Use Full Precision UVs' on %s by hand" % mesh.get_name())
        return
    try:
        settings = tools.get_lod_build_settings(mesh, 0)
        set_props(settings, {"recompute_normals": False, "recompute_tangents": False,
                             "remove_degenerates": False, "use_full_precision_u_vs": True})
        tools.set_lod_build_settings(mesh, 0, settings)
    except Exception as e:
        warn("could not set the VAT build settings on %s (%s); enable 'Use Full Precision UVs' and "
             "disable 'Recompute Normals' by hand" % (mesh.get_name(), e))


def interchange_mesh_options(meta, ext):
    """Interchange pipeline override for .glb / .obj: the asset goes straight to <dest>/<file name>
    (no <file>/StaticMeshes sub-folders), no materials or textures are created, authored normals and
    vertex colours are kept. Returns None when this engine version has no such API."""
    if not hasattr(unreal, "InterchangePipelineStackOverride") or not hasattr(unreal, "InterchangeGenericAssetsPipeline"):
        return None
    try:
        pipeline = unreal.InterchangeGenericAssetsPipeline()
        set_props(pipeline, {"scene_name_sub_folder": False, "asset_type_sub_folders": False,
                             "use_source_name_for_asset": True})
        if ext == ".obj":
            # OBJ carries no unit or up axis and is written Y-up in metres: turn it into UE's
            # Z-up centimetres so it lands exactly where the .glb / .fbx of the same mesh would.
            set_props(pipeline, {"import_offset_rotation": unreal.Rotator(roll=90.0, pitch=0.0, yaw=0.0),
                                 "import_offset_uniform_scale": 100.0})
        common = pipeline.get_editor_property("common_meshes_properties")
        if common is not None:
            set_props(common, {"recompute_normals": False, "remove_degenerates": False,
                               "use_full_precision_u_vs": bool(meta.get("vat")),
                               "vertex_color_import_option": enum_value("InterchangeVertexColorImportOption",
                                                                        "IVCIO_REPLACE")})
        mesh = pipeline.get_editor_property("mesh_pipeline")
        if mesh is not None:
            set_props(mesh, {"import_static_meshes": True, "build_nanite": False,
                             "generate_lightmap_u_vs": False, "collision": False})
        material = pipeline.get_editor_property("material_pipeline")
        if material is not None:
            set_props(material, {"import_materials": False})
            texture = material.get_editor_property("texture_pipeline")
            if texture is not None:
                set_props(texture, {"import_textures": False})
        override = unreal.InterchangePipelineStackOverride()
        override.add_pipeline(pipeline)
        return override
    except Exception as e:
        warn("Interchange pipeline override unavailable (%s); using the default import settings" % e)
        return None


def import_mesh(path, dest, meta):
    ext = os.path.splitext(path)[1].lower()
    factory, options = None, None
    if ext == ".fbx" and hasattr(unreal, "FbxFactory"):
        factory, options = unreal.FbxFactory(), fbx_options(meta)
    else:
        options = interchange_mesh_options(meta, ext)  # .glb / .gltf / .obj are imported by Interchange
    try:
        objs = import_file(path, dest, meta.get("name"), factory, options)
    except Exception as e:
        if options is None or factory is not None:
            raise
        warn("import of %s with the pipeline override failed (%s); retrying with engine defaults"
             % (os.path.basename(path), e))
        objs = import_file(path, dest, meta.get("name"))
    meshes = [o for o in objs if isinstance(o, unreal.StaticMesh)] or objs
    mesh = meshes[0]
    if meta.get("vat"):
        configure_vat_mesh(mesh)
    save_asset(mesh)
    return mesh


def import_vector_field(path, dest, meta):
    factory = unreal.VectorFieldStaticFactory() if hasattr(unreal, "VectorFieldStaticFactory") else None
    objs = import_file(path, dest, meta.get("name"), factory)
    save_asset(objs[0])
    return objs[0]


def import_point_cache(path, dest, meta):
    factory_cls = getattr(unreal, "HoudiniPointCacheFactory", None)
    if factory_cls is None:
        warn("Houdini Niagara plugin not enabled (no HoudiniPointCacheFactory); skipped " + os.path.basename(path))
        return None
    objs = import_file(path, dest, meta.get("name"), factory_cls())
    save_asset(objs[0])
    return objs[0]


def wants_sprite_material(meta):
    """The sprite material multiplies the atlas into Emissive / Opacity, which only suits colour (sRGB)
    flipbooks. Linear data atlases (six-way lightmaps, masks, caustics, ...) need a purpose-made
    material, so none is created for them."""
    return bool(meta.get("srgb", True)) and meta.get("role", "color") == "color"


def flipbook_material_name(meta):
    """M_<full texture name without the T_ prefix>, e.g. T_Fire_SubUV8x8 -> M_Fire_SubUV8x8. Texture
    names are unique in the destination folder, so two flipbooks can never share (overwrite) a material."""
    base = meta.get("name") or "Flipbook"
    if base.startswith("T_"):
        base = base[2:]
    return "M_" + base


def create_flipbook_material(tex, dest, meta):
    """Best effort: M_<name> = Translucent Unlit, ParticleSubUV x ParticleColor -> Emissive / Opacity."""
    lib = getattr(unreal, "MaterialEditingLibrary", None)
    if lib is None or not hasattr(unreal, "MaterialFactoryNew"):
        raise RuntimeError("MaterialEditingLibrary unavailable")
    mat_name = flipbook_material_name(meta)
    mat_path = dest + "/" + mat_name
    if unreal.EditorAssetLibrary.does_asset_exist(mat_path):
        mat = unreal.load_asset(mat_path)
    else:
        mat = asset_tools().create_asset(mat_name, dest, unreal.Material, unreal.MaterialFactoryNew())
    if mat is None:
        raise RuntimeError("could not create " + mat_path)
    set_props(mat, {"blend_mode": enum_value("BlendMode", "BLEND_TRANSLUCENT"),
                    "shading_model": enum_value("MaterialShadingModel", "MSM_UNLIT"),
                    "used_with_niagara_sprites": True, "used_with_particle_sprites": True})
    if hasattr(lib, "delete_all_material_expressions"):
        lib.delete_all_material_expressions(mat)
    subuv = lib.create_material_expression(mat, unreal.MaterialExpressionParticleSubUV, -600, 0)
    set_props(subuv, {"texture": tex})
    pcol = lib.create_material_expression(mat, unreal.MaterialExpressionParticleColor, -600, 300)
    mul_rgb = lib.create_material_expression(mat, unreal.MaterialExpressionMultiply, -300, 0)
    mul_a = lib.create_material_expression(mat, unreal.MaterialExpressionMultiply, -300, 250)
    lib.connect_material_expressions(subuv, "RGB", mul_rgb, "A")
    lib.connect_material_expressions(pcol, "RGB", mul_rgb, "B")
    lib.connect_material_expressions(subuv, "A", mul_a, "A")
    lib.connect_material_expressions(pcol, "A", mul_a, "B")
    lib.connect_material_property(mul_rgb, "", enum_value("MaterialProperty", "MP_EMISSIVE_COLOR"))
    lib.connect_material_property(mul_a, "", enum_value("MaterialProperty", "MP_OPACITY"))
    try:
        lib.recompile_material(mat)
    except Exception as exc:  # e.g. UE 5.9 under -nullrhi: "this editor has no renderer"
        log("%s saved uncompiled (%s); it compiles when the editor opens it" % (mat_name, str(exc).split(":")[-1].strip()))
    save_asset(mat)
    return mat


)PY"
    R"PY(# ----------------------------------------------------------------------------- main

def write_result(result):
    """Write import_result.json next to the manifest. A headless editor run cannot return an exit code
    (the value of main() is discarded there), so callers read this file instead of parsing the log."""
    path = os.path.join(SCRIPT_DIR, RESULT_NAME)
    try:
        with open(path, "w", encoding="utf-8") as f:
            json.dump(result, f, indent=2, sort_keys=True)
            f.write("\n")
    except Exception as e:
        if unreal is not None:
            warn("could not write %s: %s" % (path, e))
        else:
            print("could not write %s: %s" % (path, e))


def new_result(status, destination=""):
    return {"vfxtool": "import_result", "version": 1, "status": status, "ok": False, "destination": destination,
            "imported": 0, "skipped": 0, "failed": 0, "error": "", "files": []}


def engine_version():
    try:
        return str(unreal.SystemLibrary.get_engine_version())
    except Exception:
        return ""


def run_import(result):
    manifest = load_manifest()
    dest = os.environ.get("VFXTOOL_UE_PATH") or manifest.get("ue_content_path") or "/Game/VFX/Generated"
    dest = dest.rstrip("/")
    result["destination"] = dest
    result["engine"] = engine_version()
    files = manifest.get("files", [])
    log("importing %d file(s) from %s into %s" % (len(files), SCRIPT_DIR, dest))

    textures = {}
    order = {"texture": 0, "flipbook": 0, "mesh": 1, "vector_field": 2, "point_cache": 3, "vat": 4, "data": 5}
    for entry in sorted(files, key=lambda e: (order.get(e.get("kind"), 9), e.get("path", ""))):
        rel = entry.get("path", "")
        kind = entry.get("kind", "data")
        meta = entry.get("meta", {}) or {}
        path = os.path.join(SCRIPT_DIR, rel)
        record = {"path": rel, "kind": kind, "status": "failed", "asset": "", "message": ""}
        result["files"].append(record)
        try:
            if not os.path.isfile(path):
                raise RuntimeError("file not found: " + path)
            asset = None
            skip_reason = None
            if kind in ("texture", "flipbook"):
                asset = textures[rel] = import_texture(path, dest, meta, kind)
                if kind == "flipbook" and not wants_sprite_material(meta):
                    record["material"] = ""
                    record["message"] = "no sprite material: not a colour (sRGB) flipbook; build a material for this data"
                    log("no material created for %s (not a colour flipbook: srgb=%s, role=%s)"
                        % (rel, bool(meta.get("srgb", True)), meta.get("role", "color")))
                elif kind == "flipbook":
                    try:
                        mat = create_flipbook_material(textures[rel], dest, meta)
                        record["material"] = dest + "/" + mat.get_name()
                    except Exception as e:
                        record["material"] = ""
                        record["message"] = "material %s failed: %s" % (flipbook_material_name(meta), e)
                        warn("material for %s failed: %s" % (rel, e))
            elif kind == "mesh":
                asset = import_mesh(path, dest, meta)
            elif kind == "vector_field":
                asset = import_vector_field(path, dest, meta)
            elif kind == "point_cache":
                asset = import_point_cache(path, dest, meta)
                if asset is None:
                    skip_reason = "Houdini Niagara plugin not enabled"
            elif kind == "vat":
                # The VAT description itself is not an asset: report the decode parameters.
                log("VAT %s: %s" % (rel, json.dumps({k: meta.get(k) for k in sorted(meta) if k != "files"})))
                skip_reason = "VAT description (not an asset; its textures and mesh are separate entries)"
            else:
                skip_reason = "side file (not imported)"  # HLSL snippets, ...
            if skip_reason is not None:
                record["status"] = "skipped"
                record["message"] = skip_reason
                result["skipped"] += 1
                continue
            where = asset.get_path_name().split(".")[0] if asset is not None and hasattr(asset, "get_path_name") else dest
            record["status"] = "imported"
            record["asset"] = where
            result["imported"] += 1
            log("imported %s -> %s" % (rel, where))
        except Exception as e:
            record["status"] = "failed"
            record["message"] = str(e)
            result["failed"] += 1
            error("failed to import %s: %s" % (rel, e))

    log("done: %d imported, %d skipped, %d failed" % (result["imported"], result["skipped"], result["failed"]))
    for record in result["files"]:
        if record["status"] == "failed":
            error("  failed: " + record["path"])


def main():
    if unreal is None:
        print("import_to_unreal.py must run inside the Unreal Editor (Python Editor Script Plugin): "
              "the 'unreal' module is not available. Use the Output Log: py \"<path to this file>\".")
        return 1

    # The result file is written first ("running") and again at the end, so a stale file of an earlier
    # run is never mistaken for this one, even if the editor dies half way.
    result = new_result("running")
    write_result(result)
    try:
        run_import(result)
        result["status"] = "done"
        result["ok"] = result["failed"] == 0
    except Exception as e:  # e.g. an unreadable manifest
        result["status"] = "error"
        result["error"] = str(e)
        error("import aborted: %s" % e)
    write_result(result)
    log("result written to " + os.path.join(SCRIPT_DIR, RESULT_NAME))
    return 0 if result["ok"] else 2


if __name__ == "__main__":
    _exit_code = main()
    if unreal is None:
        sys.exit(_exit_code)  # outside the editor only; never exit the editor's interpreter
)PY";

} // namespace

json buildExportManifest(const std::string& directory, const ProjectSettings& settings, const std::vector<ExportedFile>& files) {
    // One entry per relative path (a later export of the same file replaces the earlier entry).
    std::map<std::string, const ExportedFile*> byPath;
    for (const ExportedFile& f : files) byPath[relativePath(directory, f.path)] = &f;
    std::vector<std::pair<std::string, const ExportedFile*>> sorted(byPath.begin(), byPath.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        if (a.second->kind != b.second->kind) return a.second->kind < b.second->kind;
        return a.first < b.first;
    });

    json m = json::object();
    m["vfxtool"] = "export_manifest";
    m["version"] = 1;
    m["project"] = settings.name;
    m["fps"] = settings.fps;
    m["frame_range"] = json::array({settings.frameStart, settings.frameEnd});
    m["ue_content_path"] = settings.ueContentPath;
    json list = json::array();
    for (const auto& [rel, f] : sorted) {
        json e = json::object();
        e["path"] = rel;
        e["kind"] = f->kind;
        e["meta"] = f->meta.is_null() ? json::object() : f->meta;
        list.push_back(std::move(e));
    }
    m["files"] = std::move(list);
    return m;
}

std::string buildUnrealImportScript(const json& manifest) {
    std::string s;
    s += "# import_to_unreal.py - generated by VFXTool. Imports the files listed in export_manifest.json\n"
         "# into an Unreal Engine 5 project (written for UE 5.3+, checked on UE 5.8 and 5.9).\n"
         "#\n"
         "# How to run:\n"
         "#   * In the editor: Output Log -> Python, then:  py \"<path to this file>\"\n"
         "#   * Headless:  UnrealEditor-Cmd <Project.uproject> -ExecutePythonScript=\"<path to this file>\" -unattended -nullrhi\n"
         "#     (the full editor starts without a window, so the editor subsystems exist and the vertex\n"
         "#     animation meshes get their build settings; '-run=pythonscript -script=...' also imports\n"
         "#     everything but cannot apply those settings)\n"
         "# The destination content path is ue_content_path from the manifest; override it with the\n"
         "# environment variable VFXTOOL_UE_PATH (e.g. /Game/VFX/MyEffect).\n";
    s += "\"\"\"VFXTool -> Unreal Engine importer.\n\n"
         "Reads export_manifest.json from the directory of this script and imports every listed file:\n"
         "textures and flipbooks (with sRGB / compression / address / mip / LOD group settings), meshes\n"
         "(GLB through Interchange, FBX with explicit options; VAT meshes get full-precision UVs), vector\n"
         "fields (.fga), Houdini Niagara point caches (skipped with a warning when the Houdini Niagara plugin\n"
         "is not enabled) and a best-effort particle material M_<texture name> per colour (sRGB) flipbook;\n"
         "linear data flipbooks such as six-way lightmaps get no material. Each asset is imported\n"
         "independently; a summary is logged at the end and written to import_result.json next to the\n"
         "manifest (status, imported / skipped / failed counts and a message per file), which is how a\n"
         "headless run reports failure: the editor discards the script's return value.\n"
         "\"\"\"\n";
    // Python string literal of the manifest JSON (JSON string escapes are valid Python escapes).
    const json literal = manifest.dump(-1, ' ', true);
    s += "\n# Copy of the manifest, used when export_manifest.json is not next to this script.\n";
    s += "MANIFEST_FALLBACK = " + literal.dump(-1, ' ', true) + "\n";
    s += "\n# Files handled by this script (from the manifest):\n";
    if (manifest.contains("files"))
        for (const json& f : manifest["files"]) {
            std::string p = f.value("path", std::string());
            for (char& c : p)
                if (c == '\n' || c == '\r') c = ' ';
            s += "#   " + f.value("kind", std::string("data")) + ": " + p + "\n";
        }
    s += kScriptBody;
    return s;
}

json writeExportPackage(const std::string& directory, const ProjectSettings& settings, const std::vector<ExportedFile>& files) {
    json manifest = buildExportManifest(directory, settings, files);
    const std::string mtext = manifest.dump(2) + "\n";
    const std::string script = buildUnrealImportScript(manifest);
    std::string err;
    const std::string mpath = (std::filesystem::path(directory) / "export_manifest.json").string();
    if (!writeFileBytes(mpath, mtext.data(), mtext.size(), &err)) throw std::runtime_error("cannot write " + mpath + ": " + err);
    const std::string spath = (std::filesystem::path(directory) / "import_to_unreal.py").string();
    if (!writeFileBytes(spath, script.data(), script.size(), &err)) throw std::runtime_error("cannot write " + spath + ": " + err);
    return manifest;
}

} // namespace vfx
