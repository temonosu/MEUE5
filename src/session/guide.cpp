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
- `flow.*` nodes structure a graph: `flow.subnet` holds its own inner graph, `flow.repeat` and
  `flow.foreach` run theirs in a loop, and reusable assets appear as node types `asset.<name>`
  (`list_assets`). Nodes inside are addressed by path, e.g. `"subnet1/noise1"`; `get_graph {parent}`
  lists them. See the `subnets` topic.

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
3. When an effect needs hand-drawn, illustrative or ornate motifs (magic circles, runes, emblems,
   stylised decals) that are awkward to build procedurally and you have an image-generation tool,
   generate the image, save it to disk and load it with `img.load` (then colourise, warp, pack or
   composite it with procedural nodes; see `workflows`).
4. Verify: `inspect_node` (numbers: counts, bounds, value ranges) and `render_preview`
   (a picture; use `frames` for a contact sheet of an animation, `tile: 2` to check seams).
5. Iterate with `set_params`. `undo` reverts a bad step.
6. Finish with an `out.*` node per asset and `export_assets`, then tell the user to run the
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

Other guide topics: `expressions`, `workflows`, `subnets`, `export`.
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
- Inside a subnet, loop or asset `ch("../name")` reads a promoted parameter of the container
  (`ch("../../name")` two levels up, `ch("../name.y")` one component), in snippets and expressions alike.
- `int` locals hold whole numbers (stored values are truncated towards zero); arithmetic itself is
  always floating point, so `7 / 2` is 3.5 and `int k = 7 / 2;` is 3.
- Not supported: user-defined functions, arrays, strings (other than the names given to `ch`,
  `chramp` and attribute access) and `break` / `continue`. Repeat the expression or use a loop.

## Functions
)MD";

// One entry per workflow section, in the order they appear in the guide. To document a new workflow add
// an entry here; node types written as `prefix.name` are checked against the registry by the tests.
struct GuideSection {
    const char* title;
    const char* body;
};

const char* kWorkflowsIntro = R"MD(# Workflows for common game VFX assets

Node names below are real node types; call `describe_node_type` for parameters.
)MD";

