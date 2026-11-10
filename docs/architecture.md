# プロジェクト構成

クロス API (Vulkan 1.4 / D3D12) の RHI + レンダーグラフ練習レンダラー。依存方向は一方向:

```
proj001 (アプリ) → mv_GameCore (ゲーム基盤) → mv_RendererCore (機能) → mv_RendererBackend (RHI 抽象)
                └──────────────────────────→ mv_RendererCore
tank_editor (ツール) ──────────────────────→ mv_RendererCore / mv_RendererBackend
particle_editor (ツール) ──────────────────→ mv_RendererCore / mv_RendererBackend
terrain_editor (ツール) ───────────────────→ mv_RendererCore / mv_RendererBackend
```

### tank_editor — タンクメタエディタ

glTF を読み込み、プリミティブ単位で役割 (hull / turret / wheel / track / ignore) を
クリックで塗り、砲塔リングと砲口を置いて `<モデル>.tankmeta` サイドカーに保存する
単体ツール (`tank_editor/src/main.cpp` 1 ファイル)。proj001 はサイドカーがあれば
名前マッチングのヒューリスティクスを捨ててこれを読む (engine.cpp の loadTankMeta)。

- 表示は専用のフラットライトシェーダ (`editor_model.hlsl`、push constants のみ)。
  役割が色になる: hull 灰緑 / turret 橙 / wheel 青 / track 黒 / 選択は白パルス
- 操作: 左クリック選択 (プリム AABB へのレイ)、右ドラッグ軌道、ホイールズーム、
  中ドラッグパン。「auto-assign by name」で名前ベースの初期割当
- インポート変換 (スケール + 回転プリセット) もメタに保存 — ピボット座標が
  「その空間で」意味を持つため。tiger は 0.0246 + (x,y,z)→(-z,y,x)
- メタ書式はテキスト (v2): `scale` / `rotation` (行ベクトル3行) / `prim <i> <role>` /
  `turretPivot` / `muzzle`、および履帯チューニング `trackPitch` / `beltClearance` /
  `linkSize <fill> <thickness>` / `trackWidth` / `trackColor` と、明示ベルトパスの
  `beltPoint <x> <y> <r>` (2個以上で車輪フィットを置換 — リターンローラーや
  半径違いの起動輪に対応)。役割には `link` があり、そのプリムのメッシュが
  手続きプレートの代わりに履帯リンクとして複製される (ローダが cpuIndices も
  保持するようになったのはこの持ち上げのため)。`sprocket` (起動輪) と
  `idler` (誘導輪) は車体固定 — サス追従せず、自分のグループ平均半径で
  ベルトフィットに参加し、走行距離÷自半径で回転する (転輪と回転速度が違う)。
  役割 `barrel` (砲身) と `mantlet` (防楯) は砲塔ヨーに加えて**仰俯角**で回る:
  ピボットは mantlet 群の bounds 中心 (なければ barrel 群の尾部 = max X)、
  モデル Z 軸まわり (砲は -X 向きなので上げ = 負回転)。照準は右クリック
  長押しの2段式 — 押している間だけ砲塔がカメラ方位へ旋回し、旋回が
  ほぼ収まってから仰俯角 (-0.12〜+0.30 rad、0.8 rad/s) がカメラピッチへ
  レイされる。離すとその場に保持。発射方向も仰角込み。旋回が収まると
  **砲手照準視点**へ自動遷移 (以後は RMB 不要で砲がカメラを追い続ける)。
  照準カメラは**砲塔リングのワールド位置**に係留し、**視線方向**へ
  オフセット。tankmeta の `sight <height> <distance> <side>` (エディタの
  sight height / distance / side、シアンのアイマーカーでプレビュー) から。
  side は砲手の右+/左- で、ゲーム側では**視線の右ベクトル**沿い (肩オフセット
  — 首と一緒に回るので泳がない)。エディタのモデル空間では砲が -X 向きなので
  右 = -Z。2 値だけの旧 sight 行は side=0 として読む。既定 0.85 / 1.2 / 0
  (フォールバック戦車は side=-0.4 — 実車の照準眼鏡どおり砲の左)。
  位置オフセットは**ヨーのみ**の水平前方ベクトルで取り、ピッチは視点位置の
  左右軸まわりの「うなずき」— 見上げ/見下ろしでカメラがリングを軸に
  弧を描かない。ここに教訓が2つ: 砲方向オフセットだと視線が即・
  旋回が遅れの差でカメラが横滑りし、車体中心基準だと砲の鉛直面はリングを
  軸に回るので旋回角に比例して照準がずれる。リング係留+視線オフセットで
  マウス回転は「首振り」になり、どの方位でも砲身がレティクル直下に整列。LShift で三人称へ復帰、
  降車・タイトルでもリセット。HUD のヒントバーも照準中は切り替わる。
  サスペンションは転輪ごとに独立したバネ (実測: 平地 spread≈6mm、
  不整地で最大 47mm の輪別ストローク差)。バネのターゲットは車軸から
  下向きの**物理レイ** (raycast に exclude 引数を追加して自車体を除外、
  水面は無視) — 岩・木・スカルプトなど静的コリジョンの上でも転輪が
  車体と同じものに乗る。レイが外れた場所 (マップ端) は地形
  ハイトフィールドへフォールバック。
  エディタの auto-assign は Drive_spro→sprocket / Idler→idler /
  Mantlet→mantlet / Barrel・Gun・Cannon→barrel。
  **フォールバック戦車**: engine.cpp の `buildFallbackTank` がコードだけで
  組む手続きモデル (箱+角柱、部位ごとに 1 プリム+ロール済みメタ、
  ゲーム空間で直接オーサリング: m 単位・接地 y0・砲 -X)。Tiger が無い時の
  代役であり、`kPreferFallbackTank`=true で常用にもなる — 砲身が分離されて
  いるので砲の仰俯角が実際に見えるのはこちら (Tiger は砲身が Turret_001 に
  溶接されたままで弾道にしか効かない)。ワインディングは glTF と同じ CCW 表。ベルトの幾何は
  `mv::util::buildBeltPath` (belt_path.h、円群のサンプル点の凸包を弧長リサンプル)
  に一本化され、エンジンとエディタのプレビューが同じ答えを出す。
  エディタはソースツリーのアセットの隣に保存し、proj001 は**ソースツリー側
  サイドカーを優先**して読む (exe 側コピーはビルド時 xcopy でしか更新
  されないため) — 保存→即起動で反映される

### particle_editor — パーティクルエディタ

Burst の全パラメータ (count / spread / speed / life / size / gravity / color /
intensity / direction) をスライダで調整し、`assets\particles\<名前>.pfx` に
保存する単体ツール (`particle_editor/src/main.cpp` 1 ファイル)。**ゲームと同じ
`mv::fx::ParticleSystem`** (同じ emit/sim/draw シェーダ) を回すので、ここで
光るものはゲームでも光る。

- 発射モード: 単発ボタン / repeat (間隔) / continuous (毎秒レート、端数繰越)
- スプライト画像: パスを指定して stb_image で読み、バインドレス配列に
  registerTexture して `Burst::texture` に載せる (無効値 = 従来の手続き丸ドット)。
  パーティクルレコードは 4×float4 に拡張され (4 本目 = テクスチャインデックス)、
  particle_draw の PS がインデックス有効時のみ bindless をサンプル。プリセットには
  インデックスでなく**パスを保存** (インデックスはセッション内でしか意味がない)
- パーティクル描画が要求するシーン set はダミーで成立させる: 実際に読まれる
  のは viewProj / cameraForward / viewportSize だけなので、シーン定数は
  proj001 の SceneConstants をレイアウト複製した EditorSceneConstants に
  必要フィールドだけ書き、残りバインディングは 256B バッファと 1×1
  テクスチャのプレースホルダ (参照されない限り安全)
- ソフトパーティクル用の深度は 2 パス構成: パス1 (地面+マーカー、色+深度) →
  深度を eShaderRead へバリア → パス2 (色のみ、パーティクル+ImGui)
