# VFXTool

Unreal Engine 5 向けのゲームエフェクト用アセットを手続き的に作る、C++20 製のツール。Houdini 風のノードグラフでテクスチャ・フリップブック・エフェクトメッシュ・パーティクル・ベクトル場などを組み立て、内蔵のソフトウェアレンダラで確認し、UE5 が読める形式で書き出す。

- デスクトップ GUI（`vfxtool`、Dear ImGui）で人が編集する。
- MCP サーバー（`vfxtool-cli mcp`、または GUI 内蔵の HTTP サーバー）で AI エージェントが同じ操作を行う。GUI を開いたまま、エージェントの操作を Activity パネルで見られる。
- 仕様駆動で開発している。仕様は [docs/spec/](docs/spec/00-overview.md)、要求とテストの対応は `tools/trace.py` で検査する。

## 主な機能

| 分野 | 内容 |
|---|---|
| ノード | <!-- gen:node_count -->146<!-- /gen:node_count --> 種。ジオメトリ（基本形状、カーブ、斬撃・リング・竜巻・雷・トレイルなどのエフェクトメッシュ、変形、ボロノイ破砕、属性・UV・カラー）、画像（タイル可能ノイズ、パターン、色調、チャンネルパッキング、ブラー・ワープ、法線マップ、フローマップ、SDF、フリップブック、しきい値マップ、オプティカルフロー / モーションベクター）、シミュレーション（パーティクル、2D / 3D 煙・炎）、ボリューム（カール・渦などのベクトル場、流線、移流） |
| 式とラングル | パラメータの各成分に式（`"=$F * 0.1"`）。VEX 風の VEXpr で点・ピクセル・ボクセルごとのスニペットを書ける（[05](docs/spec/05-expression-language.md)） |
| プレビュー | ジオメトリ・ボリュームのソフトウェアレンダリング、6 方向ライトマップ、画像のチャンネル / タイル表示、フレームのコンタクトシート |
| UE5 出力 | PNG8/16・TGA・EXR16/32・HDR、glTF（.glb）・ASCII FBX・OBJ、FGA ベクトル場、ポイントキャッシュ（hbjson / hjson / hcsv）、フリップブック（SubUV + モーションベクター）、VAT（soft / rigid、HLSL 付き）。マニフェストと UE 用インポートスクリプトを自動生成 |
| 操作 | <!-- gen:command_count -->28<!-- /gen:command_count --> 個のコマンドを GUI・CLI・MCP で共有。undo / redo、原子的な一括編集（`edit_graph`）、回復方法を示すエラー、レシピ、エージェント向けガイド |
| MCP | 新旧両方の版（2026-07-28 ステートレスと 2025-11-25 以前）、stdio / Streamable HTTP / stdio↔HTTP ブリッジ |

## ビルド

必要なもの: CMake 3.24 以上、C++20 コンパイラ（検証済みは macOS / Apple Silicon の Apple Clang）、Python 3（トレース検査のみ）。外部ライブラリは `third_party/` の単一ヘッダだけで、GUI を有効にすると Dear ImGui（docking 版）と GLFW を FetchContent で取得する（初回はネットワークが必要）。

```sh
# GUI + CLI + テスト
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# GUI なし（ヘッドレス環境・CI）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVFX_BUILD_GUI=OFF

# テスト（モジュール別のテスト、CLI のスモーク、仕様トレース）
ctest --test-dir build --output-on-failure
```

| CMake オプション | 既定 | 内容 |
|---|---|---|
| `VFX_BUILD_GUI` | ON | デスクトップ GUI `vfxtool` をビルドする |
| `VFX_BUILD_TESTS` | ON | `test_<module>` と CTest を登録する |

できるもの: `build/vfxtool`（GUI）、`build/vfxtool-cli`（CLI と MCP サーバー）、`build/test_*`。

## クイックスタート

### GUI

```sh
build/vfxtool                         # 空のプロジェクト。MCP サーバーが http://127.0.0.1:7801/mcp で待ち受ける
build/vfxtool --recipe fire_flipbook  # レシピを適用して起動
build/vfxtool my.vfxproj --no-mcp     # プロジェクトを開く。MCP サーバーなし
```

