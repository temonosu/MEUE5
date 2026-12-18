// Export package: export_manifest.json + import_to_unreal.py. Spec: docs/spec/10-export-ue5.md §4-5
// (REQ-EXPORT-006/007); UE editor Python API: docs/research/ue5-formats.md §6-7.
#include "core/image_io.h"
#include "export/export.h"
#include "export/impact_ue.h"

#include <algorithm>
#include <cstdio>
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


class ExistingAssetError(RuntimeError):
    """Something else already has the name an asset of this export needs."""


def existing_asset(path, *classes):
    """The asset at `path`, or None when there is none. It must be one of `classes`: creating or importing over an
    asset of another class deletes it (textures), opens a dialog or stops the editor ("Cannot replace existing
    object of a different class"), depending on the factory. Nothing is touched when this raises."""
    if not unreal.EditorAssetLibrary.does_asset_exist(path):
        return None
    obj = unreal.load_asset(path)
    if obj is None or not isinstance(obj, classes):
        raise ExistingAssetError("%s exists but is a %s, not a %s: rename, move or delete it, then import again (it was not touched)"
                                 % (path, type(obj).__name__ if obj is not None else "broken asset",
                                    " / ".join(c.__name__ for c in classes)))
    return obj


def import_file(filename, dest, name=None, factory=None, options=None, classes=()):
    """Import one file with an automated AssetImportTask and return the imported objects. `classes` names what may
    already be at the destination (see existing_asset); a redirector left by a move or rename is not one of them."""
    kinds = tuple(c for c in (getattr(unreal, n, None) for n in classes) if c is not None)
    target = dest + "/" + (name or os.path.splitext(os.path.basename(filename))[0])
    old = existing_asset(target, *kinds) if kinds else None
    if old is not None and old.get_path_name().split(".")[0].lower() != target.lower():
        raise ExistingAssetError("%s is a redirector to %s (the asset was moved or renamed): fix up the redirectors of the "
                                 "folder or import into another folder" % (target, old.get_path_name().split(".")[0]))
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
    # A long-lat .hdr may become a cube map, everything else is a Texture2D; the factory deletes what is not one.
    kinds = ("Texture2D", "TextureCube") if path.lower().endswith(".hdr") else ("Texture2D",)
    objs = import_file(path, dest, meta.get("name"), factory, None, kinds)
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


def configure_fluid_vat_bounds(mesh, meta):
    """Fluid VAT (out.vat mode fluid): the rest mesh is tiny, the animated liquid is not. Extend the
    bounds to the box of every frame (UE cm, from the manifest) or the mesh is culled."""
    try:
        lo, hi = meta["bounds_min"], meta["bounds_max"]
        vlo, vhi = meta["vat_bounds_min"], meta["vat_bounds_max"]
        pos = unreal.Vector(*[max(0.0, float(vhi[i]) - float(hi[i])) for i in range(3)])
        neg = unreal.Vector(*[max(0.0, float(lo[i]) - float(vlo[i])) for i in range(3)])
    except Exception as e:
        warn("fluid VAT %s: bounds missing in the manifest (%s); set the bounds extensions by hand" % (mesh.get_name(), e))
        return
    for key, value in (("positive_bounds_extension", pos), ("negative_bounds_extension", neg)):
        try:
            mesh.set_editor_property(key, value)
        except Exception as e:
            warn("could not set %s on %s (%s); set it by hand to %s" % (key, mesh.get_name(), e, value))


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
        objs = import_file(path, dest, meta.get("name"), factory, options, ("StaticMesh",))
    except ExistingAssetError:
        raise
    except Exception as e:
        if options is None or factory is not None:
            raise
        warn("import of %s with the pipeline override failed (%s); retrying with engine defaults"
             % (os.path.basename(path), e))
        objs = import_file(path, dest, meta.get("name"), classes=("StaticMesh",))
    meshes = [o for o in objs if isinstance(o, unreal.StaticMesh)] or objs
    mesh = meshes[0]
    if meta.get("vat"):
        configure_vat_mesh(mesh)
    if meta.get("vat_mode") == "fluid":
        configure_fluid_vat_bounds(mesh, meta)
    save_asset(mesh)
    return mesh


def import_vector_field(path, dest, meta):
    factory = unreal.VectorFieldStaticFactory() if hasattr(unreal, "VectorFieldStaticFactory") else None
    objs = import_file(path, dest, meta.get("name"), factory, None, ("VectorFieldStatic",))
    save_asset(objs[0])
    return objs[0]


def import_point_cache(path, dest, meta):
    factory_cls = getattr(unreal, "HoudiniPointCacheFactory", None)
    if factory_cls is None:
        warn("Houdini Niagara plugin not enabled (no HoudiniPointCacheFactory); skipped " + os.path.basename(path))
        return None
    objs = import_file(path, dest, meta.get("name"), factory_cls(), None, ("HoudiniPointCache",))
    save_asset(objs[0])
    return objs[0]


)PY"
    R"PY(# ----------------------------------------------------------------------------- flipbook materials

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


def flipbook_emissive_scale(meta):
    try:
        return float(meta.get("emissive_scale", 1.0) or 1.0)
    except (TypeError, ValueError):
        return 1.0


def flipbook_quality(meta):
    """Quality options out.flipbook baked into the atlas (manifest sub_uv.* and emissive_scale).
    Returns (the recorded values, notes for what UE cannot apply by itself)."""
    sub = meta.get("sub_uv") or {}
    q = {}
    for key in ("supersample", "content_offset", "content_scale", "edge_padding", "premultiplied", "timing", "frame_times"):
        if key in sub:
            q[key] = sub[key]
    if "emissive_scale" in meta:
        q["emissive_scale"] = meta["emissive_scale"]
    notes = []
    if int(q.get("supersample", 1) or 1) > 1:
        notes.append("rendered with %dx supersampling (already in the texture; nothing to set)" % int(q["supersample"]))
    if q.get("edge_padding"):
        notes.append("transparent texels are edge padded (no dark fringes with filtering and mipmaps; nothing to set)")
    if "content_scale" in q or "content_offset" in q:
        notes.append("cropped to its content (content_offset %s, content_scale %s in source UV): multiply the sprite size by "
                     "content_scale and move the pivot by content_offset in Niagara to keep the original size and position"
                     % (q.get("content_offset"), q.get("content_scale")))
    if q.get("timing") == "adaptive":
        times = q.get("frame_times") or []
        notes.append("adaptive timing: cell i shows source frame frame_times[i] (%d cells); SubUV Animation plays cells at a "
                     "constant rate, so drive the Sub Image Index with a curve from frame_times to keep the original pacing" % len(times))
    if q.get("premultiplied"):
        notes.append("premultiplied alpha: the sprite material uses BLEND_ALPHA_COMPOSITE; other materials must composite "
                     "premultiplied colour as well")
    es = flipbook_emissive_scale(meta)
    if es != 1.0:
        notes.append("colours were divided by emissive_scale %g: the sprite material's EmissiveScale parameter defaults to it; "
                     "multiply the texture colour by %g in other materials" % (es, es))
    return q, notes


def create_flipbook_material(tex, dest, meta):
    """Best effort: M_<name> = Translucent Unlit, ParticleSubUV x ParticleColor -> Emissive / Opacity.
    A premultiplied atlas gets BLEND_ALPHA_COMPOSITE (colour also scaled by the particle alpha), an
    emissive_scale other than 1 a ScalarParameter EmissiveScale (default = the scale) on the colour.
    Returns (material, settings applied)."""
    lib = getattr(unreal, "MaterialEditingLibrary", None)
    if lib is None or not hasattr(unreal, "MaterialFactoryNew"):
        raise RuntimeError("MaterialEditingLibrary unavailable")
    mat_name = flipbook_material_name(meta)
    mat_path = dest + "/" + mat_name
    mat = existing_asset(mat_path, unreal.Material)
    if mat is None:
        mat = asset_tools().create_asset(mat_name, dest, unreal.Material, unreal.MaterialFactoryNew())
    if mat is None:
        raise RuntimeError("could not create " + mat_path)
    premultiplied = bool((meta.get("sub_uv") or {}).get("premultiplied", False))
    blend = "BLEND_ALPHA_COMPOSITE" if premultiplied else "BLEND_TRANSLUCENT"
    blend_members = ("BLEND_ALPHA_COMPOSITE", "BLEND_ALPHACOMPOSITE") if premultiplied else ("BLEND_TRANSLUCENT",)
    emissive_scale = flipbook_emissive_scale(meta)
    settings = {"blend_mode": blend, "emissive_scale": emissive_scale}
    set_props(mat, {"blend_mode": enum_value("BlendMode", *blend_members),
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
    color = mul_rgb
    if premultiplied:  # premultiplied colour fades with the particle alpha too
        mul_pa = lib.create_material_expression(mat, unreal.MaterialExpressionMultiply, -150, 0)
        lib.connect_material_expressions(color, "", mul_pa, "A")
        lib.connect_material_expressions(pcol, "A", mul_pa, "B")
        color = mul_pa
    if emissive_scale != 1.0:
        es = lib.create_material_expression(mat, unreal.MaterialExpressionScalarParameter, -300, -200)
        set_props(es, {"parameter_name": "EmissiveScale", "default_value": emissive_scale})
        mul_es = lib.create_material_expression(mat, unreal.MaterialExpressionMultiply, -50, 0)
        lib.connect_material_expressions(color, "", mul_es, "A")
        lib.connect_material_expressions(es, "", mul_es, "B")
        color = mul_es
    lib.connect_material_property(color, "", enum_value("MaterialProperty", "MP_EMISSIVE_COLOR"))
    lib.connect_material_property(mul_a, "", enum_value("MaterialProperty", "MP_OPACITY"))
    try:
        lib.recompile_material(mat)
    except Exception as exc:  # e.g. UE 5.9 under -nullrhi: "this editor has no renderer"
        log("%s saved uncompiled (%s); it compiles when the editor opens it" % (mat_name, str(exc).split(":")[-1].strip()))
    save_asset(mat)
    return mat, settings


)PY"
    R"PY(# ----------------------------------------------------------------------------- effect materials

def plan_value(v):
    """Decode a property value of a material plan: enums, linear colours, plain values."""
    if isinstance(v, dict):
        if "enum" in v:
            value = enum_value(v["enum"], *v.get("members", []))
            if value is None:
                raise RuntimeError("unreal.%s has none of %s" % (v["enum"], v.get("members")))
            return value
        if "linear_color" in v:
            c = list(v["linear_color"]) + [1.0] * 4
            return unreal.LinearColor(float(c[0]), float(c[1]), float(c[2]), float(c[3]))
    return v


def find_texture_asset(ref, assets, dest):
    """Imported texture for a plan reference: by asset name, else by the exporting node and role."""
    name = ref.get("asset") or ""
    if name and name in assets:
        return assets[name]
    key = "node:%s:%s" % (ref.get("out_node") or "", ref.get("role") or "")
    if key in assets:
        return assets[key]
    if name and unreal.EditorAssetLibrary.does_asset_exist(dest + "/" + name):
        return unreal.load_asset(dest + "/" + name)
    return None


def effect_flipbook_notes(plan, flipbooks):
    """Flipbooks a layer material samples that were written with emissive_scale or premultiplied alpha:
    (largest emissive scale, notes)."""
    scale, notes = 1.0, []
    for n in plan.get("nodes", []):
        ref = n.get("texture") or {}
        fb = flipbooks.get(ref.get("asset") or "")
        if fb is None:
            continue
        es = flipbook_emissive_scale(fb)
        if es != 1.0:
            scale = max(scale, es)
            notes.append("%s was written with emissive_scale %g: the Emissive parameter default is multiplied by it" % (ref.get("asset"), es))
        members = (plan.get("blend_mode") or {}).get("members") or []
        if (fb.get("sub_uv") or {}).get("premultiplied") and "BLEND_TRANSLUCENT" in members:
            notes.append("%s has premultiplied alpha but the layer blends as alpha (translucent): set the layer's blend "
                         "to premultiplied (or additive) so the colour is not multiplied by alpha twice" % ref.get("asset"))
    return scale, notes


# An output's name can differ between engine versions: a Dynamic Parameter's outputs are named Param1..Param4
# from UE 5.9 on, and found only by their channel up to 5.8. The plan uses the newer name.
OUTPUT_FALLBACK = {"MaterialExpressionDynamicParameter": {"Param1": "R", "Param2": "G", "Param3": "B", "Param4": "A"}}


def create_effect_material(plan, dest, assets, flipbooks=None):
    """Build one layer material from its plan (export_manifest.json, out.effect entry, meta.materials).
    Every step is guarded; the problems are returned so the result file lists what to fix by hand."""
    problems = []
    emissive_scale, _ = effect_flipbook_notes(plan, flipbooks or {})
    lib = getattr(unreal, "MaterialEditingLibrary", None)
    if lib is None or not hasattr(unreal, "MaterialFactoryNew"):
        raise RuntimeError("MaterialEditingLibrary unavailable")
    name = plan["name"]
    path = dest + "/" + name
    mat = existing_asset(path, unreal.Material)
    if mat is None:
        mat = asset_tools().create_asset(name, dest, unreal.Material, unreal.MaterialFactoryNew())
    if mat is None:
        raise RuntimeError("could not create " + path)
    for key in ("blend_mode", "shading_model"):
        try:
            mat.set_editor_property(key, plan_value(plan[key]))
        except Exception as e:
            problems.append("%s: %s" % (key, e))
    for key, value in sorted((plan.get("material_props") or {}).items()):
        try:
            mat.set_editor_property(key, plan_value(value))
        except Exception as e:
            problems.append("%s: %s" % (key, e))
    try:
        lib.delete_all_material_expressions(mat)
    except Exception as e:
        problems.append("delete_all_material_expressions: %s" % e)
    nodes, classes = {}, {}
    for n in plan.get("nodes", []):
        cls = getattr(unreal, n["class"], None)
        if cls is None:
            problems.append("no class unreal.%s (node %s)" % (n["class"], n["id"]))
            continue
        classes[n["id"]] = n["class"]
        try:
            expr = lib.create_material_expression(mat, cls, int(n.get("x", 0)), int(n.get("y", 0)))
        except Exception as e:
            problems.append("create %s: %s" % (n["class"], e))
            continue
        nodes[n["id"]] = expr
        props = dict(n.get("props") or {})
        if emissive_scale != 1.0 and props.get("parameter_name") == "Emissive" and "default_value" in props:
            props["default_value"] = float(props["default_value"]) * emissive_scale
        for key, value in props.items():
            try:
                expr.set_editor_property(key, plan_value(value))
            except Exception as e:
                problems.append("%s.%s: %s" % (n["class"], key, e))
        ref = n.get("texture")
        if ref is not None:
            tex = find_texture_asset(ref, assets, dest)
            if tex is None:
                problems.append("texture %s not imported (exported by %s: %s); assign it to %s"
                                % (ref.get("asset") or "?", ref.get("out_node") or "no out.* node", ref.get("exported"),
                                   (n.get("props") or {}).get("parameter_name", n["class"])))
            else:
                try:
                    # 2D samplers use "texture"; Sparse Volume Texture samplers name it "sparse_volume_texture"
                    expr.set_editor_property(n.get("texture_property") or "texture", tex)  # PostEditChange sets the matching sampler type
                except Exception as e:
                    problems.append("texture on %s: %s" % (n["class"], e))
    for l in plan.get("links", []):
        a, b = nodes.get(l["from"]), nodes.get(l["to"])
        if a is None or b is None:
            problems.append("link %s -> %s: node missing" % (l["from"], l["to"]))
            continue
        try:
            ok = lib.connect_material_expressions(a, l.get("out", ""), b, l.get("in", ""))
            older = OUTPUT_FALLBACK.get(classes.get(l["from"]), {}).get(l.get("out", ""))
            if not ok and older is not None:
                ok = lib.connect_material_expressions(a, older, b, l.get("in", ""))
            if not ok:
                problems.append("link %s.%s -> %s.%s refused" % (l["from"], l.get("out", ""), l["to"], l.get("in", "")))
        except Exception as e:
            problems.append("link %s -> %s: %s" % (l["from"], l["to"], e))
    for o in plan.get("outputs", []):
        a = nodes.get(o["from"])
        prop = enum_value("MaterialProperty", o["property"])
        if a is None or prop is None:
            problems.append("output %s: missing node or property" % o["property"])
            continue
        try:
            if not lib.connect_material_property(a, o.get("out", ""), prop):
                problems.append("output %s refused" % o["property"])
        except Exception as e:
            problems.append("output %s: %s" % (o["property"], e))
    try:
        lib.layout_material_expressions(mat)
    except Exception:
        pass
    try:
        lib.recompile_material(mat)
    except Exception as exc:  # e.g. under -nullrhi
        log("%s saved uncompiled (%s); it compiles when the editor opens it" % (name, str(exc).split(":")[-1].strip()))
    save_asset(mat)
    return mat, problems


def create_standalone_flipbook_material(plan, tex, dest, assets, meta, record):
    """out.flipbook material_target standalone / both: the particle-free material from its plan
    (played by the material's own clock; see the plan's notes)."""
    assets[meta.get("name") or tex.get_name()] = tex
    try:
        mat, problems = create_effect_material(plan, dest, assets, {meta.get("name") or tex.get_name(): meta})
        record["standalone_material"] = dest + "/" + mat.get_name()
        record["standalone_problems"] = problems
        record["standalone_notes"] = list(plan.get("notes", []))
        log("standalone material %s%s" % (mat.get_name(), "" if not problems else ": %d problem(s)" % len(problems)))
        for p in problems:
            warn("  %s: %s" % (mat.get_name(), p))
    except Exception as e:
        record["standalone_material"] = ""
        record["message"] = "standalone material %s failed: %s" % (plan.get("name"), e)
        warn("standalone material for %s failed: %s" % (meta.get("name"), e))


def effect_leftovers(meta, dest, record):
    """Assets of an earlier import of this effect that this export no longer makes. They are never deleted or changed
    (they may be in use, or the user's own); each is listed in record["leftovers"] and the log so that it is not
    taken for a current one."""
    effect = meta.get("effect") or meta.get("name") or "effect"
    timeline = meta.get("timeline") or {}
    impact = meta.get("impact") or {}
    rows = []
    if not timeline:
        rows.append(("LS_" + effect, "this export has no timeline (out.effect timeline is not sequence): it was not rebuilt, and its tracks "
                     "belong to the materials and layers of the earlier import, not to the ones made now"))
    if not [m for m in timeline.get("markers", []) if m.get("in_range", True)]:
        rows.append(("CT_%s_Markers" % effect, "this export has no marker table: its rows are the marker times of the earlier import"))
    if "material_plan" not in impact:
        for prefix in ("MPC_", "PP_"):
            rows.append((prefix + effect, "this export has no fx.impact screen effects or camera moves: it keeps the values of the earlier import"))
    if not impact.get("camera_shake"):
        rows.append(("CS_" + effect, "this export has no camera shake or lens punch: it keeps the values of the earlier import"))
    found = record["leftovers"] = []
    for name, reason in rows:
        if unreal.EditorAssetLibrary.does_asset_exist(dest + "/" + name):
            found.append({"asset": dest + "/" + name, "reason": reason})
            warn("%s/%s is left over from an earlier import and was not changed: %s. Delete it if nothing uses it" % (dest, name, reason))


def import_effect(meta, dest, assets, record, flipbooks=None):
    """out.effect: one material per layer, then print how to assemble the Niagara system.
    Decal layers get a Deferred Decal material and their placement in record["decal_placements"]."""
    effect = meta.get("effect") or meta.get("name") or "effect"
    record["materials"] = []
    failed = 0
    for plan in meta.get("materials", []):
        entry = {"name": plan.get("name", ""), "layer": plan.get("layer", ""), "target": plan.get("target", "particles"), "status": "failed",
                 "features": plan.get("features", []), "problems": [], "notes": list(plan.get("notes", []))}
        entry["notes"] += effect_flipbook_notes(plan, flipbooks or {})[1]
        record["materials"].append(entry)
        try:
            mat, problems = create_effect_material(plan, dest, assets, flipbooks)
            entry["status"] = "created" if not problems else "created_with_problems"
            entry["asset"] = dest + "/" + mat.get_name()
            entry["problems"] = problems
            log("material %s (%s)%s" % (entry["name"], ", ".join(entry["features"]) or "plain",
                                        "" if not problems else ": %d problem(s)" % len(problems)))
            for p in problems:
                warn("  %s: %s" % (entry["name"], p))
        except Exception as e:
            failed += 1
            entry["problems"] = [str(e)]
            error("material %s failed: %s" % (entry["name"], e))
    decals = [L for L in meta.get("layers", []) if L.get("type") == "decal"]
    if decals:
        # Decal layers (docs/spec/24-decals.md §5.3): the materials only; placing them is manual.
        record["decal_placements"] = [{"layer": L.get("name", ""), "material": (L.get("material") or {}).get("name", ""),
                                       "decal": L.get("decal") or {}} for L in decals]
        log("decal layers: place them by hand (Decal Actor or Niagara Decal Renderer, steps below); this script does not spawn actors"
            if not meta.get("timeline") else "decal layers: LS_%s shows them placed; in a level place them by hand (steps below)" % effect)
    if meta.get("timeline"):  # out.effect timeline = sequence; never fails the import
        try:
            create_level_sequence(meta, dest, assets, record)
        except Exception as e:
            record.setdefault("sequence", {})["status"] = "failed"
            record["sequence"]["message"] = str(e)
            warn("LS_%s was not finished: %s" % (effect, e))
    effect_leftovers(meta, dest, record)
    if all(p.get("target") == "standalone" for p in meta.get("materials", [])) and meta.get("materials"):
        log("standalone materials only: put them on planes / meshes in the level (no Niagara system needed); see each material's notes")
    log("Niagara is not created by this script (no editing API for Niagara systems in Python).")
    log("How to assemble NS_%s in Niagara (data: FX_%s.json):" % (effect, effect))
    for step in meta.get("niagara_steps", []):
        log("  " + step)
    record["niagara_steps"] = meta.get("niagara_steps", [])
    record["editor_checks"] = meta.get("editor_checks", [])
    log("Check in the editor:")
    for c in record["editor_checks"]:
        log("  - " + c)
    if failed:
        raise RuntimeError("%d of %d material(s) failed" % (failed, len(record["materials"])))


)PY"
    R"PY(# ----------------------------------------------------------------------------- sparse volumes (out.vdb)