- sim のバウンス用ハイトフィールドはゼロ 16 個の平地 — エディタ床 y=0 で跳ねる
- `.pfx` はテキスト 1 行 1 キー。ロードはリスト内クリック

mv_GameCore は mv_RendererCore の util ヘッダ (math/types) のみに依存し、レンダラー本体とはリンクしない。

- ビルド: `my_project.slnx` (MSBuild, x64 Debug)
- シェーダ: `shaders/compile_shaders.ps1` が全 `.hlsl` を SPIR-V (`.spv`, Vulkan SDK の dxc) と署名済み DXIL (`.cso`, Windows SDK の dxc) の両方にコンパイル。エントリポイントは VSMain / PSMain / CSMain 固定で、宣言があるステージだけがビルドされる。SM 6.6 (バインドレス用)
- バックエンド切り替えは `proj001/include/engine.h` の `useVulkan_` 1 箇所。SPIR-V は `-fvk-use-dx-layout` で D3D のパッキング規則に揃えており、CPU 側の構造体は 1 定義で両対応

---

## mv_RendererBackend — RHI 抽象層

`mv::rhi::IRHI` インターフェースと、その Vulkan / D3D12 実装。上位層は API を一切知らない。

```
include/rhi/
  rhi.h              IRHI: デバイス・スワップチェーン・リソース・描画/計算コマンド・
                     即時コマンド (beginImmediateCommands)・バインドグループ更新
  resource.h         TextureDesc / BufferDesc / EResourceState / ETextureFormat / バリア構造体
  pipeline.h         パイプライン・レイアウト・バインディング記述 (EDescriptorType 等)
  commandbuffer.h    コマンドバッファのハンドルと共通部
include/memory/
  tlsf_allocator.h   TLSF アロケータ (両バックエンドのメモリサブアロケーションに使用)
include/rhi/vk1_4/   Vulkan 実装 (device / swapchain / resource / pipeline /
                     descriptor / command / frame_resource / memory / rhi)
include/rhi/dx12_0/  D3D12 実装 (同構成)
```

設計上の要点:

- **ハンドルベース**。`TextureHandle` などは u32。解放されたハンドルはフリーリストで desc 一致 (サイズ・usage 等) を条件に再利用される
- **バインドレス前提**。Vulkan は descriptor indexing、D3D12 は unbounded descriptor range。1 つのバインディングに上限 4096 のテクスチャ配列
- **push constants**: Vulkan は `[[vk::push_constant]]`、D3D12 は space9 の root constants に同一構造体をマップ。保証サイズは 128 バイト
- **Quadtree 地形 (8000m)**: ワールドを 2000m→8000m (16 倍の面積) に拡張。
  メッシュは**分散駆動の静的 Quadtree**: buildMesh がノードを再帰分割し、
  「ノード内の全頂点が粗いパッチ面から lodTolerance (既定 2m) 以上離れて
  いなければそのステップで確定」。平坦な海は巨大クアッドに崩れ、浸食された
  尾根はフル解像度が残る — **カメラ非依存の静的メッシュ**なので可視バッファ・
  物理・草・地面クエリは何も変わらない。要点:
  (a) メッシュは desc.resolution の頂点グリッド (2048 セル = 2 冪、必須) 上で
  ハイトマップ (max(resolution, textureSize) = 4097² 非 2 冪) をバイリニア
  サンプル — 旧 uniform メッシュと同じ分離。(b) パッチ = 32 セル固定、リーフ
  でも誤差が許せば step2/4 に粗くする。(c) **完全水没ノードは許容 6 倍**
  (水越しにしか見えない)。(d) パッチ境界の LOD 差はスカート (縁の垂直フラップ、
  深さ = span×texel×0.08+2m) で隠す — マテリアルが doubleSided なので巻き
  方向は不問。(e) 法線は LOD に関わらず 1 グリッドステップの中央差分 =
  陰影は LOD 継ぎ目で跳ばない。既定で約 330 万トライアングル (tol スライダー
  が Terrain タブ/terrain_editor 両方にある)。ノイズ周波数は 4 倍 (2.5→10、
  warp 1.6→6.4) で地物の物理サイズ据え置き ×16 の数、erosionDroplets 600k、
  ベイク 4096²。非 2 冪クアッド数や tol=0 は旧 uniform グリッドへフォール
  バック。
- **地形リアル化 (4段構成)**: (1) **合成ノイズ** — `noise::sampleTerrain`
  (GPU 双子は noise.hlsli の `mvTerrainCompositeSample`、逐語複製): 単一の
  NoiseDesc から低周波コントロールfBm→smoothstepで山岳マスク m を作り、
  「呼び出し元のフラクタル (billow) = 低地」と「ridged 変種 (freq×1.35,
  gain 0.45) = 山地」を `0.08 + lowland*0.30 + m*(0.28 + 0.70*mountain)` で
  合成。共通ドメインワープ1回。低地バイアスは正規化後に平地が水没しない
  ため。(2) **水力浸食** — TerrainDesc.erosionDroplets (既定 200k, 0で無効・
  GPUビルド可) で Beyer 式ドロップレット浸食を縁フェード後に CPU 実行
  (浸食有効時はビルド全体が CPU 経路)。慣性 0.05 / 容量係数 4 / 半径 2 の
  ブラシ。副産物: **flow_** (通水量, sqrt整形 [0,1]) と **soil_** (正味増減,
  符号付きsqrt整形 [-1,1])。(3) **地質ベイク** — bakeMaterial が flow/soil を
  参照: 堆積は草を岩則より下へ延ばし rock を退かせ、削剥は rock を出す。
  岩色は高度依存の地層縞 (急斜面のみ)。flow の筋は湿った土色 + roughness
  低下で排水路を色に描く。(4) **バイオーム散布** — scatterDecorations が
  flow/soil から moisture/barren を出し、広葉樹は湿潤地、松は乾いた斜面、
  岩は削剥地に重み付け (未浸食マップでは従来の 40/35/25)。
  エディタとの関係: erode() は公開、rebuildFromHeightmap は浸食を再実行
  しない (手編集保護)。assets/terrain/default.hmap の自動ロードは新地形を
  上書きするため旧マップは default.hmap.bak に退避済み。
- **テクスチャ高精細化**: ベイク解像度 1024→2048 (2000m で texel 約1m)。
  ディテールオーバーレイは 256→512 (オクターブはテクスチャ辺の分数指定で
  解像度非依存 + 最細オクターブ1段追加)、b/a に**タイル可能ディテール法線**
  の xy をパック (r=アルベド, g=ラフネスは従来どおり、全チャンネル半グレー
  中心なので mip が距離で自動フェード)。pbr.hlsli はディテールブロックで
  fine + mid×0.5 の法線オフセットを合成し、マクロ法線マップのサンプルに
  tangent 空間で加算 (detailTiling>0 のマテリアル = 地形のみ)。
