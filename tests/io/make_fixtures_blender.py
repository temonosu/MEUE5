# Generates tests/io/data fixtures with headless Blender. Usage:
#   Blender -b --factory-startup --python make_fixtures.py -- <outdir>
import bpy, bmesh, json, math, sys, os
out = sys.argv[sys.argv.index("--") + 1]
os.makedirs(out, exist_ok=True)

def reset():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    sc = bpy.context.scene
    sc.render.fps = 30
    sc.frame_start = 0
    sc.frame_end = 10
    return sc

def yup(v):  # Blender world (Z-up) -> glTF / internal (Y-up)
    return [round(v[0], 6), round(v[2], 6), round(-v[1], 6)]

def evaluated(obj, frames):
    sc = bpy.context.scene
    res = {}
    for f in frames:
        sc.frame_set(f)
        dg = bpy.context.evaluated_depsgraph_get()
        ev = obj.evaluated_get(dg)
        me = ev.to_mesh()
        mw = ev.matrix_world
        res[str(f)] = [yup(mw @ v.co) for v in me.vertices]
        ev.to_mesh_clear()
    return res

def exports(name, gltf=True, fbx=True, fbx_axes=("Y", "Z")):
    if gltf:
        bpy.ops.export_scene.gltf(filepath=os.path.join(out, name + ".glb"), export_format='GLB')
    if fbx:
        bpy.ops.export_scene.fbx(filepath=os.path.join(out, name + ".fbx"), axis_forward=fbx_axes[0], axis_up=fbx_axes[1],
                                 add_leaf_bones=False, bake_anim=True, bake_anim_use_all_actions=False,
                                 bake_anim_use_nla_strips=False, bake_anim_force_startend_keying=True)

expected = {}

# ---------------------------------------------------------------- 1. skinned bar (2 bones)
sc = reset()
bm = bmesh.new()
rings = []
for k in range(5):  # z = 0, 0.5, ..., 2
    z = k * 0.5
    rings.append([bm.verts.new((x, y, z)) for (x, y) in ((-0.1, -0.1), (0.1, -0.1), (0.1, 0.1), (-0.1, 0.1))])
for k in range(4):
    a, b = rings[k], rings[k + 1]
    for i in range(4):
        j = (i + 1) % 4
        bm.faces.new((a[i], a[j], b[j], b[i]))
bm.faces.new(list(reversed(rings[0])))
bm.faces.new(rings[4])
me = bpy.data.meshes.new("BarMesh")
bm.to_mesh(me)
bar = bpy.data.objects.new("Bar", me)
sc.collection.objects.link(bar)
arm_data = bpy.data.armatures.new("Rig")
arm = bpy.data.objects.new("Rig", arm_data)
sc.collection.objects.link(arm)
bpy.context.view_layer.objects.active = arm
bpy.ops.object.mode_set(mode='EDIT')
b1 = arm_data.edit_bones.new("Lower"); b1.head = (0, 0, 0); b1.tail = (0, 0, 1)
b2 = arm_data.edit_bones.new("Upper"); b2.head = (0, 0, 1); b2.tail = (0, 0, 2); b2.parent = b1; b2.use_connect = True
bpy.ops.object.mode_set(mode='OBJECT')
g1 = bar.vertex_groups.new(name="Lower")
g2 = bar.vertex_groups.new(name="Upper")
for v in me.vertices:
    z = v.co.z
    w2 = min(1.0, max(0.0, (z - 0.5) / 1.0))  # 0 below 0.5, 1 above 1.5
    if 1 - w2 > 0: g1.add([v.index], 1 - w2, 'REPLACE')
    if w2 > 0: g2.add([v.index], w2, 'REPLACE')
bar.parent = arm
mod = bar.modifiers.new("Armature", 'ARMATURE')
mod.object = arm
pb = arm.pose.bones["Upper"]
pb.rotation_mode = 'XYZ'
for f, ang in ((0, 0.0), (10, 90.0)):
    pb.rotation_euler = (math.radians(ang), 0, 0)
    pb.keyframe_insert("rotation_euler", frame=f)
pl = arm.pose.bones["Lower"]
pl.rotation_mode = 'XYZ'
for f, ang in ((0, 0.0), (10, -30.0)):
    pl.rotation_euler = (0, math.radians(ang), 0)
    pl.keyframe_insert("rotation_euler", frame=f)