def vdb_import_mode():
    """VFXTOOL_VDB_IMPORT = 1 (import), 0 (skip) or auto (default: skip on macOS, whose editor is built
    without OpenVDB: SparseVolumeTexture.Build.cs sets OPENVDB_AVAILABLE=0 outside Windows and Linux)."""
    mode = (os.environ.get("VFXTOOL_VDB_IMPORT") or "auto").strip().lower()
    if mode in ("1", "true", "yes", "on"):
        return True, ""
    if mode in ("0", "false", "no", "off"):
        return False, ("skipped by VFXTOOL_VDB_IMPORT=0; import the .vdb files in an editor on Windows or Linux "
                       "(the macOS editor has no OpenVDB importer)")
    if sys.platform == "darwin":
        return False, ("Unreal Editor on macOS cannot import OpenVDB (.vdb) files; import this folder in a Windows or "
                       "Linux editor (or copy the imported asset), then assign it to the SparseVolumeTexture parameter")
    return True, ""


def import_sparse_volume(path, dest, meta, record, assets):
    """out.vdb: import the first file of the sequence (UE finds the other numbered files next to it and builds an
    Animated Sparse Volume Texture), build the volume material from its plan and log how to place a
    Heterogeneous Volume actor. Returns (asset or None, skip reason or None)."""
    name = meta.get("name") or os.path.splitext(os.path.basename(path))[0]
    record["steps"] = list(meta.get("heterogeneous_volume_steps", []))
    svt, skip = None, None
    do_import, why = vdb_import_mode()
    if not do_import:
        skip = why
        warn("%s not imported: %s" % (name, why))
    else:
        factory_cls = getattr(unreal, "SparseVolumeTextureFactory", None)
        # destination_name keeps the asset name stable: without it the factory names a re-import <name>_0000.
        # One file makes a static texture, a sequence an animated one, and the factory cannot turn one into the other.
        kind = "AnimatedSparseVolumeTexture" if int(meta.get("frames") or 1) > 1 else "StaticSparseVolumeTexture"
        svt = import_file(path, dest, name, factory_cls() if factory_cls is not None else None, None, (kind,))[0]
        save_asset(svt)
        assets[name] = svt
        want = int(meta.get("frames") or 1)
        try:
            got = int(svt.get_num_frames())
        except Exception:
            got = want
        if got != want:
            note = "%s has %d frame(s) but %d were exported: remove other .vdb files next to %s" % (name, got, want, path)
            record.setdefault("notes", []).append(note)
            warn(note)
    plan = meta.get("material")
    if plan:
        try:
            mat, problems = create_effect_material(plan, dest, assets)
            record["material"] = dest + "/" + mat.get_name()
            record["material_problems"] = problems
            for p in problems:
                warn("  %s: %s" % (mat.get_name(), p))
        except Exception as e:
            record["material"] = ""
            record["message"] = "material %s failed: %s" % (plan.get("name"), e)
            warn("volume material for %s failed: %s" % (name, e))
    log("How to show %s in a level (Heterogeneous Volume):" % name)
    for step in record["steps"]:
        log("  " + step)
    return svt, skip


)PY";

// LS_<effect> (docs/spec/28-timeline.md §6). Separate constants: MSVC limits one literal, also after concatenation, to 64 KB.
const char* kSequenceScript = R"PY(# ----------------------------------------------------------------------------- level sequence (out.effect timeline)

def editor_actors():
    """The editor's actor subsystem and world, or an error that says what is missing."""
    cls = getattr(unreal, "EditorActorSubsystem", None)
    sub = unreal.get_editor_subsystem(cls) if cls is not None else None
    if sub is None:
        raise RuntimeError("the editor has no EditorActorSubsystem (run the script in the editor, or with -run=pythonscript)")
    return sub


