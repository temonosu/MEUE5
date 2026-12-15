// Built-in documentation for agents and users (MCP get_guide tool, MCP resources, GUI help).
#include "core/expr.h"
#include "session/session.h"

namespace vfx {
namespace {

const char* kOverview = R"MD(# VFXTool overview

VFXTool builds real-time VFX assets for Unreal Engine 5 procedurally, Houdini style: a graph of nodes,
each node cooks one piece of data from its inputs and parameters. Nothing is destructive; change a
parameter and everything downstream updates.

## Data types (a connection carries exactly one)
- geometry (`geo.*`): points / vertices / primitives (polygons or polylines) with named attributes
  (P, N, uv, Cd, Alpha, pscale, v, age, life, id, curveu, width, piece ...). Units are metres,
  right-handed, Y up.
- image (`img.*`): float RGBA, linear values. Pixel (0,0) and UV (0,0) are the TOP-LEFT corner.
- volume (`vol.*`): dense 3D grid, scalar (density) or vector (velocity / force field).
- `sim.*` nodes are simulations (particles, 2D/3D smoke); `out.*` nodes write files for UE5.

## How to work (agents)
1. `list_recipes` -> `apply_recipe` if a recipe is close to what is wanted; otherwise
   `list_node_types` (filter by category) and `describe_node_type` for exact parameter names.
2. Build the network with ONE `edit_graph` call (create nodes with params + inputs), e.g.
   `{"operations": [
      {"op": "create", "type": "img.noise", "name": "noise", "params": {"scale": 6, "offset": [0, 0, "=$T"]}},
      {"op": "create", "type": "img.ramp", "name": "fire", "inputs": {"image": "noise"}, "display": true},
      {"op": "create", "type": "geo.merge", "name": "all", "inputs": {"0": ["ring", "dome"]}}],
     "inspect": "fire"}`
   `inputs` maps an input port (its name from `describe_node_type`, or its index as "0") to the
   source node, `"node.output"` for a specific output, or a list for multi inputs. Parameters not
   mentioned keep their defaults, and results list only the non-default ones.
3. Verify: `inspect_node` (numbers: counts, bounds, value ranges) and `render_preview`
   (a picture; use `frames` for a contact sheet of an animation, `tile: 2` to check seams).
4. Iterate with `set_params`. `undo` reverts a bad step.
5. Finish with an `out.*` node per asset and `export_assets`, then tell the user to run the
   generated `import_to_unreal.py` inside the Unreal Editor.

## Time
Frames start at 0. The project has a frame range and fps (`get_project`). Any numeric parameter can be
animated with an expression: `"=$F"` (frame), `"=$T"` (seconds), `"=$TN"` (0..1 over the range).
Nodes become time dependent automatically. Simulations step from their start frame.
`img.flipbook` / `out.flipbook` bake an animated image into a SubUV atlas; `img.accumulate` bakes an
animation into a single threshold (dissolve) map.

## Conventions that matter for UE5
- Effect meshes: UVs are normalised 0..1 with u along the flow direction (so a panning texture
  moves along the effect) and v across; fades are stored in vertex colour (Cd) and Alpha.
- Textures that will tile must stay tileable: generators are tileable by default and filters wrap.
- Greyscale + colour ramp: author masks/noise in greyscale, colourise with `img.ramp`, or keep them
  greyscale and pack up to four into one RGBA texture with `img.channelpack`.
- Vector data in images (flow maps, motion vectors) is stored as RG = 0.5 + 0.5 * v.

Other guide topics: `expressions`, `workflows`, `export`.
)MD";

const char* kExpressions = R"MD(# Expressions and snippets (VEXpr)

A small VEX-like language used in two places.

## 1. Parameter expressions
Any numeric parameter component accepts an expression instead of a number. In JSON write it as a string
starting with `=`: `{"radius": "=1 + 0.2*sin($T*6)"}` or per component `{"translate": [0, "=$F*0.1", 0]}`.

Variables: `$F` frame, `$T` time in seconds, `$TN` normalised time 0..1 over the frame range,
`$FPS`, `$FSTART`, `$FEND`, `$NFRAMES`, `$TINC` (1/fps), `$PI`, plus every project global as `$NAME`
(`set_project_settings {"globals": {"SPEED": 2}}` -> `$SPEED`).

## 2. Wrangle snippets (`geo.wrangle`, `img.wrangle`, `vol.wrangle`, `step_code` of sim.particles,
   the `expression` of geo.delete)
Statements run once per element (point / primitive / pixel / voxel), in parallel.

```
// geo.wrangle (run over points)
float t = fit(@P.y, 0, 2, 0, 1);            // locals: float int vector2 vector vector4
@P += @N * noise(@P * 3 + $T) * ch("a");    // ch("param") reads this node's own parameter
@Cd = chramp("color_ramp", t).xyz;          // chramp samples a ramp parameter
@Alpha = 1 - t;
if (@ptnum % 2 == 0) { @pscale *= 0.5; }
```