for fc in arm.animation_data.action.fcurves if hasattr(arm.animation_data.action, "fcurves") else []:
    for kp in fc.keyframe_points: kp.interpolation = 'LINEAR'
try:
    for layer in arm.animation_data.action.layers:
        for strip in layer.strips:
            for cb in strip.channelbags:
                for fc in cb.fcurves:
                    for kp in fc.keyframe_points: kp.interpolation = 'LINEAR'
except AttributeError:
    pass
expected["skin"] = evaluated(bar, [0, 3, 5, 10])
exports("skin_bar", fbx_axes=("Y", "Z"))

# ---------------------------------------------------------------- 2. morph target plane
sc = reset()
bpy.ops.mesh.primitive_plane_add(size=2)
pl = bpy.context.active_object
pl.name = "MorphPlane"
pl.shape_key_add(name="Basis")
k = pl.shape_key_add(name="Up")
for d in k.data: d.co.z += 1.0
k.value = 0.0; k.keyframe_insert("value", frame=0)
k.value = 1.0; k.keyframe_insert("value", frame=10)
def linearize(idb):
    ad = idb.animation_data
    if not ad or not ad.action: return
    act = ad.action
    curves = list(getattr(act, "fcurves", []))
    try:
        for layer in act.layers:
            for strip in layer.strips:
                for cb in strip.channelbags: curves += list(cb.fcurves)
    except AttributeError: pass
    for fc in curves:
        for kp in fc.keyframe_points: kp.interpolation = 'LINEAR'
linearize(pl.data.shape_keys)
expected["morph"] = evaluated(pl, [0, 5, 10])
exports("morph_plane", fbx_axes=("Y", "Z"))

# ---------------------------------------------------------------- 3. static cube: 2 materials, UVs, 2 objects
sc = reset()
bpy.ops.mesh.primitive_cube_add(size=2, location=(1, 2, 3))
cube = bpy.context.active_object
cube.name = "CubeA"
m1 = bpy.data.materials.new("Red"); m2 = bpy.data.materials.new("Blue")
cube.data.materials.append(m1); cube.data.materials.append(m2)
for i, p in enumerate(cube.data.polygons): p.material_index = 1 if i < 2 else 0
bpy.ops.mesh.primitive_uv_sphere_add(radius=0.5, location=(-2, 0, 0.5), segments=8, ring_count=4)
sph = bpy.context.active_object
sph.name = "SphereB"
def bounds(objs):
    pts = [yup(o.matrix_world @ v.co) for o in objs for v in o.data.vertices]
    return [min(p[i] for p in pts) for i in range(3)], [max(p[i] for p in pts) for i in range(3)]
expected["static"] = {"bounds": bounds([cube, sph]), "cube_bounds": bounds([cube]),
                      "cube_points": len(cube.data.vertices), "cube_faces": len(cube.data.polygons),
                      "sphere_points": len(sph.data.vertices), "sphere_faces": len(sph.data.polygons)}
exports("static_scene", fbx_axes=("Y", "Z"))
bpy.ops.wm.obj_export(filepath=os.path.join(out, "static_scene.obj"), export_materials=False)
# PLY / STL of the cube only (with a colour attribute for PLY)
for o in bpy.context.scene.objects: o.select_set(o == cube)
bpy.context.view_layer.objects.active = cube
col = cube.data.color_attributes.new("Col", 'BYTE_COLOR', 'POINT')
for i, c in enumerate(col.data): c.color = (i / 7.0, 0.5, 1 - i / 7.0, 1.0)
bpy.ops.wm.ply_export(filepath=os.path.join(out, "cube_ascii.ply"), ascii_format=True, export_selected_objects=True, export_colors='LINEAR')
bpy.ops.wm.ply_export(filepath=os.path.join(out, "cube_binary.ply"), ascii_format=False, export_selected_objects=True, export_colors='LINEAR')
bpy.ops.wm.stl_export(filepath=os.path.join(out, "cube_binary.stl"), ascii_format=False, export_selected_objects=True)
expected["cube_ply_colors"] = sorted([[round(c.color[0], 4), round(c.color[1], 4), round(c.color[2], 4)] for c in col.data])

with open(os.path.join(out, "blender_expected.json"), "w") as f:
    json.dump(expected, f, indent=1)
print("FIXTURES DONE", bpy.app.version_string)