const GuideSection kWorkflowSections[] = {
    {"Tileable noise / masks (the base of almost everything)", R"MD(`img.noise` (perlin / worley bases, fbm / ridged / billow; tileable) -> shape it with `img.levels`,
`img.histogramscan`, `img.blend`, `img.noisewarp` / `img.warp` (domain warping gives flame- and
smoke-like wisps), `img.blur`, `img.polar` (turn horizontal streaks into rings and shockwaves).
Check seams with `render_preview {tile: 2}`.
)MD"},
    {"Greyscale + ramp, channel packing", R"MD(Keep textures greyscale and colour them in the material, or bake colour with `img.ramp` (gradient map).
Pack up to four masks into one texture with `img.channelpack` and export with
`out.texture {srgb: false, compression: "masks"}`.
)MD"},
    {"Dissolve / erosion (threshold) map", R"MD(A threshold map stores WHEN each pixel disappears, so one texture gives a full dissolve animation:
in UE compare it with a 0..1 parameter. Build it from a static gradient + noise
(`img.gradient` + `img.blend` + `img.levels`), or bake any animation into one with
`img.accumulate {mode: "threshold_time"}`. Finish with `img.equalize`: it spreads the values evenly
over 0..1, so the dissolve progresses at a constant rate (a threshold of 0.3 removes 30% of the area)
whatever noise the map was built from. Preview with `img.threshold` animating `threshold`.
)MD"},
    {"Flow map", R"MD(`img.flowmap` (vortex, radial, direction, noise, along_u for jets and beams, or from a height image).
RG = 0.5 + 0.5 * dir (+R = +u, +G = +v = down); `phase_noise: true` adds a 0..1 phase-noise channel in B.
Export with `out.texture {srgb: false, role: "flow", compression: "bc7", address: "wrap", channels: "rgb"}`.
To see the motion, connect it to the `flowmap` input of `fx.sprite`, `fx.mesh`, `fx.ribbon` or `fx.beam`:
`flow_strength` (UV moved per period at |v| = 1, 0.05-0.3), `flow_period` (seconds), `flow_phase_noise`
(breaks up the cross-fade pulse), `flow_target: "base" | "erosion" | "both"`. Single images only (not flipbooks
or six-way). `out.effect` builds the same two-phase flow into the UE materials (FlowTex, FlowStrength,
FlowPeriod, FlowPhaseNoise). Recipes: `flowmap_water` (the texture), `energy_cannon_flow` (on beams and sprites).
)MD"},
    {"Flipbook (SubUV) texture", R"MD(Any animated image network -> `out.flipbook {columns, rows}`. Sources: animated noise networks,
`sim.smoke2d` (2D smoke / fire: outputs density, velocity, temperature -> colour with `img.ramp`),
`img.render` (render particles or meshes to sprites), `img.rendervolume` (render `sim.smoke3d`).
Set the project frame range to columns * rows frames. `loop_blend` makes it loop;
`motion_vectors: true` also writes a motion-vector atlas for smooth frame blending at low frame counts.
Preview playback with `img.subuv`.
Simulations step from their `start_frame`, so cooking a late frame in a fresh session costs the whole
run up to it. For a flipbook that should already be burning in its first cell, pre-roll the sim:
`start_frame: "=$FSTART - 30"`. Fast flames need `substeps: 2` or more (banding otherwise), and a
plume that drifts sideways after a second is cured by a higher `velocity_damping` (about 1.5).
)MD"},
    {"Six-way lit smoke", R"MD(`sim.smoke3d` (or `vol.shape` + `vol.noise` for a static puff) -> two `img.rendervolume` nodes with
`output: "sixway_positive"` and `"sixway_negative"` -> `out.flipbook` each. The six light directions
are blended by the UE material to light the sprite from any direction. Where the opacity is 0 the
six-way RGB is 1 (fully lit) by construction: an RGB-only preview shows a white box the size of the
simulation domain, which is correct; judge the result in the RGBA view.
)MD"},
    {"Effect meshes (slashes, rings, beams, tornados, trails)", R"MD(Generators with flow-aligned UVs: `geo.slash`, `geo.disk` (ring / shockwave), `geo.tube` (beam, pillar,
dome with `geo.sphere {v_range}`), `geo.sweep` over a curve (`geo.spiral`, `geo.curve`, `geo.lightning`,
`geo.circle`, `geo.streamlines`) with `width_ramp` for tapering, `geo.revolve`, `geo.crossplanes`.
Shape them with `geo.twist`, `geo.bend`, `geo.taper`, `geo.mountain`; write fades with
`geo.color {mode: "ramp", source: "uv_x"}` (vertex colour + Alpha). Export with `out.mesh`.
Preview with `render_preview {blend: "additive", texture: "<image node>"}`.
)MD"},
    {"External and AI-generated images", R"MD(Procedural nodes excel at tileable noise, simulations, flow maps, dissolve masks and effect meshes,
whereas ornate, hand-drawn or illustrative motifs (magic circles, runes, emblems, calligraphic or
stylised decals, bespoke silhouettes) are often better authored as images. If you have an
image-generation tool, generate the asset yourself, save it to disk (e.g. under the project's
`textures/` folder), and bring it into the graph with `img.load` (PNG / JPG / TGA / BMP / HDR /
EXR, up to 8192 px; relative paths resolve against the project directory).
Authoring tips for VFXTool / UE5:
- Prefer a transparent PNG or a high-contrast white/greyscale motif on a pure black (`#000000`)
  background: convert luminance to alpha with `img.shuffle` / `img.levels` / `img.threshold`, and
  recolour freely with `img.ramp`.
- Leave padding around sprites and decals so edges do not clip. For seamless textures, prompt for
  tiling and check seams with `render_preview {tile: 2}` (blend seams with `img.maketileable` if needed).
- Colour space: keep `img.load {srgb_to_linear: true}` for colour artwork; set `false` for data
  maps (masks, height, normal maps).
- Combine with procedural nodes (`img.levels`, `img.ramp`, `img.noisewarp`, `img.normalmap`,
  `img.bloom`, `img.toon`, `img.channelpack`) and feed into `fx.sprite`, `fx.decal`, `fx.mesh` or
  export with `out.texture` / `out.effect`.
`img.load` watches file size and modification time, so overwriting the same path automatically
reloads the image and recooks downstream nodes when you next inspect, preview or export. Always
pass a path that actually exists on disk rather than guessing a filename.
)MD"},
    {"External meshes", R"MD(`geo.load` reads OBJ / glTF / GLB / FBX / PLY / STL. Animated glTF/FBX and numbered sequences
(`mesh.$F4.obj`, `mesh.####.obj`) follow the project frame by default (`follow_frame`); static files cook
once. Turn `follow_frame` off and set `frame` to freeze a pose. Follow it with `geo.matchsize` to size and
ground the import.
)MD"},
    {"Particles for Niagara", R"MD(`sim.particles` (emission, gravity, drag, turbulence, vortex, vector-field input, ramps over life)
-> `out.pointcache` (.hbjson for the Houdini Niagara plugin), or render them:
`img.render {points: "sprites"}` -> `out.flipbook`.
)MD"},
    {"Vector fields for Niagara", R"MD(`vol.curlnoise`, `vol.vortex`, `vol.radial`, combined with `vol.combine` / `vol.math`, or the
`velocity` output of `sim.smoke3d` -> `out.vectorfield` (.fga). Visualise with `geo.streamlines`.
)MD"},
    {"Real volumes for UE (Heterogeneous Volume)", R"MD(`sim.smoke3d` (density / temperature / flame / velocity) -> `out.vdb` -> UE Sparse Volume Texture +
Heterogeneous Volume actor, instead of a flipbook. Start from the `explosion_vdb` recipe. Keep files small with
`vol.resample`, a larger `clip_threshold` or `frame_step 2`; add detail with `vol.upres` first. Import details:
guide topic `export`.
)MD"},
    {"Destruction and vertex animation textures (VAT)", R"MD(`geo.voronoifracture` (box-like shapes) -> `geo.explode` (ballistic pieces, closed form: no simulation)
-> `out.vat {mode: "rigid"}`.
Colliding pieces: `geo.voronoifracture` -> `sim.rigidbody` (pieces collide with each other, the ground and
an optional collider; glue + impulse for progressive breaking) -> `out.vat` in rigid mode; output 1 of
`sim.rigidbody` (one point per piece with orient, w, active, mass, size) -> `out.pointcache` for Niagara
mesh particles.
Deforming meshes with constant topology (waving, morphing: `geo.mountain` with animated offset,
`geo.blend`) -> `out.vat {mode: "soft"}`.
)MD"},
    {"Liquids", R"MD(Splashes and pours: `sim.liquid` (FLIP; `source_shape`, `emit_rate`, `initial_fill`, walls, `ground`) ->
`geo.particlesurface` (particles to a smooth mesh; `radius`, `voxel_size`, `smoothing`) -> `out.vat {mode: "fluid"}`
(the triangle count changes every frame). Water surfaces: `sim.ripple` (height waves from drops or points)
-> `img.normalmap` -> `out.flipbook`. Any mesh to a signed-distance volume: `vol.frommesh`; any volume back to
a mesh: `geo.isosurface`.
)MD"},
    {"Toon / anime-style effects", R"MD(Cel-shaded smoke, explosions and fire: `vol.puffs` (round billowy puffs; `mode` burst = one-shot
puff or explosion, stream = an exactly looping fire; the heat output goes to the renderer's temperature input) ->
`img.rendervolume` with `shading: "toon"` (`toon_bands`, `toon_ramp`, `toon_emission_bands` with `emission_ramp`,
`opacity_mode` hard, `outline_width`, `inner_line_width` for lines where puffs overlap, `rim_width`, `toon_smoothing`;
`toon_output: "data"` gives the raw G-buffer: light, opacity, heat, depth) -> `out.flipbook` (`supersample` 2,
`edge_padding`). Any image or flipbook, e.g. a 2D fire sim: `img.toon` (`bands`, `color_mode` ramp or tint, `alpha_mode`
hard, outline, band lines, rim; `wrap` repeat keeps tiles seamless). Recipes: `toon_smoke_puff`, `toon_explosion_flipbook`,
`anime_fire_loop`, `toon_stylize_fire2d`. In UE turn Sub UV frame blending off so the steps and lines stay crisp.
)MD"},
    {"Previewing the complete effect", R"MD(Layer the exported pieces the way UE will show them: `fx.sprite` (billboards with a flipbook, erosion,
flow map, `blend`), `fx.particles` (a particle sim as sprites or mesh instances), `fx.mesh` (an effect mesh with UV
scroll, distortion, fresnel, flow map), `fx.light`, `fx.ribbon` (ribbons along curves, behind moving points with
`source: trail`, swept by a 2-point blade line with `source: blade` for sword trails, or from ribbon-id particles;
width / colour / alpha along the length and over the age, stretched or tiled scrolling UVs), `fx.beam` (lasers
and electric arcs between two points with coherent jitter, strands, flicker and sag) and `fx.decal` (projected
decals, see the next section). The `geometry` output of `fx.ribbon` / `fx.beam` is the ribbon baked to
quads for `out.mesh` / `out.vat` (fixed topology with `resample_count`). Offset layers in time with
`fx.timeshift`, combine them with `fx.merge`, add environment, bloom, tone mapping and camera with
`fx.scene`. The viewport plays the scene;
`img.renderscene` renders it to an image. `out.effect` writes `FX_<name>.json`, and the UE import script
builds one `M_FX_<effect>_<layer>` material per layer from it (Niagara assembly steps are logged).
Those materials use particle expressions (ParticleSubUV, ParticleColor, Dynamic Parameter), so they need
Niagara. For use without particles set `out.effect {material_target: "standalone"}` (or `"both"`): each
layer also gets `M_FX_<effect>_<layer>_Standalone`, which plays on any static mesh or plane from its own
clock (parameters StartTime, Loop, EffectTime) and reads colour, erosion, flipbook frame and scale over
life from a baked `T_FX_<effect>_<layer>_Curves.exr`. `out.flipbook {material_target: ...}` does the
same for a single colour flipbook (`M_<name>_Standalone`).
Ribbon / beam layers get Niagara Ribbon Renderer / Dynamic Beam steps and materials with Used with Niagara
Ribbons (a soft band across the ribbon when untextured). Recipes: `sword_trail_complete`, `laser_beam_complete`.
)MD"},
    {"Decals (scorch, cracks, splatter, magic circles)", R"MD(Marks projected onto the ground and opaque meshes: `fx.decal`
(inputs texture, normal, emissive, erosion; `position`, `normal`, `rotation`, `size`, `aspect`, `projection_depth`,
`fade_in` / `fade_out`, `glow`, `erosion_mode: "dissolve" | "grow"`, `sort_priority`). Stamps: `img.scorch` (soot +
embers), `img.cracks` (mask, height -> `img.normalmap`, growth for `erosion_mode: "grow"`, glow), `img.splatter`
(mask + rounded height); pack colour + coverage with `img.channelpack` and export with
`out.texture {address: "clamp"}` (normal maps: `role: "normal"`, `compression: "normalmap"`). Decals land only on
the fx.scene ground and opaque `fx.mesh`, like UE. `out.effect` writes each decal's placement (`decal{}`: Unreal
location / rotator / Decal Size / Sort Order) and a curves texture; the import script builds
`M_FX_<effect>_<layer>` with Material Domain Deferred Decal and prints how to place it with a Decal Actor or a
Niagara Decal Renderer (it puts none in the level). Recipe: `ground_impact_decals`.
)MD"},
    {"Volumes in the effect (smoke, steam, fire jets)", R"MD(`fx.volume` puts a simulated volume into the composed effect: connect
`sim.smoke3d` density (and temperature / flame for emission) and place it with `translate` / `rotate` / `scale` /
`pivot`; `input_frame_mode: "layer"` replays the simulation from the layer's start (`input_start`, `input_speed`).
It is ray-marched with the same shading as `img.rendervolume` (`density_scale` per metre, `steps`, emission ramp or
black body, `flame_color`, up to 4 scene lights, `ambient_scale`), held out by opaque meshes and the ground, and
composited with the other layers. `fx.scene {volume_translucency: "behind_translucency"}` (UE default) draws
translucent layers over the volume; `"per_pixel"` orders them per pixel and needs Project Settings > Rendering >
Heterogeneous Volumes > "Composite with Translucency" in UE. Export (`out.effect`), `ue_output`: `"vdb"` writes an
OpenVDB sequence VDB_FX_<effect>_<layer> with a Volume material M_VDB_FX_... and the Heterogeneous Volume placement
steps (VDB import needs a Windows / Linux editor), `"flipbook"` renders the volume into a sprite flipbook layer
`<layer>_Flipbook`, `"both"` writes both (use one of them in UE). Recipe: `smoke_jet_volume`.
)MD"},
    {"Timing: markers and the Unreal Level Sequence", R"MD(Name the moments gameplay has to meet (fire, hit, gone) with
`fx.marker {frame: 45, name: "impact"}`, one node per moment, chained or joined with `fx.merge`. Markers travel with
the scene: `fx.timeshift` moves them with the effect, `inspect_node` lists them (`markers`) and the timeline shows them.
`out.effect {timeline: "sequence"}` (default) writes `FX_<name>_Timeline.json` (layer spans, reduced keys, markers,
camera, lights), `.csv` and `.svg` (a chart to look at or paste into a task), and the import script builds the Level
Sequence `LS_<name>`: scrub it in Sequencer and every frame number is the tool's, seen through the same camera. It needs
a particle-free material per layer: set `material_target: "standalone"` or `"both"`, otherwise only decals, lights,
the camera and the marks appear. Particle layers are not in it (they need Niagara): with an assembled `NS_<name>` in the
import folder the sequence plays that instead. `import_result.json` lists what is missing (`sequence_skipped`) and what
is approximated (`sequence_notes`). A re-import rebuilds `LS_<name>` in place, so add your own tracks to a duplicate.
In gameplay: Play To a marked frame by its name, or read seconds from the curve table `CT_<name>_Markers`.
All times are output time, with hit stops and time shifts already in them: add no slow-motion track.
)MD"},
    {"Impact (hit stop, camera shake, impact frames)", R"MD(`fx.impact` gives a hit its weight. Put it after `fx.scene`, before
`out.effect` / `img.renderscene`, and set three things: `frame` (the impact), `center` (world position of the hit) and
`strength` (0.5 = light hit, 2 = finishing blow). The defaults already hold the effect for 4 frames while the camera
shakes, punch the field of view in, show two inverted two-tone impact frames, then a flash, radial blur, colour fringes
and speed lines. The hold makes the timeline `stop_frames` longer: extend the project's end frame by as much. Switch
parts off with `shake`, `impact_frames`, `flash`, ...; for speed lines over a bright picture set a dark `lines_color`.
One `fx.impact` per hit: chain them, and count the second `frame` after the first one's hold. Look at single frames
(impact, +1, +2, +5, +12) with `render_preview` (post on): the effects are part of the preview, not of baked layers.
A warning says when impact frames and flashes exceed 3 full-screen flashes per second (photosensitivity): on the
`fx.impact`, on the `fx.merge`, loop or `fx.timeshift` that brings hits close together, and on `out.effect` for the whole
exported range. `fx.timeshift` hold / clip plays only the hits inside its range; loop repeats them. Export (`out.effect`):
the import script builds PP_<effect> (post-process material), CS_<effect> (camera shake) and MPC_<effect> (parameters),
keys the hit in the Level Sequence LS_<effect>, and logs the gameplay steps (Post Process Volume, ImpactTime, Start
Camera Shake, Custom Time Dilation).
)MD"},
    {"Quality", R"MD(Fire and explosions: `sim.smoke3d {combustion: true}` with `source_fuel`, `burn_rate`, `heat_output`,
`soot_output`, `advection: "maccormack"`; add small-scale detail with `vol.upres`. Rendering:
`img.rendervolume` with `multi_scatter`, `emission_mode: "blackbody"` and `detail_amount`. Post:
`img.bloom`, `img.tonemap`, `img.grade`. Flipbooks: `out.flipbook` with `supersample` (anti-aliasing),
`fit_to_content` (crop to the visible area), `edge_padding` (no dark halos), `mv_quality: "high"`.
)MD"},
    {"GPU renderer", R"MD(`set_renderer {backend: "cpu" | "gpu" | "auto"}` chooses the renderer for previews, the viewport and
the render nodes (CLI: `--renderer`, environment VFXTOOL_RENDERER). The CPU renderer is the deterministic
reference; the GPU one is much faster for volumes and effect scenes. Without a usable GPU it falls back to
the CPU and results carry a `renderer_note` saying why.
)MD"},
    {"Reusable building blocks and per-piece work", R"MD(Wrap a group of nodes that belongs together with `collapse_nodes`, expose its controls with
`promote_param` and keep it for other projects with `save_asset` (it becomes `asset.<name>`).
Built-in assets: `asset.wispy_noise`, `asset.radial_ring_mask` (image generators),
`asset.scatter_copy` (copies an instance over a surface), `asset.erode_trail` (smear loop).
To treat every fracture piece or every connected part separately (own UVs, own pivot, a value that
depends on the piece number), put the nodes into a `flow.foreach`; iterative build-up (growth,
erosion, trails) is a `flow.repeat`. Details and examples: guide topic `subnets`.
)MD"},
};