- `@name` reads/writes an attribute of the current element. Writing a new attribute creates it.
  Type prefixes for new attributes: `f@` float, `u@` vector2, `v@` vector, `p@` vector4, `i@` int.
  Well-known names have their natural type (P, N, v, Cd = vector; uv = vector2; orient = vector4).
- Built-in variables: `@ptnum` / `@primnum` / `@elemnum` (element index), `@numelem`, `@Frame`, `@Time`.
- Vectors: `set(x, y, z)`, `{x, y, z}` literals, swizzles `.x .xy .xyz .rgb`, component-wise operators.
- Control flow: `if / else`, `for (int i = 0; i < n; i++)`, `while`; operators `+ - * / % < > == != && || !`
  and `cond ? a : b`.
- Image snippets: `@C` (rgba, read/write), `@uv`, `@x`, `@y`, `@resx`, `@resy`, `tex(input, u, v)` samples
  an input image. Volume snippets: `@P`, `@ix @iy @iz`, `@density` (scalar) or `@v` (vector).
- Nodes with a snippet expose spare parameters `a b c d` (float), `va` (vector), `ramp`, `color_ramp`
  for `ch()` / `chramp()` so the look can be tuned without editing code.
- `int` locals hold whole numbers (stored values are truncated towards zero); arithmetic itself is
  always floating point, so `7 / 2` is 3.5 and `int k = 7 / 2;` is 3.
- Not supported: user-defined functions, arrays, strings (other than the names given to `ch`,
  `chramp` and attribute access) and `break` / `continue`. Repeat the expression or use a loop.

## Functions
)MD";

const char* kWorkflows = R"MD(# Workflows for common game VFX assets

Node names below are real node types; call `describe_node_type` for parameters.

## Tileable noise / masks (the base of almost everything)
`img.noise` (perlin / worley bases, fbm / ridged / billow; tileable) -> shape it with `img.levels`,
`img.histogramscan`, `img.blend`, `img.noisewarp` / `img.warp` (domain warping gives flame- and
smoke-like wisps), `img.blur`, `img.polar` (turn horizontal streaks into rings and shockwaves).
Check seams with `render_preview {tile: 2}`.

## Greyscale + ramp, channel packing
Keep textures greyscale and colour them in the material, or bake colour with `img.ramp` (gradient map).
Pack up to four masks into one texture with `img.channelpack` and export with
`out.texture {srgb: false, compression: "masks"}`.

## Dissolve / erosion (threshold) map
A threshold map stores WHEN each pixel disappears, so one texture gives a full dissolve animation:
in UE compare it with a 0..1 parameter. Build it from a static gradient + noise
(`img.gradient` + `img.blend` + `img.levels`), or bake any animation into one with
`img.accumulate {mode: "threshold_time"}`. Finish with `img.equalize`: it spreads the values evenly
over 0..1, so the dissolve progresses at a constant rate (a threshold of 0.3 removes 30% of the area)
whatever noise the map was built from. Preview with `img.threshold` animating `threshold`.

## Flow map
`img.flowmap` (vortex, radial, direction, noise, or from a height image). RG = 0.5 + 0.5 * dir.
Export with `out.texture {srgb: false, role: "flow"}`.

## Flipbook (SubUV) texture
Any animated image network -> `out.flipbook {columns, rows}`. Sources: animated noise networks,
`sim.smoke2d` (2D smoke / fire: outputs density, velocity, temperature -> colour with `img.ramp`),
`img.render` (render particles or meshes to sprites), `img.rendervolume` (render `sim.smoke3d`).
Set the project frame range to columns * rows frames. `loop_blend` makes it loop;
`motion_vectors: true` also writes a motion-vector atlas for smooth frame blending at low frame counts.
Preview playback with `img.subuv`.
Simulations step from their `start_frame`, so cooking a late frame in a fresh session costs the whole
run up to it. For a flipbook that should already be burning in its first cell, pre-roll the sim:
`start_frame: "=$FSTART - 30"`. Fast flames need `substeps: 2` or more (banding otherwise), and a
plume that drifts sideways after a second is cured by a higher `velocity_damping` (about 1.5).

## Six-way lit smoke
`sim.smoke3d` (or `vol.shape` + `vol.noise` for a static puff) -> two `img.rendervolume` nodes with
`output: "sixway_positive"` and `"sixway_negative"` -> `out.flipbook` each. The six light directions
are blended by the UE material to light the sprite from any direction. Where the opacity is 0 the
six-way RGB is 1 (fully lit) by construction: an RGB-only preview shows a white box the size of the
simulation domain, which is correct; judge the result in the RGBA view.

## Effect meshes (slashes, rings, beams, tornados, trails)
Generators with flow-aligned UVs: `geo.slash`, `geo.disk` (ring / shockwave), `geo.tube` (beam, pillar,
dome with `geo.sphere {v_range}`), `geo.sweep` over a curve (`geo.spiral`, `geo.curve`, `geo.lightning`,
`geo.circle`, `geo.streamlines`) with `width_ramp` for tapering, `geo.revolve`, `geo.crossplanes`.
Shape them with `geo.twist`, `geo.bend`, `geo.taper`, `geo.mountain`; write fades with
`geo.color {mode: "ramp", source: "uv_x"}` (vertex colour + Alpha). Export with `out.mesh`.
Preview with `render_preview {blend: "additive", texture: "<image node>"}`.

