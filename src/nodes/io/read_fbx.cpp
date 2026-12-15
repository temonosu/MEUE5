// FBX reader (binary and ASCII) on top of ufbx, including animation stacks, skinning and blend
// shapes. Spec: docs/spec/15-mesh-import.md REQ-MESHIO-003 / 009
#include "nodes/io/mesh_import.h"

#include <ufbx/ufbx.h>

#include <cmath>

namespace vfx::meshio {
namespace {

struct SceneDeleter {
    void operator()(ufbx_scene* s) const { ufbx_free_scene(s); }
};
using ScenePtr = std::unique_ptr<ufbx_scene, SceneDeleter>;

std::string errorText(const ufbx_error& e) {
    char buf[512];
    ufbx_format_error(buf, sizeof(buf), &e);
    std::string s(buf);
    // Keep the first line (the rest is an internal stack trace).
    const size_t nl = s.find('\n');
    if (nl != std::string::npos) s.resize(nl);
    return s;
}

Vec3 v3(ufbx_vec3 v) { return Vec3((float)v.x, (float)v.y, (float)v.z); }

class ParsedFbx final : public ParsedFile {
public:
    ScenePtr scene;

    ImportedMesh evaluate(size_t clip, double time) const override {
        if (clip >= scene->anim_stacks.count) return rest;
        ufbx_evaluate_opts eo{};
        eo.evaluate_skinning = true;
        eo.load_external_files = false;
        eo.temp_allocator.memory_limit = (size_t)1 << 32;
        eo.result_allocator.memory_limit = (size_t)1 << 32;
        ufbx_error err{};
        ScenePtr ev(ufbx_evaluate_scene(scene.get(), scene->anim_stacks.data[clip]->anim, time, &eo, &err));
        if (!ev) throw ImportError("cannot evaluate the FBX animation: " + errorText(err));
        return extract(*ev);
    }