const char* kSubnets = R"MD(# Subnets, assets and loops

Four node types contain a graph of their own (they are "containers"):
`flow.subnet` (a group), `flow.repeat` and `flow.foreach` (loops), and asset instances `asset.<name>`.

## Addressing
- A node inside a container is named by its path from the top: `"ring_fx/noise1"`,
  `"ring_fx/inner_loop/blur1"`. Paths work wherever a node is expected (`set_params`, `connect`,
  `inspect_node`, `render_preview`, `delete_nodes` ...). Numeric ids are unique in the whole project.
- `get_graph` lists a container as ONE node with a `subnet` summary. `get_graph {parent: "ring_fx"}`
  lists the nodes inside. `create_node` and every `edit_graph` operation take `parent` too; plain node
  names then refer to that inner graph.
- Connections never cross a container's boundary. Data enters through an input node inside
  (`flow.input_geo`, `flow.input_image`, `flow.input_volume`, `flow.input_scene`) and leaves through an
  output node (`flow.output_geo`, `flow.output_image`, `flow.output_volume`, `flow.output_scene`). Each
  of them is one port of the container; the node's name is the port's name and `index` its position.

## Making and editing a subnet
- Easiest: build the nodes flat, then `collapse_nodes {nodes: ["blur1", "levels1"], name: "soften"}`.
  Everything is rewired and the result does not change. `expand_subnet` is the reverse.