class SequenceWriter:
    """Fills one LevelSequence from the timeline block of an out.effect entry (docs/spec/28-timeline.md section 6).
    Actors are spawnables: each is configured on a transient actor in the editor world, copied into the sequence and
    destroyed at once, so the level keeps nothing and is not modified."""

    def __init__(self, seq, timeline):
        self.seq = seq
        self.t = timeline
        num, den = timeline["frame_rate"]
        self.rate = (int(num), int(den))
        self.actors = editor_actors()
        self.linear = unreal.MovieSceneKeyInterpolation.LINEAR
        self.tick_unit = unreal.MovieSceneTimeUnit.TICK_RESOLUTION
        self.folders = {}
        self.count = 0

    # ---- time
    def setup(self):
        num, den = self.rate
        seq, t = self.seq, self.t
        # Every frame must fall on a whole tick: 24000 ticks per second, or a multiple of an odd frame rate.
        ticks = (24000, 1)
        if 24000 * den % num != 0:
            ticks = (num * (24000 * den // num + 1), den)
        seq.set_tick_resolution_directly(unreal.FrameRate(*ticks))
        seq.set_display_rate(unreal.FrameRate(num, den))
        self.ticks_per_frame = ticks[0] * den / float(ticks[1] * num)
        self.start, self.end = float(t["frame_range"][0]), float(t["frame_end_exclusive"])
        seq.set_playback_start(int(self.start // 1))
        seq.set_playback_end(int(-(-self.end // 1)))
        s0, s1 = self.start * den / float(num), self.end * den / float(num)
        pad = 0.05 * (s1 - s0)
        for name in ("set_view_range_start", "set_work_range_start"):
            getattr(seq, name)(s0 - pad)
        for name in ("set_view_range_end", "set_work_range_end"):
            getattr(seq, name)(s1 + pad)

    def tick(self, frame):
        return unreal.FrameNumber(int(round(float(frame) * self.ticks_per_frame)))

    def clear(self):
        """Empty an existing sequence in place: level references to the asset stay valid and no dialog opens."""
        seq = self.seq
        for b in list(seq.get_bindings()):
            if b.is_valid():  # newer versions remove the component bindings with their actor
                b.remove()
        for track in list(seq.get_tracks()):
            seq.remove_track(track)
        for track in list(seq.find_tracks_by_type(unreal.MovieSceneCameraCutTrack)):
            seq.remove_track(track)
        seq.delete_marked_frames()
        for folder in list(seq.get_root_folders_in_sequence()):
            seq.remove_root_folder_from_sequence(folder)

    def folder(self, name, binding):
        if name not in self.folders:
            self.folders[name] = self.seq.add_root_folder_to_sequence(name)
        self.folders[name].add_child_object_binding(binding)

    def mark(self, m):
        mark = unreal.MovieSceneMarkedFrame()
        color = [float(c) for c in m.get("color", [1, 1, 1, 1])]
        # Color and comment are not script properties in every version; the struct's text form has them.
        def quoted(s):  # a line break inside the quotes ends the text form: the mark would lose its colour and comment
            return s.replace("\\", "\\\\").replace('"', '\\"').replace("\r", "\\r").replace("\n", "\\n")

        text = '(FrameNumber=(Value=%d),Label="%s",Comment="%s",CustomColor=(R=%f,G=%f,B=%f,A=1.0),bUseCustomColor=True)' % (
            self.tick(m["frame"]).value, quoted(m["name"]), quoted(m.get("comment", "")), color[0], color[1], color[2])
        try:
            mark.import_text(text)
        except Exception:
            pass
        if str(mark.get_editor_property("label")) != m["name"]:
            mark = unreal.MovieSceneMarkedFrame()
            mark.set_editor_property("label", m["name"])
            mark.set_editor_property("frame_number", self.tick(m["frame"]))
        self.seq.add_marked_frame_to_sequence(mark, self.tick_unit)

    # ---- actors
    def add_spawnable(self, actor):
        """The sequence's own function works on a closed sequence; its replacement (5.5+) needs it open in Sequencer."""
        import warnings
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)
            if hasattr(self.seq, "add_spawnable_from_instance"):
                binding = self.seq.add_spawnable_from_instance(actor)
            else:
                unreal.LevelSequenceEditorBlueprintLibrary.open_level_sequence(self.seq)
                binding = unreal.get_editor_subsystem(unreal.LevelSequenceEditorSubsystem).add_spawnable_from_instance(self.seq, actor)
        if not binding.is_valid():
            raise RuntimeError("could not add %s to the sequence as a spawnable" % actor.get_class().get_name())
        return binding

    def temporary(self, actor_class, use=lambda actor: None):
        """use(actor) on a transient actor in the editor world. It is destroyed at once and the selection is put back."""
        selected = list(self.actors.get_selected_level_actors())
        actor = self.actors.spawn_actor_from_class(actor_class, unreal.Vector(0, 0, 0), unreal.Rotator(0, 0, 0), True)
        if actor is None:
            raise RuntimeError("could not spawn a temporary %s in the editor world" % actor_class.__name__)
        try:
            return use(actor)
        finally:
            self.actors.destroy_actor(actor)
            self.actors.set_selected_level_actors(selected)

    def spawnable(self, actor_class, name, folder, configure, spans=None, active=True):
        """A spawnable of actor_class; configure(actor) sets it up and returns the component to animate (or None).
        Returns (actor binding, component binding)."""
        def bind(actor):
            component = configure(actor)
            binding = self.add_spawnable(actor)
            child = None
            if component is not None:
                child = self.seq.add_possessable(component)  # also makes a possessable for the temporary actor
                auto = child.get_parent()
                child.set_parent(binding)
                if auto.is_valid() and auto.get_id().to_string() != binding.get_id().to_string():  # str() has the address, 5.8 has no ==
                    auto.remove()
            return binding, child

        binding, child = self.temporary(actor_class, bind)
        binding.set_display_name(name)
        self.folder(folder, binding)
        self.spawn_range(binding, spans or [[self.start, self.end]], active)
        self.count += 1
        return binding, child

    def spawn_range(self, binding, spans, active):
        """The actor exists only during `spans` (frames, end exclusive)."""
        for track in binding.find_tracks_by_exact_type(unreal.MovieSceneSpawnTrack) or [binding.add_track(unreal.MovieSceneSpawnTrack)]:
            for section in track.get_sections() or [track.add_section()]:
                self.set_range(section, spans)
                channel = section.get_all_channels()[0]
                channel.set_default(True)
                for a, b in (spans if len(spans) > 1 else []):
                    channel.add_key(self.tick(a), True, 0.0, self.tick_unit)
                    if b != spans[-1][1]:
                        channel.add_key(self.tick(b), False, 0.0, self.tick_unit)
                if not active:
                    section.set_is_active(False)

    def set_range(self, section, spans):
        section.set_range(int(float(spans[0][0]) // 1), int(-(-float(spans[-1][1]) // 1)))

    # ---- keys
    def keys(self, channel, keys, index=None, scale=1.0):
        values = [(v if index is None else v[index]) * scale for v in keys["values"]]
        channel.set_default(values[0])
        for f, v in zip(keys["frames"], values):
            channel.add_key(self.tick(f), v, 0.0, self.tick_unit, self.linear)

    def transform(self, binding, spans, item):
        """location [cm], rotation [pitch, yaw, roll], scale; a missing one keeps its default."""
        track = binding.add_track(unreal.MovieScene3DTransformTrack)
        section = track.add_section()
        self.set_range(section, spans)
        ch = section.get_all_channels()  # Location.X/Y/Z, Rotation.X (roll) / Y (pitch) / Z (yaw), Scale.X/Y/Z
        identity = {"location": [0.0] * 3, "rotation": [0.0] * 3, "scale": [1.0] * 3}
        for name, channels in (("location", (0, 1, 2)), ("rotation", (4, 5, 3)), ("scale", (6, 7, 8))):
            keys = item.get(name)
            for i, c in enumerate(channels):
                if keys is None:
                    ch[c].set_default(identity[name][i])
                else:
                    self.keys(ch[c], keys, i)
        return section

    def prop(self, binding, name, spans, keys, track_class=None, color=False):
        """Property track; `name` is the engine's property name, e.g. Intensity."""
        track = binding.add_track(track_class or unreal.MovieSceneFloatTrack)
        track.set_property_name_and_path(name, name)
        section = track.add_section()
        self.set_range(section, spans)
        ch = section.get_all_channels()
        if color:
            for i in range(3):
                self.keys(ch[i], keys, i)
            ch[3].set_default(1.0)
        else:
            self.keys(ch[0], keys)

    def material(self, binding, spans, scalars, colors=None, slots=1, decal=False):
        """Material parameter tracks of a component: scalars {name: keys}, colors {name: RGBA keys}."""
        for slot in range(max(1, slots)):
            track = binding.add_track(unreal.MovieSceneComponentMaterialTrack)
            info = unreal.ComponentMaterialInfo()
            kinds = unreal.ComponentMaterialType
            info.set_editor_property("material_type", kinds.DECAL_MATERIAL if decal else kinds.INDEXED_MATERIAL)
            if not decal:
                info.set_editor_property("material_slot_index", slot)
            track.set_material_info(info)
            section = track.add_section()
            self.set_range(section, spans)
            for name, keys in sorted(scalars.items()):
                p = unreal.MaterialParameterInfo()
                p.set_editor_property("name", name)
                for f, v in zip(keys["frames"], keys["values"]):
                    section.add_scalar_parameter_key(p, self.tick(f), float(v), "", "", self.linear)
            for name, keys in sorted((colors or {}).items()):
                p = unreal.MaterialParameterInfo()
                p.set_editor_property("name", name)
                for f, v in zip(keys["frames"], keys["values"]):
                    section.add_color_parameter_key(p, self.tick(f), unreal.LinearColor(*[float(c) for c in v]), "", "",
                                                    unreal.ParameterChannelNames(), self.linear)


)PY"
    R"PY(def sequence_asset(name, assets, dest, what):
    """An asset the sequence uses: just imported, already in the destination, or an engine path."""
    if name in assets:
        return assets[name]
    path = name if name.startswith("/") else dest + "/" + name
    obj = unreal.load_asset(path) if unreal.EditorAssetLibrary.does_asset_exist(path) else None
    if obj is None:
        raise RuntimeError("%s %s is not in the project" % (what, name))
    return obj


def add_sequence_layer(w, layer, dest, assets, active):
    """Spawnables of one layer (one per sprite): mesh / plane with its standalone material, or a decal."""
    a = layer["actor"]
    material = sequence_asset(a["material"], assets, dest, "material")
    spans = layer["spans"]
    mesh = sequence_asset(a["mesh"], assets, dest, "mesh") if a["kind"] != "decal" else None
    blend = material.get_editor_property("blend_mode") if a["kind"] != "decal" else None
    solid = blend in (unreal.BlendMode.BLEND_OPAQUE, unreal.BlendMode.BLEND_MASKED)

    def configure_mesh(actor):
        c = actor.static_mesh_component
        set_props(c, {"mobility": unreal.ComponentMobility.MOVABLE})
        c.set_static_mesh(mesh)
        for slot in range(max(1, c.get_num_materials())):
            c.set_material(slot, material)
        set_props(c, {"cast_shadow": solid, "translucency_sort_priority": int(a.get("sort_priority", 0))})
        c.set_collision_enabled(unreal.CollisionEnabled.NO_COLLISION)
        return c

    def configure_decal(actor):
        c = actor.decal
        c.set_decal_material(material)
        c.set_editor_property("decal_size", unreal.Vector(*[float(v) for v in a["decal_size"]]))
        c.set_sort_order(int(a.get("sort_priority", 0)))
        return c

    slots = max(1, len(mesh.get_editor_property("static_materials"))) if mesh is not None else 1
    many = len(a["instances"]) > 1
    for i, inst in enumerate(a["instances"]):
        own = inst.get("spans", spans)
        name = "%s_%02d" % (layer["name"], i + 1) if many else layer["name"]
        if mesh is None:
            binding, comp = w.spawnable(unreal.DecalActor, name, "Layers", configure_decal, own, active)
        else:
            binding, comp = w.spawnable(unreal.StaticMeshActor, name, "Layers", configure_mesh, own, active)
        w.transform(binding, own, inst)
        colors = {"Tint": inst["tint"]} if "tint" in inst else {}
        w.material(comp, own, a["scalars"], colors, slots, mesh is None)


def add_sequence_volume(w, layer, dest, assets):
    """Heterogeneous Volume of an fx.volume layer; its Frame is keyed (Playing stays off), so it scrubs."""
    a = layer["actor"]
    material = sequence_asset(a["material"], assets, dest, "material")

    def configure(actor):
        c = actor.get_component_by_class(unreal.HeterogeneousVolumeComponent)
        c.set_material(0, material)
        for key in ("playing", "looping"):
            try:
                c.set_editor_property(key, False)
            except Exception:
                pass
        return c

    binding, comp = w.spawnable(unreal.HeterogeneousVolume, layer["name"], "Layers", configure, layer["spans"])
    w.transform(binding, layer["spans"], a["instances"][0])
    w.prop(comp, "Frame", layer["spans"], a["frame"])
    scalars = {}
    for mul, names in (("density_mul", ("DensityScale",)), ("emissive_mul", ("EmissionScale", "FlameIntensity"))):
        for name in names if mul in a else ():
            try:
                base = unreal.MaterialEditingLibrary.get_material_default_scalar_parameter_value(material, name)
            except Exception:
                continue
            scalars[name] = {"frames": a[mul]["frames"], "values": [base * v for v in a[mul]["values"]]}
    if scalars:
        w.material(comp, layer["spans"], scalars)


def add_sequence_light(w, light):
    """A point / directional light with the preview's brightness. The preview's own sun is added switched off."""
    a = light["actor"]
    point = a["kind"] == "point_light"

    def configure(actor):
        c = actor.get_component_by_class(unreal.PointLightComponent if point else unreal.DirectionalLightComponent)
        c.set_editor_property("mobility", unreal.ComponentMobility.MOVABLE)
        set_props(c, {"intensity": float(a["intensity"]["values"][0]), "cast_shadows": False})
        if point:
            set_props(c, {"use_inverse_squared_falloff": False, "light_falloff_exponent": float(a["falloff_exponent"]),
                          "attenuation_radius": float(a["attenuation_radius"]["values"][0])})
        return c

    env = bool(light.get("environment"))
    cls = unreal.PointLight if point else unreal.DirectionalLight
    binding, comp = w.spawnable(cls, light["name"], "Preview environment" if env else "Lights", configure, light["spans"], not env)
    w.transform(binding, light["spans"], a)
    w.prop(comp, "Intensity", light["spans"], a["intensity"])
    w.prop(comp, "LightColor", light["spans"], a["color"], unreal.MovieSceneColorTrack, True)
    if point and len(a["attenuation_radius"]["values"]) > 1:
        w.prop(comp, "AttenuationRadius", light["spans"], a["attenuation_radius"])


def add_sequence_camera(w, cam):
    """CineCamera with the preview's position, rotation and vertical field of view, and the camera cut to it."""
    def configure(actor):
        c = actor.get_cine_camera_component()
        film = c.get_editor_property("filmback")
        set_props(film, {"sensor_width": float(cam["sensor_width_mm"]), "sensor_height": float(cam["sensor_height_mm"])})
        c.set_editor_property("filmback", film)
        lens = c.get_editor_property("lens_settings")
        set_props(lens, {"min_focal_length": 0.1, "max_focal_length": 10000.0})
        c.set_editor_property("lens_settings", lens)
        focus = c.get_editor_property("focus_settings")
        focus.set_editor_property("focus_method", unreal.CameraFocusMethod.DISABLE)
        c.set_editor_property("focus_settings", focus)
        c.set_editor_property("current_focal_length", float(cam["focal_length_mm"]["values"][0]))
        return c

    spans = [[w.start, w.end]]
    binding, comp = w.spawnable(unreal.CineCameraActor, "PreviewCamera", "Camera", configure, spans)
    w.transform(binding, spans, cam)
    w.prop(comp, "CurrentFocalLength", spans, cam["focal_length_mm"])
    cut = w.seq.add_track(unreal.MovieSceneCameraCutTrack).add_section()
    w.set_range(cut, spans)
    cut.set_camera_binding_id(w.seq.get_binding_id(binding))
    return binding


def add_sequence_niagara(w, system, name):
    """The assembled NS_<effect>, evaluated at the sequence time (Desired Age), so it scrubs."""
    def configure(actor):
        c = actor.get_component_by_class(unreal.NiagaraComponent)
        c.set_asset(system)
        return c

    binding, comp = w.spawnable(unreal.NiagaraActor, name, "Niagara", configure)
    section = comp.add_track(unreal.MovieSceneNiagaraSystemTrack).add_section()
    w.set_range(section, [[w.start, w.end]])
    section.set_age_update_mode(unreal.NiagaraAgeUpdateMode.DESIRED_AGE)


def import_marker_table(effect, dest, csv_path):
    """CT_<effect>_Markers: a Curve Table, row = marker name, value = seconds. A Data Table would need a row struct
    that the engine does not have and Python cannot create; Blueprint reads this one with Evaluate Curve Table Row."""
    factory = unreal.CSVImportFactory()
    settings = factory.get_editor_property("automated_import_settings")
    settings.set_editor_property("import_type", unreal.CSVImportType.ECSV_CURVE_TABLE)
    settings.set_editor_property("import_curve_interp_mode", unreal.RichCurveInterpMode.RCIM_CONSTANT)
    factory.set_editor_property("automated_import_settings", settings)
    table = import_file(csv_path, dest, "CT_%s_Markers" % effect, factory, None, ("CurveTable",))[0]  # over another class the factory stops the editor
    save_asset(table)
    return table


)PY"
    R"PY(def begin_hidden_edit(title):
    """Open an undo transaction that end_hidden_edit throws away. Every temporary actor otherwise leaves "Add Actor" and
    "Delete Actors" in the undo history, and undoing those puts the actors into the level. Cancelling removes the entry
    without undoing anything (UTransBuffer::Cancel), so the assets keep what was built. Returns the transaction index:
    0 = ours, above 0 = inside somebody else's, -1 = no undo buffer (a commandlet)."""
    try:
        return int(unreal.SystemLibrary.begin_transaction("VFXTool", unreal.Text(title), None))
    except Exception:
        return -1


def end_hidden_edit(index):
    try:
        if index == 0:
            unreal.SystemLibrary.cancel_transaction(0)
        elif index > 0:  # a transaction cannot be cancelled in part: the outer one keeps the entries
            unreal.SystemLibrary.end_transaction()
    except Exception as e:
        warn("could not close the undo transaction: %s" % e)


def reload_saved_asset(obj):
    """Read an asset's package back from disk, dropping what this run did to it. True when the saved version is back.
    It never asks (ASSUME_POSITIVE also reloads a modified package) and refuses a package that was never saved.
    The engine clears the undo history when it reloads a package."""
    try:
        mode = unreal.ReloadPackagesInteractionMode.ASSUME_POSITIVE
        result = unreal.EditorLoadingAndSavingUtils.reload_packages([obj.get_outermost()], mode)
        return bool(result[0] if isinstance(result, (tuple, list)) else result)
    except Exception as e:
        warn("could not read %s back from disk: %s" % (obj.get_name(), e))
        return False


def create_level_sequence(meta, dest, assets, record):
    """LS_<effect>: the effect on the preview's timeline, to scrub in Sequencer (docs/spec/28-timeline.md section 6).
    record gets "sequence", "sequence_skipped" (layers it cannot show, with the reason), "sequence_notes", "sequence_steps".
    An existing LS_ is rebuilt in place; when that fails its saved version is read back, so it is never left empty."""
    t = meta["timeline"]
    name = "LS_" + t["effect"]
    path = dest + "/" + name
    info = record["sequence"] = {"asset": path, "status": "failed", "message": ""}
    record["sequence_skipped"], record["sequence_notes"] = [], []
    w = SequenceWriter(None, t)
    w.temporary(unreal.StaticMeshActor)  # before anything is created or emptied: stops here when the editor cannot place actors now
    seq = existing_asset(path, unreal.LevelSequence)
    existed = seq is not None
    if seq is None:
        seq = asset_tools().create_asset(name, dest, unreal.LevelSequence, unreal.LevelSequenceFactoryNew())
    if seq is None:
        raise RuntimeError("could not create " + path)
    w.seq = seq
    failure = None
    undo = begin_hidden_edit("VFXTool: build " + name)
    try:
        fill_level_sequence(w, existed, meta, dest, assets, record)
    except Exception as e:
        failure = e
    end_hidden_edit(undo)
    if failure is None:
        return
    if not existed:
        state = "the new %s is unfinished and was not saved; the next import builds it again" % name
    elif reload_saved_asset(seq):
        info["restored"] = True
        state = "the saved %s was read back from disk, so it is as it was before this import" % name
    else:
        state = ("%s is left half rebuilt in the editor and was NOT saved: do not save it. Asset Actions > Reload, or closing the "
                 "editor without saving it, brings the old one back" % name)
    raise RuntimeError("%s; %s" % (failure, state))


def fill_level_sequence(w, existed, meta, dest, assets, record):
    """The content of LS_<effect>; create_level_sequence handles the asset, the undo history and a failure."""
    t = meta["timeline"]
    effect = t["effect"]
    name = "LS_" + effect
    path = dest + "/" + name
    seq, info, skipped, notes = w.seq, record["sequence"], record["sequence_skipped"], record["sequence_notes"]

    def skip(layer, reason):
        skipped.append({"layer": layer["name"], "type": layer.get("type", ""), "reason": reason})
        log("%s: layer %s is not shown: %s" % (name, layer["name"], reason))

    if existed:
        w.clear()
        notes.append("%s was rebuilt in place: tracks added to it by hand are gone (work in a duplicate, or a master sequence that uses it as a subsequence)" % name)
    w.setup()

    marks = [m for m in t.get("markers", []) if m.get("in_range", True)]
    for m in marks:
        w.mark(m)
    info["markers"] = [m["name"] for m in marks]
    for m in t.get("markers", []):
        if m not in marks:
            notes.append("marker %s (frame %s) is outside the sequence" % (m["name"], m["frame"]))

    camera = None
    if "camera" in t:
        try:
            camera = add_sequence_camera(w, t["camera"])
        except Exception as e:
            skip({"name": "PreviewCamera", "type": "camera"}, "error: %s" % e)
    else:
        notes.append(t.get("camera_note", "no camera"))

    # An assembled Niagara system holds every layer, so the layer actors stay in the sequence switched off.
    ns_path = dest + "/NS_" + effect
    niagara = False
    if unreal.EditorAssetLibrary.does_asset_exist(ns_path) and hasattr(unreal, "MovieSceneNiagaraSystemTrack"):
        try:
            add_sequence_niagara(w, unreal.load_asset(ns_path), "NS_" + effect)
            niagara = True
            notes.append("NS_%s is played with Desired Age; the mesh, sprite and ribbon actors are in the sequence switched off (their Spawn section "
                         "is inactive) so nothing shows twice. Decals and lights stay on: switch them off if the Niagara system has them" % effect)
        except Exception as e:
            notes.append("NS_%s could not be added: %s" % (effect, e))
            warn("%s: NS_%s could not be added: %s" % (name, effect, e))

    flipbook_of = {}  # flipbook layers replaced by their Heterogeneous Volume
    layer_notes = {}  # what the exporter says about a layer -> the layers
    for layer in t["layers"]:
        a = layer["actor"]
        if a["kind"] != "volume":
            continue
        if a["asset"] not in assets:
            why = "its Sparse Volume Texture %s was not imported (OpenVDB needs a Windows or Linux editor)" % a["asset"]
            skip(layer, why + ("; the flipbook layer %s stands in for it" % a["flipbook_layer"] if a.get("flipbook_layer") else ""))
            continue
        try:
            add_sequence_volume(w, layer, dest, assets)
            if a.get("flipbook_layer"):
                flipbook_of[a["flipbook_layer"]] = layer["name"]
        except Exception as e:
            skip(layer, "error: %s" % e)
    for layer in t["layers"]:
        a = layer["actor"]
        if a["kind"] == "volume":
            continue
        if a["kind"] == "none":
            skip(layer, "no actor of its own: NS_%s plays it if the system has its emitter" % effect if niagara else a["reason"])
        elif layer["name"] in flipbook_of:
            skip(layer, "the Heterogeneous Volume of layer %s is used instead" % flipbook_of[layer["name"]])
        else:
            try:
                add_sequence_layer(w, layer, dest, assets, a["kind"] == "decal" or not niagara)
                for note in a.get("notes", []):
                    layer_notes.setdefault(note, []).append(layer["name"])
            except Exception as e:
                skip(layer, "error: %s" % e)
    notes.extend("%s: %s" % (", ".join(names), note) for note, names in sorted(layer_notes.items()))
    for light in t.get("lights", []):
        try:
            add_sequence_light(w, light)
            if light.get("environment"):
                notes.append("%s is the preview's sun; it is switched off (activate its Spawn section to light an empty level)" % light["name"])
        except Exception as e:
            skip(light, "error: %s" % e)
    errors = [k["reason"][7:] for k in skipped if k["reason"].startswith("error: ")]
    if w.count == 0 and errors:
        raise RuntimeError("no actor could be added to the sequence (%s)" % errors[0])

    impact_tracks = globals().get("add_impact_tracks")
    if meta.get("impact") and impact_tracks is not None:
        try:
            impact_tracks(seq, camera, meta, dest, assets, record)
        except Exception as e:
            notes.append("impact tracks failed: %s" % e)
            warn("%s: impact tracks failed: %s" % (name, e))

    table = os.path.join(SCRIPT_DIR, os.path.dirname(record.get("path", "")), "FX_%s_Markers.csv" % effect)
    if marks and os.path.isfile(table):
        try:
            import_marker_table(effect, dest, table)
            info["marker_table"] = "%s/CT_%s_Markers" % (dest, effect)
        except Exception as e:
            notes.append("marker table CT_%s_Markers failed: %s" % (effect, e))
            warn("marker table for %s failed: %s" % (effect, e))

    save_asset(seq)
    try:  # redraw it if it is open in Sequencer
        editor = unreal.LevelSequenceEditorBlueprintLibrary
        if editor.get_current_level_sequence() == seq:
            editor.refresh_current_level_sequence()
    except Exception:
        pass
    info.update({"status": "updated" if existed else "created", "frames": t["frame_range"], "bindings": w.count})
    impact = meta.get("impact") or {}
    steps = record["sequence_steps"] = [
        "Open %s in Sequencer%s and scrub; frame numbers are the tool's" % (
            path, ", turn on the camera cut's camera icon to see the preview's framing," if camera is not None else ""),
        "In gameplay: Level Sequence Player > Play, Play To (Marked Frame) or Set Playback Position%s" % (
            (" with a marker's name; or Evaluate Curve Table Row on CT_%s_Markers (In XY 0) = seconds from the start, rows: %s" % (
                effect, ", ".join(m.get("table_row", m["name"]) for m in marks))) if "marker_table" in info
            else " with a marker's name" if marks else ""),
    ]
    if camera is not None:
        steps.append("Playing it takes the player's view: the Camera Cuts track switches to PreviewCamera. To keep the game camera turn on "
                     "Disable Camera Cuts in the Playback settings of the Level Sequence Actor (or of Create Level Sequence Player)" +
                     ("; the shake and lens punch of the sequence are on PreviewCamera and are then not seen: start %s on the game camera instead"
                      % impact["camera_shake"]["name"] if impact.get("camera_shake") else ""))
    steps.append("The actors are keyed where the preview had them, in world space. To play the effect somewhere else: on the Level Sequence Actor "
                 "turn on Override Instance Data and set Transform Origin Actor (or Transform Origin) in its Default Instance Data")
    if "collection" in impact:
        centers = [list(c)[:3] for c in (impact.get("samples") or {}).get("center_ue_cm", [])]
        steps.append("%s Center (the middle of the blur, the colour fringes and the speed lines) is a world position that the Transform Origin does "
                     "not move: set it to the hit's place with Set Vector Parameter Value%s" % (
                         impact["collection"]["name"], " after deleting the Center keys of the %s track (they would overwrite it every frame)"
                         % impact["collection"]["name"] if any(c != centers[0] for c in centers) else ""))
    log("%s %s: %d actor(s), %d marker(s), %d layer(s) not shown" % (name, info["status"], w.count, len(marks), len(skipped)))
    for line in steps + notes:
        log("  " + line)


)PY";

const char* kScriptMain = R"PY(# ----------------------------------------------------------------------------- main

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


def play_session_running():
    """True during Play In Editor / Simulate. The editor's asset functions then answer "no such asset" for everything, so
    the import would create its assets over the existing ones (an Overwrite dialog, or worse). A commandlet has no play
    session. The play world is asked for, not LevelEditorSubsystem.is_in_play_in_editor: in a commandlet of UE 5.8 that
    function reads a null pointer and the editor stops (nothing a try can catch)."""
    try:
        sub = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
        return sub is not None and sub.get_game_world() is not None
    except Exception:
        return False


def run_import(result):
    if play_session_running():
        raise RuntimeError("a Play In Editor session is running: stop it (Esc or the Stop button) and run this script again; nothing was imported")
    manifest = load_manifest()
    dest = os.environ.get("VFXTOOL_UE_PATH") or manifest.get("ue_content_path") or "/Game/VFX/Generated"
    dest = dest.rstrip("/")
    result["destination"] = dest
    result["engine"] = engine_version()
    files = manifest.get("files", [])
    log("importing %d file(s) from %s into %s" % (len(files), SCRIPT_DIR, dest))

    textures = {}
    assets = {}  # imported assets by name (T_..., SM_...), for the effect materials
    flipbooks = {}  # flipbook meta by texture name, for the effect materials (emissive_scale, premultiplied)
    order = {"texture": 0, "flipbook": 0, "mesh": 1, "vector_field": 2, "sparse_volume": 2, "point_cache": 3, "vat": 4, "data": 5, "effect": 6}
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
                if kind == "flipbook":
                    flipbooks[meta.get("name") or os.path.splitext(os.path.basename(rel))[0]] = meta
                    quality, notes = flipbook_quality(meta)
                    if quality:
                        record["flipbook_quality"] = quality
                    if notes:
                        record["notes"] = notes
                        for note in notes:
                            log("%s: %s" % (rel, note))
                if kind == "flipbook" and not wants_sprite_material(meta):
                    record["material"] = ""
                    record["message"] = "no sprite material: not a colour (sRGB) flipbook; build a material for this data"
                    log("no material created for %s (not a colour flipbook: srgb=%s, role=%s)"
                        % (rel, bool(meta.get("srgb", True)), meta.get("role", "color")))
                elif kind == "flipbook":
                    target = meta.get("material_target") or "particles"
                    if target in ("particles", "both"):
                        try:
                            mat, settings = create_flipbook_material(textures[rel], dest, meta)
                            record["material"] = dest + "/" + mat.get_name()
                            record["material_settings"] = settings
                        except Exception as e:
                            record["material"] = ""
                            record["message"] = "material %s failed: %s" % (flipbook_material_name(meta), e)
                            warn("material for %s failed: %s" % (rel, e))
                    plan = meta.get("standalone_material")
                    if plan:
                        create_standalone_flipbook_material(plan, textures[rel], dest, assets, meta, record)
            elif kind == "mesh":
                asset = import_mesh(path, dest, meta)
            elif kind == "vector_field":
                asset = import_vector_field(path, dest, meta)
            elif kind == "point_cache":
                asset = import_point_cache(path, dest, meta)
                if asset is None:
                    skip_reason = "Houdini Niagara plugin not enabled"
            elif kind == "sparse_volume":
                asset, skip_reason = import_sparse_volume(path, dest, meta, record, assets)
            elif kind == "effect":
                import_impact(meta, dest, assets, record)  # first: the Level Sequence uses PP_ and MPC_
                import_effect(meta, dest, assets, record, flipbooks)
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
            if asset is not None:
                assets[meta.get("name") or os.path.splitext(os.path.basename(rel))[0]] = asset
                if meta.get("node"):
                    assets["node:%s:%s" % (meta.get("node"), meta.get("role") or "")] = asset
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

// ------------------------------------------------------------------ effect material plans
// One plan per out.effect layer (docs/spec/19-effect-preview.md §5.3): the material settings, the
// expression nodes with their properties, the links and the material outputs, all named as the UE 5.8
// editor Python API exposes them (class names from Engine/Source/Runtime/Engine/Public/Materials,
// snake_case properties, input pins as UMaterialGraphNode::GetShortenPinName gives them: Coordinates
// -> "UVs", Input -> "" (first input), DepthFade input 0 -> "Opacity"). The import script executes the
// plans generically (create_effect_material), so what it builds can be inspected and tested here.
class MaterialPlan {
public:
    json nodes = json::array(), links = json::array(), outputs = json::array();
    int column = 0;

    std::string node(const std::string& cls, json props = json::object(), int x = 0, int y = 0) {
        const std::string id = "n" + std::to_string(nodes.size());
        json n = {{"id", id}, {"class", cls}, {"x", x}, {"y", y}, {"props", std::move(props)}};
        nodes.push_back(std::move(n));
        return id;
    }
    void texture(const std::string& id, const json& ref) {
        for (json& n : nodes)
            if (n["id"] == id) n["texture"] = ref;
    }
    void link(const std::string& from, const std::string& out, const std::string& to, const std::string& in) {
        links.push_back({{"from", from}, {"out", out}, {"to", to}, {"in", in}});
    }
    void output(const std::string& from, const std::string& out, const std::string& property) {
        outputs.push_back({{"from", from}, {"out", out}, {"property", property}});
    }
    // Small helpers for the arithmetic expressions. Each returns the id of the new node.
    std::string binary(const char* cls, const std::string& a, const std::string& aOut, const std::string& b, const std::string& bOut, int x, int y) {
        const std::string id = node(cls, json::object(), x, y);
        link(a, aOut, id, "A");
        link(b, bOut, id, "B");
        return id;
    }
    std::string binaryConst(const char* cls, const std::string& a, const std::string& aOut, float constB, int x, int y) {
        const std::string id = node(cls, {{"const_b", constB}}, x, y);
        link(a, aOut, id, "A");
        return id;
    }
    std::string unary(const char* cls, const std::string& in, const std::string& inOut, int x, int y) {
        const std::string id = node(cls, json::object(), x, y);
        link(in, inOut, id, "");
        return id;
    }
    std::string scalar(const std::string& name, float v, int x, int y) {
        return node("MaterialExpressionScalarParameter", {{"parameter_name", name}, {"default_value", v}}, x, y);
    }
    std::string vector(const std::string& name, const json& rgba, int x, int y) {
        return node("MaterialExpressionVectorParameter", {{"parameter_name", name}, {"default_value", json{{"linear_color", rgba}}}}, x, y);
    }
};

json enumRef(const char* enumName, std::initializer_list<const char*> members) {
    json m = json::array();
    for (const char* s : members) m.push_back(s);
    return {{"enum", enumName}, {"members", m}};
}

float jf(const json& j, const char* key, float def) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number()) return def;
    return j[key].get<float>();
}
json jv(const json& j, const char* key, json def) { return j.is_object() && j.contains(key) ? j[key] : def; }

// Texture reference the script resolves to an imported asset: by asset name, else by (out node, role).
json textureRef(const json& ref) {
    json r = json::object();
    r["asset"] = ref.value("asset", std::string());
    r["out_node"] = ref.value("out_node", std::string());
    r["role"] = ref.value("role", std::string());
    r["exported"] = ref.value("exported", false);
    return r;
}

// Erosion mask of `e` (the material's "erosion" object) on the sample `s`.R against the threshold node `th`:
// SmoothStep(th, th + ErosionSoftness, R), or Step(Y = th, X = R) when softness is 0, which is the preview's
// e >= th (docs/spec/25-toon.md REQ-TOON-041; SmoothStep(th, th) would divide by zero in HLSL).
// `sOut` is the output of `s` that holds the erosion value ("R" of the sample; "" for a flowed Lerp, docs/spec/27 §5.2).
std::string erosionMaskNode(MaterialPlan& p, const json& e, const std::string& s, const std::string& th, json& features,
                            const std::string& sOut = "R") {
    const float softness = jf(e, "softness", 0.1f);
    if (softness == 0.0f) {
        const std::string st = p.node("MaterialExpressionStep", json::object(), -700, 1400);
        p.link(th, "", st, "Y");
        p.link(s, sOut, st, "X");
        features.push_back("erosion_hard");
        return st;
    }
    const std::string soft = p.scalar("ErosionSoftness", softness, -1000, 1750);
    const std::string thMax = p.binary("MaterialExpressionAdd", th, "", soft, "", -850, 1700);
    const std::string ss = p.node("MaterialExpressionSmoothStep", json::object(), -700, 1400);
    p.link(th, "", ss, "Min");
    p.link(thMax, "", ss, "Max");
    p.link(s, sOut, ss, "Value");
    return ss;
}

// Edge band (before gating) for edge width node `width`: soft = 1 - saturate((R - th) / EdgeWidth); hard
// (edge_mode "hard", toon dissolve) = 1 - Step(Y = th + EdgeWidth, X = R), a solid band R < th + EdgeWidth.
std::string erosionBandNode(MaterialPlan& p, const json& e, const std::string& s, const std::string& th, const std::string& width,
                            json& features, const std::string& sOut = "R") {
    if (e.is_object() && e.value("edge_mode", std::string()) == "hard") {
        const std::string top = p.binary("MaterialExpressionAdd", th, "", width, "", -550, 1500);
        const std::string st = p.node("MaterialExpressionStep", json::object(), -400, 1500);
        p.link(top, "", st, "Y");
        p.link(s, sOut, st, "X");
        features.push_back("erosion_edge_hard");
        return p.unary("MaterialExpressionOneMinus", st, "", -100, 1500);
    }
    const std::string diff = p.binary("MaterialExpressionSubtract", s, sOut, th, "", -550, 1500);
    const std::string q = p.binary("MaterialExpressionDivide", diff, "", width, "", -400, 1500);
    const std::string sat = p.unary("MaterialExpressionSaturate", q, "", -250, 1500);
    return p.unary("MaterialExpressionOneMinus", sat, "", -100, 1500);
}

// UV chain: TextureCoordinate (tiling) [+ UVOffset (static offset)] -> Panner (scroll) [+ distortion].
// `clock` (a node) replaces the Panner's world time. Returns {node, output}.
std::pair<std::string, std::string> uvChain(MaterialPlan& p, const json& scale, const json& scroll, int y,
                                            const std::pair<std::string, std::string>& distortion, const json& offset = json(),
                                            const std::string& clock = {}) {
    const float su = scale.is_array() && scale.size() >= 2 ? scale[0].get<float>() : 1.0f;
    const float sv = scale.is_array() && scale.size() >= 2 ? scale[1].get<float>() : 1.0f;
    const float pu = scroll.is_array() && scroll.size() >= 2 ? scroll[0].get<float>() : 0.0f;
    const float pv = scroll.is_array() && scroll.size() >= 2 ? scroll[1].get<float>() : 0.0f;
    std::string cur = p.node("MaterialExpressionTextureCoordinate", {{"coordinate_index", 0}, {"u_tiling", su}, {"v_tiling", sv}}, -1800, y);
    std::string out;
    const float ou = offset.is_array() && offset.size() >= 2 && offset[0].is_number() ? offset[0].get<float>() : 0.0f;
    const float ov = offset.is_array() && offset.size() >= 2 && offset[1].is_number() ? offset[1].get<float>() : 0.0f;
    if (ou != 0.0f || ov != 0.0f) {
        // uv * uv_scale + uv_offset, as the preview samples (docs/spec/19 §4.4); a parameter so instances can move it.
        const std::string off = p.vector("UVOffset", json::array({ou, ov, 0, 0}), -1800, y + 120);
        const std::string rg = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", false}, {"a", false}}, -1700, y + 120);
        p.link(off, "", rg, "");
        cur = p.binary("MaterialExpressionAdd", cur, "", rg, "", -1700, y);
    }
    if (pu != 0.0f || pv != 0.0f) {
        const std::string pan = p.node("MaterialExpressionPanner", {{"speed_x", pu}, {"speed_y", pv}}, -1600, y);
        p.link(cur, "", pan, "Coordinate");
        if (!clock.empty()) p.link(clock, "", pan, "Time");
        cur = pan;
    }
    if (!distortion.first.empty()) cur = p.binary("MaterialExpressionAdd", cur, out, distortion.first, distortion.second, -1400, y);
    return {cur, out};
}

// Exported textures by asset name (meta.name), for what the effect plans need to know about them.
using TextureMetaMap = std::map<std::string, json>;

// Particle-free ("standalone") materials (docs/spec/19-effect-preview.md §5.4): the playback position comes
// from the material's own clock (Time - StartTime, Loop, EffectTime override) instead of the Niagara particle,
// so the material works on a static mesh or a plane. Effect layers read their over-life curves (particle
// colour, erosion threshold, flipbook frame, scale) from a small curves texture written by out.effect.
struct StandaloneSpec {
    json curves;              // texture ref of the curves texture (out.effect layers); null for out.flipbook
    int samples = 1;          // width of the curves texture
    float effectDuration = 1, layerStart = 0, layerDuration = 1;
    int frames = 0;           // out.flipbook: frame = life x frames (no curves texture)
    int cells = 0;            // cells the frame index wraps at (0 = columns x rows)
    bool scale = false;       // World Position Offset from the scale curve (row 1 B)
    bool sequence = false;    // out.effect timeline = sequence: LayerAge, CurveScale and UV scroll on the effect clock (docs/spec/28 §5.1)
};

struct Timeline {
    std::string life, visible, lut0, lut1; // lut0 = particle colour RGBA, lut1 = (erosion threshold, frame, scale, 1)
    std::pair<std::string, std::string> frame;
    std::string age; // te - LayerStart: seconds since the layer start (the flow-map clock, docs/spec/27 §5.2)
    std::string scrollClock; // Time of the UV Panners ("" = world time)
};

Timeline standaloneTimeline(MaterialPlan& p, const StandaloneSpec& sa) {
    const int x = -3400, y = -900;
    Timeline t;
    const std::string time = p.node("MaterialExpressionTime", json::object(), x, y);
    const std::string start = p.scalar("StartTime", 0.0f, x, y + 120);
    const std::string rel = p.binary("MaterialExpressionSubtract", time, "", start, "", x + 160, y);
    const std::string dur = p.scalar("EffectDuration", std::max(1e-3f, sa.effectDuration), x, y + 240);
    const std::string norm = p.binary("MaterialExpressionDivide", rel, "", dur, "", x + 320, y);
    const std::string frac = p.unary("MaterialExpressionFrac", norm, "", x + 480, y);
    const std::string looped = p.binary("MaterialExpressionMultiply", frac, "", dur, "", x + 640, y);
    const std::string loop = p.scalar("Loop", 1.0f, x, y + 360);
    const std::string autoT = p.node("MaterialExpressionLinearInterpolate", json::object(), x + 800, y);
    p.link(rel, "", autoT, "A");
    p.link(looped, "", autoT, "B");
    p.link(loop, "", autoT, "Alpha");
    // EffectTime >= 0 replaces the clock (Sequencer / Blueprint scrubbing).
    const std::string ovr = p.scalar("EffectTime", -1.0f, x, y + 480);
    const std::string useOvr = p.node("MaterialExpressionStep", {{"const_y", 0.0f}}, x + 640, y + 480);
    p.link(ovr, "", useOvr, "X");
    const std::string te = p.node("MaterialExpressionLinearInterpolate", json::object(), x + 960, y);
    p.link(autoT, "", te, "A");
    p.link(ovr, "", te, "B");
    p.link(useOvr, "", te, "Alpha");
    const std::string ls = p.scalar("LayerStart", sa.layerStart, x + 960, y + 120);
    const std::string tl = p.binary("MaterialExpressionSubtract", te, "", ls, "", x + 1120, y);
    t.age = tl;
    if (sa.sequence) {
        // LayerAge >= 0 replaces the layer's age: the Level Sequence keys the preview's, which follows fx.timeshift and hit stops.
        const std::string la = p.scalar("LayerAge", -1.0f, x + 960, y - 240);
        const std::string use = p.node("MaterialExpressionStep", {{"const_y", 0.0f}}, x + 1120, y - 240);
        p.link(la, "", use, "X");
        t.age = p.node("MaterialExpressionLinearInterpolate", json::object(), x + 1280, y - 240);
        p.link(tl, "", t.age, "A");
        p.link(la, "", t.age, "B");
        p.link(use, "", t.age, "Alpha");
        t.scrollClock = t.age;
    }
    const std::string ld = p.scalar("LayerDuration", std::max(1e-3f, sa.layerDuration), x + 1120, y + 120);
    const std::string life = p.binary("MaterialExpressionDivide", tl, "", ld, "", x + 1280, y);
    // Visible while 0 <= life <= 1.
    const std::string in0 = p.node("MaterialExpressionStep", {{"const_y", 0.0f}}, x + 1440, y + 120);
    p.link(life, "", in0, "X");
    const std::string rest = p.unary("MaterialExpressionOneMinus", life, "", x + 1440, y + 240);
    const std::string in1 = p.node("MaterialExpressionStep", {{"const_y", 0.0f}}, x + 1600, y + 240);
    p.link(rest, "", in1, "X");
    t.visible = p.binary("MaterialExpressionMultiply", in0, "", in1, "", x + 1760, y + 120);
    t.life = p.unary("MaterialExpressionSaturate", life, "", x + 1440, y);
    if (!sa.curves.is_null()) {
        // Texel centres: u = life x (w - 1) / w + 0.5 / w; row 0 at v = 0.25, row 1 at v = 0.75.
        const float w = (float)std::max(1, sa.samples);
        const std::string u0 = p.binaryConst("MaterialExpressionMultiply", t.life, "", (w - 1.0f) / w, x + 1600, y);
        const std::string u = p.binaryConst("MaterialExpressionAdd", u0, "", 0.5f / w, x + 1760, y);
        auto row = [&](float v, int yy) {
            const std::string c = p.node("MaterialExpressionConstant", {{"r", v}}, x + 1760, yy + 100);
            const std::string uv = p.node("MaterialExpressionAppendVector", json::object(), x + 1920, yy);
            p.link(u, "", uv, "A");
            p.link(c, "", uv, "B");
            const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "CurvesTex"}}, x + 2080, yy);
            p.texture(s, sa.curves);
            p.link(uv, "", s, "UVs");
            return s;
        };
        t.lut0 = row(0.25f, y - 300);
        t.lut1 = row(0.75f, y + 600);
        t.frame = {t.lut1, "G"};
    } else if (sa.frames > 0) {
        const float n = (float)sa.frames;
        const std::string f = p.binaryConst("MaterialExpressionMultiply", t.life, "", n, x + 1600, y);
        const std::string last = p.node("MaterialExpressionMin", {{"const_b", n - 1.0f}}, x + 1760, y + 120);
        p.link(f, "", last, "A");
        const std::string fr = p.node("MaterialExpressionLinearInterpolate", json::object(), x + 1920, y);
        p.link(last, "", fr, "A"); // one-shot: hold the last cell
        p.link(f, "", fr, "B");    // looping: life 1 wraps to cell 0
        p.link(loop, "", fr, "Alpha");
        t.frame = {fr, ""};
    }
    return t;
}