- **アイランドマスク (エッジフォールオフ)**: 四方の崖対策。Chebyshev 距離
  ベースの正方形ボーダーフェードで、`edgeFalloffStart` (既定 0.70) から外側の
  陸を `edgeDepth` (既定 0.02、海面よりはるか下) まで沈める。フェード開始は
  格子バリューノイズ (`coastNoise` — terrain.cpp と terrain_normalise.hlsl に
  **同一のハッシュを複製**、両ビルドパスで同じ海岸線) で ±edgeCoastNoise
  揺らし、入り江と岬を作る。CPU パスは生成直後、GPU パスは normalise パスの
  正規化後 (edgeDepth の意味を CPU と揃えるため) に適用。start≥1 で無効。
  Terrain タブ「Island edge」スライダー3本+エディタの「Reapply edge
  falloff」ボタン (手編集後に縁だけ沈め直す)。フェードの形状は: 6乗
  スーパー楕円距離 (Chebyshev の対角折り目なし)、quintic イージング
  (フェード開始にも縁にも傾斜の折れなし)、ターゲット自体が edgeDepth→0 へ
  降下 (水中に平坦な棚を作らない)。
  かつて見えた「マップ境界の水の継ぎ目」の正体は**ハイトフォグ**:
  水は深度を書かないため、海底シートの外の海面画素は空の深度を運び、
  フォグがスキップ→境界がフォグ有無の直線になっていた。fog.hlsl は
  地平線より下の sky-depth レイを「床なしの海」とみなし、水面平面
  (FogConstants.waterLevel、エンジンが毎フレーム同期) との交点まで
  フォグする。安全弁が2つ: (1) 水無効時のセンチネル (waterLevel=-1e6) では
  発動しない — さもないと地平線下の虚空全体が「100万m下の海面まで」の
  霧の壁になる。(2) 地平線直下 0.03rad はフェード — 直下のレイは低高度
  経路が数十kmで即最大不透明になり、直上のゼロとの間に硬い水平線が
  出るため、最後の約1.7°は空自身のヘイズに引き渡す。
  **「謎の筋」対策**: 主因はフォグ色の環境キューブ方位サンプル。フォグ色は
  カメラから同一方位のレイ全てで一定なので、キューブの水平方向の構造
  (地平線近くに焼き込まれた雲、夕暮れの太陽のホットテクセル) が海一面の
  フォグに放射状の扇として掃き出される。シャフト強度 0 でも出るのが特徴
  (A/B 検証: フォグ off で消滅、雲影 off では残存)。サンプルミップを
  2→4 (128 キューブの 8x8) に上げて方位セクターを消し、太陽側が明るい
  広いトーンだけ残した。増幅要因も 2 点修正 — (a) cloudShadowFactor は
  ウィンドウ端でクランプ延長せず最後の数%で「晴れ」へフェード (端の暗
  テクセルが無限遠までストライプを引く)、(b) 影中フォグ色のフロアを
  0.35→0.55。
  **深度ベース化 (最終形)**: 上記の対症の後、フォグ本体を完全な深度ベースに
  再構成した。ベースのフォグ量は毎ピクセル「深度バッファから復元した距離
  (水は深度を書かないので水面平面との解析交点を min で統合 — 外洋は水面
  まで、湖底は水面で打ち切り、手前のジオメトリはそのまま) に沿った指数
  高度プロファイルの閉形式積分」のみで決まり、マーチも影サンプルも一切
  関与しない。litFraction によるフォグ色の暗調変調 (筋の発生機構) は廃止。
  ライトシャフトは shaftIntensity>0 のときだけ走る加算グロー専用のマーチ
  (カスケード+雲影で可視の空気を拾い前方散乱ローブ分だけ加算) となり、
  オン/オフでベースのフォグは 1 ビットも変わらない。地平線フェザーと
  水無効センチネルは従来どおり。
- **地形エディタ (terrain_editor.exe — 独立プロジェクト)**: かつて Terrain
  タブに住んでいた編集機能は tank_editor / particle_editor と同じ形の
  スタンドアロンツールへ分離した。構成: RHI(D3D12) + MaterialSystem +
  Terrain モジュール (CPU パス、compute ヘルパなし) + 専用シェーダー
  editor_terrain.hlsl (bindless セットを set0 に置き、Terrain::baseColorSlot()
  のベイク済みベースカラーで陰影、**ブラシリングは PS が地面に直接描く**)。
  水位は半透明の参照プレーン。操作: WASD+QE フライ、RMB ルック、LMB
  ブラシ、**Shift+LMB が逆ブラシ** (ゲーム内時代の RMB 逆ブラシから変更 —
  RMB はルック専任)。ブラシ: raise/lower・smooth・flatten (ストローク開始
  高さへ)・crater (単発、リム付き、Shift でマウンド)・road (2クリック整地+
  砂ペイント、Escape でキャンセル)・paint rock/sand。編集は
  Terrain::editableHeightmap() 直書き + rebuildFromHeightmap (0.35s
  スロットル)。レイキャストはハイトフィールドのレイマーチ+二分法 (物理
  不要)。Regenerate / Erode more / Reapply edge falloff ボタンあり。
  **ファイル**: `.terrain` = ノイズ+TerrainDesc+水位のテキストプリセット、
  `.hmap` = HMP1 ヘッダ+生 f32 高さ (+ペイント) — proj001 側と**バイト
  同一の HeightmapFileHeader を両者が複製**して保持 (tankmeta/.pfx と同じ
  サイドカー流儀)。`assets/terrain/` (exe から ..\\..\\assets\\terrain) に保存。
  proj001 に残るのは **loadTerrainHeightmap + default.hmap の起動時
  自動ロード + rebuildTerrainFromEdit** のみ (ブラシ・プリセット保存・
  エディタ UI は削除済み)。注意: vcxproj 単体ビルドは $(SolutionDir) が
  未定義になるため常に my_project.slnx 経由でビルドする。
- **RenderGraph ビューワー**: RHI パネルの Graph タブ。compile() 直後に
  captureGraphSnapshot がパス/リソース/バリア数をスナップショット (毎フレーム、
  数十エントリの文字列コピーのみ)。**GPU タイムスタンプ**は IRHI::writeTimestamp /
  readTimestamps (kMaxTimestamps=64 スロット × frames-in-flight のリング、D3D12 は
  query heap + ResolveQueryData + readback、Vulkan は未実装の no-op 既定) を
  RenderGraph::execute が各パス前+末尾に打ち、パス i の ms = stamp[i+1]-stamp[i]
  (自分のバリア込み)。表示は: パス表 (ms+バー)、**ライフタイム・マトリクス**
  (行=リソース、列=パス、用途を色文字で C/D/R/W/s/d/P)、リソース表、
  ノードビュー (DrawList、ms で発熱色、リソースはレーン+ドット)。
  **プレビュー**: imported テクスチャを rg_preview.hlsl で全画面表示 (UI の
  直前に Graph Preview パスを挿入、endUsage→ShaderRead→endUsage と往復
  バリア)。深度はコントラスト指数、色は露出スケール。UINT (Visibility) と
  Backbuffer は選択不可。選択はハンドルでなく**名前**で保持 (ハンドルは
  フレームごとに変わる)
- **メッセージポンプ**: proj001 の run() は毎フレーム**キューを全件排出**してから
  tick() する (内側 while PeekMessage)。かつて「1フレーム1件」だったため、
  ポーリングレートの高いマウス (WM_MOUSEMOVE + Raw Input の WM_INPUT で
  数百〜数千件/秒) に 60件/秒 の処理が追い越され、クリック・ImGui・
  閉じるボタンが数秒遅れる大渋滞になっていた。ポーリング系
  (GetAsyncKeyState) だけ無事なのが特徴的な症状
