# VFXTool

[日本語](README.md) | **English**

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

A tool that procedurally builds game-effect assets for Unreal Engine 5. In a Houdini-style node graph you build textures, flipbooks, effect meshes, particles and simulations. You check the finished effect in the built-in renderer, then export it in a form you can import straight into UE5.

- People edit in the **GUI** (`vfxtool`).
- Scripts and CI do the same operations with the **CLI** (`vfxtool-cli`).
- AI agents (Claude Code, Cursor and others) do the same operations through the **MCP server**. With the GUI open, you can watch what the agent does.

It comes with <!-- gen:node_count -->194<!-- /gen:node_count --> node types and <!-- gen:recipe_count -->41<!-- /gen:recipe_count --> ready-to-run recipes (worked examples). They cover fire, explosion and smoke flipbooks, slash and ribbon trails, decals, destruction VATs and more.

## Contents

- [Getting started](#getting-started) (build → open a recipe → export → import into UE5)
- [Using it from an AI agent (MCP)](#using-it-from-an-ai-agent-mcp)
- [What it can do](#what-it-can-do)
- [Recipes](#recipes)
- [Importing into UE5 (details)](#importing-into-ue5-details)
- [Troubleshooting](#troubleshooting)
- [Learn more](#learn-more)
- [For developers](#for-developers)
- [License](#license)

## Getting started

### 1. What you need

- CMake 3.24 or later
- A C++20 compiler (verified with Apple Clang on macOS / Apple Silicon)
- Python 3 (for the tests)
- A network connection for the first build (it fetches Dear ImGui and GLFW for the GUI)
- Unreal Engine 5 to import into, with the Python Editor Script Plugin enabled

All other external libraries are bundled in `third_party/`.

### 2. Build

```sh
git clone https://github.com/temonosu/MEUE5.git VFXTool
cd VFXTool
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

This produces `build/vfxtool` (GUI) and `build/vfxtool-cli` (CLI and MCP server). If you don't need the GUI, add `-DVFX_BUILD_GUI=OFF`.

On macOS you can also make an app that starts from Finder or the Dock:

```sh
tools/make_macos_app.sh    # builds build/VFXTool.app; copy it to the Applications folder
```

Run the script again whenever you rebuild the GUI.

### 3. Open a recipe and look at it

A recipe is a finished node graph you can learn from. Opening one and running it is the quickest way in.

```sh
build/vfxtool --recipe fire_flipbook
```

Using the GUI:

- Pick other recipes from the **Recipes** menu.
- Select a node in the **Node Graph** and change its values in **Parameters**.
- To add a node, press Tab or right-click in the Node Graph. Drag a wire from a pin and drop it on the empty canvas to see only the nodes that connect to it; the one you pick is created already wired. From an output pin it is added after the node, from an input pin before it.
- The result appears in the **Viewport**.

Without the GUI, create a project file and render a preview image:

```sh
build/vfxtool-cli call apply_recipe '{"name":"fire_flipbook"}' --project fire.vfxproj --save
build/vfxtool-cli render fire.vfxproj --node edge_fade --frame 30 --out preview.png --size 512
```

### 4. Export

In the GUI, use **File → Export Assets…**. From the CLI:

```sh
build/vfxtool-cli export fire.vfxproj --dir out
```

The output folder receives three kinds of file:

- the assets (here `T_Fire_SubUV8x8.png` and `T_Fire_MV.png`)
- `export_manifest.json`
- the UE import script `import_to_unreal.py`

### 5. Import into UE5

In the **Output Log** of the UE5 editor, run:

```
py "<absolute path of the output folder>/import_to_unreal.py"
```

Textures, meshes and materials are created under `/Game/VFX/Generated`. The import is done when the last line reads `done: N imported, N skipped, N failed`.

Next steps:

- Open another recipe. List them with `build/vfxtool-cli recipes`, or see [Recipes](#recipes) below.
- For complete effects, try `explosion_complete`, `sword_trail_complete` or `magic_hit_complete`. `wave_cannon_complete` also has impact direction on the hit and a timeline. `elemental_projectile_complete` is a cast / flight / hit projectile whose element changes with one project global, `ELEMENT` (0 fire, 1 ice, 2 lightning, 3 poison).
- Before you build your own graph, read the guide with `build/vfxtool-cli call get_guide`.

## Using it from an AI agent (MCP)

Register the MCP server with your agent, and you can hand it an instruction like "make an explosion flipbook". The agent then builds the graph and exports it. All <!-- gen:command_count -->38<!-- /gen:command_count --> commands of the GUI are available as tools.

Claude Code:

```sh
# the agent starts the server (stdio)
claude mcp add --transport stdio vfx -- /abs/path/build/vfxtool-cli mcp --stdio

# connect to a running GUI (HTTP); the GUI listens on http://127.0.0.1:7801/mcp when it starts
claude mcp add --transport http vfx-http http://127.0.0.1:7801/mcp
```

When an agent connects to the GUI over HTTP, its operations show up in the GUI's Activity panel. To start the GUI without MCP, pass `--no-mcp`.

Other clients (`/abs/path` is the absolute path of `vfxtool-cli`):

| Client | Config file | Entry |
|---|---|---|
| Claude Desktop | `~/Library/Application Support/Claude/claude_desktop_config.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}` (stdio only; to reach a running GUI use `"args": ["mcp", "--connect", "http://127.0.0.1:7801/mcp"]`) |
| Cursor | `.cursor/mcp.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`, HTTP: `{"url": "http://127.0.0.1:7801/mcp"}` |
| VS Code | `.vscode/mcp.json` | `{"servers": {"vfx": {"type": "stdio", "command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`, HTTP: `{"type": "http", "url": …}` |
| Codex CLI | `~/.codex/config.toml` | `[mcp_servers.vfx]` with `command = "/abs/path/vfxtool-cli"`, `args = ["mcp", "--stdio"]` (raise `tool_timeout_sec` for heavy work) |
| Gemini CLI | `~/.gemini/settings.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`, HTTP: `{"httpUrl": …}` |

Have the agent read `get_guide` and `list_recipes` first (the server's instructions say so too). Both old and new MCP versions are supported: the stateless 2026-07-28 version, and 2025-11-25 and earlier.

## What it can do

**What you can make**

| Kind | Examples |
|---|---|
| Textures | Tileable noise, channel packs, normal maps, flow maps, magic circles, scorch / crack / splatter masks for decals |
| Flipbooks | 2D / 3D smoke, fire and explosion simulations baked into SubUV atlases, with motion vectors, six-way lightmaps and toon (cel) shading |
| Effect meshes | Slashes, rings, shockwave domes, tornadoes and lightning, with UVs and vertex-colour fades |
| Complete effects | Layers of sprites, particles, meshes, ribbons, beams, decals, volumes and lights. A 3D smoke or fire simulation can be layered in as a real volume with a volume layer (`fx.volume`). Textures can flow along a flow map, so energy and water surfaces look fluid. Exported as UE materials plus Niagara assembly steps |
| Impact direction | Add `fx.impact` and a hit gains weight: hit stop, camera shake, a field-of-view punch, black-and-white impact frames, flash, radial blur, colour fringes and speed lines, each of which you can switch off or tune. It plays in the preview and reaches UE as a camera shake and a post-process material |
| Timeline | When each part appears and disappears, as JSON, CSV and a chart image (SVG). `fx.marker` names moments such as "fire" and "impact". UE gets a Level Sequence you can scrub |
| Simulations | Particles, rigid bodies (destruction), liquids (FLIP) and water ripples, baked to VATs or point caches |
| Volumes | Vector fields (FGA); OpenVDB for Sparse Volume Textures / Heterogeneous Volumes. Volume layers inside a complete effect can also be exported as OpenVDB sequences |

**How it works**

- **External meshes** — `geo.load` reads OBJ / glTF·GLB / FBX / PLY / STL, including animation and numbered file sequences.
- **Reuse and loops**
  - Group nodes with `flow.subnet` and save them as `.vfxasset` assets to use in other projects.
  - Build loops with `flow.repeat` and `flow.foreach`.
- **Expressions and snippets**
  - Parameters accept expressions (e.g. `"=$F * 0.1"`).
  - A VEX-like language lets you write per-point, per-pixel or per-voxel code.
- **Renderer**
  - Switch between CPU (the deterministic reference) and GPU (OpenGL).
  - Choose with `--renderer cpu|gpu|auto` or the `VFXTOOL_RENDERER` environment variable.
  - When the GPU is unavailable, it falls back to the CPU and reports why.
- **Output for UE5**
  - Images: PNG / TGA / EXR / HDR. Meshes: glTF / FBX / OBJ.
  - Also FGA, point caches, OpenVDB, flipbooks, VATs (soft / rigid / fluid) and effect descriptions.
  - It also generates the import script that creates the materials.
  - It can also make materials that play without particles (`*_Standalone`).
  - It can also make a Level Sequence of the whole effect.
- **Operation**
  - The GUI, CLI and MCP share <!-- gen:command_count -->38<!-- /gen:command_count --> commands.
  - Undo / redo and batch edits are supported. Errors tell you how to fix them.

## Recipes

<details>
<summary><!-- gen:recipe_count -->41<!-- /gen:recipe_count --> recipes (click to expand)</summary>

<!-- gen:recipes:begin -->
Generated by `tools/gen_docs.py` from the output of `vfxtool-cli call list_recipes` (41 recipes). Apply one from the GUI's Recipes menu, with `apply_recipe`, or with `vfxtool --recipe <name>`. The description is the first sentence of the recipe's own description.

| name | Title | Category | Description |
|---|---|---|---|
| `anime_fire_loop` | Anime Fire Loop | Flipbook | Looping anime-style fire: vol.puffs in stream mode emits 22 hot puffs that rise, shrink into tongues and break off, repeating exactly every 24 frames; shading=toon turns the heat into flat red / orange / yellow / white bands with a dark-red outline. |
| `asset_magic_ring` | Magic Ring (Assets) | Texture | A glowing magic ring texture T_MagicRing built from reusable assets: asset.radial_ring_mask (used twice, as the soft body and as the thin bright core) and asset.wispy_noise wrapped around the centre with img.polar, multiplied, coloured by a ramp and given a glow. |
| `caustics_tile` | Caustics Tile | Flipbook | Seamlessly looping, tileable underwater caustics: two Worley F2-F1 layers evolving in opposite directions with loop_period (cells_a / cells_b) are turned into thin light lines, added, warped and baked into an 8x8 greyscale SubUV atlas T_Caustics_SubUV8x8 (256 px cells, each cell tiles). |
| `dissolve_noise_pack` | Dissolve Noise Pack | Texture | A 512x512 tileable channel-packed mask texture T_DissolveNoisePack (linear, Masks compression): R = soft fbm clouds, G = Worley cells, B = horizontal streaks for U-panning, A = a full-range dissolve/erosion threshold map (fbm + cells, warped). |
| `dust_shockwave_flipbook` | Ground Dust Shockwave Flipbook | Flipbook | A ground-level dust shockwave (landing impact / explosion base): a flat disc of dust on the ground is pushed outwards by a short burst of divergence (dust_sim source_expansion) against a closed floor (boundary_bottom = closed), so the dust rolls out hugging the ground; disturbance and MacCormack advection keep it lumpy. |
| `elemental_projectile_complete` | Elemental Projectile (complete effect) | Effect | A cast-and-hit projectile whose element is one setting: the global ELEMENT (0 fire, 1 ice, 2 lightning, 3 poison) drives every colour (three steps per element: hot for small cores, main for bodies, deep for halos and rims; none is white, so the hue survives tone mapping) and the element-specific amounts. |
| `energy_cannon_flow` | Fluid Energy Cannon (flow maps) | Effect | A wave-motion-cannon style energy jet whose plasma flows like a fluid: flow maps (img.flowmap along_u with curl-noise turbulence and a phase-noise channel) move the beam textures with two-phase flow on top of the scrolling UVs. |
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
| `smoke_jet_volume` | Smoke jet (volume layer, complete effect) | Effect | A 3D smoke / steam jet in the composed effect: sim.smoke3d pushes smoke out of a nozzle along +X and fx.volume ray-marches it into the scene with the sun and an orange flash light, held out by the opaque nozzle and a post in front of it, together with an additive muzzle flash sprite on a ground. |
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
| `wave_cannon_complete` | Wave Cannon (complete effect) | Effect | A big charged energy cannon shot as a finished effect, previewed with bloom and ACES. |
<!-- gen:recipes:end -->

</details>

## Importing into UE5 (details)

**Exporting**

- Export with `export_assets` (MCP / `vfxtool-cli call`), `vfxtool-cli export <project>`, or Export Assets… in the GUI.
- The output folder defaults to the project's `export_dir`; relative paths are relative to the project file.

**Running the import**

- In the UE5 editor's Output Log, run `py "<output folder>/import_to_unreal.py"`.
- To import without opening the editor:

  ```sh
  UnrealEditor-Cmd <Project>.uproject -run=pythonscript -script="<output folder>/import_to_unreal.py" -unattended -nullrhi
  ```

  This method does not apply the build settings of VAT meshes. To apply them, use `-ExecutePythonScript="<output folder>/import_to_unreal.py"` instead (it starts the full editor).

**Destination**

- The default is `/Game/VFX/Generated`, stored as the manifest's `ue_content_path`.
- Change it with `set_project_settings`, or override it with the `VFXTOOL_UE_PATH` environment variable.

**What the script creates**

- **Textures** — compression, sRGB and addressing are set from the manifest.
- **Flipbooks** — sRGB colour flipbooks also get a simple translucent Unlit material. The HDR emissive scale becomes the `EmissiveScale` parameter.
- **Meshes, vector fields and point caches**
  - Point caches need the Houdini Niagara plugin; without it they are skipped with a warning.
- **Effects**
  - Each layer gets a material `M_FX_*` and Niagara assembly steps.
  - Ribbon / beam materials have `Used with Niagara Ribbons` set.
  - Decals get Deferred Decal materials and placement steps only; no actors are placed in the level.
  - Layers that use a flow map get the material parameters `FlowTex`, `FlowStrength` and `FlowPeriod`.
  - Volume layers become the following, depending on `ue_output`. The default is `both`, which makes both.
    - `vdb`: an OpenVDB sequence and a Heterogeneous Volume material, with placement and playback steps.
    - `flipbook`: a flipbook of the layer alone and a sprite layer that shows it. It works in Niagara and on macOS.
- **Level Sequence `LS_<name>`**
  - Created when `timeline` on `out.effect` is `sequence` (the default). `files` writes only the timeline files, `off` neither.
  - Scrub the layers, decals and lights in Sequencer with the preview's frame numbers and camera. `fx.marker` times become marks.
  - To include meshes, sprites and ribbons, set `material_target` to `standalone` or `both`.
  - Particle layers are left out. Put your assembled Niagara system in the import folder as `NS_<name>` and import again, and the sequence plays it.
  - Layers that are left out are listed with the reason in `sequence_skipped` in `import_result.json`.
  - Importing again rebuilds `LS_<name>`, so add your own tracks to a duplicate.
  - Importing again after turning `timeline` or the impact off deletes nothing. The log and `import_result.json` list the assets that are left over.
- **Impact (`fx.impact`)**
  - Creates a camera shake `CS_<name>`, a post-process material for the screen effects `PP_<name>` and its parameters `MPC_<name>`.
  - The Level Sequence gets keys for the shake, field of view and screen effects at the time of the hit.
  - The steps for gameplay (playing the shake, starting the screen effects, hit stop) are printed to the log.
  - Flashing pictures can trigger photosensitive seizures. The defaults stay at 2 flashes per second, and both the node and the export result warn when the settings exceed 3.
- **Standalone materials**
  - Created when `material_target` on `out.effect` / `out.flipbook` is `standalone` or `both`.
  - They need no particles: put one on a static mesh or a quad and it plays.
  - Their parameters are `StartTime`, `Loop` and `EffectTime`.
- **VATs** — the decoding parameters are logged. Use the bundled `.ush` in your own material.
- **OpenVDB**
  - Imported as Sparse Volume Textures, with a Volume material `M_VDB_<name>`.
  - The macOS editor cannot import .vdb files, so on macOS only the material is created.
- The result is written to `import_result.json`.

**Verified**

- Headless import into Unreal Engine 5.8.4 / 5.9.0.
- Loading in Blender 5.2, including reading .vdb files back.

`get_guide {topic: "export"}` describes the formats in detail.

## Troubleshooting

| Problem | What to do |
|---|---|
| The first cmake run fails | Fetching the GUI libraries needs a network connection. Offline, build only the CLI with `-DVFX_BUILD_GUI=OFF` |
| The GPU renderer is unavailable | It falls back to the CPU and reports why. `-DVFX_BUILD_GPU=OFF` still builds everything |
| UE does not know `py` | Enable the Python Editor Script Plugin and restart the editor |
| Point caches are not imported | They need the Houdini Niagara plugin |
| .vdb files are not imported on macOS | A limit of the macOS UE editor. Import them in a Windows or Linux editor; the material is still created. A volume layer in an effect can still be used as a flipbook: set `ue_output` to `flipbook` or `both` |
| Relative paths are wrong in the app started from Finder | Its working folder is your home folder. Use absolute paths |
| An agent times out on a heavy simulation | Raise the client's tool timeout |

## Learn more

The tool documents itself.

| Where | What |
|---|---|
| `get_guide` (MCP, `vfxtool-cli call get_guide '{"topic": "…"}'`, Help in the GUI) | These topics:<br>`overview`: data types, conventions, workflow<br>`expressions`: expressions, snippets and built-in functions<br>`workflows`: noise, flipbooks, six-way lighting, liquids, toon, ribbons, decals, GPU and more<br>`subnets`: subnets, assets, loops<br>`export`: importing into UE5 |
| `vfxtool-cli nodes --markdown` | Parameters and descriptions of every node type |
| `vfxtool-cli commands --json` | Argument schemas of every command (= MCP tool) |
| `vfxtool-cli recipes` / `vfxtool-cli assets` | Lists of recipes and assets |
| `vfxtool-cli batch script.json --project fx.vfxproj --save` | Runs `[{"command": ..., "args": {...}}, ...]` in order |

## For developers

| CMake option | Default | What it does |
|---|---|---|
| `VFX_BUILD_GUI` | ON | Builds the desktop GUI `vfxtool` |
| `VFX_BUILD_TESTS` | ON | Registers `test_<module>` and CTest |
| `VFX_BUILD_GPU` | ON | Builds the GPU renderer (OpenGL) |

```sh
ctest --test-dir build --output-on-failure   # per-module tests and CLI smoke tests
```

- **It is developed spec-first.**
  - Every requirement ID (`REQ-…`) has tests (`TEST_CASE("REQ-…: …")`).
  - `tools/trace.py` checks that specs and tests match.
  - The specification (`docs/`) is kept on the developer's machine and is not in the repository. Builds and tests pass without it.
- **Parts of this README are generated.** `tools/gen_docs.py` fills in the node count, command count and recipe list from the output of `vfxtool-cli`.

## License

Released under the [MIT License](LICENSE). You may use, modify and redistribute it, commercially or not. When you redistribute it, keep the copyright notice and the license text.

Bundled and fetched libraries are under their own licenses (all compatible with MIT):

- Bundled in `third_party/`: nlohmann/json, stb, doctest, cpp-httplib, cgltf, ufbx (MIT, or public domain / Unlicense). See [third_party/README.md](third_party/README.md).
- Fetched at build time: Dear ImGui (MIT), GLFW (zlib), Jolt Physics (MIT).

Assets you make with the tool (textures, meshes, materials and so on) are yours to use as you like.