// Atlas UVs of the two cells a flipbook frame blends (same rule as the preview, docs/spec/19 §4.3:
// i0 = floor(f) mod n, i1 = i0 + 1 mod n, blend = frac(f)), optionally offset by the distortion in cell UV.
struct CellUvs {
    std::pair<std::string, std::string> a, b, blend;
};
CellUvs standaloneCells(MaterialPlan& p, const std::pair<std::string, std::string>& frame, int cols, int rows, int n,
                        const std::pair<std::string, std::string>& dist, int y) {
    const int x = -2600;
    const float nf = (float)std::max(1, n);
    const std::string f0 = p.unary("MaterialExpressionFloor", frame.first, frame.second, x, y);
    CellUvs c;
    c.blend = {p.unary("MaterialExpressionFrac", frame.first, frame.second, x, y + 100), ""};
    std::string local = p.node("MaterialExpressionTextureCoordinate", {{"coordinate_index", 0}}, x, y + 200);
    if (!dist.first.empty()) local = p.binary("MaterialExpressionAdd", local, "", dist.first, dist.second, x + 150, y + 200);
    const std::string grid = p.node("MaterialExpressionConstant2Vector", {{"r", (float)cols}, {"g", (float)rows}}, x, y + 300);
    auto cell = [&](bool next, int yy) {
        std::string g = next ? p.binaryConst("MaterialExpressionAdd", f0, "", 1.0f, x + 150, yy) : f0;
        const std::string d = p.binaryConst("MaterialExpressionDivide", g, "", nf, x + 300, yy);
        const std::string fr = p.unary("MaterialExpressionFrac", d, "", x + 450, yy);
        const std::string m = p.binaryConst("MaterialExpressionMultiply", fr, "", nf, x + 600, yy);
        const std::string i = p.unary("MaterialExpressionRound", m, "", x + 750, yy);
        const std::string cd = p.binaryConst("MaterialExpressionDivide", i, "", (float)cols, x + 900, yy);
        const std::string cf = p.unary("MaterialExpressionFrac", cd, "", x + 1050, yy);
        const std::string cm = p.binaryConst("MaterialExpressionMultiply", cf, "", (float)cols, x + 1200, yy);
        const std::string col = p.unary("MaterialExpressionRound", cm, "", x + 1350, yy);
        const std::string ih = p.binaryConst("MaterialExpressionAdd", i, "", 0.5f, x + 900, yy + 80);
        const std::string rd = p.binaryConst("MaterialExpressionDivide", ih, "", (float)cols, x + 1050, yy + 80);
        const std::string row = p.unary("MaterialExpressionFloor", rd, "", x + 1200, yy + 80);
        const std::string cr = p.node("MaterialExpressionAppendVector", json::object(), x + 1500, yy);
        p.link(col, "", cr, "A");
        p.link(row, "", cr, "B");
        const std::string sum = p.binary("MaterialExpressionAdd", local, "", cr, "", x + 1650, yy);
        return std::make_pair(p.binary("MaterialExpressionDivide", sum, "", grid, "", x + 1800, yy), std::string());
    };
    c.a = cell(false, y + 400);
    c.b = cell(true, y + 600);
    return c;
}

