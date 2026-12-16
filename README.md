# VFXTool

**日本語** | [English](README.en.md)

Unreal Engine 5 向けのゲームエフェクト用アセットを手続き的に作る、C++20 製のツール。Houdini 風のノードグラフでテクスチャ・フリップブック・エフェクトメッシュ・パーティクル・ベクトル場・剛体や液体のシミュレーションなどを組み立て、内蔵のレンダラ（CPU / GPU）で完成形のエフェクトとして確認し、UE5 が読める形式で書き出す。

- デスクトップ GUI（`vfxtool`、Dear ImGui）で人が編集する。
- MCP サーバー（`vfxtool-cli mcp`、または GUI 内蔵の HTTP サーバー）で AI エージェントが同じ操作を行う。GUI を開いたまま、エージェントの操作を Activity パネルで見られる。
- 仕様駆動で開発している。要求 ID（`REQ-…`）ごとにテスト（`TEST_CASE("REQ-…: …")`）を書き、仕様とテストの対応は `tools/trace.py` で検査する。仕様書（`docs/`）はローカルで管理しており、リポジトリには含めていない（無くてもビルドとテストは通る）。

## 主な機能

| 分野 | 内容 |
|---|---|
| ノード | <!-- gen:node_count -->191<!-- /gen:node_count --> 種。ジオメトリ（基本形状、カーブ、斬撃・リング・竜巻・雷・トレイルなどのエフェクトメッシュ、変形、ボロノイ破砕、属性・UV・カラー）、画像（タイル可能ノイズ、パターン、色調、チャンネルパッキング、ブラー・ワープ、法線マップ、フローマップ、SDF、フリップブック、しきい値マップ、オプティカルフロー / モーションベクター、ブルーム・トーンマップ・グレード、デカール用の焦げ跡・ひび割れ・飛び散り、トゥーン化）、シミュレーション（パーティクル、2D / 3D 煙・炎・燃焼、剛体、液体、波紋）、ボリューム（カール・渦などのベクトル場、流線、移流、ディテール付加、メッシュ→SDF、トゥーン用の丸いパフ）、エフェクトのレイヤー（スプライト・パーティクル・メッシュ・リボン・ビーム・デカール・ライト） |
| 外部メッシュの読み込み | `geo.load` で OBJ / glTF・GLB / FBX / PLY / STL を読む。glTF / FBX のアニメーション（ノード・スキニング・ブレンドシェイプ）と連番ファイル（`mesh.$F4.obj`）はプロジェクトのフレームに自動で追従し、静止ファイルはフレームごとに読み直さない。`geo.matchsize` で大きさと接地を合わせる |
| サブネット・アセット・ループ | `flow.subnet` でノードをまとめ、パラメータを公開して（`ch("../name")`、スニペットからも読める）`.vfxasset` のアセット（`asset.<名前>` のノード型）として別プロジェクトで再利用する。`flow.repeat`（繰り返し）と `flow.foreach`（破片・連結成分・点ごと）のループ。組み込みアセット付き |
| 剛体 | `sim.rigidbody`: 破片どうし・地面・コライダーとの衝突、接着と衝撃による段階的な破壊。結果を VAT（rigid）やポイントキャッシュに焼く |
| 液体 | `sim.liquid`（FLIP）→ `geo.particlesurface` で表面メッシュ化 → 流体 VAT（`out.vat` の fluid モード、フレームごとに三角形数が変わる）。`sim.ripple` で水面の波紋、`vol.frommesh` / `geo.isosurface` でメッシュとボリュームの相互変換 |
| 式とラングル | パラメータの各成分に式（`"=$F * 0.1"`）。VEX 風の VEXpr で点・ピクセル・ボクセルごとのスニペットを書ける（関数一覧は `get_guide {topic: "expressions"}`） |
| プレビュー | ジオメトリ・ボリュームのレンダリング、6 方向ライトマップ、画像のチャンネル / タイル表示、フレームのコンタクトシート |
| 完成形のプレビュー | `fx.sprite` / `fx.particles` / `fx.mesh` / `fx.light` のレイヤーを UE のマテリアル相当（加算・半透明・SubUV・エロージョン・UV スクロール・歪み・ソフトパーティクル）で重ね、`fx.timeshift` / `fx.merge` / `fx.scene`（環境・ブルーム・トーンマップ・カメラ）で組んで、エフェクトそのものをビューポートや `img.renderscene` で再生する。`out.effect` で書き出すと、インポートスクリプトがレイヤーごとの UE マテリアル（`M_FX_*`）を作り、Niagara での組み立て手順を出す。`fx.decal` で焦げ跡・ひび割れ・飛び散りを地面や不透明メッシュに投影し（`img.scorch` / `img.cracks` / `img.splatter`）、UE の Deferred Decal マテリアルと配置（回転子・Decal Size・Sort Order）を書き出す |
| リボンとビーム | `fx.ribbon`（カーブ・動く点の軌跡・剣の刃が掃いた面・ribbon id 付きパーティクルから帯を作る。長さと年齢に沿った幅 / 色 / アルファ、タイル・スクロールする UV）と `fx.beam`（2 点間のレーザー・電撃のアーク: 滑らかな揺れ・複数本・明滅・たわみ）。プレビューは CPU / GPU で同じ展開。書き出しは Niagara の Ribbon Renderer / Dynamic Beam の手順と `Used with Niagara Ribbons` 付きマテリアル、Niagara 無しで使うためのベイク済みメッシュ（`out.mesh` / `out.vat`） |
| トゥーン | `vol.puffs`（丸いパフの塊、burst / ループする stream、熱）→ `img.rendervolume` の `shading: "toon"`（段の陰影・硬いアルファ・輪郭線・重なりの線・リム、CPU / GPU）→ フリップブック。`img.toon` で任意の画像・2D シムをセル調に |
| GPU レンダラ | CPU（決定的な基準実装）と GPU（OpenGL、ボリュームやエフェクトのシーンで大幅に高速）を切り替えられる。`--renderer cpu\|gpu\|auto`、環境変数 `VFXTOOL_RENDERER`、コマンド `set_renderer`。GPU が使えなければ理由を添えて CPU に落ちる |
| 品質 | 高次移流（MacCormack）と燃焼（燃料・着火・発熱・すす）の煙・炎、ボリュームのディテール付加（`vol.upres`）、多重散乱近似・黒体放射・ディテールノイズのボリューム描画、ブルーム・トーンマップ・グレード、フリップブックのスーパーサンプル・内容に合わせた切り抜き・エッジパディング・プリマルチプライ・非等間隔タイミング・HDR 発光スケール・高品質モーションベクター（インポートスクリプトがマテリアルに反映） |
| UE5 出力 | PNG8/16・TGA・EXR16/32・HDR、glTF（.glb）・ASCII FBX・OBJ、FGA ベクトル場、ポイントキャッシュ（hbjson / hjson / hcsv）、OpenVDB（`.vdb` 連番。UE の Sparse Volume Texture / Heterogeneous Volume 用）、フリップブック（SubUV + モーションベクター）、VAT（soft / rigid / fluid、HLSL 付き）、エフェクト記述（`FX_<名前>.json`）。マニフェストと UE 用インポートスクリプト（マテリアル生成付き）を自動生成。マテリアルは Niagara 用のほか、`material_target` でパーティクル不要の版（スタティックメッシュや板ポリに貼るだけで再生する `*_Standalone`）も作れる |
| 操作 | <!-- gen:command_count -->38<!-- /gen:command_count --> 個のコマンドを GUI・CLI・MCP で共有。undo / redo、原子的な一括編集（`edit_graph`）、回復方法を示すエラー、レシピ、エージェント向けガイド |
| MCP | 新旧両方の版（2026-07-28 ステートレスと 2025-11-25 以前）、stdio / Streamable HTTP / stdio↔HTTP ブリッジ |