- From scratch: `create_node {type: "flow.subnet", name: "fx"}`, then
  `edit_interface {node: "fx", inputs: [{name: "image", type: "image"}], outputs: [{name: "result", type: "image"}]}`,
  then create the inner nodes with `parent: "fx"` and connect them to the nodes `image` and `result`.
- Parameters: `promote_param {node: "soften/blur1", param: "radius"}` puts the parameter on the
  container with the same range, help and current value; set it with
  `set_params {node: "soften", params: {radius: 8}}`. `edit_interface` adds, renames, removes and
  reorders promoted parameters and ports.
- How inner nodes read a promoted parameter: numeric values with the expression `ch("../name")`
  (one component of a vector: `ch("../name.x")`; two levels up: `ch("../../name")`), other types
  (menus, strings, ramps, bools) with the value `{"link": "../name"}`. Snippets (wrangle code) read
  them the same way: `@P.y += ch("../amount");`.
- An error inside is reported on the container as `error in 'container/inner': message`; inspect the
  inner node by path to look at intermediate results.

## Assets (reusable containers)
- `save_asset {node: "soften", name: "soften", description: "...", category: "Image/Filter"}` writes
  `soften.vfxasset` (inner graph, ports, promoted parameters; their current values become the
  defaults). From then on `asset.soften` is a node type in every project: it shows up in
  `list_node_types`, `describe_node_type {type: "asset.soften"}` gives its parameters, and
  `create_node {type: "asset.soften"}` makes an instance. `list_assets` shows all assets and where
  they come from; `install_asset {path}` adds a .vfxasset file somebody else made.
