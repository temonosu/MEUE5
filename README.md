# VFXTool

**日本語** | [English](README.en.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

Unreal Engine 5 向けのゲームエフェクト用アセットを手続き的に作るツール。Houdini 風のノードグラフでテクスチャ・フリップブック・エフェクトメッシュ・パーティクル・シミュレーションを組み、内蔵のレンダラで完成形を確認して、UE5 にそのまま取り込める形で書き出す。

- **GUI**（`vfxtool`）で人が編集する。
- **CLI**（`vfxtool-cli`）でスクリプトや CI から同じ操作をする。
- **MCP サーバー**で AI エージェント（Claude Code、Cursor など）が同じ操作をする。GUI を開いたまま、エージェントの操作を見られる。

炎・爆発・煙のフリップブック、斬撃やリボンのトレイル、デカール、破壊の VAT など <!-- gen:node_count -->194<!-- /gen:node_count --> 種のノードと、すぐに試せる <!-- gen:recipe_count -->41<!-- /gen:recipe_count --> 本のレシピ（作例）が付いている。

## 目次

- [はじめる](#はじめる)（ビルド → レシピを開く → 書き出す → UE5 に取り込む）
- [AI エージェントから使う（MCP）](#ai-エージェントから使うmcp)
- [できること](#できること)
- [レシピ一覧](#レシピ一覧)
- [UE5 への取り込み（詳細）](#ue5-への取り込み詳細)
- [困ったとき](#困ったとき)
- [もっと知る](#もっと知る)
- [開発者向け](#開発者向け)
- [ライセンス](#ライセンス)

## はじめる

### 1. 必要なもの

- CMake 3.24 以上
- C++20 コンパイラ（検証済みは macOS / Apple Silicon の Apple Clang）
- Python 3（テスト用）
- 初回ビルドのネットワーク接続（GUI 用の Dear ImGui と GLFW を取得する）
- 取り込み先の Unreal Engine 5（Python Editor Script Plugin を有効にする）

ほかの外部ライブラリは `third_party/` に同梱している。

### 2. ビルド

```sh
git clone https://github.com/temonosu/MEUE5.git VFXTool
cd VFXTool
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

`build/vfxtool`（GUI）と `build/vfxtool-cli`（CLI と MCP サーバー）ができる。GUI が要らなければ `-DVFX_BUILD_GUI=OFF` を付ける。

macOS では、Finder や Dock から起動できるアプリにもできる。

```sh
tools/make_macos_app.sh    # build/VFXTool.app を作る。「アプリケーション」フォルダへコピーして使う
```

GUI をビルドし直したら、このスクリプトも実行し直す。

### 3. レシピを開いて見る

レシピは、完成したノードグラフの作例。まず 1 本開いて動かしてみるのが早い。

```sh
build/vfxtool --recipe fire_flipbook
```

GUI の使い方:

- メニューの **Recipes** から別のレシピを選べる。
- **Node Graph** でノードを選び、**Parameters** で値を変える。
- ノードを足すには、Node Graph で Tab キーか右クリック。ピンからワイヤーを伸ばして何もない所で離すと、そこにつながるノードだけが候補に出て、選ぶとつながった状態で作られる。出力ピンからなら後ろ、入力ピンからなら前に足せる。
- 結果は **Viewport** に出る。

GUI を使わない場合は、プロジェクトファイルを作ってプレビュー画像を出す。

```sh
build/vfxtool-cli call apply_recipe '{"name":"fire_flipbook"}' --project fire.vfxproj --save
build/vfxtool-cli render fire.vfxproj --node edge_fade --frame 30 --out preview.png --size 512
```

### 4. 書き出す

GUI では **File → Export Assets…** を使う。CLI では次のようにする。

```sh
build/vfxtool-cli export fire.vfxproj --dir out
```

出力先には次の 3 種類ができる。

- アセット（この例では `T_Fire_SubUV8x8.png` と `T_Fire_MV.png`）
- `export_manifest.json`
- UE 用のインポートスクリプト `import_to_unreal.py`

### 5. UE5 に取り込む

UE5 エディタの **Output Log** で次を実行する。

```
py "<出力先の絶対パス>/import_to_unreal.py"
```

テクスチャやメッシュ、マテリアルが `/Game/VFX/Generated` に作られる。最後の行が `done: N imported, N skipped, N failed` になれば完了。

次の一歩:

- 別のレシピを開いてみる。一覧は `build/vfxtool-cli recipes`、または下の[レシピ一覧](#レシピ一覧)を見る。
- 完成形のエフェクトを見るなら `explosion_complete`、`sword_trail_complete`、`magic_hit_complete` がよい。`wave_cannon_complete` には、着弾のインパクト演出とタイムラインも入っている。`elemental_projectile_complete` は詠唱・発射・飛翔・着弾の飛び道具一式で、プロジェクト設定のグローバル `ELEMENT`（0 火 / 1 氷 / 2 雷 / 3 毒）を変えるだけで属性が切り替わる。
- ノードを足して自分で組むときは、`build/vfxtool-cli call get_guide` で使い方を読む。

## AI エージェントから使う（MCP）

エージェントに MCP サーバーを登録すると、「爆発のフリップブックを作って」のような指示でノードの組み立てから書き出しまで任せられる。GUI と同じ <!-- gen:command_count -->38<!-- /gen:command_count --> 個のコマンドがツールとして使える。

Claude Code の例:

```sh
# エージェントがサーバーを起動する（stdio）
claude mcp add --transport stdio vfx -- /abs/path/build/vfxtool-cli mcp --stdio

# 起動中の GUI に接続する（HTTP）。GUI は起動すると http://127.0.0.1:7801/mcp で待ち受ける
claude mcp add --transport http vfx-http http://127.0.0.1:7801/mcp
```

HTTP で GUI につなぐと、エージェントの操作が GUI の Activity パネルに出る。GUI を MCP なしで起動するときは `--no-mcp` を付ける。

ほかのクライアントの設定（`/abs/path` は `vfxtool-cli` の絶対パス）:

| クライアント | 設定ファイル | 書き方 |
|---|---|---|
| Claude Desktop | `~/Library/Application Support/Claude/claude_desktop_config.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`（stdio のみ。起動中の GUI へは `"args": ["mcp", "--connect", "http://127.0.0.1:7801/mcp"]`） |
| Cursor | `.cursor/mcp.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`、HTTP は `{"url": "http://127.0.0.1:7801/mcp"}` |
| VS Code | `.vscode/mcp.json` | `{"servers": {"vfx": {"type": "stdio", "command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`、HTTP は `{"type": "http", "url": …}` |
| Codex CLI | `~/.codex/config.toml` | `[mcp_servers.vfx]` に `command = "/abs/path/vfxtool-cli"`、`args = ["mcp", "--stdio"]`（重い処理では `tool_timeout_sec` を延ばす） |
| Gemini CLI | `~/.gemini/settings.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`、HTTP は `{"httpUrl": …}` |

エージェントには最初に `get_guide` と `list_recipes` を読ませるとよい（サーバーの instructions にも書いてある）。MCP は新旧両方の版に対応している（2026-07-28 のステートレス版と 2025-11-25 以前）。

## できること

**作れるもの**

| 種類 | 例 |
|---|---|
| テクスチャ | タイル可能ノイズ、チャンネルパック、法線マップ、フローマップ、魔法陣、デカール用の焦げ跡・ひび割れ・飛び散り |
| フリップブック | 2D / 3D の煙・炎・爆発のシミュレーションを SubUV アトラスに焼く。モーションベクター、6 方向ライトマップ、トゥーン（セル調）にも対応 |
| エフェクトメッシュ | 斬撃、リング、衝撃波ドーム、竜巻、雷。UV と頂点カラーのフェード付き |
| 完成形のエフェクト | スプライト・パーティクル・メッシュ・リボン・ビーム・デカール・ボリューム・ライトを重ねる。煙や炎の 3D シミュレーションも、ボリュームのレイヤー（`fx.volume`）として立体のまま重ねられる。テクスチャをフローマップに沿って流し、エネルギーや水の表面を流体のように見せられる。UE のマテリアルと Niagara の組み立て手順を書き出す |
| インパクト演出 | `fx.impact` を足すだけで、着弾や打撃に重みが付く。ヒットストップ、カメラシェイク、画角のパンチ、白黒のインパクトフレーム、フラッシュ、放射ブラー、色ずれ、集中線を、個別に切り替えて調整できる。プレビューでそのまま再生され、UE にはカメラシェイクとポストプロセスマテリアルとして渡る |
| タイムライン | いつ何が出て消えるかを JSON・CSV・チャート画像（SVG）に書き出す。`fx.marker` で「発射」「着弾」などの時刻に名前を付けられる。UE には、スクラブできる Level Sequence として渡る |
| シミュレーション | パーティクル、剛体（破壊）、液体（FLIP）、水面の波紋。VAT やポイントキャッシュに焼く |
| ボリューム | ベクトル場（FGA）、OpenVDB（Sparse Volume Texture / Heterogeneous Volume 用）。完成形のエフェクトの中のボリュームのレイヤーも、OpenVDB の連番として書き出せる |

**仕組み**

- **外部メッシュ** — `geo.load` で OBJ / glTF・GLB / FBX / PLY / STL を読む。アニメーションと連番ファイルにも対応する。
- **再利用とループ**
  - `flow.subnet` でノードをまとめ、`.vfxasset` のアセットとして別のプロジェクトで使う。
  - `flow.repeat` と `flow.foreach` でループを組む。
- **式とスニペット**
  - パラメータに式を書ける（例 `"=$F * 0.1"`）。
  - VEX 風の言語で、点・ピクセル・ボクセルごとの処理を書ける。
- **レンダラ**
  - CPU（決定的な基準実装）と GPU（OpenGL）を切り替えられる。
  - 指定は `--renderer cpu|gpu|auto`、または環境変数 `VFXTOOL_RENDERER`。
  - GPU が使えなければ、理由を出して CPU に切り替わる。
- **UE5 への出力**
  - 画像は PNG / TGA / EXR / HDR、メッシュは glTF / FBX / OBJ。
  - ほかに FGA、ポイントキャッシュ、OpenVDB、フリップブック、VAT（soft / rigid / fluid）、エフェクト記述。
  - マテリアルを作るインポートスクリプトも生成する。
  - パーティクルを使わずに再生できるマテリアル（`*_Standalone`）も作れる。
  - エフェクト全体の Level Sequence も作れる。
- **操作**
  - <!-- gen:command_count -->38<!-- /gen:command_count --> 個のコマンドを GUI・CLI・MCP で共有する。
  - undo / redo と一括編集ができる。エラーには直し方が付く。

## レシピ一覧

<details>
<summary><!-- gen:recipe_count -->41<!-- /gen:recipe_count --> 本のレシピ（クリックで開く）</summary>

<!-- gen:recipes:begin -->
`vfxtool-cli call list_recipes` の出力から `tools/gen_docs.py` が生成した一覧（41 件）。適用は GUI の Recipes メニュー、`apply_recipe`、または `vfxtool --recipe <name>`。説明はレシピに書かれた英語の原文の 1 文目。

| name | タイトル | カテゴリ | 内容 |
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

## UE5 への取り込み（詳細）

**書き出し**

- `export_assets`（MCP / `vfxtool-cli call`）、`vfxtool-cli export <project>`、GUI の Export Assets… のどれでも書き出せる。
- 出力先は既定でプロジェクトの `export_dir`。相対パスはプロジェクトファイルを基準にする。

**取り込みの実行**

- UE5 エディタの Output Log で `py "<出力先>/import_to_unreal.py"` を実行する。
- エディタを開かずに取り込む場合:

  ```sh
  UnrealEditor-Cmd <Project>.uproject -run=pythonscript -script="<出力先>/import_to_unreal.py" -unattended -nullrhi
  ```

  この方法では、VAT メッシュのビルド設定は反映されない。反映したいときは `-ExecutePythonScript="<出力先>/import_to_unreal.py"` を使う（フルエディタが起動する）。

**取り込み先**

- 既定は `/Game/VFX/Generated`。マニフェストの `ue_content_path` に入っている。
- 変更するには `set_project_settings` を使うか、環境変数 `VFXTOOL_UE_PATH` で上書きする。

**スクリプトが作るもの**

- **テクスチャ** — 圧縮設定・sRGB・アドレスをマニフェストから設定する。
- **フリップブック** — sRGB のカラーフリップブックには、簡易な半透明 Unlit マテリアルも作る。HDR 発光スケールは `EmissiveScale` パラメータになる。
- **メッシュ・ベクトル場・ポイントキャッシュ**
  - ポイントキャッシュには Houdini Niagara プラグインが必要。無ければ警告してスキップする。
- **エフェクト**
  - レイヤーごとにマテリアル `M_FX_*` と、Niagara での組み立て手順を作る。
  - リボン / ビームのマテリアルは `Used with Niagara Ribbons` 付き。
  - デカールは Deferred Decal のマテリアルと配置の手順だけを作り、レベルにアクタは置かない。
  - フローマップを使うレイヤーのマテリアルには、パラメータ `FlowTex`・`FlowStrength`・`FlowPeriod` が付く。
  - ボリュームのレイヤーは、`ue_output` に応じて次のものになる。既定は `both` で、両方を作る。
    - `vdb`：OpenVDB の連番と、Heterogeneous Volume 用のマテリアル。配置と再生の手順も付ける。
    - `flipbook`：レイヤーだけを描いたフリップブックと、それを貼るスプライトのレイヤー。Niagara と macOS でも使える。
- **Level Sequence `LS_<名前>`**
  - `out.effect` の `timeline` が `sequence`（既定）のとき作る。`files` ならタイムラインのファイルだけ、`off` なら何も作らない。
  - プレビューと同じフレーム番号・同じカメラで、レイヤー・デカール・ライトを Sequencer でスクラブできる。`fx.marker` の時刻はマークになる。
  - メッシュ・スプライト・リボンを並べるには、`material_target` を `standalone` か `both` にする。
  - パーティクルのレイヤーは入らない。組み立てた Niagara システムを `NS_<名前>` として取り込み先に置いて再度取り込むと、それを再生する。
  - 入らなかったレイヤーと理由は、`import_result.json` の `sequence_skipped` に書く。
  - 再度取り込むと `LS_<名前>` を作り直す。自分のトラックは複製に足す。
  - `timeline` やインパクトを切って取り込み直しても、前に作ったアセットは消さない。残っているものはログと `import_result.json` に書く。
- **インパクト（`fx.impact`）**
  - カメラシェイク `CS_<名前>`、画面効果のポストプロセスマテリアル `PP_<名前>`、そのパラメータ `MPC_<名前>` を作る。
  - Level Sequence では、着弾の時刻に揺れ・画角・画面効果のキーが入る。
  - ゲーム中に使う手順（シェイクの再生、画面効果の開始、ヒットストップ）はログに出す。
  - 点滅は光過敏性発作の原因になりうる。既定値は 1 秒に 2 回に抑えてあり、3 回を超える設定では、ノードと書き出しの結果が警告する。
- **Standalone マテリアル**
  - `out.effect` / `out.flipbook` の `material_target` を `standalone` か `both` にすると作る。
  - パーティクル不要で、スタティックメッシュや板ポリに貼るだけで再生する。
  - パラメータは `StartTime`・`Loop`・`EffectTime`。
- **VAT** — 復号パラメータをログに出す。付属の `.ush` を自分のマテリアルで使う。
- **OpenVDB**
  - Sparse Volume Texture として取り込み、ボリュームマテリアル `M_VDB_<名前>` を作る。
  - macOS 版のエディタは .vdb を取り込めないので、マテリアルだけ作る。
- 結果は `import_result.json` に書く。

**検証済みの環境**

- Unreal Engine 5.8.4 / 5.9.0 でのヘッドレス取り込み。
- Blender 5.2 での読み込み。.vdb の読み戻しも含む。

形式の詳細は `get_guide {topic: "export"}` にある。

## 困ったとき

| 症状 | 対処 |
|---|---|
| 初回の cmake が失敗する | GUI 用ライブラリの取得にネットワークが必要。オフラインなら `-DVFX_BUILD_GUI=OFF` で CLI だけビルドする |
| GPU レンダラが使えない | 理由を出して CPU に切り替わる。`-DVFX_BUILD_GPU=OFF` でも全体がビルドできる |
| UE で `py` が見つからない | Python Editor Script Plugin を有効にしてエディタを再起動する |
| ポイントキャッシュが取り込まれない | Houdini Niagara プラグインが必要 |
| macOS で .vdb が取り込まれない | macOS 版の UE エディタの制限。Windows か Linux のエディタで取り込む。マテリアルは作られる。エフェクトのボリュームのレイヤーは、`ue_output` を `flipbook` か `both` にすればフリップブックとして使える |
| Finder から起動したアプリで相対パスがずれる | 作業フォルダがホームフォルダになるため。絶対パスを使う |
| 重いシミュレーションでエージェントがタイムアウトする | クライアント側のツールのタイムアウトを延ばす |

## もっと知る

詳しい使い方はツール自身が持っている。

| 入口 | 内容 |
|---|---|
| `get_guide`（MCP、`vfxtool-cli call get_guide '{"topic": "…"}'`、GUI の Help） | 次のトピックがある。<br>`overview`: データ型・規約・作業の流れ<br>`expressions`: 式とスニペット、組み込み関数<br>`workflows`: ノイズ、フリップブック、6 方向ライト、液体、トゥーン、リボン、デカール、GPU など<br>`subnets`: サブネット・アセット・ループ<br>`export`: UE5 への取り込み |
| `vfxtool-cli nodes --markdown` | 全ノード型のパラメータと説明 |
| `vfxtool-cli commands --json` | 全コマンド（= MCP ツール）の引数のスキーマ |
| `vfxtool-cli recipes` / `vfxtool-cli assets` | レシピとアセットの一覧 |
| `vfxtool-cli batch script.json --project fx.vfxproj --save` | `[{"command": ..., "args": {...}}, ...]` を順に実行する |

## 開発者向け

| CMake オプション | 既定 | 内容 |
|---|---|---|
| `VFX_BUILD_GUI` | ON | デスクトップ GUI `vfxtool` をビルドする |
| `VFX_BUILD_TESTS` | ON | `test_<module>` と CTest を登録する |
| `VFX_BUILD_GPU` | ON | GPU レンダラ（OpenGL）をビルドする |

```sh
ctest --test-dir build --output-on-failure   # モジュール別のテストと CLI のスモークテスト
```

- **仕様駆動で開発している。**
  - 要求 ID（`REQ-…`）ごとにテスト（`TEST_CASE("REQ-…: …")`）を書く。
  - 仕様とテストの対応は `tools/trace.py` で検査する。
  - 仕様書（`docs/`）は開発者のローカルで管理していて、リポジトリには含めていない。無くてもビルドとテストは通る。
- **README の一部は自動生成している。** ノード数・コマンド数・レシピ一覧は `tools/gen_docs.py` が `vfxtool-cli` の出力から作る。

## ライセンス

[MIT License](LICENSE) で公開している。商用・非商用を問わず、使用・改変・再配布ができる。再配布するときは、著作権表示とライセンス文を残す。

同梱・取得するライブラリには、それぞれのライセンスが適用される（いずれも MIT と両立する）。

- `third_party/` に同梱: nlohmann/json、stb、doctest、cpp-httplib、cgltf、ufbx（MIT、または Public Domain / Unlicense）。詳細は [third_party/README.md](third_party/README.md)。
- ビルド時に取得: Dear ImGui（MIT）、GLFW（zlib）、Jolt Physics（MIT）。

このツールで作ったアセット（テクスチャ・メッシュ・マテリアルなど）の扱いは利用者の自由。