- **プレゼント遅延**: D3D12 スワップチェーンは latency-waitable (最大キュー2)。
  既定では DXGI が3枚まで Present を先行キューし、frames-in-flight 2 と合わせて
  体感できるマウス遅延になる。1 は CPU/GPU オーバーラップまで失い FPS が
  落ちる実測 (Debug 55→39、Release 80→54) があるので 2 が最適点。残る遅延は
  フレームタイム自体で決まるため、体感を詰めるなら Release ビルド
  (`/p:Configuration=Release`、Debug 56→Release 82 FPS)。Release の実行には
  `x64\Release\shaders\` と `x64\Release\assets\` の配置が必要 (Debug 側からコピー)。
  ResizeBuffers はフラグを
  引き継がないので waitable フラグの再指定必須。proj001 の tick は
  beginFrame (フェンス+プレゼントキューの待機) を入力サンプリングの
  **前**に呼ぶ — 待機後に読んだマウスで当フレームのカメラを組むため
- **マウス視点**: WM_INPUT (Raw Input) のデバイスカウントで回転 — ポインタ
  加速の影響なし・画面端なし。^ キー (JIS, VK_OEM_7) でデバッグパネルを
  開閉し、モードが切り替わる: パネル非表示かつ**プレイ中** = FPSモード
  (クリック不要のフリールック、カーソル非表示+毎フレーム中央へワープ)、
  それ以外 (パネル表示、またはタイトル/エディタ的なセッション) =
  カーソルモード (RMB押下時ラッチのルック、UI操作可)。SetCursorPos 系の
  注入入力 (自動化/RDP) や ABSOLUTE 報告デバイス (一部タッチパッド/
  タブレット) は相対 WM_INPUT を生まないため、フォールバックが2系統:
  非捕捉モードは ImGui のカーソルデルタ、**捕捉モードはワープ直前に読む
  「中心からのカーソルドリフト」** (io.MouseDelta はワープ自身が混ざるので
  使えない)。ドリフトには2つの安全弁: (1) 相対 raw を一度でも観測した
  デバイスでは永久に無効 — 同じ移動がカーソルに即時・raw キューに1フレーム
  遅れで届き両方数えると感度が倍化する。(2) 捕捉に入った初回フレームは
  捨てる — まだホーミング前のカーソル位置との差はデスクトップnoiseで、
  適用すると一発大回転になる。キー入力ゲートは WantTextInput
  (WantCaptureKeyboard はスライダー操作中も立つため WASD が死ぬ)
- **ステート遷移**は `EResourceState` の before/after 指定。`eUndefined` を before に渡すと「現在の状態から」の意味 (バックエンドが追跡値を使う)。同一ステート指定 (write→write) は D3D12 では UAV バリアになる
- **3D テクスチャ** (`TextureDesc::volume`)、ストレージイメージ、コンピュートパイプライン、即時実行 (ベイク用・submit して待つ) に対応
- 既知の注意: `EResourceState` に `eCopySrc/eCopyDst` と `eTransferSrc/eTransferDst` が重複しており、バックエンドがマップするのは前者のみ (整理タスクが別途進行中)

## mv_RendererCore — 機能モジュール群

RHI の上に立つレンダラー機能。各モジュールは「シェーダを与えられて初期化され、コマンドバッファに記録する」小さなクラスで統一されている。

```
include/rg/         render_graph.h    パス宣言 (setup/execute ラムダ) から自動バリア生成。
                                      transient / import、フレーム末に initialState へ復元
include/material/   material_system.h シーン set(0) / バインドレス set(1) のレイアウト所有、
                                      マテリアルバッファ、テクスチャ登録、パイプライン変種キャッシュ
include/asset/      gltf_loader.h     glTF → 単一のグローバル頂点/インデックス配列 (cgltf)
include/virtual_texture/              ページアトラス + ページテーブル + フィードバック解決
include/shadow/     cascaded_shadow_map.h  4 カスケード 2048² アトラス。ログ分割・テクセルスナップ・
                                      シーン半径 ×2.4 の距離フィット。深度レンジはスライス球
                                      ±10m にタイト化 (ライト側のキャスタはシャドウパイプラインの
                                      depth clamp でニア面に張り付く)。以前はレンジがシーン全長
                                      (~2.5km) あり、NDC 定数バイアス 0.0015 が世界空間 ~4m に
                                      化けて戦車以下の低いキャスタが一切影を落とせなかった
include/env/        environment.h     大気散乱スカイ・SH9 放射照度 (CPU 投影)・prefilter チェーン
include/compute/    mip_generator.h   ミップ生成 (dispatch)
                    buffer_fill.h     バッファクリア (フィードバック用)
                    terrain_builder.h ハイトマップ・メッシュ・マテリアルベイクを GPU 生成
                    environment_baker.h  スカイ+prefilter を dispatch でベイク。
                                      昼夜サイクル (Sky タブ「Day cycle」): 太陽が 1 日で方位を
                                      一周、夜半分は地平すれすれの低仰角に。直接光・カスケード・
                                      解析太陽・水は毎フレーム滑らか、環境ベイク+SH だけ 1.5 秒
                                      間隔のスロットル (26ms/回、プローブは自動再収束)。
                                      level 0 は「雲入りでベイク→ミップ/SH に反映→雲なしで再描画」
include/clouds/     cloud_renderer.h  ボリューメトリック雲: 128³ shape + 32³ detail + 512² weather、
                                      半解像度マーチ + 深度考慮アップサンプル合成、
                                      512² 雲影マップ (毎フレーム、カメラ追従)
include/water/      water_surface.h   解析平面の水面: 波法線・Beer-Lambert 吸収・
                                      フル解像度 SSR (compute マーチ) + キューブ反射の confidence 合成。
                                      屈折: プリパスの grab CS がシーンカラーを複製し、PS が
                                      Snell で曲げたレイのプローブ点を画面へ逆投影して読む。
                                      透過光は PS が自前合成して α=1 出力 (ブレンド先の寄与は
                                      grab 経由で届く)。曲げ先が水面より手前ならストレートに
                                      フォールバック。shoreFade は退役 (吸収が渚を連続にする)。
                                      屈折強度は WaterConstants の旧パディングにリップルの
                                      フリップとパックして 128B 予算を維持。
                                      インタラクティブリップル: 世界固定トーラス上の 256²
                                      波動方程式ハイトフィールド (48m 周期、60Hz 固定ステップの
                                      ピンポン CS、ping/pong 両バッファを PS に常時バインドし
                                      フリップは WaterConstants の旧パディングで通知)。
                                      addRipple() が cos² バンプを現在バッファへ注入 → 外向きの
                                      リングに崩壊。法線のみ摂動、32m でフェード (トーラスの
                                      ゴースト隠し兼サブピクセル打ち切り)。トリガ: プロップ着水・
                                      プレイヤー徒渉 (距離駆動)・Water タブのテストボタン
include/fog/        height_fog.h      指数高度フォグ + ライトシャフト (カスケード/雲影を
                                      サンプルするジッタ付きマーチ、圏外は閉形式積分)
include/gi/         probe_grid.h      GI ステージ 2: 32×8×32 の L1 SH イラディアンスプローブ格子
                                      (間隔 4m、世界固定トーラス = リップルの手口の 3D 版)。
                                      更新 CS が毎フレーム 256 プローブをラウンドロビンで再計算:
                                      64 本の固定フィボナッチレイを地形ハイトフィールドに
                                      マーチし、ミスは環境キューブ (雲込み)、ヒットは高さ/傾斜の
                                      マテリアル帯 × 太陽可視 (二次マーチ) + 空アンビエント =
                                      1 バウンス。埋没プローブは validity 0。プローブバッファは
                                      scene set binding 7 に常駐し、evaluateIBL と草が空 SH と
                                      クロスフェード (水平 48m/垂直 14m でフェード = トーラスの
                                      窓保証)。giStrength は SceneConstants の旧パディング。
                                      デバッグビュー GI probes (圏外はパープル)。
                                      **プローブデバッグ表示**: Scene タブ GI probes の
                                      「Probe debug」で、全スロットをライティング済みの球
                                      (ビルボード + 擬似球法線) として描画。各球は自分の
                                      プローブの L1 SH をその法線で評価した生の格納値
                                      (トライリニア/近傍なし)、validity 0 は縮退して非表示。
                                      位置は updater と同じ mvGiNearestWorld のトーラス復元、
                                      プローブバッファは scene set 経由 (gi_probe_debug.hlsl、
                                      深度テストあり書き込みなし、Particles 後 Fog 前のパス)
include/gi/         ssgi.h            GI ステージ 3: SSGI (半解像度)。深度からレイを 2 本
                                      コサイン分布で発射し、水 SSR と同族の画面空間マーチで
                                      ヒット面を検出 → **前フレームのライティング済みカラー**
                                      (ライティング末尾で grab した専用ヒストリを prevViewProj で
                                      再投影) を回収 = プロップ含む画面内 1 バウンス。GTAO が
                                      奪った空を遮蔽物の反射光で返すペアなので AO は掛けず、
                                      iblIntensity も掛けない (履歴は既にスケール済み)。
                                      バイラテラル整形 + シーン TAA がデノイザ。VB リゾルブ
                                      set2 binding 6、強度は SceneConstants の旧パディング。
                                      プッシュ定数は行列込み 128B ちょうど。デバッグビュー SSGI
include/gi/         gtao.h            GI ステージ 1: GTAO (深度のみから水平線サーチ、フル解像度
                                      compute + バイラテラルデノイズ)。ベントノーマル rgb +
                                      可視性 a の 1 テクスチャを VB リゾルブが set2 で読み、
                                      evaluateIBL のアンビエントだけを遮蔽 (直接光には掛けない)。
                                      ベントノーマルは SH 引きの方向に置換。IGN で毎フレーム
                                      回転しシーン TAA が時間平滑を兼ねる。intensity は指数で
                                      0 が厳密オフ。デバッグビュー GTAO / Bent normal。
                                      制限: フォワード系 (プロップ/草/フォックス) は深度に
                                      間に合わず受影も遮蔽もしない