メニューの Recipes からレシピを選び、Node Graph でノードを選んで Parameters を編集し、Viewport で確認して File → Export Assets… で書き出す。詳細は [docs/spec/12-gui.md](docs/spec/12-gui.md)。

### CLI

```sh
build/vfxtool-cli recipes                                     # レシピ一覧
build/vfxtool-cli call apply_recipe '{"name":"slash_trail"}' --project slash.vfxproj --save
build/vfxtool-cli render slash.vfxproj --node <ノード名> --out preview.png --size 512
build/vfxtool-cli export slash.vfxproj --dir out              # out.* ノードをすべて書き出す
build/vfxtool-cli batch script.json --project fx.vfxproj --save   # [{"command": ..., "args": {...}}, ...] を順に実行
build/vfxtool-cli nodes --markdown                            # ノード型の一覧
build/vfxtool-cli commands                                    # コマンド（= MCP ツール）の一覧
```

コマンドの引数と結果は [docs/spec/11-mcp.md](docs/spec/11-mcp.md) §4。

### MCP（AI エージェントから使う）

```sh
# stdio（エージェントがサーバーを起動する）
claude mcp add --transport stdio vfx -- /abs/path/build/vfxtool-cli mcp --stdio

# HTTP（起動中の GUI、または `vfxtool-cli mcp --http` に接続する）
claude mcp add --transport http vfx-http http://127.0.0.1:7801/mcp

# stdio しか使えないクライアントから起動中の GUI へ
/abs/path/build/vfxtool-cli mcp --connect http://127.0.0.1:7801/mcp
```

Claude Desktop・Cursor・VS Code・Codex CLI・Gemini CLI の設定例は [docs/spec/11-mcp.md](docs/spec/11-mcp.md) §12。エージェントにはまず `get_guide` と `list_recipes` を読ませるとよい（サーバーの instructions にも書いてある）。

## レシピ

<!-- gen:recipes:begin -->
`vfxtool-cli call list_recipes` の出力から `tools/gen_docs.py` が生成した一覧（18 件）。適用は GUI の Recipes メニュー、`apply_recipe`、または `vfxtool --recipe <name>`。説明はレシピに書かれた英語の原文の 1 文目。