## ビルド

必要なもの: CMake 3.24 以上、C++20 コンパイラ（検証済みは macOS / Apple Silicon の Apple Clang）、Python 3（インポートスクリプトのテストと仕様トレース）。外部ライブラリは `third_party/` に同梱した小さなもの（メッシュ読み込みの cgltf・ufbx を含む）だけで、GUI を有効にすると Dear ImGui（docking 版）と GLFW を FetchContent で取得する（初回はネットワークが必要）。

```sh
# GUI + CLI + テスト
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# GUI なし（ヘッドレス環境・CI）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVFX_BUILD_GUI=OFF

# テスト（モジュール別のテスト、CLI のスモーク。docs/ がある環境では仕様トレースも）
ctest --test-dir build --output-on-failure
```

| CMake オプション | 既定 | 内容 |
|---|---|---|
| `VFX_BUILD_GUI` | ON | デスクトップ GUI `vfxtool` をビルドする |
| `VFX_BUILD_TESTS` | ON | `test_<module>` と CTest を登録する |
| `VFX_BUILD_GPU` | ON | GPU レンダラ（OpenGL）をビルドする。OFF でも全体がビルドでき、CPU レンダラだけになる |

できるもの: `build/vfxtool`（GUI）、`build/vfxtool-cli`（CLI と MCP サーバー）、`build/test_*`。