include/terrain/    terrain.h         ハイトマップ→asset::Model 化 (下流は地形を知らない)。
                                      タイルディテール: 256² のタイル化フラクタルノイズ
                                      (CPU 生成・格子をオクターブ周期でラップ) を 2.5m 周期で
                                      繰り返し、GpuMaterial の旧パッド (detailTexture/
                                      detailTiling) 経由で shadeSurface がグレー中心の
                                      オーバーレイとしてアルベド×とラフネス変調。ミップが
                                      グレーへ収束するので距離フェードは自動。detailTiling=0
                                      が無効センチネルで他マテリアルは不変
include/props/      prop_renderer.h   エンティティ配置モデルの前方描画。プロップ: ヘルメット
                                      (凸包)・クレート (箱)・戦車 (CC0, Quaternius, poly.pizza
                                      経由。テクスチャなし・マテリアル色のみ、UV 欠落は
                                      ローダが 0 埋め。オーサリングが 17m 級なので
                                      GltfLoader::setLoadScale(0.4) で焼き込み縮小)。
                                      戦車は初回プレイ開始時にスポーン前方へ 3 両、
                                      質量 120 の箱ボディで斜面に馴染む。
                                      現行の戦車はユーザー提供 tiger_tank.3DS を assimpjs で
                                      オフライン変換した assets/models/tiger/tiger.gltf
                                      (3DS にテクスチャ参照が無いため tank1.jpg を変換時に
                                      手動結線、単一マテリアル)。GltfLoader::setLoadRotation
                                      (回転ベイク、法線も回す) で Z-up・+Z 長手を
                                      「前方 -X」へ、スケール 0.0246 で全長 8.4m。
                                      砲塔リングは頂点実測 (12.47, 2.2, 0.48)。
                                      転輪/起動輪 (Wheel*/Drive_spro*) と履帯 (Tracks*) は
                                      ローダが保持するノード名で抽出: 転輪は車軸まわりに
                                      個別スピン、履帯は PropConstants の uvScroll で表面が
                                      這う (メッシュは静止)。サスペンション: 各転輪ごとに
                                      弱減衰ばね (k=90, c=9) が自軸直下の地形高さを追い、
                                      ±0.3m の世界垂直ストロークを描画行列に加算 —
                                      稜線で沈み、窪みや落下で伸び、わずかに弾む。
                                      コリジョンは btCompoundShape で 3 分割
                                      (PhysicsWorld::addBoxCompound): 車体スラブ
                                      (車体+転輪+履帯のバウンズ結合)、リング後方の砲塔箱、
                                      砲身バー (0.16m 角) — いずれもプリミティブリストと
                                      実測ピボットから自動導出なので、継ぎ目を満たすモデルは
                                      フィットした複合形状を無償で得る。砲塔箱は視覚の旋回に
                                      追従しない (剛体) 点だけが既知の妥協。三人称カメラの注視高さは
                                      thirdPersonHeight_ (Play タブ、既定 1.2m)。
                                      kUseTankModelFile=false で箱スタンドインに戻せる。
                                      戦車ビジュアルは「アセット継ぎ目」経由: モデル +
                                      車体/砲塔プリミティブ分割 + 砲塔ピボット + マズル諸元 +
                                      ハーフエクステントの一式を、buildBoxTank() (現行
                                      プレースホルダ: 車体+砲塔+砲身の直方体、上下 2 本の
                                      履帯帯、8 角柱の転輪 x10 — 各転輪は 1 プリミティブで、
                                      走行時に車軸まわりへ個別スピン (tankWheelSpin_ =
                                      コマンド速度の積分 / 半径)。前方 -X) か
                                      kUseTankModelFile=true で Tank.glb ローダ分岐が充填。
                                      専用モデル導入 = フラグ切替かローダ分岐の差し替えのみで、
                                      操縦/砲塔/発射コードは不変。
                                      履帯: 閉ベルトパス (mv::util::buildBeltPath — 車輪円か
                                      メタの beltPoint 群の凸包を弧長一様サンプル) に剛体リンクを
                                      インスタンス配置。リンクは手続きプレート+ガイドホーン、
                                      または "link" ロールのプリムをテンプレートに持ち上げ。
                                      ピッチ・クリアランス・寸法・色は tankmeta で調整
                                      (既定はタイガー実測値)。走行距離
                                      tankTrackDistance_ でリンクが実際に周回し、下側の直線は
                                      最寄り転輪のサス travel に追従してたわむ。駆動戦車のみ
                                      毎フレーム個別描画 (recordArray/recordShadowArray、影は
                                      カスケード0のみ)、駐車ベルトは1メッシュに焼いて1ドロー
                                      (tankBeltModel_)。ベイク済み履帯プリムは非表示、
                                      uvスクロールはビルド失敗時のフォールバック
                                      影: shadow_prop/shadow_skinned でプロップ・装飾・
                                      フォックスもカスケードに描く (モデル行列 + cascadeViewProj、
                                      シーンと同じバイアス。キャスタは shadowDistance+25m で
                                      距離カリング)。メインのプロップ描画は距離 250m + 背面 +
                                      側面平面のカリング付き。
                                      戦車は F で搭乗可能: driveBody (水平速度とヨー直接制御、
                                      鉛直は Bullet 任せ) で W/S スロットル・A/D 旋回 (2.2rad/s)、
                                      カプセル/フォックス/カメラは甲板にテレポートして随伴。
                                      砲身はローカル -X = 前方。砲塔はカメラのヨーを最短弧で
                                      追従 (2.5rad/s): ロード時にプリミティブ単位バウンズ
                                      (ModelPrimitive に追加) の高さ 55% で砲塔/車体を分割し、
                                      recordSubset でリング軸まわりのピボット回転行列を前置。
                                      LMB 発射: 不可視の球ボディ (r0.3/10kg/40m/s) + マズル
                                      フラッシュ + 毎フレームの曳光パーティクル。着弾音/パフは
                                      既存の汎用接触経路がそのまま面倒を見る。寿命 6 秒で除去。
                                      装飾: Tree/PineTree/Rocks (いずれも CC0, Quaternius) を
                                      固定シードで全土に 400 個散布 (scatterDecorations)。
                                      木は緩斜面かつ水面+4.5m 以上、岩はどこでも。ボディなしの
                                      純装飾で、transform (位置/ランダム yaw/スケール 0.6-1.8)
                                      から描画。フラットカラー素材の metallic=1 問題は
                                      GltfLoader::setMetallicOverride(0) で艶消しに。
                                      レンダラーで唯一
                                      モデル行列を持つパス (VB は per-draw 行列を復元できない)。
                                      物理形状はボディ原点に中心を置くので、描画行列は
                                      バウンズ中心を先に畳んで両者の「真ん中」を一致させる
                                      (GltfLoader::setRetainGeometry で CPU 頂点を保持し、
                                      凸包や半エクステントをレンダーメッシュ自身から採寸)
include/anim/       animator.h        スケルタルアニメーション再生: チャネルサンプリング →
                                      レストポーズに上書き → jointOrder (親→子) で
                                      グローバル化 → inverseBind を畳んでパレット。全 CPU。
                                      クォータニオンは nlerp (キー間隔なら slerp と不可分)。
                                      **クロスフェード**: play(clip, loop, fadeSeconds) で旧クリップが
                                      自分の時計のままフェードアウト (ローカルポーズを nlerp/lerp 合成)。
                                      **2ボーンIK**: solveTwoBoneIK(upper,mid,end,target) は
                                      3ステップ (チェーン全体を目標方向へ→余弦定理で膝の開閉→
                                      再照準)。回転は「モデル空間の点まわり回転」をグローバルに
                                      掛け、親の逆行列でローカルへ戻して composeGlobals で伝播。
                                      膝の符号: cross(toEnd,toUpper) まわり正回転は膝を閉じる →
                                      delta = acos(current) - acos(wanted)。findJoint は名前部分一致
                                      (SkinnedJoint::name をローダーが保存)。
                                      エンジン側: 狐は速度で Survey/Walk(>0.3)/Run(>9m/s) を
                                      0.25s クロスフェード切替、レートはクリップの地上速度に整合。
                                      フットIK: 4 脚 (前=Arm系, 後=Leg系ジョイント名) の足先を
                                      「足元の地面と原点の地面の高度差」だけ持ち上げ/下げ
                                      (平地では恒等、リーチの ±45% でクランプ)。Scene タブ Fox
                                      セクションに Foot IK トグル。