    static ImportedMesh extract(const ufbx_scene& sc) {
        ImportedMesh out;
        uint64_t total = 0;
        for (size_t ni = 0; ni < sc.nodes.count; ++ni) {
            const ufbx_node* node = sc.nodes.data[ni];
            const ufbx_mesh* mesh = node->mesh;
            if (!mesh) continue;
            total += mesh->num_vertices;
            if (total > kMaxPoints || mesh->num_indices > kMaxCorners) throw ImportError("the FBX scene has more than 50,000,000 vertices, above the import limit");
            MeshObject o;
            o.name = node->name.length ? std::string(node->name.data, node->name.length)
                     : mesh->name.length ? std::string(mesh->name.data, mesh->name.length)
                                         : "mesh" + std::to_string(out.objects.size());
            const ufbx_matrix& M = node->geometry_to_world;
            const ufbx_matrix NM = ufbx_matrix_for_normals(&M);
            const bool skinned = mesh->skinned_position.exists && mesh->skinned_position.values.count == mesh->num_vertices;
            const bool local = !skinned || mesh->skinned_is_local;
            o.P.resize(mesh->num_vertices);
            for (size_t v = 0; v < mesh->num_vertices; ++v) {
                ufbx_vec3 p = skinned ? mesh->skinned_position.values.data[v] : mesh->vertices.data[v];
                if (local) p = ufbx_transform_position(&M, p);
                o.P[v] = v3(p);
                if (!std::isfinite(o.P[v].x) || !std::isfinite(o.P[v].y) || !std::isfinite(o.P[v].z)) throw ImportError("the FBX mesh '" + o.name + "' has non-finite vertex positions");
            }
            const ufbx_vertex_vec3& nrm = skinned && mesh->skinned_normal.exists ? mesh->skinned_normal : mesh->vertex_normal;
            const bool nrmLocal = !(skinned && mesh->skinned_normal.exists) || mesh->skinned_is_local;
            const ufbx_vertex_vec2* uv0 = mesh->uv_sets.count > 0 ? &mesh->uv_sets.data[0].vertex_uv : nullptr;
            const ufbx_vertex_vec2* uv1 = mesh->uv_sets.count > 1 ? &mesh->uv_sets.data[1].vertex_uv : nullptr;
            const bool hasCol = mesh->vertex_color.exists;
            // Materials: per-instance list first (FBX allows instance overrides), else the mesh's.
            const ufbx_material_list& mats = node->materials.count ? node->materials : mesh->materials;
            for (size_t m = 0; m < mats.count; ++m)
                o.materials.push_back(mats.data[m] && mats.data[m]->name.length ? std::string(mats.data[m]->name.data, mats.data[m]->name.length)
                                                                                : "material" + std::to_string(m));
            for (size_t f = 0; f < mesh->faces.count; ++f) {
                const ufbx_face face = mesh->faces.data[f];
                if (face.num_indices < 2) continue;
                if (face.num_indices > (uint32_t)kMaxPolygonCorners) throw ImportError("the FBX mesh '" + o.name + "' has a polygon with more than 65,536 corners");
                for (uint32_t k = 0; k < face.num_indices; ++k) {
                    const size_t ix = face.index_begin + k;
                    o.corner.push_back((int32_t)mesh->vertex_indices.data[ix]);
                    if (nrm.exists) {
                        ufbx_vec3 n = ufbx_get_vertex_vec3(&nrm, ix);
                        if (nrmLocal) n = ufbx_transform_direction(&NM, n);
                        o.cN.push_back(normalize(v3(n)));
                    }
                    if (uv0 && uv0->exists) { ufbx_vec2 t = ufbx_get_vertex_vec2(uv0, ix); o.cUv.push_back(Vec2((float)t.x, 1.0f - (float)t.y)); }
                    if (uv1 && uv1->exists) { ufbx_vec2 t = ufbx_get_vertex_vec2(uv1, ix); o.cUv2.push_back(Vec2((float)t.x, 1.0f - (float)t.y)); }
                    if (hasCol) { ufbx_vec4 c = ufbx_get_vertex_vec4(&mesh->vertex_color, ix); o.cCd.push_back(Vec4((float)c.x, (float)c.y, (float)c.z, (float)c.w)); }
                }
                int mat = -1;
                if (mesh->face_material.count == mesh->num_faces && f < mesh->face_material.count) {
                    const uint32_t mi = mesh->face_material.data[f];
                    if (mi < o.materials.size()) mat = (int)mi;
                }
                o.addPrim(face.num_indices >= 3, mat);
            }
            o.hasAlpha = hasCol;
            if (o.materials.empty()) o.primMaterial.clear();
            out.objects.push_back(std::move(o));
        }
        return out;
    }
};

} // namespace

std::shared_ptr<ParsedFile> readFbx(const char* data, size_t size, const std::string& path) {
    (void)path;
    ufbx_load_opts opts{};
    opts.load_external_files = false;
    opts.ignore_embedded = true;
    opts.file_format = UFBX_FILE_FORMAT_FBX;
    opts.target_axes = ufbx_axes_right_handed_y_up;
    opts.target_unit_meters = 1.0;
    opts.space_conversion = UFBX_SPACE_CONVERSION_MODIFY_GEOMETRY;
    opts.temp_allocator.memory_limit = (size_t)1 << 32;
    opts.result_allocator.memory_limit = (size_t)1 << 32;
    opts.evaluate_skinning = false;
    ufbx_error err{};
    ScenePtr scene(ufbx_load_memory(data, size, &opts, &err));
    if (!scene) throw ImportError("cannot parse FBX: " + errorText(err));
    auto f = std::make_shared<ParsedFbx>();
    f->format = "fbx";
    f->axisFromFile = true;
    // Clips: animation stacks that actually animate something.
    const bool anyCurves = scene->anim_curves.count > 0;
    if (anyCurves) {
        for (size_t i = 0; i < scene->anim_stacks.count; ++i) {
            const ufbx_anim_stack* st = scene->anim_stacks.data[i];
            ClipInfo ci;
            ci.name = st->name.length ? std::string(st->name.data, st->name.length) : "stack" + std::to_string(i);
            ci.start = st->time_begin;
            ci.end = std::max(st->time_begin, st->time_end);
            f->clips.push_back(ci);
        }
    }
    f->scene = std::move(scene);
    f->rest = f->clips.empty() ? ParsedFbx::extract(*f->scene) : f->evaluate(0, f->clips[0].start);
    f->bytes = f->rest.memoryUsage() + size * 4;
    return f;
}

} // namespace vfx::meshio
