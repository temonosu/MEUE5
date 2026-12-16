# VFXTool

[日本語](README.md) | **English**

A C++20 tool that procedurally builds game-effect assets for Unreal Engine 5. In a Houdini-style node graph you assemble textures, flipbooks, effect meshes, particles, vector fields and rigid-body or liquid simulations, check them as the finished effect in the built-in renderer (CPU / GPU), and export them in formats UE5 can read.

- People edit in the desktop GUI (`vfxtool`, Dear ImGui).
- AI agents do the same operations through the MCP server (`vfxtool-cli mcp`, or the HTTP server built into the GUI). With the GUI open, you can watch what the agent does in the Activity panel.
- It is developed spec-first. Every requirement ID (`REQ-…`) has tests (`TEST_CASE("REQ-…: …")`), and `tools/trace.py` checks that specs and tests match. The specification (`docs/`) is kept locally and is not part of the repository (builds and tests pass without it).

## Features

| Area | What it does |
|---|---|
| Nodes | <!-- gen:node_count -->191<!-- /gen:node_count --> types. Geometry (primitives, curves, effect meshes such as slashes, rings, tornadoes, lightning and trails, deformers, Voronoi fracture, attributes, UVs, colour), images (tileable noise, patterns, colour adjustment, channel packing, blur and warp, normal maps, flow maps, SDFs, flipbooks, threshold maps, optical flow / motion vectors, bloom, tone mapping, grading, scorch, crack and splatter stamps for decals, toon shading), simulation (particles, 2D / 3D smoke, fire and combustion, rigid bodies, liquids, ripples), volumes (vector fields such as curl and vortex, streamlines, advection, added detail, mesh → SDF, round puffs for toon effects), effect layers (sprites, particles, meshes, ribbons, beams, decals, lights) |
| External meshes | `geo.load` reads OBJ / glTF·GLB / FBX / PLY / STL. glTF / FBX animation (node, skinning, blend shapes) and numbered file sequences (`mesh.$F4.obj`) follow the project frame automatically; static files are not reloaded every frame. `geo.matchsize` fits the size and puts the mesh on the ground |
| Subnets, assets, loops | Group nodes with `flow.subnet`, expose parameters (`ch("../name")`, also readable from snippets) and reuse them in other projects as `.vfxasset` assets (node type `asset.<name>`). Loops with `flow.repeat` (repeat) and `flow.foreach` (per piece, connected component or point). Built-in assets included |
| Rigid bodies | `sim.rigidbody`: collisions between pieces, the ground and colliders, with glue and impact-driven progressive breakage. Bake the result to a VAT (rigid) or a point cache |
| Liquids | `sim.liquid` (FLIP) → `geo.particlesurface` for the surface mesh → fluid VAT (`out.vat` in fluid mode, the triangle count changes every frame). `sim.ripple` for water-surface ripples, `vol.frommesh` / `geo.isosurface` to convert between meshes and volumes |
| Expressions and wrangles | Expressions in each parameter component (`"=$F * 0.1"`). Per-point, per-pixel and per-voxel snippets in VEXpr, a VEX-like language (function list: `get_guide {topic: "expressions"}`) |
| Preview | Rendering of geometry and volumes, six-way lightmaps, channel / tiled views of images, frame contact sheets |
| Finished-effect preview | Stack `fx.sprite` / `fx.particles` / `fx.mesh` / `fx.light` layers with UE-like materials (additive, translucent, SubUV, erosion, UV scrolling, distortion, soft particles), combine them with `fx.timeshift` / `fx.merge` / `fx.scene` (environment, bloom, tone mapping, camera), and play the effect itself in the viewport or with `img.renderscene`. Exported with `out.effect`, the import script creates a UE material per layer (`M_FX_*`) and prints the steps to assemble it in Niagara. `fx.decal` projects scorch marks, cracks and splatter onto the ground and opaque meshes (`img.scorch` / `img.cracks` / `img.splatter`) and exports UE Deferred Decal materials with their placement (rotator, Decal Size, Sort Order) |
| Ribbons and beams | `fx.ribbon` (ribbons from curves, trails behind moving points, the area swept by a sword blade, or ribbon-id particles; width / colour / alpha along the length and over the age, tiled scrolling UVs) and `fx.beam` (lasers and electric arcs between two points: smooth jitter, strands, flicker, sag). CPU and GPU previews share one expansion. Exports Niagara Ribbon Renderer / Dynamic Beam steps, materials with `Used with Niagara Ribbons`, and a baked ribbon mesh (`out.mesh` / `out.vat`) for use without Niagara |
| Toon | `vol.puffs` (round billowy puff clusters, one-shot burst or looping stream, heat) → `img.rendervolume` with `shading: "toon"` (stepped bands, hard alpha, outlines, overlap lines, rim; CPU / GPU) → flipbook. `img.toon` cel-shades any image or 2D sim |
| GPU renderer | Switch between CPU (deterministic reference) and GPU (OpenGL, much faster for volumes and effect scenes): `--renderer cpu\|gpu\|auto`, the `VFXTOOL_RENDERER` environment variable, or the `set_renderer` command. When the GPU cannot be used it falls back to the CPU and says why |
| Quality | Smoke and fire with high-order advection (MacCormack) and combustion (fuel, ignition, heat release, soot), added volume detail (`vol.upres`), volume rendering with approximate multiple scattering, black-body emission and detail noise, bloom, tone mapping and grading, and flipbooks with supersampling, content-fitted cropping, edge padding, premultiplication, non-uniform timing, HDR emissive scale and high-quality motion vectors (applied to the material by the import script) |
| UE5 output | PNG8/16, TGA, EXR16/32, HDR, glTF (.glb), ASCII FBX, OBJ, FGA vector fields, point caches (hbjson / hjson / hcsv), OpenVDB (`.vdb` sequences for UE Sparse Volume Textures / Heterogeneous Volumes), flipbooks (SubUV + motion vectors), VAT (soft / rigid / fluid, with HLSL), effect descriptions (`FX_<name>.json`). A manifest and an import script for UE (which also creates materials) are generated automatically. Besides the Niagara materials, `material_target` also makes particle-free ones (`*_Standalone`) that play on any static mesh or plane |
| Operation | <!-- gen:command_count -->38<!-- /gen:command_count --> commands shared by the GUI, CLI and MCP. Undo / redo, atomic batch edits (`edit_graph`), errors that say how to recover, recipes, and a guide for agents |
| MCP | Both the new and the old protocol versions (2026-07-28 stateless and 2025-11-25 and earlier), stdio / Streamable HTTP / a stdio↔HTTP bridge |