## クイックスタート

### GUI

```sh
build/vfxtool                         # 空のプロジェクト。MCP サーバーが http://127.0.0.1:7801/mcp で待ち受ける
build/vfxtool --recipe fire_flipbook  # レシピを適用して起動
build/vfxtool my.vfxproj --no-mcp     # プロジェクトを開く。MCP サーバーなし
```

macOS では、アイコンのダブルクリックや Dock から起動できるアプリにもできる。

```sh
tools/make_macos_app.sh               # build/VFXTool.app を作る（GUI をビルドし直したら再実行）
```

できた `VFXTool.app` を「アプリケーション」フォルダや Dock に置いて起動する。Finder から起動したときの作業フォルダはホームフォルダになる。

メニューの Recipes からレシピを選び、Node Graph でノードを選んで Parameters を編集し、Viewport で確認して File → Export Assets… で書き出す。

### CLI

```sh
build/vfxtool-cli recipes                                     # レシピ一覧
build/vfxtool-cli call apply_recipe '{"name":"slash_trail"}' --project slash.vfxproj --save
build/vfxtool-cli render slash.vfxproj --node <ノード名> --out preview.png --size 512 --renderer gpu
build/vfxtool-cli export slash.vfxproj --dir out              # out.* ノードをすべて書き出す
build/vfxtool-cli batch script.json --project fx.vfxproj --save   # [{"command": ..., "args": {...}}, ...] を順に実行
build/vfxtool-cli nodes --markdown                            # ノード型の一覧
build/vfxtool-cli commands                                    # コマンド（= MCP ツール）の一覧
build/vfxtool-cli assets                                      # 再利用できるアセットの一覧
```

コマンドの引数と結果は `vfxtool-cli commands --json`（各コマンドの JSON Schema）と `vfxtool-cli call get_guide` で確認できる。

### MCP（AI エージェントから使う）

```sh
# stdio（エージェントがサーバーを起動する）
claude mcp add --transport stdio vfx -- /abs/path/build/vfxtool-cli mcp --stdio

# HTTP（起動中の GUI、または `vfxtool-cli mcp --http` に接続する）
claude mcp add --transport http vfx-http http://127.0.0.1:7801/mcp

# stdio しか使えないクライアントから起動中の GUI へ
/abs/path/build/vfxtool-cli mcp --connect http://127.0.0.1:7801/mcp
```

ほかのクライアントも同じコマンドを登録する（`/abs/path` は `vfxtool-cli` の絶対パス）。

| クライアント | 設定ファイル | 書き方 |
|---|---|---|
| Claude Desktop | `~/Library/Application Support/Claude/claude_desktop_config.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`（stdio のみ。GUI へは `"args": ["mcp", "--connect", "http://127.0.0.1:7801/mcp"]`） |
| Cursor | `.cursor/mcp.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`、HTTP は `{"url": "http://127.0.0.1:7801/mcp"}` |
| VS Code | `.vscode/mcp.json` | `{"servers": {"vfx": {"type": "stdio", "command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`、HTTP は `{"type": "http", "url": …}` |
| Codex CLI | `~/.codex/config.toml` | `[mcp_servers.vfx]` に `command = "/abs/path/vfxtool-cli"`、`args = ["mcp", "--stdio"]`（重いクックでは `tool_timeout_sec` を延ばす） |
| Gemini CLI | `~/.gemini/settings.json` | `{"mcpServers": {"vfx": {"command": "/abs/path/vfxtool-cli", "args": ["mcp", "--stdio"]}}}`、HTTP は `{"httpUrl": …}` |

エージェントにはまず `get_guide` と `list_recipes` を読ませるとよい（サーバーの instructions にも書いてある）。ガイドには外部メッシュ・液体・完成形のプレビュー・品質・GPU レンダラの作り方も載っている。

## レシピ

<!-- gen:recipes:begin -->
`vfxtool-cli call list_recipes` の出力から `tools/gen_docs.py` が生成した一覧（37 件）。適用は GUI の Recipes メニュー、`apply_recipe`、または `vfxtool --recipe <name>`。説明はレシピに書かれた英語の原文の 1 文目。

| name | タイトル | カテゴリ | 内容 |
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

## UE5 への取り込み