// Two-phase flow map (docs/spec/27-flowmap.md §5.2), the preview's formula (§4): F = (FlowTex.RG - 0.5) x 2 x
// FlowStrength, c = clock / FlowPeriod [+ FlowTex.B x FlowPhaseNoise], p0 = frac(c), p1 = frac(c + 0.5),
// w = |2 p0 - 1|. The clock is world Time for particle materials and the effect clock (te - LayerStart) for
// standalone ones. A target texture is sampled at uv' - o0 and uv' - o1 and the two are blended by w.
struct FlowNodes {
    std::string o0, o1, w; // offsets F p0 and F p1, blend weight
};
FlowNodes flowSetup(MaterialPlan& p, const json& flow, const json& ref, const TextureMetaMap& textures, const Timeline* standalone,
                    json& features, json& notes) {
    const int x = -3000, y = 2600;
    FlowNodes r;
    const std::string clock = standalone ? standalone->age : p.node("MaterialExpressionTime", json::object(), x, y);
    const std::string period = p.scalar("FlowPeriod", std::max(0.01f, jf(flow, "period_s", 1.0f)), x, y + 120);
    const std::string periodSafe = p.binaryConst("MaterialExpressionMax", period, "", 0.001f, x + 150, y + 120);
    const std::string cycles = p.binary("MaterialExpressionDivide", clock, "", periodSafe, "", x + 300, y);
    auto uv = uvChain(p, jv(flow, "uv_scale", json()), jv(flow, "uv_scroll", json()), y + 300, {}, json(), standalone ? standalone->scrollClock : std::string());
    const std::string ft = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "FlowTex"}}, x + 300, y + 300);
    p.texture(ft, textureRef(ref));
    p.link(uv.first, uv.second, ft, "UVs");
    const std::string rg = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", false}, {"a", false}}, x + 500, y + 300);
    p.link(ft, "RGB", rg, "");
    const std::string centred = p.binaryConst("MaterialExpressionSubtract", rg, "", 0.5f, x + 650, y + 300);
    const std::string strength = p.scalar("FlowStrength", jf(flow, "strength", 0.15f), x + 650, y + 420);
    const std::string twice = p.binaryConst("MaterialExpressionMultiply", strength, "", 2.0f, x + 800, y + 420);
    const std::string F = p.binary("MaterialExpressionMultiply", centred, "", twice, "", x + 950, y + 300);
    std::string c = cycles;
    const float noise = jf(flow, "phase_noise", 0.0f);
    if (noise != 0.0f) {
        const std::string pn = p.scalar("FlowPhaseNoise", noise, x + 500, y + 520);
        const std::string nb = p.binary("MaterialExpressionMultiply", ft, "B", pn, "", x + 650, y + 520);
        c = p.binary("MaterialExpressionAdd", cycles, "", nb, "", x + 800, y);
        features.push_back("flow_phase_noise");
    }
    const std::string p0 = p.unary("MaterialExpressionFrac", c, "", x + 950, y);
    const std::string half = p.binaryConst("MaterialExpressionAdd", c, "", 0.5f, x + 950, y + 100);
    const std::string p1 = p.unary("MaterialExpressionFrac", half, "", x + 1100, y + 100);
    const std::string twoP0 = p.binaryConst("MaterialExpressionMultiply", p0, "", 2.0f, x + 1100, y);
    const std::string centP0 = p.binaryConst("MaterialExpressionSubtract", twoP0, "", 1.0f, x + 1250, y);
    r.w = p.unary("MaterialExpressionAbs", centP0, "", x + 1400, y);
    r.o0 = p.binary("MaterialExpressionMultiply", F, "", p0, "", x + 1250, y + 300);
    r.o1 = p.binary("MaterialExpressionMultiply", F, "", p1, "", x + 1250, y + 400);
    notes.push_back(standalone ? "flow map: the phase runs on the effect clock (te - LayerStart) / FlowPeriod, as in the preview; a looping effect "
                                 "jumps at the loop unless EffectDuration is a multiple of FlowPeriod"
                               : "flow map: the phase runs on world Time / FlowPeriod (the preview starts it at the layer start: the same "
                                 "motion with a different phase)");
    // Texture settings that break the RG decode (docs/spec/27 §5.3).
    const std::string asset = ref.value("asset", std::string());
    const auto it = textures.find(asset);
    if (it != textures.end() && it->second.is_object()) {
        const json& m = it->second;
        const std::string comp = m.value("compression", std::string("default"));
        if (m.value("srgb", false)) notes.push_back("flow texture " + asset + " is sRGB: export it with srgb false (role flow) so RG decodes linearly");
        if (comp == "normalmap" || comp == "grayscale" || comp == "alpha")
            notes.push_back("flow texture " + asset + " has compression " + comp + ", which breaks the RG decode (sampler type Normal / Grayscale / "
                            "Alpha): use compression bc7");
        else if (comp == "default" || comp == "masks")
            notes.push_back("flow texture " + asset + " has compression " + comp + ": BC1 quantises RG (a still area drifts); prefer compression "
                            "bc7 or vector_displacement");
        if (m.value("address", std::string("wrap")) == "clamp")
            notes.push_back("flow texture " + asset + " has address clamp but the preview wraps the flow lookup: use address wrap");
        if (m.contains("channels") && m["channels"].is_number() && m["channels"].get<int>() < 3)
            notes.push_back("flow texture " + asset + " is written with " + std::to_string(m["channels"].get<int>()) +
                            " channel(s): the flow needs RG (and B for the phase noise); export channels rgb");
    }
    return r;
}