include/props/      skinned_prop_renderer.h  prop パスの変形版: 頂点 4 ジョイント LBS。
                                      パレットはフレームインフライト分の storage buffer に
                                      float4 行として置く (structured float4x4 は 2 コンパイラ
                                      間のレイアウト問題を招くので行 4 本で構成)。
                                      ジョイント index は f32x4 頂点属性 (eFloat4 は必ずある)
include/voxel/      (現在未配線 — 岩盤キャップが地形の見た目を覆いすぎたため、地面としての
                    敷設はゲームプレイから撤去。モジュールと以下の設計は再登板まで保存)
                    sculpt_volume.h   掘れる/盛れるマーチングキューブ: CPU 密度グリッド
                                      (40³ セル、コーナーサンプル正=中身)、Bourke の古典
                                      テーブル、法線は密度勾配の負向き。編集はキー押下レート
                                      なので全面 CPU 再メッシュで十分 (数 ms)。頂点バッファは
                                      フレームインフライト分二重化。同じ三角形スープが
                                      描画 (prop パス、ワールド焼き込み・identity 行列) と
                                      Bullet の btBvhTriangleMeshShape (編集毎に丸ごと再構築)
                                      の両方に流れる — 見えている彫りと立てる彫りが常に一致
                    sculpt_gpu.h      同じ密度の GPU メッシュパス (デフォルト): 密度を
                                      host-visible バッファへアップロード → コンピュート MC
                                      (セル毎 1 スレッド、テーブルは storage buffer) →
                                      InterlockedAdd で頂点追記 → drawIndirect。草カリングと
                                      同じ追記+間接描画+バリアの形。CPU 側は Bullet 用に併存
                                      (物理は CPU にしか住めない)。UI でパス切替可。
                                      連続変形 (Waves): 毎フレーム deform CS がベース密度を
                                      進行波の変位で縦に再サンプリング → その結果を march。
                                      ベースは不変なので彫刻も物理も無傷、波を止めれば元通り。
                                      ブラシも GPU: queueBrush → brush CS が GPU 密度を
                                      その場で加筆 (デバイスローカル化、全量アップロードは
                                      place/reset 時のみ)。CPU は物理用ミラーにブラシだけ
                                      即時適用し、メッシュ再構築はストローク休止後 0.3s に
                                      遅延 — 連打中の CPU 再メッシュ+BVH コストがゼロ。
                                      **チャンク化**: パイプライン/テーブル共有、バッファ類は
                                      チャンク毎 (addChunk)。初回 Play 突入時にスポーン周辺
                                      5×5 チャンク (24m 角、計 120m 四方) を地形から初期化
                                      (placeFromGround: ground+2.5m の岩盤キャップ、密度は
                                      y に線形なので MC が斜面法線ごと地表を正確に再現)。
                                      ブラシは重なる全チャンクに同一適用 → 共有コーナーが
                                      同値になり継ぎ目は割れない。物理はチャンク毎スロットで
                                      ダーティのみ遅延リビルド。既知の限界: 地形メッシュは
                                      マスクできないため、キャップ厚 (2.5m) を超えて掘ると
                                      埋まっている地形面が床として現れる。
                                      **ストリーミング**: チャンクは絶対セル座標 floor(xz/24m)
                                      で識別し、25 スロットへトーラス写像 ((c mod 5))。窓が
                                      プレイヤーのセルを追い、欠けたセルはキュー経由で
                                      毎フレーム 1 個だけ補充 (境界越え 5 個が 5 フレームに
                                      分散、ヒッチなし)。編集済みセルは退場時に密度を
                                      unordered_map へスタッシュ、再入場で復元 — 掘った洞窟は
                                      世界のどこへ行って戻っても残る
include/fx/         particle_system.h GPU 常駐パーティクル: 固定プール 65536 をリング割当
                                      (単調増加のアトミックカーソル % N で最古を上書き —
                                      フリーリスト無し)。バースト要求だけ CPU、emit CS が
                                      スロットを確保して乱数初期化、sim CS が重力+抗力+寿命、
                                      描画は全プールをインスタンス描画するカメラフェイシング
                                      クアッド (死骸はゼロ面積で棄却)。深度テストあり書き込み
                                      なしのアルファブレンド、寿命末尾 35% でフェード。
                                      地面バウンス: 草と同じ正規化ハイトバッファを sim が
                                      バイリニアで読み、反発 0.35 + 水平摩擦、微小反発は静止
                                      (ハイトフィールド未設定なら素通り)。
                                      ソフトパーティクル: HW 深度テスト無し — PS が深度
                                      テクスチャを自前で線形比較し、面への接近 0.6m で
                                      フェード。このフェードが遮蔽そのものでもある。
                                      **プローブGI**: Burst::lit (既定 1) で VS が粒子中心の
                                      アンビエント (mvGiIrradiance ↔ shIrradiance のクロス
                                      フェード = 面と同一式、法線は world-up) を色に乗算。
                                      レコード slot3.y に lit が乗る。マズルフラッシュと
                                      曳光は lit=0 (自発光)。エディタは中立 L0
                                      (1/0.886227) をダミー SH に入れてプレビュー無変化、
                                      .pfx に lit 行 + スライダー追加。
                                      **トレイル (リボン)**: Burst::trail (slot3.z) 秒の履歴を
                                      たどる**曲がる**リボン。kTrailPoints=8 の過去位置を
                                      粒子毎に別バッファ (8MB, compute u3 / draw t2) に保持:
                                      entry0 は常に現在位置 (w=サンプル時計)、trail/7 秒毎に
                                      シフトレジスタ式に後送 (時間基準なのでフレームレート
                                      非依存)。emit が全 8 点をスポーン位置で初期化 (前住人の
                                      死に場所へ線を引かないため)。描画は 6 頂点×7 セグメント
                                      /インスタンス (丸ビルボードはセグメント0のみ、残りは
                                      縮退)。辺方向は隣接点差分×視線の cross を頂点毎に計算
                                      = 曲がる。尾に向かい幅 -65%・アルファはフェード。
                                      注意: HLSL の `point` は予約語 (コンパイルエラーの元)。
                                      曳光 0.05s、水しぶき 0.03s。
                                      **乱流**: Burst::turbulence / turbulenceFrequency
                                      (slot3.w に f16×2 パック)。sim が静的 sin フィールドを
                                      粒子位置×周波数で引き、age とスロット別位相で個体
                                      分散した力を加える (垂直成分 0.6 倍)。足元の砂埃が
                                      使用。エディタに trail / turbulence / freq スライダー
                                      + .pfx 行
                                      (深度は fog と同じ ShaderRead + 再ポイントパターン、
                                      near/far は activeNear_/activeFar_ に追従)。
                                      発火点: 衝突パフ・水しぶき・足元の砂埃
include/hud/        hud_renderer.h    ゲーム側の画面 (クロスヘア・タイトル・プロンプト)。
                                      ImGui は開発者パネル、こちらはプレイヤーの層。組み込み
                                      8x8 ピクセルフォント (font8x8_basic, PD) を起動時に
                                      アトラス化、白スロットで矩形も同一ドローに同乗。
                                      バックバッファに UI パス内で ImGui の直前に描く
include/debug/      debug_line_renderer.h  ワールド空間ラインの上書き描画 (LineList、深度
                                      テストあり書き込みなし)。頂点は毎フレーム CPU から
                                      書き直し (フレームインフライト分の host-visible VB)。
                                      物理ワイヤーフレーム (Bullet btIDebugDraw 収集) が使う