## Building

Requirements: CMake 3.24 or later, a C++20 compiler (tested with Apple Clang on macOS / Apple Silicon), and Python 3 (for the import-script tests and the spec trace). The only external libraries are small ones bundled in `third_party/` (including cgltf and ufbx for mesh import); with the GUI enabled, Dear ImGui (docking branch) and GLFW are fetched with FetchContent (the first build needs network access).

```sh
# GUI + CLI + tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# Without the GUI (headless machines, CI)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVFX_BUILD_GUI=OFF

# Tests (per-module tests and CLI smoke tests; also the spec trace where docs/ exists)
ctest --test-dir build --output-on-failure
```

| CMake option | Default | What it does |
|---|---|---|
| `VFX_BUILD_GUI` | ON | Builds the desktop GUI `vfxtool` |
| `VFX_BUILD_TESTS` | ON | Builds `test_<module>` and registers them with CTest |
| `VFX_BUILD_GPU` | ON | Builds the GPU renderer (OpenGL). With OFF everything still builds, with the CPU renderer only |

Outputs: `build/vfxtool` (GUI), `build/vfxtool-cli` (CLI and MCP server), `build/test_*`.

## Quick start

### GUI

```sh
build/vfxtool                         # empty project; the MCP server listens on http://127.0.0.1:7801/mcp
build/vfxtool --recipe fire_flipbook  # start with a recipe applied
build/vfxtool my.vfxproj --no-mcp     # open a project, without the MCP server
```

On macOS you can also make it an app that starts from a double-click on its icon or from the Dock.

```sh
tools/make_macos_app.sh               # creates build/VFXTool.app (run it again after rebuilding the GUI)
```

Put the resulting `VFXTool.app` in the Applications folder or the Dock and start it from there. When started from Finder, its working folder is your home folder.

Pick a recipe from the Recipes menu, select nodes in the Node Graph and edit them in Parameters, check the result in the Viewport and export with File → Export Assets….

### CLI