json effectMaterialPlan(const json& layer, const TextureMetaMap& textures = {}, const StandaloneSpec* sa = nullptr) {
    const json mat = jv(layer, "material", json::object());
    const json tex = jv(layer, "textures", json::object());
    const std::string type = layer.value("type", std::string("sprite"));
    const bool meshLike = layer.value("kind", std::string("sprites")) == "mesh";
    const bool ribbon = layer.value("kind", std::string()) == "ribbons"; // fx.ribbon / fx.beam (docs/spec/23-ribbons.md §5)
    const std::string blend = mat.value("blend", std::string("alpha"));
    const bool lit = mat.value("lit", false);
    json features = json::array();
    json notes = json::array();
    MaterialPlan p;

    json plan = json::object();
    plan["name"] = mat.value("name", std::string("M_FX_Layer")) + (sa ? "_Standalone" : "");
    plan["target"] = sa ? "standalone" : "particles";
    plan["layer"] = layer.value("name", std::string());
    plan["blend_mode"] = blend == "additive"        ? enumRef("BlendMode", {"BLEND_ADDITIVE"})
                         : blend == "premultiplied" ? enumRef("BlendMode", {"BLEND_ALPHA_COMPOSITE", "BLEND_ALPHACOMPOSITE"})
                         : blend == "opaque"        ? enumRef("BlendMode", {"BLEND_MASKED"})
                                                    : enumRef("BlendMode", {"BLEND_TRANSLUCENT"});
    plan["shading_model"] = lit ? enumRef("MaterialShadingModel", {"MSM_DEFAULT_LIT"}) : enumRef("MaterialShadingModel", {"MSM_UNLIT"});
    json mprops = json::object();
    mprops["two_sided"] = mat.value("two_sided", true) || !meshLike;
    if (blend == "opaque") mprops["opacity_mask_clip_value"] = 0.5f;
    if (lit && blend != "opaque") mprops["translucency_lighting_mode"] = enumRef("TranslucencyLightingMode", {"TLM_SURFACE"});
    json usage = json::array();
    if (sa) {
        // A plain surface material: no particle usage flags, nothing that needs a particle.
    } else if (meshLike) {
        usage.push_back("used_with_niagara_mesh_particles");
        usage.push_back("used_with_mesh_particles");
    } else if (ribbon) {
        usage.push_back("used_with_niagara_ribbons");
        usage.push_back("used_with_beam_trails");
    } else {
        usage.push_back("used_with_niagara_sprites");
        usage.push_back("used_with_particle_sprites");
    }
    for (const json& u : usage) mprops[u.get<std::string>()] = true;
    Timeline tl;
    if (sa) {
        tl = standaloneTimeline(p, *sa);
        features.push_back("standalone");
    }

    // ---- distortion (shared by base and erosion UVs)
    std::pair<std::string, std::string> dist;
    const bool hasDist = mat.contains("distortion") && tex.contains("distortion");
    if (hasDist) {
        const json d = mat["distortion"];
        auto uv = uvChain(p, jv(d, "uv_scale", json()), jv(d, "uv_scroll", json()), 900, {}, json(), tl.scrollClock);
        const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "DistortionTex"}}, -1400, 900);
        p.texture(s, textureRef(tex["distortion"]));
        p.link(uv.first, uv.second, s, "UVs");
        const std::string rg = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", false}, {"a", false}}, -1200, 900);
        p.link(s, "RGB", rg, "");
        const std::string centred = p.binaryConst("MaterialExpressionSubtract", rg, "", 0.5f, -1050, 900);
        const std::string strength = p.scalar("DistortionStrength", jf(d, "strength", 0.05f), -1050, 1000);
        const std::string twice = p.binaryConst("MaterialExpressionMultiply", strength, "", 2.0f, -900, 1000);
        dist = {p.binary("MaterialExpressionMultiply", centred, "", twice, "", -900, 900), ""};
        features.push_back("distortion");
    }

    // ---- base colour / alpha
    std::string colN, colO, alphaN, alphaO;
    std::map<std::string, std::string> alphaSplit; // standalone blended samples: colour mask node -> its alpha mask node
    const bool hasTex = tex.contains("color");
    const int cols = mat.contains("subuv") ? mat["subuv"].value("columns", 1) : 1;
    const int rows = mat.contains("subuv") ? mat["subuv"].value("rows", 1) : 1;
    const bool flip = hasTex && cols * rows > 1;
    const bool hasMv = flip && mat.value("motion_vectors", false) && tex.contains("motion_vectors");
    const bool sixWay = mat.value("six_way", false) && tex.contains("sixway_positive") && tex.contains("sixway_negative");
    const int cellCount = sa && sa->cells > 0 ? sa->cells : cols * rows;
    // Flow map (docs/spec/27 §5.2): moves the single-image base and / or the erosion lookup. Its nodes exist only
    // when it is on, so plans without a flow map keep their node ids.
    const json flowJ = jv(mat, "flow", json());
    const bool hasFlow = flowJ.is_object() && tex.contains("flow");
    const bool flowBase = hasFlow && flowJ.value("base", false) && hasTex && !flip && !sixWay;
    const bool flowEro = hasFlow && flowJ.value("erosion", false) && mat.contains("erosion") && tex.contains("erosion");
    FlowNodes fl;
    if (flowBase || flowEro) fl = flowSetup(p, flowJ, tex["flow"], textures, sa ? &tl : nullptr, features, notes);
    // Standalone flipbook sample: cell A (and B, cross-faded by the frame's fraction when blending).
    // Returns the node; *rgbOut / *aOut receive the output names of its colour and alpha.
    auto flipSample = [&](const CellUvs& cu, const char* param, const json& ref, bool blend, int x, int y, std::string* rgbOut, std::string* aOut) {
        const std::string a = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", param}}, x, y);
        p.texture(a, textureRef(ref));
        p.link(cu.a.first, cu.a.second, a, "UVs");
        if (!blend) {
            if (rgbOut) *rgbOut = "RGB";
            if (aOut) *aOut = "A";
            return a;
        }
        const std::string b = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", param}}, x, y + 150);
        p.texture(b, textureRef(ref));
        p.link(cu.b.first, cu.b.second, b, "UVs");
        const std::string l = p.node("MaterialExpressionLinearInterpolate", json::object(), x + 200, y);
        p.link(a, "RGBA", l, "A");
        p.link(b, "RGBA", l, "B");
        p.link(cu.blend.first, cu.blend.second, l, "Alpha");
        // Callers that need colour and alpha separately mask the RGBA result.
        const std::string rgb = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", true}, {"a", false}}, x + 350, y);
        p.link(l, "", rgb, "");
        const std::string al = p.node("MaterialExpressionComponentMask", {{"r", false}, {"g", false}, {"b", false}, {"a", true}}, x + 350, y + 100);
        p.link(l, "", al, "");
        if (rgbOut) *rgbOut = "";
        if (aOut) *aOut = "";
        alphaSplit[rgb] = al;
        return rgb;
    };
    if (sixWay) {
        // Approximation (UE has no stock six-way material): lit translucent, colour from the lightmaps' average.
        std::string P, N, PRgb = "RGB", NRgb = "RGB", PA = "A";
        if (sa) {
            const auto cu = standaloneCells(p, tl.frame, cols, rows, cellCount, dist, 2600);
            P = flipSample(cu, "SixWayPositive", tex["sixway_positive"], true, -1300, 0, &PRgb, &PA);
            N = flipSample(cu, "SixWayNegative", tex["sixway_negative"], true, -1300, 300, &NRgb, nullptr);
        } else {
            P = p.node("MaterialExpressionParticleSubUV", {{"blend", true}}, -1200, 0);
            p.texture(P, textureRef(tex["sixway_positive"]));
            N = p.node("MaterialExpressionParticleSubUV", {{"blend", true}}, -1200, 300);
            p.texture(N, textureRef(tex["sixway_negative"]));
        }
        const std::string sum = p.binary("MaterialExpressionAdd", P, PRgb, N, NRgb, -1000, 100);
        const std::string rg = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", false}, {"a", false}}, -850, 100);
        p.link(sum, "", rg, "");
        const std::string one = p.node("MaterialExpressionConstant2Vector", {{"r", 0.25f}, {"g", 0.25f}}, -850, 200);
        const std::string dot = p.node("MaterialExpressionDotProduct", json::object(), -700, 100);
        p.link(rg, "", dot, "A");
        p.link(one, "", dot, "B");
        colN = dot;
        alphaN = alphaSplit.count(P) ? alphaSplit[P] : P;
        alphaO = PA;
        plan["shading_model"] = enumRef("MaterialShadingModel", {"MSM_DEFAULT_LIT"});
        mprops["translucency_lighting_mode"] = enumRef("TranslucencyLightingMode", {"TLM_SURFACE"});
        notes.push_back("six-way lighting is approximated (average of the lightmaps as a lit translucent colour); build a proper six-way material for final quality");
        features.push_back("six_way");
    } else if (hasMv) {
        // Motion-vector frame blending: ParticleSubUVProperties (standalone: the material's own clock) gives
        // both cells' UVs and the blend factor.
        std::pair<std::string, std::string> tcA, tcB, bl;
        if (sa) {
            const CellUvs cu = standaloneCells(p, tl.frame, cols, rows, cellCount, dist, 2600);
            tcA = cu.a;
            tcB = cu.b;
            bl = cu.blend;
        } else {
            const std::string props = p.node("MaterialExpressionParticleSubUVProperties", json::object(), -1800, 0);
            tcA = {props, "TextureCoordinate0"};
            tcB = {props, "TextureCoordinate1"};
            bl = {props, "Blend"};
        }
        // The atlas decodes with the strength out.flipbook encoded it with (mv_max_displacement or the auto value).
        float mvs = jf(mat, "mv_strength", 0.05f);
        const auto mvTex = textures.find(tex["motion_vectors"].value("asset", std::string()));
        if (mvTex != textures.end() && mvTex->second.contains("motion_vector_strength") && mvTex->second["motion_vector_strength"].is_number()) {
            const float enc = mvTex->second["motion_vector_strength"].get<float>();
            if (std::abs(enc - mvs) > 1e-4f) {
                char buf[256];
                std::snprintf(buf, sizeof(buf), "%s was encoded with motion_vector_strength %g: MotionVectorStrength defaults to it; the "
                              "layer's mv_strength (%g) differs, set it to %g so the tool preview blends the frames like Unreal",
                              mvTex->first.c_str(), enc, mvs, enc);
                notes.push_back(buf);
            }
            mvs = enc;
        }
        const std::string strength = p.scalar("MotionVectorStrength", mvs, -1800, 300);
        const std::string grid = p.node("MaterialExpressionConstant2Vector", {{"r", 1.0f / (float)cols}, {"g", 1.0f / (float)rows}}, -1800, 400);
        const std::string scale2 = p.binaryConst("MaterialExpressionMultiply", strength, "", 2.0f, -1650, 300);
        const std::string scaleUv = p.binary("MaterialExpressionMultiply", scale2, "", grid, "", -1500, 350);
        auto warp = [&](const std::pair<std::string, std::string>& tc, bool forward, int y) {
            const std::string mvS = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "MotionVectorTex"}}, -1500, y);
            p.texture(mvS, textureRef(tex["motion_vectors"]));
            p.link(tc.first, tc.second, mvS, "UVs");
            const std::string rg = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", false}, {"a", false}}, -1300, y);
            p.link(mvS, "RGB", rg, "");
            const std::string centred = p.binaryConst("MaterialExpressionSubtract", rg, "", 0.5f, -1150, y);
            const std::string disp = p.binary("MaterialExpressionMultiply", centred, "", scaleUv, "", -1000, y);
            std::string w = bl.first;
            std::string wo = bl.second;
            if (forward) {
                // B is pulled back by (1 - t)
                w = p.unary("MaterialExpressionOneMinus", bl.first, bl.second, -1000, y + 100);
                wo = "";
            }
            const std::string amount = p.binary("MaterialExpressionMultiply", disp, "", w, wo, -850, y);
            const std::string uv = p.binary(forward ? "MaterialExpressionAdd" : "MaterialExpressionSubtract", tc.first, tc.second, amount, "", -700, y);
            const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "BaseTex"}}, -550, y);
            p.texture(s, textureRef(tex["color"]));
            p.link(uv, "", s, "UVs");
            return s;
        };
        const std::string a = warp(tcA, false, -200);
        const std::string b = warp(tcB, true, 150);
        const std::string lerp = p.node("MaterialExpressionLinearInterpolate", json::object(), -350, 0);
        p.link(a, "RGBA", lerp, "A");
        p.link(b, "RGBA", lerp, "B");
        p.link(bl.first, bl.second, lerp, "Alpha");
        colN = lerp;
        const std::string am = p.node("MaterialExpressionComponentMask", {{"r", false}, {"g", false}, {"b", false}, {"a", true}}, -200, 120);
        p.link(lerp, "", am, "");
        const std::string cm = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", true}, {"a", false}}, -200, 0);
        p.link(lerp, "", cm, "");
        colN = cm;
        alphaN = am;
        features.push_back("subuv");
        features.push_back("motion_vectors");
        if (!dist.first.empty() && !sa) notes.push_back("distortion is not applied to a motion-vector flipbook (ParticleSubUVProperties UVs)");
    } else if (flip && sa) {
        const CellUvs cu = standaloneCells(p, tl.frame, cols, rows, cellCount, dist, 2600);
        colN = flipSample(cu, "BaseTex", tex["color"], jv(mat["subuv"], "frame_blend", true).get<bool>(), -1000, 0, &colO, &alphaO);
        alphaN = alphaSplit.count(colN) ? alphaSplit[colN] : colN;
        features.push_back("subuv");
    } else if (flip) {
        const std::string s = p.node("MaterialExpressionParticleSubUV", {{"blend", jv(mat["subuv"], "frame_blend", true)}}, -600, 0);
        p.texture(s, textureRef(tex["color"]));
        colN = s;
        colO = "RGB";
        alphaN = s;
        alphaO = "A";
        features.push_back("subuv");
        if (meshLike) notes.push_back("mesh flipbook: set Sub Image Size on the Niagara mesh renderer so ParticleSubUV gets the cell");
    } else if (hasTex) {
        auto uv = uvChain(p, jv(mat, "uv_scale", json()), jv(mat, "uv_scroll", json()), 0, dist, jv(mat, "uv_offset", json()), tl.scrollClock);
        if (flowBase) {
            // Two BaseTex lookups at uv' - F p0 and uv' - F p1, blended by w (docs/spec/27 §5.2).
            const std::string ua = p.binary("MaterialExpressionSubtract", uv.first, uv.second, fl.o0, "", -1150, -150);
            const std::string ub = p.binary("MaterialExpressionSubtract", uv.first, uv.second, fl.o1, "", -1150, 150);
            const std::string sa0 = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "BaseTex"}}, -1000, -150);
            p.texture(sa0, textureRef(tex["color"]));
            p.link(ua, "", sa0, "UVs");
            const std::string sb0 = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "BaseTex"}}, -1000, 150);
            p.texture(sb0, textureRef(tex["color"]));
            p.link(ub, "", sb0, "UVs");
            const std::string l = p.node("MaterialExpressionLinearInterpolate", json::object(), -800, 0);
            p.link(sa0, "RGBA", l, "A");
            p.link(sb0, "RGBA", l, "B");
            p.link(fl.w, "", l, "Alpha");
            const std::string rgb = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", true}, {"b", true}, {"a", false}}, -650, 0);
            p.link(l, "", rgb, "");
            const std::string al = p.node("MaterialExpressionComponentMask", {{"r", false}, {"g", false}, {"b", false}, {"a", true}}, -650, 100);
            p.link(l, "", al, "");
            colN = rgb;
            colO = "";
            alphaN = al;
            alphaO = "";
            features.push_back("flow_map");
        } else {
            const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "BaseTex"}}, -1000, 0);
            p.texture(s, textureRef(tex["color"]));
            p.link(uv.first, uv.second, s, "UVs");
            colN = s;
            colO = "RGB";
            alphaN = s;
            alphaO = "A";
        }
        features.push_back("texture");
        const json sc = jv(mat, "uv_scroll", json());
        if (sc.is_array() && sc.size() >= 2 && (sc[0].get<float>() != 0 || sc[1].get<float>() != 0)) features.push_back("uv_scroll");
        const json uo = jv(mat, "uv_offset", json());
        if (uo.is_array() && uo.size() >= 2 && (uo[0].get<float>() != 0 || uo[1].get<float>() != 0)) features.push_back("uv_offset");
    } else if (ribbon) {
        // Soft band across the ribbon: 1 - smoothstep(0.5, 1, 2 |v - 0.5|)
        const std::string tc = p.node("MaterialExpressionTextureCoordinate", {{"coordinate_index", 0}}, -1350, 0);
        const std::string g = p.node("MaterialExpressionComponentMask", {{"r", false}, {"g", true}, {"b", false}, {"a", false}}, -1200, 0);
        p.link(tc, "", g, "");
        const std::string c = p.binaryConst("MaterialExpressionSubtract", g, "", 0.5f, -1050, 0);
        const std::string ab = p.unary("MaterialExpressionAbs", c, "", -950, 0);
        const std::string d2 = p.binaryConst("MaterialExpressionMultiply", ab, "", 2.0f, -850, 0);
        const std::string ss = p.node("MaterialExpressionSmoothStep", {{"const_min", 0.5f}, {"const_max", 1.0f}}, -750, 0);
        p.link(d2, "", ss, "Value");
        alphaN = p.unary("MaterialExpressionOneMinus", ss, "", -600, 0);
        features.push_back("soft_band");
    } else if (!meshLike) {
        // Soft disc: 1 - smoothstep(0.5, 1, 2 |uv - 0.5|)
        const std::string tc = p.node("MaterialExpressionTextureCoordinate", {{"coordinate_index", 0}}, -1200, 0);
        const std::string c = p.node("MaterialExpressionConstant2Vector", {{"r", 0.5f}, {"g", 0.5f}}, -1200, 100);
        const std::string d = p.binary("MaterialExpressionDistance", tc, "", c, "", -1050, 0);
        const std::string d2 = p.binaryConst("MaterialExpressionMultiply", d, "", 2.0f, -900, 0);
        const std::string ss = p.node("MaterialExpressionSmoothStep", {{"const_min", 0.5f}, {"const_max", 1.0f}}, -750, 0);
        p.link(d2, "", ss, "Value");
        alphaN = p.unary("MaterialExpressionOneMinus", ss, "", -600, 0);
        features.push_back("soft_disc");
    }

    // ---- tint, particle / vertex colour, emissive
    // Tint and Emissive default to 1: the layer's tint and emissive reach Unreal once, through the Niagara
    // particle colour (curves.particle_color, niagara_steps); the parameters are for per-instance tweaks.
    // Standalone: the over-life colour comes from the curves texture (row 0), and the layer is hidden
    // outside its time span (visible = 0 also blacks out additive colour).
    const std::string tint = p.vector("Tint", json::array({1, 1, 1, 1}), -600, 500);
    const std::string pcol = !sa ? p.node("MaterialExpressionParticleColor", json::object(), -600, 650) : tl.lut0;
    std::string color = colN.empty() ? tint : p.binary("MaterialExpressionMultiply", colN, colO, tint, "RGB", -400, 0);
    std::string colorOut = colN.empty() ? "RGB" : "";
    std::string alpha = alphaN.empty() ? tint : p.binary("MaterialExpressionMultiply", alphaN, alphaO, tint, "A", -400, 300);
    std::string alphaOut = alphaN.empty() ? "A" : "";
    if (sa) {
        color = p.binary("MaterialExpressionMultiply", color, colorOut, tl.visible, "", -320, 0);
        alpha = p.binary("MaterialExpressionMultiply", alpha, alphaOut, tl.visible, "", -320, 300);
        colorOut = alphaOut = "";
    }
    if (!pcol.empty()) {
        color = p.binary("MaterialExpressionMultiply", color, colorOut, pcol, "RGB", -250, 0);
        alpha = p.binary("MaterialExpressionMultiply", alpha, alphaOut, pcol, "A", -250, 300);
    }
    if ((meshLike || (ribbon && sa)) && mat.value("use_vertex_color", true)) {
        const std::string vc = p.node("MaterialExpressionVertexColor", json::object(), -400, 750);
        color = p.binary("MaterialExpressionMultiply", color, "", vc, "", -150, 0);
        alpha = p.binary("MaterialExpressionMultiply", alpha, "", vc, "A", -150, 300);
        features.push_back("vertex_color");
    }
    std::string edgeEmissive;

    // ---- erosion
    if (mat.contains("erosion") && tex.contains("erosion")) {
        const json e = mat["erosion"];
        auto uv = uvChain(p, jv(e, "uv_scale", json()), jv(e, "uv_scroll", json()), 1300, dist, json(), tl.scrollClock);
        std::string s, sOut = "R"; // the erosion value: ErosionTex.R, or the blend of two flowed lookups
        if (flowEro) {
            // Two ErosionTex lookups at uv' - F p0 and uv' - F p1; their R blended by w (docs/spec/27 §5.2).
            const std::string ea = p.binary("MaterialExpressionSubtract", uv.first, uv.second, fl.o0, "", -1350, 1250);
            const std::string eb = p.binary("MaterialExpressionSubtract", uv.first, uv.second, fl.o1, "", -1350, 1350);
            const std::string xa = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "ErosionTex"}}, -1200, 1250);
            p.texture(xa, textureRef(tex["erosion"]));
            p.link(ea, "", xa, "UVs");
            const std::string xb = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "ErosionTex"}}, -1200, 1350);
            p.texture(xb, textureRef(tex["erosion"]));
            p.link(eb, "", xb, "UVs");
            s = p.node("MaterialExpressionLinearInterpolate", json::object(), -1050, 1300);
            p.link(xa, "R", s, "A");
            p.link(xb, "R", s, "B");
            p.link(fl.w, "", s, "Alpha");
            sOut = "";
            features.push_back("flow_erosion");
        } else {
            s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "ErosionTex"}}, -1200, 1300);
            p.texture(s, textureRef(tex["erosion"]));
            p.link(uv.first, uv.second, s, "UVs");
        }
        // Threshold = Dynamic Parameter Param1 (driven by Niagara from curves.erosion_threshold; standalone: row 1 R
        // of the curves texture, else an Erode parameter) + ErodeOffset (instance preview).
        std::pair<std::string, std::string> thSrc;
        if (!sa) thSrc = {p.node("MaterialExpressionDynamicParameter", {{"parameter_index", 0}, {"default_value", json{{"linear_color", json::array({0, 0, 0, 0})}}}}, -1200, 1550), "Param1"}; // UE 5.9's name of the first output; the import falls back to "R" for 5.8
        else if (!tl.lut1.empty()) thSrc = {tl.lut1, "R"};
        else thSrc = {p.scalar("Erode", 0.0f, -1200, 1550), ""};
        const std::string bias = p.scalar("ErodeOffset", 0.0f, -1200, 1700);
        const std::string th = p.binary("MaterialExpressionAdd", thSrc.first, thSrc.second, bias, "", -1000, 1600);
        const std::string ss = erosionMaskNode(p, e, s, th, features, sOut);
        // Threshold <= 0 disables erosion, as in the preview (docs/spec/19 REQ-FX-006): on = Step(1e-6, th),
        // mask = Lerp(1, smoothstep, on), and the edge band is multiplied by `on` too.
        const std::string on = p.node("MaterialExpressionStep", {{"const_y", 1e-6f}}, -850, 1850);
        p.link(th, "", on, "X");
        const std::string gated = p.node("MaterialExpressionLinearInterpolate", {{"const_a", 1.0f}}, -550, 1400);
        p.link(ss, "", gated, "B");
        p.link(on, "", gated, "Alpha");
        alpha = p.binary("MaterialExpressionMultiply", alpha, "", gated, "", -100, 300);
        features.push_back("erosion");
        const float ew = jf(e, "edge_width", 0.0f);
        if (ew > 0) {
            const std::string width = p.scalar("EdgeWidth", ew, -700, 1600);
            const std::string band = erosionBandNode(p, e, s, th, width, features, sOut);
            const std::string masked = p.binary("MaterialExpressionMultiply", band, "", gated, "", 50, 1450);
            const std::string maskedOn = p.binary("MaterialExpressionMultiply", masked, "", on, "", 120, 1500);
            const json ec = jv(e, "edge_color", json::array({0, 0, 0}));
            json rgba = json::array({ec.size() > 0 ? ec[0] : json(0), ec.size() > 1 ? ec[1] : json(0), ec.size() > 2 ? ec[2] : json(0), 1});
            const std::string ecol = p.vector("EdgeColor", rgba, 50, 1650);
            edgeEmissive = p.binary("MaterialExpressionMultiply", maskedOn, "", ecol, "RGB", 200, 1500);
            features.push_back("erosion_edge");
        }
    }

    // ---- fresnel
    if (mat.contains("fresnel")) {
        const json f = mat["fresnel"];
        const float st = jf(f, "strength", 0.0f);
        std::string fr = p.node("MaterialExpressionFresnel", {{"exponent", jf(f, "power", 1.0f)}, {"base_reflect_fraction", 0.0f}}, -400, 1900);
        if (st < 0) fr = p.unary("MaterialExpressionOneMinus", fr, "", -250, 1900);
        const std::string l = p.node("MaterialExpressionLinearInterpolate", {{"const_a", 1.0f}, {"const_alpha", std::abs(st)}}, -100, 1900);
        p.link(fr, "", l, "B");
        alpha = p.binary("MaterialExpressionMultiply", alpha, "", l, "", 50, 300);
        features.push_back("fresnel");
    }

    // ---- emissive multiplier and outputs
    const std::string emissive = p.scalar("Emissive", 1.0f, -250, 150); // neutral: emissive comes with the particle colour
    std::string emis;
    if (!lit && !sixWay) {
        emis = p.binary("MaterialExpressionMultiply", color, "", emissive, "", 100, 0);
        if (!edgeEmissive.empty()) emis = p.binary("MaterialExpressionAdd", emis, "", edgeEmissive, "", 250, 0);
        p.output(emis, "", "MP_EMISSIVE_COLOR");
    } else {
        p.output(color, "", "MP_BASE_COLOR");
        if (!edgeEmissive.empty()) {
            const std::string e = p.binary("MaterialExpressionMultiply", edgeEmissive, "", emissive, "", 350, 1500);
            p.output(e, "", "MP_EMISSIVE_COLOR");
        }
    }
    const float df = jf(mat, "depth_fade_m", 0.0f);
    if (blend == "opaque") {
        p.output(alpha, "", "MP_OPACITY_MASK");
    } else {
        if (df > 0) {
            const std::string fade = p.node("MaterialExpressionDepthFade", {{"fade_distance_default", df * 100.0f}}, 250, 300);
            p.link(alpha, "", fade, "Opacity");
            alpha = fade;
            features.push_back("depth_fade");
        }
        p.output(alpha, "", "MP_OPACITY");
    }
    const float refr = jf(mat, "refraction", 0.0f);
    // A ribbon without a distortion texture refracts by its view-space normal in the preview (~0 for a camera-facing
    // ribbon); the TexCoord bulge would be huge on tiled ribbons (u >> 1), so such a ribbon gets no refraction output.
    const bool ribbonNoRefraction = ribbon && dist.first.empty();
    if (refr > 0 && blend != "opaque" && ribbonNoRefraction)
        notes.push_back("refraction is not built for a ribbon without a distortion texture (the preview offsets by the ribbon normal, "
                        "about 0 when it faces the camera): connect a distortion texture to refract in UE");
    if (refr > 0 && blend != "opaque" && !ribbonNoRefraction) {
        // 2D screen offset = 0.1 x Refraction x alpha x n; n from the distortion RG, else a bulge from the UVs.
        std::string n;
        if (!dist.first.empty()) {
            n = dist.first;
        } else {
            const std::string tc = p.node("MaterialExpressionTextureCoordinate", {{"coordinate_index", 0}}, -400, 2200);
            const std::string c = p.binaryConst("MaterialExpressionSubtract", tc, "", 0.5f, -250, 2200);
            n = p.binaryConst("MaterialExpressionMultiply", c, "", 2.0f, -100, 2200);
        }
        const std::string amount = p.scalar("Refraction", refr, -100, 2350);
        const std::string k = p.binaryConst("MaterialExpressionMultiply", amount, "", 0.1f, 50, 2350);
        const std::string ka = p.binary("MaterialExpressionMultiply", k, "", alpha, "", 200, 2350);
        const std::string off = p.binary("MaterialExpressionMultiply", n, "", ka, "", 350, 2200);
        p.output(off, "", "MP_REFRACTION");
        mprops["refraction_method"] = enumRef("RefractionMode", {"RM_2D_OFFSET", "RM_2DOFFSET"});
        features.push_back("refraction");
    }

    if (sa && sa->scale && !tl.lut1.empty()) {
        // Scale about the object's pivot: offset = (world position - object position) x (scale - 1).
        const std::string wp = p.node("MaterialExpressionWorldPosition", json::object(), 200, 2600);
        const std::string op = p.node("MaterialExpressionObjectPositionWS", json::object(), 200, 2700);
        const std::string rel = p.binary("MaterialExpressionSubtract", wp, "", op, "", 350, 2600);
        std::string s1 = p.binaryConst("MaterialExpressionSubtract", tl.lut1, "B", 1.0f, 350, 2750);
        if (sa->sequence) s1 = p.binary("MaterialExpressionMultiply", s1, "", p.scalar("CurveScale", 1.0f, 350, 2900), "", 450, 2750); // 0 = the actor's scale is animated instead
        const std::string off = p.binary("MaterialExpressionMultiply", rel, "", s1, "", 500, 2600);
        p.output(off, "", "MP_WORLD_POSITION_OFFSET");
        features.push_back("scale_over_life");
    }
    if (sa) {
        notes.push_back("standalone material (no particle nodes): use it on a static mesh or a plane. It plays from the material's clock: "
                        "StartTime = world time in seconds when it starts (set it on a dynamic material instance, e.g. from Get Game Time in "
                        "Seconds), Loop 1 repeats every EffectDuration seconds (0 plays once), EffectTime >= 0 replaces the clock (animate it "
                        "in Sequencer)");
        if (sa->sequence)
            notes.push_back("Level Sequence parameters: LayerAge >= 0 sets the seconds the UV scroll and flow map have run (-1 = from the clock); "
                            "CurveScale 0 turns the World Position Offset scale off, for an actor whose scale is animated");
        if (ribbon) {
            notes.push_back("ribbon layer: put the material on the baked ribbon mesh (fx.ribbon / fx.beam 'geometry' output -> out.mesh "
                            "static mesh; see layer.baked_mesh); camera-facing ribbons are baked facing bake_view. It has no VAT World "
                            "Position Offset: for an out.vat bake (SM_<name>_VAT) use a material with the out.vat HLSL snippet on World "
                            "Position Offset instead");
        } else if (!meshLike) {
            char buf[320];
            const float size = layer.contains("standalone") ? jf(layer["standalone"], "size_ref_m", 0.0f) : 0.0f;
            std::snprintf(buf, sizeof(buf), "%s layer: put the material on a plane%s; it does not turn to the camera%s",
                          type.c_str(), size > 0 ? (" of " + std::to_string((int)std::lround(size * 100.0f)) + " cm (the largest sprite)").c_str() : "",
                          type == "particles" ? ", and particle motion and counts need Niagara or the point cache" : "");
            notes.push_back(buf);
        }
    }
    plan["material_props"] = mprops;
    plan["usage"] = usage;
    plan["nodes"] = std::move(p.nodes);
    plan["links"] = std::move(p.links);
    plan["outputs"] = std::move(p.outputs);
    plan["features"] = features;
    plan["notes"] = notes;
    (void)type;
    return plan;
}