## Particles for Niagara
`sim.particles` (emission, gravity, drag, turbulence, vortex, vector-field input, ramps over life)
-> `out.pointcache` (.hbjson for the Houdini Niagara plugin), or render them:
`img.render {points: "sprites"}` -> `out.flipbook`.

## Vector fields for Niagara
`vol.curlnoise`, `vol.vortex`, `vol.radial`, combined with `vol.combine` / `vol.math`, or the
`velocity` output of `sim.smoke3d` -> `out.vectorfield` (.fga). Visualise with `geo.streamlines`.

## Destruction and vertex animation textures (VAT)
`geo.voronoifracture` (box-like shapes) -> `geo.explode` (ballistic pieces) -> `out.vat {mode: "rigid"}`.
Deforming meshes with constant topology (waving, morphing: `geo.mountain` with animated offset,
`geo.blend`) -> `out.vat {mode: "soft"}`.
)MD";

const char* kExport = R"MD(# Exporting to Unreal Engine 5

Add one `out.*` node per asset, then call `export_assets`. Files go to the project's export
directory together with `export_manifest.json` and `import_to_unreal.py`.

| Node | File | UE asset |
|---|---|---|
| `out.texture` | T_<name>.png / .tga / .exr / .hdr | Texture2D (sRGB, compression, tiling set by the script) |
| `out.flipbook` | T_<name>_SubUV<c>x<r>.png (+ T_<name>_MV.png) | SubUV texture (+ motion vectors) and a basic sprite material |
| `out.mesh` | SM_<name>.glb / .fbx / .obj | Static Mesh (vertex colours and UVs kept) |
| `out.vat` | position / normal / rotation textures + SM_<name>_VAT.glb + .json + .ush | Vertex animation set |
| `out.vectorfield` | VF_<name>.fga | Vector Field (Niagara "Sample Vector Field") |
| `out.pointcache` | PC_<name>.hbjson | Houdini Niagara point cache |

Texture settings that matter:
- `srgb: true` only for colour; masks, flow maps, normal maps and other data use `srgb: false`.
- `compression`: `default` (colour), `masks` (packed linear channels), `grayscale`, `normalmap`,
  `hdr` (float data), `vector_displacement`, `bc7`.
- Flipbooks: SubUV cells are ordered row by row from the top-left, exactly as Niagara / Cascade expect.

Importing: in the Unreal Editor enable the "Python Editor Script Plugin", then run in the Output Log
`py "<export dir>/import_to_unreal.py"`. Assets are created under the project's `ue_content_path`
(default /Game/VFX/Generated; change with `set_project_settings`). Re-running re-imports in place.

Coordinates are converted automatically (internal metres, Y-up, right-handed -> Unreal centimetres,
Z-up, left-handed).
)MD";

} // namespace

const std::vector<std::pair<std::string, std::string>>& Session::guideTopics() {
    static const std::vector<std::pair<std::string, std::string>> topics = {
        {"overview", "Overview: data model, conventions, how to work"},
        {"expressions", "Expression and snippet language (VEXpr)"},
        {"workflows", "Workflows for common game VFX assets"},
        {"export", "Exporting to Unreal Engine 5"},
    };
    return topics;
}

std::string Session::guide(const std::string& topic) {
    if (topic == "overview") return kOverview;
    if (topic == "workflows") return kWorkflows;
    if (topic == "export") return kExport;
    if (topic == "expressions") {
        std::string text = kExpressions;
        std::string line;
        for (const std::string& f : exprBuiltinFunctions()) {
            if (line.size() + f.size() > 92) {
                text += line + "\n";
                line.clear();
            }
            line += (line.empty() ? "" : ", ") + f;
        }
        text += line + "\n\n";
        text += "Notable: `fit(v, a, b, c, d)` remap, `lerp`/`mix`, `smoothstep`, `clamp`, `noise(p)` (0..1), `fbm(p, octaves)`,\n"
                "`curlnoise(p)` (vector), `rand(seed)` (0..1, deterministic), `length`, `normalize`, `dot`, `cross`, `hsvtorgb`.\n";
        return text;
    }
    throw CommandError("unknown guide topic '" + topic + "' (topics: overview, expressions, workflows, export)");
}

std::string Session::serverInstructions() {
    // Clients may truncate instructions: the first sentences carry the essentials.
    return "VFXTool: procedural VFX authoring for Unreal Engine 5 (Houdini-style node graph for textures, flipbooks, effect meshes, "
           "particles, vector fields). Workflow: list_recipes/apply_recipe or list_node_types + describe_node_type -> build with "
           "edit_graph -> check with inspect_node and render_preview -> add out.* nodes -> export_assets. Call get_guide "
           "(topics: overview, expressions, workflows, export) before building something non-trivial. Parameters accept "
           "expressions written as \"=expr\" ($F frame, $T seconds). Images: (0,0) is top-left, linear RGBA. Geometry: metres, Y-up.";
}

} // namespace vfx