- Where assets live (first match wins): `assets/` next to the project file (`scope: "project"`), the
  directories in the environment variable VFXTOOL_ASSET_PATH, the user's asset directory (default
  scope), built-in assets.
- Instances are locked: use their promoted parameters, look inside with `get_graph {parent}`, but the
  inner graph cannot be edited. `unlock_asset {node}` gives one instance its own editable copy; after
  editing, `save_asset {node}` writes the change back (every locked instance in the project follows)
  or `update_asset {node, revert: true}` throws the edits away.
- A project embeds the definitions it uses, so it opens and cooks without the asset files and does
  not change when an asset is updated elsewhere. `list_assets` reports `differs_from_library` when a
  newer definition exists; `update_asset {name}` adopts it (values and connections that still match by
  name and type are kept, the rest is listed under `dropped`).
- Built-in: `asset.wispy_noise`, `asset.radial_ring_mask`, `asset.scatter_copy`, `asset.erode_trail`.
  Recipes `asset_magic_ring` and `foreach_shatter_pieces` show assets and a loop in use.

## Loops
- `flow.repeat {iterations}` runs its inner graph several times with feedback: input port k and
  output port k of the same data type form a pair - the first pass reads the outer input, every
  later pass reads what the previous pass put into the paired output. The result is the last pass.
  Inputs without a pair give the same outer data every pass. Use it for growth, erosion, smear
  and other build-up effects (`asset.erode_trail` is one).