// Deferred Decal material of an fx.decal layer (docs/spec/24-decals.md §5.2). It always plays from its own clock
// (the standalone timeline of §5.4 with the layer's curves texture): lut0 = tint RGB / opacity (incl. fade),
// lut1 = (erosion threshold, glow, footprint scale, 1). Deferred decals cannot use World Position Offset, so a
// footprint that changes size scales the UVs inside the largest box and masks the rest.
json decalMaterialPlan(const json& layer, const TextureMetaMap& textures, const json& effectMeta) {
    (void)textures;
    const json mat = jv(layer, "material", json::object());
    const json tex = jv(layer, "textures", json::object());
    const json dj = jv(layer, "decal", json::object());
    const json st = jv(layer, "standalone", json::object());
    json features = json::array({"decal", "decal_color"});
    json notes = json::array();
    MaterialPlan p;
    json plan = json::object();
    plan["name"] = mat.value("name", std::string("M_FX_Decal"));
    plan["target"] = "decal";
    plan["layer"] = layer.value("name", std::string());
    plan["blend_mode"] = enumRef("BlendMode", {"BLEND_TRANSLUCENT"});
    plan["shading_model"] = enumRef("MaterialShadingModel", {"MSM_DEFAULT_LIT"});
    json mprops = json::object();
    mprops["material_domain"] = enumRef("MaterialDomain", {"MD_DEFERRED_DECAL", "MD_DEFERREDDECAL"});

    StandaloneSpec sa;
    sa.curves = st.contains("curves") ? textureRef(st["curves"]) : json();
    sa.samples = st.value("samples", 1);
    sa.scale = st.value("scale", false);
    sa.effectDuration = jf(effectMeta, "duration_seconds", 1.0f);
    sa.layerStart = jf(layer, "start_seconds", 0.0f);
    sa.layerDuration = jf(layer, "duration_seconds", 1.0f);
    sa.sequence = effectMeta.contains("timeline");
    const Timeline tl = standaloneTimeline(p, sa);

    // ---- decal UV (TexCoord0 is the decal's projected uv), scaled inside the largest box
    std::string uv = p.node("MaterialExpressionTextureCoordinate", {{"coordinate_index", 0}}, -1800, 0);
    std::string box;
    if (sa.scale && !tl.lut1.empty()) {
        const std::string c = p.binaryConst("MaterialExpressionSubtract", uv, "", 0.5f, -1700, 0);
        const std::string dv = p.binary("MaterialExpressionDivide", c, "", tl.lut1, "B", -1600, 0);
        uv = p.binaryConst("MaterialExpressionAdd", dv, "", 0.5f, -1500, 0);
        const std::string ab = p.unary("MaterialExpressionAbs", dv, "", -1500, 120);
        const std::string inside = p.node("MaterialExpressionSubtract", {{"const_a", 0.5f}}, -1400, 120);
        p.link(ab, "", inside, "B");
        const std::string stp = p.node("MaterialExpressionStep", {{"const_y", 0.0f}}, -1300, 120);
        p.link(inside, "", stp, "X");
        const std::string r = p.node("MaterialExpressionComponentMask", {{"r", true}, {"g", false}, {"b", false}, {"a", false}}, -1200, 120);
        p.link(stp, "", r, "");
        const std::string g = p.node("MaterialExpressionComponentMask", {{"r", false}, {"g", true}, {"b", false}, {"a", false}}, -1200, 200);
        p.link(stp, "", g, "");
        box = p.binary("MaterialExpressionMultiply", r, "", g, "", -1100, 120);
        features.push_back("scale_over_life");
    }

    // ---- base colour / coverage
    std::string colN, colO, alphaN, alphaO;
    if (tex.contains("color")) {
        const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "BaseTex"}}, -1000, 0);
        p.texture(s, textureRef(tex["color"]));
        p.link(uv, "", s, "UVs");
        colN = s;
        colO = "RGB";
        alphaN = s;
        alphaO = "A";
        features.push_back("texture");
    } else {
        // Soft disc: 1 - smoothstep(0.5, 1, 2 |uv - 0.5|), as the preview.
        const std::string c = p.node("MaterialExpressionConstant2Vector", {{"r", 0.5f}, {"g", 0.5f}}, -1200, 300);
        const std::string d = p.binary("MaterialExpressionDistance", uv, "", c, "", -1050, 300);
        const std::string d2 = p.binaryConst("MaterialExpressionMultiply", d, "", 2.0f, -900, 300);
        const std::string ss = p.node("MaterialExpressionSmoothStep", {{"const_min", 0.5f}, {"const_max", 1.0f}}, -750, 300);
        p.link(d2, "", ss, "Value");
        alphaN = p.unary("MaterialExpressionOneMinus", ss, "", -600, 300);
        features.push_back("soft_disc");
    }
    const std::string tint = p.vector("Tint", json::array({1, 1, 1, 1}), -800, 500);
    const std::string dcol = p.node("MaterialExpressionDecalColor", json::object(), -800, 650);
    const std::string life = p.node("MaterialExpressionDecalLifetimeOpacity", json::object(), -800, 750);
    std::string color = colN.empty() ? tint : p.binary("MaterialExpressionMultiply", colN, colO, tint, "RGB", -600, 0);
    std::string colorOut = colN.empty() ? "RGB" : "";
    color = p.binary("MaterialExpressionMultiply", color, colorOut, tl.lut0, "RGB", -450, 0);
    color = p.binary("MaterialExpressionMultiply", color, "", dcol, "RGB", -300, 0);
    std::string alpha = p.binary("MaterialExpressionMultiply", alphaN, alphaO, tint, "A", -600, 300);
    alpha = p.binary("MaterialExpressionMultiply", alpha, "", tl.lut0, "A", -500, 300);
    alpha = p.binary("MaterialExpressionMultiply", alpha, "", tl.visible, "", -400, 300);
    alpha = p.binary("MaterialExpressionMultiply", alpha, "", life, "", -300, 300);
    alpha = p.binary("MaterialExpressionMultiply", alpha, "", dcol, "A", -200, 300);
    if (!box.empty()) alpha = p.binary("MaterialExpressionMultiply", alpha, "", box, "", -100, 300);

    // ---- erosion (threshold from the curves: dissolve = ramp, grow = 1 - ramp)
    std::string edgeEmissive;
    if (mat.contains("erosion") && tex.contains("erosion")) {
        const json e = mat["erosion"];
        const json sc = jv(e, "uv_scale", json::array({1, 1})), sp = jv(e, "uv_scroll", json::array({0, 0}));
        const float su = sc.is_array() && sc.size() >= 2 ? sc[0].get<float>() : 1.0f, sv = sc.is_array() && sc.size() >= 2 ? sc[1].get<float>() : 1.0f;
        const float pu = sp.is_array() && sp.size() >= 2 ? sp[0].get<float>() : 0.0f, pv = sp.is_array() && sp.size() >= 2 ? sp[1].get<float>() : 0.0f;
        std::string euv = uv;
        if (su != 1.0f || sv != 1.0f) {
            const std::string k = p.node("MaterialExpressionConstant2Vector", {{"r", su}, {"g", sv}}, -1500, 1400);
            euv = p.binary("MaterialExpressionMultiply", euv, "", k, "", -1400, 1300);
        }
        if (pu != 0.0f || pv != 0.0f) {
            const std::string pan = p.node("MaterialExpressionPanner", {{"speed_x", pu}, {"speed_y", pv}}, -1300, 1300);
            p.link(euv, "", pan, "Coordinate");
            if (!tl.scrollClock.empty()) p.link(tl.scrollClock, "", pan, "Time");
            euv = pan;
        }
        const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "ErosionTex"}}, -1200, 1300);
        p.texture(s, textureRef(tex["erosion"]));
        p.link(euv, "", s, "UVs");
        const std::string bias = p.scalar("ErodeOffset", 0.0f, -1200, 1700);
        const std::string th = p.binary("MaterialExpressionAdd", tl.lut1, "R", bias, "", -1000, 1600);
        const std::string ss = erosionMaskNode(p, e, s, th, features);
        const std::string on = p.node("MaterialExpressionStep", {{"const_y", 1e-6f}}, -850, 1850);
        p.link(th, "", on, "X");
        const std::string gated = p.node("MaterialExpressionLinearInterpolate", {{"const_a", 1.0f}}, -550, 1400);
        p.link(ss, "", gated, "B");
        p.link(on, "", gated, "Alpha");
        alpha = p.binary("MaterialExpressionMultiply", alpha, "", gated, "", 0, 300);
        features.push_back("erosion");
        const float ew = jf(e, "edge_width", 0.0f);
        if (ew > 0) {
            const std::string width = p.scalar("EdgeWidth", ew, -700, 1600);
            const std::string band = erosionBandNode(p, e, s, th, width, features);
            const std::string masked = p.binary("MaterialExpressionMultiply", band, "", gated, "", 50, 1450);
            const std::string maskedOn = p.binary("MaterialExpressionMultiply", masked, "", on, "", 120, 1500);
            const json ec = jv(e, "edge_color", json::array({0, 0, 0}));
            json rgba = json::array({ec.size() > 0 ? ec[0] : json(0), ec.size() > 1 ? ec[1] : json(0), ec.size() > 2 ? ec[2] : json(0), 1});
            const std::string ecol = p.vector("EdgeColor", rgba, 50, 1650);
            edgeEmissive = p.binary("MaterialExpressionMultiply", maskedOn, "", ecol, "RGB", 200, 1500);
            features.push_back("erosion_edge");
        }
    }

    // ---- outputs
    if (dj.value("affect_color", true)) p.output(color, "", "MP_BASE_COLOR");
    else notes.push_back("affect_color off: the decal writes no BaseColor (normal / emissive only)");
    if (tex.contains("normal")) {
        const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "NormalTex"}}, -1000, 2000);
        p.texture(s, textureRef(tex["normal"]));
        p.link(uv, "", s, "UVs");
        const std::string ns = p.scalar("NormalStrength", jf(dj, "normal_strength", 1.0f), -1000, 2150);
        const std::string xy = p.binary("MaterialExpressionAppendVector", ns, "", ns, "", -850, 2150);
        const std::string one = p.node("MaterialExpressionConstant", {{"r", 1.0f}}, -850, 2250);
        const std::string xyz = p.binary("MaterialExpressionAppendVector", xy, "", one, "", -700, 2150);
        const std::string n = p.binary("MaterialExpressionMultiply", s, "RGB", xyz, "", -550, 2000);
        p.output(n, "", "MP_NORMAL");
        features.push_back("decal_normal");
    }
    const float rough = jf(dj, "roughness", -1.0f);
    if (rough >= 0) {
        p.output(p.scalar("Roughness", rough, -400, 2400), "", "MP_ROUGHNESS");
        features.push_back("roughness");
    }
    std::string emis;
    if (jf(dj, "glow_max", 0.0f) > 0) {
        const json gc = jv(dj, "glow_color", json::array({1, 0.35, 0.08}));
        const json rgba = json::array({gc.size() > 0 ? gc[0] : json(1), gc.size() > 1 ? gc[1] : json(1), gc.size() > 2 ? gc[2] : json(1), 1});
        const std::string glowCol = p.vector("GlowColor", rgba, -600, 2600);
        emis = glowCol;
        std::string emisOut = "RGB";
        if (tex.contains("emissive")) {
            const std::string s = p.node("MaterialExpressionTextureSampleParameter2D", {{"parameter_name", "EmissiveTex"}}, -1000, 2700);
            p.texture(s, textureRef(tex["emissive"]));
            p.link(uv, "", s, "UVs");
            emis = p.binary("MaterialExpressionMultiply", s, "RGB", glowCol, "RGB", -450, 2650);
            emisOut = "";
        }
        emis = p.binary("MaterialExpressionMultiply", emis, emisOut, tl.lut1, "G", -300, 2650);
        features.push_back("decal_emissive");
    }
    if (!edgeEmissive.empty()) emis = emis.empty() ? edgeEmissive : p.binary("MaterialExpressionAdd", emis, "", edgeEmissive, "", 350, 2650);
    if (!emis.empty()) p.output(emis, "", "MP_EMISSIVE_COLOR");
    p.output(alpha, "", "MP_OPACITY");

    notes.push_back(std::string("deferred decal material: place it with a Decal Actor or a Niagara Decal Renderer (see niagara_steps); ") +
                    (sa.sequence ? "the Level Sequence shows it placed" : "this script spawns no actors") + ". It plays from the material's clock: StartTime = world time when it appears, Loop 1 repeats every "
                    "EffectDuration seconds (set 0 for gameplay), EffectTime >= 0 replaces the clock (Niagara: bind it to Engine.System.Age)");
    notes.push_back("receivers need 'Receives Decals' (default on); with Substrate enabled the legacy decal inputs are converted - check the look");
    if (sa.scale) notes.push_back("the footprint scales inside the largest Decal Size (deferred decals cannot use World Position Offset); the texture "
                                  "needs a transparent border and clamp addressing");
    plan["material_props"] = mprops;
    plan["usage"] = json::array();
    plan["nodes"] = std::move(p.nodes);
    plan["links"] = std::move(p.links);
    plan["outputs"] = std::move(p.outputs);
    plan["features"] = features;
    plan["notes"] = notes;
    return plan;
}