```sh
build/vfxtool-cli recipes                                     # list recipes
build/vfxtool-cli call apply_recipe '{"name":"slash_trail"}' --project slash.vfxproj --save
build/vfxtool-cli render slash.vfxproj --node <node name> --out preview.png --size 512 --renderer gpu
build/vfxtool-cli export slash.vfxproj --dir out              # export every out.* node
build/vfxtool-cli batch script.json --project fx.vfxproj --save   # run [{"command": ..., "args": {...}}, ...] in order
build/vfxtool-cli nodes --markdown                            # list node types
build/vfxtool-cli commands                                    # list commands (= MCP tools)
build/vfxtool-cli assets                                      # list reusable assets
```

`vfxtool-cli commands --json` (a JSON Schema for each command) and `vfxtool-cli call get_guide` describe the arguments and results of each command.

### MCP (for AI agents)

```sh
# stdio (the agent starts the server)
claude mcp add --transport stdio vfx -- /abs/path/build/vfxtool-cli mcp --stdio

# HTTP (connect to a running GUI, or to `vfxtool-cli mcp --http`)
claude mcp add --transport http vfx-http http://127.0.0.1:7801/mcp

# From a stdio-only client to a running GUI
/abs/path/build/vfxtool-cli mcp --connect http://127.0.0.1:7801/mcp
```

Other clients register the same command (`/abs/path` is the absolute path of `vfxtool-cli`).

| Client | Config file | Entry |
|---|---|---|
| Claude Desktop | `~/Library/Application Support/Claude/claude_desktop_config.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}` (stdio only; for the GUI use `"args": ["mcp", "--connect", "http://127.0.0.1:7801/mcp"]`) |
| Cursor | `.cursor/mcp.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`; for HTTP `{"url": "http://127.0.0.1:7801/mcp"}` |
| VS Code | `.vscode/mcp.json` | `{"servers": {"vfx": {"type": "stdio", "command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`; for HTTP `{"type": "http", "url": …}` |
| Codex CLI | `~/.codex/config.toml` | `command = "/abs/path/vfxtool-cli"` and `args = ["mcp", "--stdio"]` under `[mcp_servers.vfx]` (raise `tool_timeout_sec` for heavy cooks) |
| Gemini CLI | `~/.gemini/settings.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`; for HTTP `{"httpUrl": …}` |