- `flow.foreach` runs its inner graph once per piece of a geometry and gathers the results.
  `method`: `attribute` (one pass per value of an int or string attribute, default `piece` as written
  by `geo.voronoifracture`), `connected` (per connected part), `point` (per point), `number` (`count`
  passes, no piece input). The first `flow.input_geo` inside yields the current piece. `gather`:
  `merge` (geometry is merged; images and volumes are combined with `combine`: add, max, min,
  average, multiply, over) or `feedback` (like `flow.repeat`).
- Quick way to make one: build the per-piece chain flat on the whole geometry, then
  `collapse_nodes {nodes: [...], type: "flow.foreach"}`.
- Inside a loop, expressions and snippets can use `$ITER` (pass number from 0), `$NUMITER` (number
  of passes) and `$VALUE` (the piece's attribute value; the point number for `point`), e.g.
  `{"rotate": [0, "=$ITER * 30", 0]}` or `{"seed": "=$VALUE"}`. Bounding-box based nodes
  (`geo.matchsize`, `geo.uvproject`, `geo.color` with a bbox source) work on the single piece.
- Looking at one pass: `inspect_node {node: "loop1/blur1", iteration: 3}` (also `render_preview`,
  `get_geometry_data`, `sample_image`); nested loops take an array, outermost first. Default: pass 0.
- Cost: inner nodes that do not depend on the pass (no piece, feedback or loop variable upstream)
  cook once for the whole loop, and an unchanged loop is a cache hit. `max_iterations` (default 1000)
  stops runaway loops before they start. A simulation node cannot depend on the pass: simulate
  outside the loop and process the result inside.
- The parameter `loop` of an input node overrides its role: `input` (outer data every pass),
  `feedback`, `piece`; `auto` (default) picks as described above.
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
| `out.vdb` | VDB_<name>/VDB_<name>_0000.vdb ... (OpenVDB, half + zip) | Sparse Volume Texture (animated) + Volume material M_VDB_<name> for a Heterogeneous Volume actor |
| `out.effect` | FX_<name>.json, FX_<name>_Timeline.json / .csv / .svg (`timeline`) | Level Sequence LS_<name> (`timeline: "sequence"`). One material M_FX_<effect>_<layer> per fx layer + Niagara assembly steps in the log; `material_target` standalone / both adds M_FX_<effect>_<layer>_Standalone + T_FX_<effect>_<layer>_Curves.exr; ribbon / beam layers get Ribbon Renderer / Dynamic Beam steps and materials with Used with Niagara Ribbons (a soft band across the ribbon when untextured); decal layers get Deferred Decal materials, a curves texture and their placement (no actors are spawned); fx.volume layers get a VDB sequence + M_VDB_FX_* Volume material + Heterogeneous Volume steps and / or a `<layer>_Flipbook` sprite layer (`ue_output`) |

Texture settings that matter:
- `srgb: true` only for colour; masks, flow maps, normal maps and other data use `srgb: false`.
- `compression`: `default` (colour), `masks` (packed linear channels), `grayscale`, `normalmap`,
  `hdr` (float data), `vector_displacement`, `bc7`.
- Flipbooks: SubUV cells are ordered row by row from the top-left, exactly as Niagara / Cascade expect.
- Flipbook quality options are applied by the import script where UE can: `premultiply` -> the sprite
  material blends as alpha composite, `emissive_scale` -> its EmissiveScale parameter. Crop
  (`fit_to_content`) and `timing: "adaptive"` need Niagara settings; the script writes the steps as
  `notes` into import_result.json.
- Materials without particles: `material_target: "standalone"` or `"both"` on `out.flipbook` and
  `out.effect` adds `*_Standalone` materials for static meshes and planes (no Niagara needed): they play
  from StartTime (world seconds), Loop (1 = repeat, 0 = once) and EffectTime (>= 0 overrides the clock,
  e.g. from Sequencer); sprite layers go on a plane of the size given in the material's notes.
- Volumes (`out.vdb`): density (required), temperature, flame and velocity become OpenVDB grids, one file
  per frame in their own folder (stale frames are removed). Density is normalised to max 1
  (`density_scale` 0 = auto); the material's DensityScale undoes it. UE puts `density` in Attributes A as
  8 bit (rename it with `density_name` for 16 bit) and the rest in Attributes B (manifest `svt_channels`).
  The macOS editor cannot import .vdb: the script skips it there (VFXTOOL_VDB_IMPORT=1 forces it, 0 skips)
  and still creates M_VDB_<name>; import the folder in a Windows or Linux editor. Place a Heterogeneous
  Volume actor at the origin and set its material (the steps are in the log and in import_result.json
  `steps`).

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
        {"subnets", "Subnets, reusable assets, repeat and for-each loops"},
        {"export", "Exporting to Unreal Engine 5"},
    };
    return topics;
}