| name | タイトル | カテゴリ | 内容 |
|---|---|---|---|
| `caustics_tile` | Caustics Tile | Flipbook | Seamlessly looping, tileable underwater caustics: two Worley F2-F1 layers evolving in opposite directions with loop_period (cells_a / cells_b) are turned into thin light lines, added, warped and baked into an 8x8 greyscale SubUV atlas T_Caustics_SubUV8x8 (256 px cells, each cell tiles). |
| `dissolve_noise_pack` | Dissolve Noise Pack | Texture | A 512x512 tileable channel-packed mask texture T_DissolveNoisePack (linear, Masks compression): R = soft fbm clouds, G = Worley cells, B = horizontal streaks for U-panning, A = a full-range dissolve/erosion threshold map (fbm + cells, warped). |
| `energy_scroll_textures` | Energy Scroll Textures | Texture | A tileable 512 px channel-packed set for UV-scrolling beams, trails and auras, T_EnergyScroll_Masks (linear, Masks): R = soft streaks along U, G = thin electric veins, B = wispy billow smoke, A = a soft cross-section mask along V. |
| `explosion_flipbook` | Explosion Flipbook | Flipbook | One-shot explosion: an eroded, expanding sphere (blast_shape + blast_noise) seeds a hot 3D smoke sim (blast_sim) whose fireball cools into billowing dark smoke, ray-marched with temperature emission by blast_render and baked to an 8x8 SubUV atlas T_Explosion_SubUV8x8 plus motion vectors T_Explosion_MV. |
| `fire_flipbook` | Fire Flipbook | Flipbook | Stylised looping campfire: a flickering fuel shape (fire_source) drives a 2D smoke/fire sim (fire_sim) whose temperature is colourised by fire_ramp and exported as an 8x8 SubUV atlas (T_Fire_SubUV8x8, 256 px cells) plus a motion-vector atlas (T_Fire_MV). |
| `flowmap_water` | Flow Map Water | Texture | Tileable 512 px water set for a UE flow-map material: T_WaterFlow (RG flow = current + curl-noise swirls, linear), T_WaterRipple_N (DirectX normal map of rounded wavelets) and T_WaterFoam (greyscale foam lines). |
| `fracture_vat` | Fracture Explosion (Rigid VAT) | Destruction | A stone pillar Voronoi-fractured into 28 chunks (inner crack faces marked in vertex colour) that is blown apart by geo.explode with spin, gravity and ground contact, baked to a rigid-body vertex animation texture set (position + rotation textures, SM_PillarFracture_VAT rest mesh with uv2 lookup, JSON and .ush) plus the intact pillar mesh. |
| `lightning_bolt` | Lightning Bolt | Mesh | A branching lightning bolt (geo.lightning, clipped at the ground) swept into crossed ribbons so it reads from any angle, with U along each strand, V across, Alpha fading the branch tips, a new shape every 2 frames from the seed expression, three frozen variants exported as separate meshes, and a greyscale core/halo glow texture. |
| `magic_aura_planes` | Magic Aura (Column + Rising Rings) | Mesh | A character aura made of an open, slightly flared column and three stacked, shrinking ground rings, all with flow-aligned UVs (column: U around, V top to ground; rings: radial U around, V inner to outer) and vertex colour + Alpha fades, plus a tileable greyscale rising-streak texture. |
| `magic_circle` | Magic Circle | Texture | Procedural 1024 px magic circle: rune glyph band, tick marks and circles laid out in unwrapped space (rune_band) and wrapped with img.polar, plus a hexagram from two XOR'd triangle shapes, an inner ring and a baked glow. |
| `shockwave_mesh` | Shockwave Ring & Dome | Mesh | A ground shockwave ring with a raised wave crest (geo.disk + wrangle) and a flattened hemisphere dome, both with radial UVs (U around, V inner/pole to outer/ground) and vertex colour + Alpha fades, plus a greyscale erosion (threshold) texture with outward streaks. |
| `shockwave_ring` | Shockwave Ring | Texture | Radial shockwave as a static channel-packed texture T_Shockwave_Masks (R = streaky ring with a bright leading edge, G = noise erosion/threshold map biased to break up from the inside out, B = soft distortion mask), built in unwrapped space and wrapped with img.polar. |
| `slash_trail` | Slash Trail | Mesh | A crescent sword-slash mesh (geo.slash) with U running along the swing and V from the inner to the outer edge, vertex Alpha fading the tail and head and vertex colour tinting the blade towards a white-hot cutting edge, plus a tileable greyscale streak mask. |
| `smoke_puff_sixway` | Smoke Puff (Six-Way Lighting) | Flipbook | A one-shot billowing smoke puff from a 3D smoke sim (puff_sim fed by an eroded, growing sphere source), rendered with a shared orthographic camera into a lit beauty flipbook (T_SmokePuff_SubUV8x8 + T_SmokePuff_MV motion vectors) and the two six-way lightmap atlases T_SmokePuff_SixWay_01 (RGB = right/top/back light, A = opacity) and T_SmokePuff_SixWay_02 (RGB = left/bottom/front, A = emission), both linear. |
| `soft_vat_wobble` | Waving Flag (Soft VAT) | Animation | A 2 x 1.25 m banner (28x16 grid, pivot at the top corner where it attaches to the pole) deformed by a looping wind-wave wrangle (travelling folds, secondary ripples and a drooping free corner, all in whole cycles of the frame range) and baked to a looping soft-body vertex animation texture set (position + normal textures, SM_FlagWave_VAT rest mesh with uv2 lookup, JSON and .ush). |
| `sparks_pointcache` | Spark Burst (Point Cache) | Particles | A burst of 350 hot sparks (sim.particles from a small point-cloud emitter) with gravity, drag, light turbulence and ground bounce/friction, cooling from white-yellow to dark red with shrinking size and fading alpha, baked over the frame range to a Houdini Niagara point cache; the display node shows short motion trails like velocity-aligned sprites. |
| `tornado_mesh` | Tornado Mesh | Mesh | Two nested, twisted and leaning funnel meshes (geo.tube -> taper -> twist -> bend) whose UVs run around the funnel (U) and from top to ground (V), with vertex colour and Alpha fading the rim and the ground contact, plus a tileable RGBA streak texture (RGB shading, A opacity). |
| `vector_field_swirl` | Swirl Vector Field | Vector Field | A 32^3 Niagara vector field (FIELD_SIZE metres, sitting on the ground) made of a vortex with suction and updraft plus divergence-free curl-noise turbulence, exported as VF_SwirlField.fga; the display node shows streamlines seeded near the ground and coloured by speed. |
<!-- gen:recipes:end -->