include/post/       post_process.h    ポストチェーン基盤 (TAA→Bloom→Tonemap→FXAA→Lens)
                    effects.h         各エフェクト
include/ui/         imgui_renderer.h  ImGui バックエンド
include/util/       math.h (行ベクトル/RH/深度0..1) / noise.h (地形用ノイズ) /
                    types.h (INVALID_HANDLE 等) / parallel.h
```

モジュール共通の作法:

- 記述子は**変更されたときだけ**再ポイント (`boundDepth_` パターン)。フライト中のフレームが読んでいる set の書き換えは両 API で競合、Vulkan では validation エラー
- エンジン所有のテクスチャ (深度・速度・雲影・SSR 反射先など) はグラフに import するか、雲マーチのようにパス内で手動バリア
- CPU/GPU 両実装を持つものは CPU 側を残す (terrain / environment)。GPU 経路が失われてもビルドは劣化動作する

## mv_GameCore — ゲーム基盤モジュール

レンダリングを知らないゲームプレイ側の部品。静的ライブラリ。

```
include/game/
  game_clock.h            固定タイムステップ (60 Hz + 補間 alpha)。ヘッダオンリー
  input.h / input.cpp     役割ベースのキー列挙 (EKey)、ポーリング + エッジ検出。
                          仮想キーの対応は input.cpp の 1 箇所のみ
  transform.h             位置・yaw/pitch/roll・スケール → 行ベクトル行列。ヘッダオンリー
  world.h / world.cpp     エンティティレジストリ: 世代付きハンドル + フリーリスト。
                          ECS ではない (必要になるまで構造体プール)
  height_field.h/.cpp     ゲーム側の「地面」: サンプラコールバック経由で高さ・法線・
                          レイキャスト (二分法)。地形データの所有者を知らない。
                          エンジンが渡すサンプラは**三角形厳密** — 描画メッシュと同じ
                          (i+1,j)-(i,j+1) 対角割りの平面で補間する (バイリニアはセル縁
                          でしか一致せず、セル中央でキツネの足が沈む)
  character_controller.h/.cpp  Bullet のキネマティックカプセルに乗るキャラクター。手触り
                          (指数収束の操舵・ジャンプ) と 前/現在ペアの補間はここ、衝突は
                          全部スイープ側。step 前に update(操舵)、step 後に sync(読み戻し)。
                          プレイはオービット三人称: RMB はカメラだけを回し、WASD は
                          カメラ相対移動。characterYaw_ (アバターの向き) は移動方向へ
                          最短弧の指数イーズで旋回 (10/s)。カメラは視線レイ沿いに
                          後方 6m (地形より下に潜らない clamp、Play タブで
                          距離/一人称切替)。
                          アバターはフォックス (タイトルでは円周散歩、プレイ中は
                          プレイヤー位置に憑依し、実移動速度で Run/Survey を切替・再生率同期)
  physics_world.h/.cpp    Bullet ラッパー (pimpl、ヘッダに bt 型を出さない)。地形は
                          btHeightfieldTerrainShape (ハイトマップの実体を参照)、動的ボディは
                          球・箱・凸包 (btShapeHull でレンダーメッシュから間引き)、
                          btKinematicCharacterController (up 軸は明示必須・デフォルトは X)、
                          行列は getOpenGLMatrix がそのまま行ベクトル行優先に一致。
                          bodyMatrix(handle, out, alpha) は直前ステップの姿勢を各ボディに
                          スナップショットしておき、描画側がクロックの alpha で
                          lerp+slerp 補間して読む (60Hz シムを任意フレームレートで滑らかに
                          描く定石。ロジックはデフォルト alpha=1 で生の状態を読む)。
                          戦車は btRaycastVehicle: makeVehicle が既存ボディをシャーシに
                          サスペンションレイ (戦車は片側3本×2) を張り、driveVehicle が
                          左右トラック別の駆動力+ブレーキを与える (スキッドステア —
                          その場旋回は左右逆力、旋回レートは摩擦から創発)。前進は
                          シャーシローカル -X。vehicleSpeed が符号付き実速度を返し、
                          転輪スピン/履帯スクロールはコマンドでなく実速度に同期。
                          車両化したボディは DISABLE_DEACTIVATION、駐車はブレーキで保持。
                          レイキャスタは自シャーシ・水面・キャラゴーストを除外する自前実装
                          (デフォルトのは自分に当たってサスが自壊する)。搭乗中は
                          setCharacterSolid(false) でカプセルの接触応答を切る — キネマティック
                          ゴーストはソルバーには不動の壁で、甲板に立つと接触摩擦がハルを
                          ピン留めして車両が一切動けなくなる。ハルスラブのコリジョン底面は
                          履帯下端より 0.45m 上 (接地はサスレイの仕事)。ライドハイトは
                          ホイール取付点の式の末項 (現在 -0.06m): 自重で ~5cm 沈んだ
                          釣り合いで履帯下端がちょうど接地する。
                          砲塔旋回は setCompoundChildYaw で砲塔箱+砲身バーの子シェイプを
                          リング周りに再ポーズ (0.01rad 閾値)、シャドウは recordShadowSubset
                          でカラーパスと同じ spin 行列の分割描画
                          raycast() は world->rayTest 一発で地形/プロップ/水面を等しく見る:
                          水面はレイ専用衝突グループの静的平面で、ボディとは絶対にペアに
                          ならない (グループ/マスクとも水ビットのみ)。自キャラは常に除外。
                          step 後にマニフォールドから衝突イベントを収穫 (最強接触点の
                          インパルス付き、微小インパルスは足切り) → takeContactEvents
  audio.h/.cpp            XAudio2 ラッパー (pimpl)。モノ 44.1kHz float バッファ登録 +
                          ボイスプールで撃ちっ放し再生。3D は距離減衰 + ヨーからのパン
                          だけの安い空間化。COM は自前で初期化/返却
  sound_synth.h/.cpp      効果音を合成する「アセット」: impact/splash/footstep/jump/land。
                          固定シード xorshift + ワンポール LP。ファイル無し・ライセンス
                          無し、実録音への差し替えは SoundHandle の向こうで自由
  game_state.h            Title/Playing/Paused のステートマシン (ヘッダオンリー)。合法な
                          遷移が表になっており、違法な要求は半端に適用されず拒否される。
                          「入るとき何が起きるか」はエンジン側 (startPlay のテレポート等)。
                          ポーズは固定クロックを tick しないだけ — 再開はそのステップの続き