Have the agent read `get_guide` and `list_recipes` first (the server's instructions say so too). The guide also explains how to work with external meshes, liquids, the finished-effect preview, quality settings and the GPU renderer.

## Recipes

<!-- gen:recipes:begin -->
Generated by `tools/gen_docs.py` from the output of `vfxtool-cli call list_recipes` (37 recipes). Apply one from the GUI's Recipes menu, with `apply_recipe`, or with `vfxtool --recipe <name>`. The description is the first sentence of the recipe's own description.

| name | Title | Category | Description |
|---|---|---|---|
| `anime_fire_loop` | Anime Fire Loop | Flipbook | Looping anime-style fire: vol.puffs in stream mode emits 22 hot puffs that rise, shrink into tongues and break off, repeating exactly every 24 frames; shading=toon turns the heat into flat red / orange / yellow / white bands with a dark-red outline. |
| `asset_magic_ring` | Magic Ring (Assets) | Texture | A glowing magic ring texture T_MagicRing built from reusable assets: asset.radial_ring_mask (used twice, as the soft body and as the thin bright core) and asset.wispy_noise wrapped around the centre with img.polar, multiplied, coloured by a ramp and given a glow. |
| `caustics_tile` | Caustics Tile | Flipbook | Seamlessly looping, tileable underwater caustics: two Worley F2-F1 layers evolving in opposite directions with loop_period (cells_a / cells_b) are turned into thin light lines, added, warped and baked into an 8x8 greyscale SubUV atlas T_Caustics_SubUV8x8 (256 px cells, each cell tiles). |
| `dissolve_noise_pack` | Dissolve Noise Pack | Texture | A 512x512 tileable channel-packed mask texture T_DissolveNoisePack (linear, Masks compression): R = soft fbm clouds, G = Worley cells, B = horizontal streaks for U-panning, A = a full-range dissolve/erosion threshold map (fbm + cells, warped). |
| `dust_shockwave_flipbook` | Ground Dust Shockwave Flipbook | Flipbook | A ground-level dust shockwave (landing impact / explosion base): a flat disc of dust on the ground is pushed outwards by a short burst of divergence (dust_sim source_expansion) against a closed floor (boundary_bottom = closed), so the dust rolls out hugging the ground; disturbance and MacCormack advection keep it lumpy. |
| `energy_scroll_textures` | Energy Scroll Textures | Texture | A tileable 512 px channel-packed set for UV-scrolling beams, trails and auras, T_EnergyScroll_Masks (linear, Masks): R = soft streaks along U, G = thin electric veins, B = wispy billow smoke, A = a soft cross-section mask along V. |
| `explosion_complete` | Explosion (complete effect) | Effect | The whole explosion as it will look in the game, previewed in the tool: the baked smoke-sim fireball flipbook (blast_* nodes, 8x8 + motion vectors) on a sprite, an additive flash, a ground shock ring that expands and burns away with a glowing erosion edge, a scorch mark and glowing ground cracks projected onto the ground as decals (fx.decal: img.scorch with cooling embers, img.cracks growing out with erosion grow and a normal map; UE Deferred Decal materials), a fresnel / heat-haze shock dome, velocity-stretched sparks from a particle burst and a point-light flash lighting the ground, combined by explosion_fx with bloom and ACES (fx.scene env). |
| `explosion_flipbook` | Explosion Flipbook | Flipbook | One-shot explosion with a combustion model: a torn, multi-lobed fuel cloud (blast_fuel: 24 warped, noise-eroded lobes) is ignited in a 3D smoke sim (blast_sim: MacCormack advection, multigrid pressure, fuel burning into heat, soot and expansion, radiative cooling, disturbance and shredding active from the first frame). |
| `explosion_hd_flipbook` | Explosion HD Flipbook | Flipbook | High-detail one-shot explosion with a combustion model: a torn, multi-lobed fuel cloud (blast_fuel: 24 warped, noise-eroded lobes) is ignited in a 3D smoke sim (blast_sim: MacCormack advection, multigrid pressure, fuel burning into heat, soot and expansion, radiative cooling, disturbance and shredding active from the first frame), up-res'd x3 with advected detail (blast_upres: density and temperature). |
| `explosion_vdb` | Explosion VDB (Heterogeneous Volume) | Volume | The Explosion Flipbook simulation (blast_fuel: torn multi-lobed fuel cloud; blast_sim: 64^3 combustion smoke sim with burning, soot, expansion and radiative cooling) exported as real volumes instead of a flipbook: explosion_vdb_out (out.vdb) writes density, temperature and flame for every frame as an OpenVDB sequence VDB_Explosion/VDB_Explosion_0000.vdb to _0063.vdb (half floats + zip, 0.05-0.6 MB per frame, about 21 MB in all). |
| `fire_flipbook` | Fire Flipbook | Flipbook | Stylised looping campfire: a flickering fuel shape (fire_source) drives a 2D smoke/fire sim (fire_sim) whose temperature is colourised by fire_ramp and exported as an 8x8 SubUV atlas (T_Fire_SubUV8x8, 256 px cells) plus a motion-vector atlas (T_Fire_MV). |
| `flowmap_water` | Flow Map Water | Texture | Tileable 512 px water set for a UE flow-map material: T_WaterFlow (RG flow = current + curl-noise swirls, linear), T_WaterRipple_N (DirectX normal map of rounded wavelets) and T_WaterFoam (greyscale foam lines). |
| `foreach_shatter_pieces` | For-Each Debris Kit | Mesh | A fractured block whose pieces are processed one at a time by a flow.foreach loop: every piece gets its own 0-1 UVs, a bottom-to-top colour gradient with a per-piece tint ($ITER) and its own cell in a grid, grounded and centred, so the result is a kit of separate debris meshes (SM_DebrisKit). |
| `fracture_vat` | Fracture Explosion (Rigid VAT) | Destruction | A stone pillar Voronoi-fractured into 28 chunks (inner crack faces marked in vertex colour) that is blown apart by geo.explode with spin, gravity and ground contact, baked to a rigid-body vertex animation texture set (position + rotation textures, SM_PillarFracture_VAT rest mesh with uv2 lookup, JSON and .ush) plus the intact pillar mesh. |
| `ground_impact_decals` | Ground impact decals (complete effect) | Effect | Projected decals on the ground after an impact, previewed in the tool and exported as UE Deferred Decal materials: glowing lava cracks that run out from the impact point (img.cracks growth map + fx.decal erosion grow, a hot front from edge_color, a normal map from the crack height) and then cool, a scorch mark whose ember speckles fade (img.scorch), a dark liquid splat with a wet normal map landing beside it (img.splatter), an additive flash and a point light that shows the normal maps. |
| `laser_beam_complete` | Laser Beam (complete effect) | Effect | A laser / energy beam previewed as the finished effect: three fx.beam layers between the same two points - a thin white-hot core, a wide blue glow with streaks tiled along the beam and scrolling toward the target, and three flickering electric arcs - plus muzzle and impact glows, a blue impact light, bloom and ACES. |
| `lightning_bolt` | Lightning Bolt | Mesh | A branching lightning bolt (geo.lightning, clipped at the ground) swept into crossed ribbons so it reads from any angle, with U along each strand, V across, Alpha fading the branch tips, a new shape every 2 frames from the seed expression, three frozen variants exported as separate meshes, and a greyscale core/halo glow texture. |
| `liquid_splash_vat` | Liquid Splash (Fluid VAT) | Simulation | A blob of water (18 cm radius) falls one metre into a shallow pool and splashes against a pillar: sim.liquid (FLIP, the pool and blob are one closed emitter mesh, the pillar a collider SDF) -> geo.particlesurface (smooth level set, marching cubes, Taubin smoothing) -> out.vat in fluid mode, which bakes the changing mesh as a fixed-size triangle soup (T_LiquidSplash_VAT_Pos absolute positions, T_LiquidSplash_VAT_Nrm normals, SM_LiquidSplash_VAT rest mesh with the uv2 lookup, LiquidSplash_VAT.json and .ush). |
| `magic_aura_planes` | Magic Aura (Column + Rising Rings) | Mesh | A character aura made of an open, slightly flared column and three stacked, shrinking ground rings, all with flow-aligned UVs (column: U around, V top to ground; rings: radial U around, V inner to outer) and vertex colour + Alpha fades, plus a tileable greyscale rising-streak texture. |
| `magic_circle` | Magic Circle | Texture | Procedural 1024 px magic circle: rune glyph band, tick marks and circles laid out in unwrapped space (rune_band) and wrapped with img.polar, plus a hexagram from two XOR'd triangle shapes, an inner ring and a baked glow. |
| `magic_hit_complete` | Magic Hit (complete effect) | Effect | A complete mesh-driven magic hit previewed as the finished effect: a spinning ground magic circle (horizontal sprite) that erodes away, two crossing slash arcs (geo.slash meshes) with scrolling UVs and glowing erosion edges, a scrolling energy pillar with fresnel-faded silhouette, rising swirling motes, an impact flash and a blue point light, with bloom and ACES. |
| `rbd_debris_steps` | Debris Tumbling Down Steps (Rigid Body Sim) | Destruction | A 0.45 m stone block Voronoi-fractured into 14 chunks is pushed off the top of three steps: sim.rigidbody collides the chunks with each other, with the steps (static collider input) and with the ground, so they bounce and tumble down and come to rest. |
| `rbd_wall_destruction_vat` | Wall Destruction (Rigid Body Sim, Rigid VAT) | Destruction | A 3 x 2 m stone wall Voronoi-fractured into 70 glued chunks and hit by an explosion impulse at frame 8: sim.rigidbody (Jolt) collides the chunks with each other and the ground, and the glue bonds near the blast break first so the wall cracks progressively instead of exploding all at once. |
| `ripple_normal_flipbook` | Rain Ripples (Normal Flipbook) | Simulation | Raindrops falling on a puddle: sim.ripple solves the 2D wave equation on a tileable 128 px height field (random drops, wrap boundary, damping), img.normalmap turns the heights into a DirectX tangent-space normal map and out.flipbook packs 64 frames into an 8x8 SubUV atlas (T_RainRipples_N, normal-map compression, sRGB off, wrap addressing, loop cross-fade). |
| `shockwave_mesh` | Shockwave Ring & Dome | Mesh | A ground shockwave ring with a raised wave crest (geo.disk + wrangle) and a flattened hemisphere dome, both with radial UVs (U around, V inner/pole to outer/ground) and vertex colour + Alpha fades, plus a greyscale erosion (threshold) texture with outward streaks. |
| `shockwave_ring` | Shockwave Ring | Texture | Radial shockwave as a static channel-packed texture T_Shockwave_Masks (R = streaky ring with a bright leading edge, G = noise erosion/threshold map biased to break up from the inside out, B = soft distortion mask), built in unwrapped space and wrapped with img.polar. |
| `slash_trail` | Slash Trail | Mesh | A crescent sword-slash mesh (geo.slash) with U running along the swing and V from the inner to the outer edge, vertex Alpha fading the tail and head and vertex colour tinting the blade towards a white-hot cutting edge, plus a tileable greyscale streak mask. |
| `smoke_puff_sixway` | Smoke Puff (Six-Way Lighting) | Flipbook | A one-shot billowing smoke puff from a 3D smoke sim (puff_sim fed by an eroded, growing sphere source), rendered with a shared orthographic camera into a lit beauty flipbook (T_SmokePuff_SubUV8x8 + T_SmokePuff_MV motion vectors) and the two six-way lightmap atlases T_SmokePuff_SixWay_01 (RGB = right/top/back light, A = opacity) and T_SmokePuff_SixWay_02 (RGB = left/bottom/front, A = emission), both linear. |
| `soft_vat_wobble` | Waving Flag (Soft VAT) | Animation | A 2 x 1.25 m banner (28x16 grid, pivot at the top corner where it attaches to the pole) deformed by a looping wind-wave wrangle (travelling folds, secondary ripples and a drooping free corner, all in whole cycles of the frame range) and baked to a looping soft-body vertex animation texture set (position + normal textures, SM_FlagWave_VAT rest mesh with uv2 lookup, JSON and .ush). |
| `sparks_pointcache` | Spark Burst (Point Cache) | Particles | A burst of 350 hot sparks (sim.particles from a small point-cloud emitter) with gravity, drag, light turbulence and ground bounce/friction, cooling from white-yellow to dark red with shrinking size and fading alpha, baked over the frame range to a Houdini Niagara point cache; the display node shows short motion trails like velocity-aligned sprites. |
| `sword_trail_complete` | Sword Trail (complete effect) | Effect | A sword swing trail previewed as the finished effect: a blade line swept by an animated transform drives two fx.ribbon layers in blade mode (the swept area over the last 0.2 s, like a Niagara ribbon with Custom Side Vector facing): a hot-to-red streaked trail with a scrolling noise texture and late erosion, and a bright narrow core, plus a flash sprite, a warm light, bloom and ACES. |
| `toon_explosion_flipbook` | Toon Explosion Flipbook | Flipbook | Anime-style explosion: vol.puffs bursts 14 puffs outward (expand) with heat in their cores; the heat output drives img.rendervolume's temperature so shading=toon draws stepped fire bands (toon_emission_bands 4: red, orange, yellow, white-hot from emission_ramp) that cool into dark two-tone brown smoke with a near-black outline and inner lines. |
| `toon_smoke_puff` | Toon Smoke Puff | Flipbook | Anime-style (cel-shaded) one-shot smoke puff: vol.puffs grows a cluster of round, billowy puffs that drift, rise and break up with hard-edged erosion; img.rendervolume shading=toon renders it with three flat light/shadow bands (toon_ramp), hard alpha, a dark outline and inner lines where puffs overlap. |
| `toon_stylize_fire2d` | Toon Stylize Fire 2D | Flipbook | Cel-shades a 2D fire sim: the same flickering campfire as fire_flipbook (fire_source -> fire_sim -> fire_ramp, bloom, tonemap, edge_fade) goes through img.toon (color_mode tint: each pixel keeps its hue, brightness snapped to 4 bands; hard alpha; dark-red outline), and is exported as a 64-frame 8x8 SubUV atlas T_ToonFire2D_SubUV8x8 (no loop cross-fade, which would ghost the cel shapes; for an exactly looping toon fire use anime_fire_loop). |
| `torch_flame_flipbook` | Torch Flame Flipbook | Flipbook | Looping torch / candle-like flame with a combustion model: fuel from a small nozzle (torch_sim source) burns above ignition_temperature, the heat lifts a narrow flame that radiative cooling and shredding tear into flickering tongues. |
| `tornado_mesh` | Tornado Mesh | Mesh | Two nested, twisted and leaning funnel meshes (geo.tube -> taper -> twist -> bend) whose UVs run around the funnel (U) and from top to ground (V), with vertex colour and Alpha fading the rim and the ground contact, plus a tileable RGBA streak texture (RGB shading, A opacity). |
| `vector_field_swirl` | Swirl Vector Field | Vector Field | A 32^3 Niagara vector field (FIELD_SIZE metres, sitting on the ground) made of a vortex with suction and updraft plus divergence-free curl-noise turbulence, exported as VF_SwirlField.fga; the display node shows streamlines seeded near the ground and coloured by speed. |
<!-- gen:recipes:end -->

## Importing into UE5

1. Export with `export_assets` (MCP, or `call` in the CLI), `vfxtool-cli export <project>`, or Export Assets… in the GUI. The output folder (by default the project's `export_dir`; relative paths are relative to the project file) receives the assets, `export_manifest.json` and `import_to_unreal.py`.
2. In the UE5 editor (with the Python Editor Script Plugin enabled), choose Python in the Output Log and run `py "<output folder>/import_to_unreal.py"`. Headless: `UnrealEditor-Cmd <Project>.uproject -ExecutePythonScript="<output folder>/import_to_unreal.py" -unattended -nullrhi` (starts the full editor without a window. `-run=pythonscript -script=…` also imports, but does not apply the build settings of VAT meshes).
3. Assets go to the manifest's `ue_content_path` (default `/Game/VFX/Generated`, change it with `set_project_settings`). The `VFXTOOL_UE_PATH` environment variable overrides it.
4. The script imports textures (compression, sRGB and addressing set from the manifest), flipbooks (for sRGB colour flipbooks it also creates a simple translucent Unlit material `M_<texture name without T_>`; premultiplied atlases use alpha composite, and the HDR emissive scale becomes the `EmissiveScale` parameter; none is created for masks or six-way lightmaps), meshes (including the bounds extension for fluid VATs), vector fields, point caches and effects (a material `M_FX_*` per layer and the Niagara assembly steps; ribbon / beam layers get `Used with Niagara Ribbons`, decal layers get Deferred Decal materials and placement steps, and no actors are spawned). With `material_target` set to `standalone` or `both` on `out.effect` / `out.flipbook`, it also creates particle-free materials `*_Standalone` (they play from their own clock with the StartTime, Loop and EffectTime parameters; effect layers read their over-life curves from a baked `T_FX_<name>_<layer>_Curves.exr`). It ends with `done: N imported, N skipped, N failed` and writes the result to `import_result.json` (next to the manifest). For VATs it logs the decoding parameters; use the bundled `.ush` in your own material. Point caches need the Houdini Niagara plugin (without it they are skipped with a warning). `out.vdb` sequences are imported as Sparse Volume Textures with a Volume material `M_VDB_<name>`, and the log (and `steps`) explains how to place a Heterogeneous Volume actor. The macOS editor cannot import .vdb files, so on macOS the script skips them and only creates the material (`VFXTOOL_VDB_IMPORT=1` / `0` forces it); import them in a Windows or Linux editor.

Headless import into Unreal Engine 5.8.4 / 5.9.0 (30 files of real output from 10 recipes) and loading in Blender 5.2 have been verified; .vdb files were read back in Blender 5.2 (OpenVDB 13). `get_guide {topic: "export"}` summarises the export formats and the import flow.

## Documentation

The tool documents itself.

| Where | What |
|---|---|
| `get_guide` (MCP / `vfxtool-cli call get_guide '{"topic": "…"}'`, Help in the GUI) | `overview` (data types, conventions, workflow), `expressions` (expressions and snippets, list of built-in functions), `workflows` (noise, flipbooks, six-way lighting, effect meshes, external meshes, liquids, toon, real volumes, finished-effect preview (ribbons, beams), decals, quality, GPU renderer and more), `subnets` (subnets, assets, loops), `export` (importing into UE5) |
| `vfxtool-cli nodes --markdown` | All node types with their parameters and descriptions |
| `vfxtool-cli commands --json` | All commands (= MCP tools) and their argument schemas |
| `vfxtool-cli recipes` / `assets` | Lists of recipes and assets |
| `examples/` | Examples an agent made using MCP only |

The specification (requirements, design, traceability) lives in the developer's local `docs/` and is not distributed through git.