## UE5 への取り込み

1. `export_assets`（MCP / CLI の `call`）、`vfxtool-cli export <project>`、または GUI の Export Assets… で書き出す。出力先（既定はプロジェクトの `export_dir`、相対パスはプロジェクトファイル基準）にアセットと `export_manifest.json`、`import_to_unreal.py` ができる。
2. UE5 エディタ（Python Editor Script Plugin を有効にする）の Output Log で Python を選び、`py "<出力先>/import_to_unreal.py"` を実行する。ヘッドレスなら `UnrealEditor-Cmd <Project>.uproject -ExecutePythonScript="<出力先>/import_to_unreal.py" -unattended -nullrhi`（ウィンドウなしでフルエディタが起動する。`-run=pythonscript -script=…` でも取り込めるが、VAT メッシュのビルド設定は反映されない）。
3. 取り込み先はマニフェストの `ue_content_path`（既定 `/Game/VFX/Generated`、`set_project_settings` で変更）。環境変数 `VFXTOOL_UE_PATH` で上書きできる。
4. スクリプトはテクスチャ（圧縮設定・sRGB・アドレスをマニフェストから設定）、フリップブック（sRGB のカラーフリップブックには簡易な半透明 Unlit マテリアル `M_<テクスチャ名から T_ を除いた名前>` も作る。マスクや 6 方向ライトマップには作らない）、メッシュ、ベクトル場、ポイントキャッシュを取り込み、最後に `done: N imported, N skipped, N failed` を出し、結果を `import_result.json`（マニフェストと同じ場所）に書く。VAT は復号パラメータをログに出し、付属の `.ush` を自分のマテリアルで使う。ポイントキャッシュには Houdini Niagara プラグインが必要（無ければ警告してスキップ）。

Unreal Engine 5.8.4 / 5.9.0 でのヘッドレス取り込み（レシピ 10 本の実出力 30 ファイル）と Blender 5.2 での読み込みを確認済み（[docs/spec/13-testing.md](docs/spec/13-testing.md) §7）。形式の詳細は [docs/spec/10-export-ue5.md](docs/spec/10-export-ue5.md)。

## ドキュメント

| 文書 | 内容 |
|---|---|
| [00-overview](docs/spec/00-overview.md) | 目的・範囲・用語・仕様駆動の手順 |
| [01-requirements](docs/spec/01-requirements.md) | ユーザー要望、製品要求と根拠、非機能要求 |
| [02-architecture](docs/spec/02-architecture.md) | モジュール構成と実装規約 |
| [03-data-model](docs/spec/03-data-model.md) | ジオメトリ・画像・ボリューム、ノイズ、画像入出力 |
| [04-graph-eval](docs/spec/04-graph-eval.md) | パラメータ、グラフ、プロジェクトファイル、評価器 |
| [05-expression-language](docs/spec/05-expression-language.md) | 式言語 VEXpr |
| [06](docs/spec/06-nodes-geometry.md) / [07](docs/spec/07-nodes-image.md) / [08](docs/spec/08-nodes-sim-volume.md) | ノード仕様（ジオメトリ / 画像 / シミュレーション・ボリューム） |
| [09-render-preview](docs/spec/09-render-preview.md) | レンダラとプレビュー |
| [10-export-ue5](docs/spec/10-export-ue5.md) | UE5 エクスポート |
| [11-mcp](docs/spec/11-mcp.md) | コマンド、MCP、CLI、クライアント設定 |
| [12-gui](docs/spec/12-gui.md) | デスクトップ GUI |
| [13-testing](docs/spec/13-testing.md) | テストとトレーサビリティ |
| [traceability](docs/spec/traceability.md) | 要求 → テストの対応表（自動生成） |
| [docs/research](docs/research/) | 業界事例・MCP・UE5 形式の調査 |