1. `export_assets`（MCP / CLI の `call`）、`vfxtool-cli export <project>`、または GUI の Export Assets… で書き出す。出力先（既定はプロジェクトの `export_dir`、相対パスはプロジェクトファイル基準）にアセットと `export_manifest.json`、`import_to_unreal.py` ができる。
2. UE5 エディタ（Python Editor Script Plugin を有効にする）の Output Log で Python を選び、`py "<出力先>/import_to_unreal.py"` を実行する。ヘッドレスなら `UnrealEditor-Cmd <Project>.uproject -ExecutePythonScript="<出力先>/import_to_unreal.py" -unattended -nullrhi`（ウィンドウなしでフルエディタが起動する。`-run=pythonscript -script=…` でも取り込めるが、VAT メッシュのビルド設定は反映されない）。
3. 取り込み先はマニフェストの `ue_content_path`（既定 `/Game/VFX/Generated`、`set_project_settings` で変更）。環境変数 `VFXTOOL_UE_PATH` で上書きできる。
4. スクリプトはテクスチャ（圧縮設定・sRGB・アドレスをマニフェストから設定）、フリップブック（sRGB のカラーフリップブックには簡易な半透明 Unlit マテリアル `M_<テクスチャ名から T_ を除いた名前>` も作る。プリマルチプライのアトラスはアルファコンポジット、HDR 発光スケールは `EmissiveScale` パラメータになる。マスクや 6 方向ライトマップには作らない）、メッシュ（流体 VAT のバウンズ拡張を含む）、ベクトル場、ポイントキャッシュ、エフェクト（レイヤーごとのマテリアル `M_FX_*` と Niagara の組み立て手順。リボン / ビームのレイヤーは `Used with Niagara Ribbons` 付き、デカールのレイヤーは Deferred Decal のマテリアルと配置の手順で、アクタは置かない）を取り込み、`out.effect` / `out.flipbook` の `material_target` を `standalone` か `both` にすると、パーティクル不要のマテリアル `*_Standalone`（自前の時計で再生。パラメータ StartTime・Loop・EffectTime、エフェクトのレイヤーは寿命カーブを焼いた `T_FX_<名前>_<レイヤー>_Curves.exr` を読む）も作る。最後に `done: N imported, N skipped, N failed` を出し、結果を `import_result.json`（マニフェストと同じ場所）に書く。VAT は復号パラメータをログに出し、付属の `.ush` を自分のマテリアルで使う。ポイントキャッシュには Houdini Niagara プラグインが必要（無ければ警告してスキップ）。`out.vdb` の連番は Sparse Volume Texture として取り込み、ボリュームマテリアル `M_VDB_<名前>` と Heterogeneous Volume アクタの置き方（ログと `steps`）を出す。macOS 版のエディタは .vdb を取り込めないため、macOS では取り込みを飛ばしてマテリアルだけ作る（`VFXTOOL_VDB_IMPORT=1` / `0` で強制）。.vdb は Windows か Linux のエディタで取り込む。

Unreal Engine 5.8.4 / 5.9.0 でのヘッドレス取り込み（レシピ 10 本の実出力 30 ファイル）と Blender 5.2 での読み込みを確認済み。.vdb は Blender 5.2（OpenVDB 13）で読み戻しを確認済み。書き出す形式と取り込みの流れは `get_guide {topic: "export"}` にまとめてある。

## ドキュメント

使い方の説明はツール自身が持っている。

| 入口 | 内容 |
|---|---|
| `get_guide`（MCP / `vfxtool-cli call get_guide '{"topic": "…"}'`、GUI のヘルプ） | `overview`（データ型・規約・作業の流れ）、`expressions`（式とスニペット、組み込み関数の一覧）、`workflows`（ノイズ、フリップブック、6 方向ライト、エフェクトメッシュ、外部メッシュ、液体、トゥーン、実ボリューム、完成形のプレビュー（リボン・ビーム）、デカール、品質、GPU レンダラ など）、`subnets`（サブネット・アセット・ループ）、`export`（UE5 への取り込み） |
| `vfxtool-cli nodes --markdown` | 全ノード型とパラメータ、説明 |
| `vfxtool-cli commands --json` | 全コマンド（= MCP ツール）と引数のスキーマ |
| `vfxtool-cli recipes` / `assets` | レシピとアセットの一覧 |
| `examples/` | エージェントが MCP だけで作った作例 |

仕様書（要求・設計・トレーサビリティ）は開発者のローカルの `docs/` にあり、git では配布していない。