// Extra editor checks for effects with decal layers (docs/spec/24-decals.md §5.4); nothing otherwise.
void appendDecalEditorChecks(json& meta) {
    if (!meta.is_object() || !meta.contains("layers") || !meta["layers"].is_array() || !meta.contains("editor_checks")) return;
    bool any = false;
    for (const json& L : meta["layers"]) any = any || (L.is_object() && L.value("type", std::string()) == "decal");
    if (!any) return;
    json& c = meta["editor_checks"];
    c.push_back("decal layers: each M_FX_* decal material compiles (Material Domain Deferred Decal) and shows on a surface when placed with a "
                "Decal Actor (location / rotation / Decal Size / Sort Order from niagara_steps or decal_placements)");
    c.push_back("decal layers in Niagara: Decal Renderer on a CPU-simulated emitter, Particles.DecalSize / DecalOrientation set, EffectTime "
                "bound to Engine.System.Age");
    c.push_back("decal materials: set Loop = 0 on the instance for gameplay (the default 1 repeats the effect)");
    c.push_back("decal receivers: the receiving meshes have Receives Decals on (Decal Response); translucent surfaces get no decals");
    c.push_back("Substrate projects: the decal's legacy inputs (BaseColor, Normal, Emissive, Opacity) are converted; compare with the tool preview");
}

json effectEditorChecks() {
    return json::array({
        "open each M_FX_* material: it compiles without errors (a -nullrhi run saves materials uncompiled)",
        "flipbook layers: the Niagara sprite / mesh renderer has Sub Image Size = columns x rows and a SubUV Animation module",
        "motion-vector flipbooks: frame blending looks smooth (MotionVectorStrength = out.flipbook motion_vector_strength)",
        "erosion layers: add a Dynamic Material Parameters module and drive Param1 from curves.erosion_threshold (0 = no erosion)",
        "layer colour: the Niagara Color module carries curves.particle_color (Tint and Emissive parameters stay 1)",
        "refraction layers: strength of the 2D offset (Refraction parameter) against the tool preview",
        "lit translucent and six-way layers: brightness under the level lighting",
        "post process (bloom, exposure, tone mapping): match FX_<name>.json 'post' with a Post Process Volume",
        "standalone materials (*_Standalone): on a plane or mesh in the level they play from StartTime (Loop 1 by default); scrub with EffectTime",
    });
}

// Extra editor checks for effects with ribbon / beam layers (docs/spec/23-ribbons.md §5); nothing otherwise, so
// manifests without ribbons are unchanged.
void appendRibbonEditorChecks(json& meta) {
    if (!meta.is_object() || !meta.contains("layers") || !meta["layers"].is_array() || !meta.contains("editor_checks")) return;
    bool any = false, blade = false, beam = false;
    for (const json& L : meta["layers"]) {
        if (!L.is_object() || L.value("kind", std::string()) != "ribbons") continue;
        any = true;
        const json r = L.value("ribbon", json::object());
        blade = blade || r.value("source", std::string()) == "blade";
        beam = beam || L.value("type", std::string()) == "beam";
    }
    if (!any) return;
    json& c = meta["editor_checks"];
    c.push_back("ribbon layers: Ribbon Renderer UV0 Settings (Distribution Mode, Tiling Length) as in niagara_steps, and the material has "
                "Used with Niagara Ribbons");
    c.push_back("ribbon layers: texture direction against the tool preview (U from the head = newest point to the tail, V 0 -> 1 across "
                "the width); if it is mirrored, set UV0 Scale (1, -1) and Offset (0, 1) (or Scale (-1, 1) / Offset (1, 0) along the length)");
    if (blade)
        c.push_back("blade ribbons (Facing Mode Custom Side Vector): the ribbon spans the blade from base to tip (RibbonWidth = blade length; "
                    "RibbonFacing = the blade direction)");
    if (beam)
        c.push_back("beam layers: the Dynamic Beam template's Beam Start / Beam End / Beam Width inputs (module input names differ between "
                    "engine versions) and the jitter against the preview");
}

// Extra editor checks for effects with fx.volume layers (docs/spec/26-fx-volume.md §5.4); nothing otherwise.
void appendVolumeEditorChecks(json& meta) {
    if (!meta.is_object() || !meta.contains("layers") || !meta["layers"].is_array() || !meta.contains("editor_checks")) return;
    bool any = false, vdb = false, flip = false;
    for (const json& L : meta["layers"]) {
        if (!L.is_object() || L.value("type", std::string()) != "volume") continue;
        any = true;
        const json v = L.value("volume", json::object());
        vdb = vdb || v.contains("vdb");
        flip = flip || v.contains("flipbook_layer");
    }
    if (!any) return;
    json& c = meta["editor_checks"];
    if (vdb) {
        c.push_back("volume layers: each M_VDB_FX_* material compiles (Material Domain Volume, Additive, Used with Heterogeneous Volumes)");
        c.push_back("volume layers: the VDB_FX_* Sparse Volume Texture imports (Windows / Linux editor) with the frame count of the layer's vdb.frames");
        c.push_back("volume layers: the Heterogeneous Volume actor matches the preview's position and size (volume.placement)");
        c.push_back("volume layers: the density looks like the preview at the DensityScale default (extinction per voxel)");
        c.push_back("volume layers: Project Settings > Rendering > Heterogeneous Volumes > Composite with Translucency matches volume.translucency_mode");
        c.push_back("volume layers: point lights fall off differently (UE inverse square vs the preview's (1 - d / r)^2); the volume gets no "
                    "ambient light unless r.HeterogeneousVolumes.IndirectLighting is on");
    }
    if (flip)
        c.push_back("volume flipbook layers (*_Flipbook): the camera-facing sprite has the lighting baked in; it reads correctly only from "
                    "around the preview camera's direction");
}

// material_target of out.effect / out.flipbook: particles (default), standalone or both.
std::string materialTarget(const json& meta) {
    const std::string t = meta.is_object() ? meta.value("material_target", std::string("particles")) : std::string("particles");
    return t == "standalone" || t == "both" ? t : std::string("particles");
}

json buildEffectMaterialPlans(const json& effectMeta, const TextureMetaMap& textures) {
    json plans = json::array();
    if (!effectMeta.is_object() || !effectMeta.contains("layers") || !effectMeta["layers"].is_array()) return plans;
    const std::string target = materialTarget(effectMeta);
    for (const json& L : effectMeta["layers"]) {
        // Volume layers: the material comes with their sparse_volume entry (docs/spec/26-fx-volume.md §5.2).
        if (L.value("type", std::string()) == "volume") continue;
        if (L.value("type", std::string()) == "decal") { // one Deferred Decal material whatever the target (docs/spec/24 §5.2)
            plans.push_back(decalMaterialPlan(L, textures, effectMeta));
            continue;
        }
        if (target != "standalone") plans.push_back(effectMaterialPlan(L, textures));
        if (target == "particles") continue;
        const json st = jv(L, "standalone", json::object());
        StandaloneSpec sa;
        sa.curves = st.contains("curves") ? textureRef(st["curves"]) : json();
        sa.samples = st.value("samples", 1);
        sa.scale = st.value("scale", false);
        sa.effectDuration = jf(effectMeta, "duration_seconds", 1.0f);
        sa.layerStart = jf(L, "start_seconds", 0.0f);
        sa.layerDuration = jf(L, "duration_seconds", 1.0f);
        sa.sequence = effectMeta.contains("timeline");
        plans.push_back(effectMaterialPlan(L, textures, &sa));
    }
    return plans;
}

// Particle-free material for a colour out.flipbook (material_target standalone / both): the atlas played by
// the material's clock at the flipbook's fps, with frame blending (motion vectors when the atlas has them),
// premultiplied alpha as alpha composite and the emissive scale on the Emissive default (applied by the script).
json flipbookStandalonePlan(const json& meta, const TextureMetaMap& textures) {
    const json sub = jv(meta, "sub_uv", json::object());
    const int cols = std::max(1, sub.value("columns", 1)), rows = std::max(1, sub.value("rows", 1));
    const int frames = std::max(1, sub.value("frames", cols * rows));
    const float fps = jf(sub, "fps", 30.0f) > 0 ? jf(sub, "fps", 30.0f) : 30.0f;
    std::string base = meta.value("name", std::string("Flipbook"));
    if (base.rfind("T_", 0) == 0) base = base.substr(2);
    const json colorRef = {{"asset", meta.value("name", std::string())}, {"out_node", meta.value("node", std::string())}, {"role", "color"}, {"exported", true}};
    json m = {{"name", "M_" + base},
              {"blend", sub.value("premultiplied", false) ? "premultiplied" : "alpha"},
              {"lit", false},
              {"two_sided", true},
              {"subuv", {{"columns", cols}, {"rows", rows}, {"frame_blend", true}}},
              {"motion_vectors", false},
              {"mv_strength", jf(meta, "motion_vector_strength", 0.05f)}};
    json tex = {{"color", colorRef}};
    const std::string mvFile = meta.value("motion_vector_texture", std::string());
    if (!mvFile.empty()) {
        const std::string mvName = std::filesystem::path(mvFile).stem().string();
        m["motion_vectors"] = true;
        tex["motion_vectors"] = {{"asset", mvName}, {"out_node", meta.value("node", std::string())}, {"role", "motion_vector"}, {"exported", true}};
    }
    const json layer = {{"name", meta.value("name", std::string())}, {"type", "sprite"}, {"kind", "sprites"}, {"material", m}, {"textures", tex}};
    StandaloneSpec sa;
    sa.frames = frames;
    sa.cells = frames;
    sa.effectDuration = sa.layerDuration = (float)frames / fps;
    json plan = effectMaterialPlan(layer, textures, &sa);
    plan["layer"] = "";
    return plan;
}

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
    TextureMetaMap textures; // for the effect material plans (e.g. the MV atlas's motion_vector_strength)
    for (const auto& [rel, f] : sorted)
        if ((f->kind == "texture" || f->kind == "flipbook") && f->meta.is_object() && f->meta.contains("name") && f->meta["name"].is_string())
            textures[f->meta["name"].get<std::string>()] = f->meta;
    json list = json::array();
    for (const auto& [rel, f] : sorted) {
        json e = json::object();
        e["path"] = rel;
        e["kind"] = f->kind;
        e["meta"] = f->meta.is_null() ? json::object() : f->meta;
        if (f->kind == "flipbook" && e["meta"].is_object() && materialTarget(e["meta"]) != "particles" && e["meta"].value("srgb", true) &&
            e["meta"].value("role", std::string("color")) == "color") {
            // out.flipbook material_target standalone / both: a particle-free material plan (§5.4).
            e["meta"]["standalone_material"] = flipbookStandalonePlan(e["meta"], textures);
        }
        if (f->kind == "effect" && e["meta"].is_object()) {
            // out.effect: one material plan per layer for the import script (docs/spec/19-effect-preview.md §5.3).
            e["meta"]["materials"] = buildEffectMaterialPlans(e["meta"], textures);
            e["meta"]["editor_checks"] = effectEditorChecks();
            appendRibbonEditorChecks(e["meta"]);
            appendDecalEditorChecks(e["meta"]);
            appendVolumeEditorChecks(e["meta"]);
            addImpactAssets(e["meta"]); // fx.impact (docs/spec/29-impact.md §5.2)
        }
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
         "#   * Headless:  UnrealEditor-Cmd <Project.uproject> -run=pythonscript -script=\"<path to this file>\" -unattended -nullrhi\n"
         "#     (a commandlet: no window, nothing asks). It imports everything; only the build settings of vertex\n"
         "#     animation (VAT) meshes need the full editor: for those use -ExecutePythonScript=\"<path to this file>\"\n"
         "#     in place of -run=pythonscript -script=...\n"
         "#   Stop Play In Editor first: the script does nothing while a play session is running.\n"
         "# The destination content path is ue_content_path from the manifest; override it with the\n"
         "# environment variable VFXTOOL_UE_PATH (e.g. /Game/VFX/MyEffect).\n";
    s += "\"\"\"VFXTool -> Unreal Engine importer.\n\n"
         "Reads export_manifest.json from the directory of this script and imports every listed file:\n"
         "textures and flipbooks (with sRGB / compression / address / mip / LOD group settings), meshes\n"
         "(GLB through Interchange, FBX with explicit options; VAT meshes get full-precision UVs), vector\n"
         "fields (.fga), Houdini Niagara point caches (skipped with a warning when the Houdini Niagara plugin\n"
         "is not enabled) and a best-effort particle material M_<texture name> per colour (sRGB) flipbook\n"
         "(premultiplied atlases blend as alpha composite, emissive_scale becomes the EmissiveScale default;\n"
         "crop, timing and the other flipbook quality options are noted in import_result.json);\n"
         "linear data flipbooks such as six-way lightmaps get no material. out.effect entries get one\n"
         "material M_FX_<effect>_<layer> per layer (SubUV, motion vectors, erosion, UV scroll, distortion,\n"
         "depth fade, fresnel, refraction) and the steps to assemble the Niagara system are printed\n"
         "With material_target standalone / both, out.effect layers and colour flipbooks also get a particle-free\n"
         "material (*_Standalone) that plays from its own clock on any static mesh or plane.\n"
         "(Niagara itself cannot be created from Python). Each asset is imported\n"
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
    s += kSequenceScript;
    s += impactImportScript(); // fx.impact (docs/spec/29-impact.md §5.3)
    s += kScriptMain;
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