```

作法: 高さ取得は `std::function<f32(x,z)>` で受ける（レンダラーのハイトマップでも将来の別データでも同じコードが動く）。シミュレーションは固定ステップで回し、カメラは補間された目線を描く。物理ボディの描画 (プロップのカラー/シャドウ両パス、搭乗中のハル読み) も同じ alpha で補間する。戦車の駆動はレイキャスト車両のエンジン力 (スロットルはdt×6で入りdt×14で抜けるイージング、速度キャップへ向けて力がフェード)。減速は**エンジンブレーキ**: スロットルオフで速度比例の逆向き駆動力 (-speed×300N、±900Nクランプ、≈8m/s²) — Bulletのホイールブレーキはスキッドクランプで飽和して1m/s²程度しか出ないので、止める力は駆動力経路で与える。ホイールブレーキは停止保持用 (直進50/旋回中15/駐車20)。tiger の tank1.jpg はベイク陰影を除去済み (低周波輝度で除算するデライト2パス、原本は tank1_orig.jpg)。

glTF ローダ補足: `loadSkinned` はスキン付きモデル専用のパス — 頂点はメッシュ空間の生値
(スキンがノード変換を無効化するのは仕様)、JOINTS_0/WEIGHTS_0 を float4 で保持、スケルトン
(逆バインドは glTF 列優先バイト列 = 行ベクトル行優先バイト列なので直コピー) とクリップ全部。
**Khronos Fox は非インデックス** — indices が無い primitive には連番を合成する。
Fox.glb (CC-BY 4.0: PixelMannen モデル / @tomkranis アニメーション) が assets/models に同梱。

## proj001 — アプリケーション

```
include/engine.h   全パラメータのデフォルトと Engine クラス (useVulkan_ もここ)
src/engine.cpp     初期化・フレーム構築 (レンダーグラフのパス列)・ImGui パネル
src/winmain.cpp    Win32 エントリ・リサイズ通知
```

フレームのパス列 (レンダーグラフ):

```
Skybox → Cloud Shadows (dispatch) → Shadow Cascades → Visibility Pass →
Visibility Resolve (シェーディング) → [Clouds ⇄ Water SSR + Water] →
Particles → Height Fog (+ light shafts) → Post Process (TAA→Bloom→Tonemap→FXAA→Lens) → UI
```

- 太陽方向のミー散乱 (env.hlsli) は g=0.90 + **Reinhard 圧縮**
  `p/(1+2p)` (漸近 0.5)。min() の上限クランプは g=0.9 では太陽から数十度が
  頭打ちになり「平坦な露出過多の板」を作るため不可 — 圧縮なら単調減衰の
  まま (明るいコア→滑らかな減衰)。ハローのコアはスカイボックスの解析
  ディスクの仕事で、この散乱の仕事ではない
- 太陽は skybox.hlsl が**解析的に**描く (ディスク + 狭いハロー、lightDirection 直結)。
  環境キューブに焼かないのは IBL/反射に千倍テクセルを入れないため。IBL スケールの外で
  加算するので Ambient を絞っても太陽は消えない。雲コンポジットが上に乗るため曇天では
  自然に隠れる。注入輝度は控えめ (disc×8) — 盛るとブルームが周辺ごと白飛びさせて
  肝心のディスクが埋没する、を一度やった
- Clouds と Water の順序は**カメラ高度で入れ替わる**: 雲底より上では Water→Clouds (雲が湖を隠す)、下では Clouds→Water (水中でも雲が水越しに見える)
- **Particles は水・雲の後**: 水はフルスクリーン解析パスで海の全ピクセルを
  所有するため、前に描いたパーティクルは水面下に埋まる (水際のしぶきが
  消えた既知バグ)。水の後に描けば水面の上に乗り、ソフト深度比較は
  ジオメトリの深度 (水は書かない) に対して従来どおり効く
- ImGui は 8 タブ構成: Scene / Clouds / Terrain / Water / Post / Sky / Shadows / Streaming。タブは選択中のみウィジェットが実行される (dirty フラグの再ベイクはタブ表示中に発火)
- シーンは地形シーン (8000 m, 頂点グリッド 2049², ハイトフィールド 4096²) と Sponza を切り替え可能。ビジビリティバッファはグローバル頂点配列から id で再フェッチするため、切り替えは set(2) の差し替えだけ

## shaders/ — HLSL (SPIR-V / DXIL 両対応)

共有ヘッダ (`.hlsli`):

| ヘッダ | 内容 |
|---|---|
| common.hlsli | SceneConstants cbuffer (set0)・バインドレス配列 (set1)・velocity/デバッグ補助・`cloudShadowFactor` |
| shadow.hlsli | カスケード選択・表面用 `shadowFactor` (法線オフセット+PCF)・空気用 `shadowVisibilityAt` (1 タップ) |
| pbr.hlsli / ibl.hlsli | GGX BRDF・SH 放射照度・prefilter 反射。direct 項に地形影 × 雲影 |
| clouds.hlsli / cloud_density.hlsli | 雲の定数と密度場。密度場はビューマーチ・雲影ベイク・環境ベイクの 3 者で共有 |
| water_common.hlsli | WaterConstants・波の勾配ノイズ・レイ再構成/投影。水面描画と SSR マーチで共有 |
| ripple_common.hlsli | リップルトーラスの解像度/周期・RippleConstants・ラップインデックス。inject/step CS と水面 PS で共有 |
| track_common.hlsli | 履帯跡フィールド (2048², 192m 周期のワールド固定トーラス、リップルと同方式) の定数・ラップ・バイリニア。stamp/fade CS・vb_shade (轍の泥色)・grass_cull (草の押し倒し) で共有。読む側は必ずカメラ距離 55→80m でフェードし半周期内に収める (ラップのゴースト対策)。エンジン側は fx::TrackMarks (mv_RendererCore): 運転中の戦車が左右接地点のセグメントを毎フレーム addStamp、recordUpdate が減衰 (τ=75s, 0.25s 間隔)+スタンプをディスパッチ。リンクピッチでトレッドパターンの位相連続。**弾痕も同フィールド**: 砲弾の contact event (impulse>40) で a==b・pitch=0 の円形スタンプ=焦げ跡 (半径は impulse 比例 0.9〜2.2m)。装飾 (木/岩 400 個) は scatterDecorations で静的ボディ付き — 幹は細いポール箱・岩は縮めた bounds 箱、ハンドルは decorationBodies_ (エンティティに持たせると「ボディから描く」扱いになるため別持ち) |
| gtao.hlsl / gtao_denoise.hlsl | GTAO 本体 (水平線サーチ + アーク積分 + ベントノーマル) とバイラテラル整形。GtaoConstants を両者で共有 |
| shadow_prop.hlsl / shadow_skinned.hlsl | プロップ/スキンのカスケード深度書き。モデル行列 + cascadeViewProj[push]、葉のアルファテスト付き |
| gi_common.hlsli | プローブ格子の定数・スロット/トーラス座標系。更新 CS と common.hlsli のサンプラで共有 |
| env.hlsli | 大気散乱 (Rayleigh+Mie)・キューブ面⇔方向 |
| noise.hlsli / noise3.hlsli | 2D/3D の tileable ノイズ (value/Perlin/simplex/Worley, fBm 系) |
| vt.hlsli / terrain.hlsli / post.hlsli / bloom_cs.hlsli | 仮想テクスチャ・地形・ポスト共通 |

エントリ (`.hlsl`) は機能名で対応が取れる: `vb`/`vb_shade` (ビジビリティバッファ)、`cloud_*`、`water`/`water_ssr`、`fog`、`terrain_*`、`env_*`、`bloom_*`/`taa`/`tonemap`/`fxaa`/`lens` (ポスト)、`shadow_depth`、`skybox`、`model` (フォワード経路)、`mipgen`/`bufferfill` (ユーティリティ)。

### バインディング規約 (space = set)

- **space0** = シーン set: b0 SceneConstants / t1,t2 VT バッファ / t3 影アトラス / s4 比較サンプラ / t5 環境キューブ / t6 雲影マップ
- **space1** = バインドレス set: t0 マテリアル / t1[] テクスチャ配列 (無制限) / s2[4] サンプラプリセット
- **space2** = パス固有 set (vb_shade のジオメトリ、fog の深度など)
- **space9** = push constants / root constants (`MV_CUSTOM_PUSH_CONSTANTS` で独自構造体に差し替え)

CPU 側構造体には必ず `// Must match ...` コメントで対応先を明記する。

## thirdparty / assets

- `thirdparty/`: imgui, cgltf, stb, bullet3 (3.25 を mv_Bullet.vcxproj で静的ライブラリ化。
  LinearMath + BulletCollision + BulletDynamics のみ、Debug でも /O2)
- `assets/models/Sponza`: テストシーン (マテリアル多数・共有テクスチャ・アルファマスク)

---

## 落とし穴メモ (このリポジトリで実際に踏んだもの)

- **シェーダの反映は compile_shaders.ps1 → msbuild の順**。アプリは `x64/Debug/shaders/` を読み、コピーするのはビルド。コンパイルだけして実行すると古いシェーダを測ることになる
- 初期化順: モジュールが `materialSystem_` のレイアウトを借りる場合、その初期化は material system の**後**に置く (INVALID_HANDLE を掴んで黙って無効化される)
- グラフの transient はフレームごとにハンドルが変わり得る。記述子に名前を焼くテクスチャはエンジン所有 + import にする
- 深度→距離は逆行列ではなく射影係数 2 つ (`linear = B / (raw + A)`)。レイはカメラ基底 + tanHalfFov から再構成 (スカイボックスと同じ規約)