std::string Session::guide(const std::string& topic) {
    if (topic == "overview") return kOverview;
    if (topic == "workflows") {
        std::string text = kWorkflowsIntro;
        for (const GuideSection& sec : kWorkflowSections) text += std::string("\n## ") + sec.title + "\n" + sec.body;
        return text;
    }
    if (topic == "subnets") return kSubnets;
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
    throw CommandError("unknown guide topic '" + topic + "' (topics: overview, expressions, workflows, subnets, export)");
}

std::string Session::serverInstructions() {
    // Clients may truncate instructions: the first sentences carry the essentials.
    return "VFXTool: procedural VFX authoring for Unreal Engine 5 (Houdini-style node graph for textures, flipbooks, effect meshes, "
           "particles, vector fields). Workflow: list_recipes/apply_recipe or list_node_types + describe_node_type -> build with "
           "edit_graph -> check with inspect_node and render_preview -> add out.* nodes -> export_assets. Call get_guide "
           "(topics: overview, expressions, workflows, subnets, export) before building something non-trivial. For hand-drawn/ornate "
           "motifs (magic circles, runes, decals), generate an image with your own tool if available, save it, and load via img.load "
           "(auto-reloads on overwrite). Parameters accept expressions written as \"=expr\" ($F frame, $T seconds). Images: (0,0) "
           "is top-left, linear RGBA. Geometry: metres, Y-up. Subnets, loops (flow.repeat, flow.foreach) and reusable assets "
           "(asset.<name>, list_assets) contain inner graphs: address inner nodes by path (\"subnet1/noise1\") and list them with "
           "get_graph {parent}.";
}

} // namespace vfx
