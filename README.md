# mdklod

LOD（Level of Detail）を持たない glTF モデルを読み込み、ポリゴン数を減らした LOD メッシュを追加して書き出すコマンドラインツールです。

LOD は [`MSFT_lod`](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Vendor/MSFT_lod) 拡張としてノード単位で付与されるため、描画側ではインスタンスごとに異なる LOD レベルを選択できます。

## 特徴

- 入力・出力とも `.gltf` / `.glb` に対応（出力形式は拡張子で決定）
- [meshoptimizer](https://github.com/zeux/meshoptimizer) による簡略化
  - 頂点データ（POSITION / NORMAL / TEXCOORD / JOINTS / WEIGHTS / モーフターゲット）は元メッシュと共有し、LOD ごとにインデックスだけを追加（`--separate-vertices` 指定時は LOD ごとに使う頂点だけをコピー）
  - UV シームなどの属性の継ぎ目を保ったまま簡略化
  - LOD ごとに頂点キャッシュ最適化を実施
- LOD の段数・削減率・許容誤差・切り替えの画面占有率をコマンドラインで指定可能
- 既に `MSFT_lod` を持つノードはそのまま保持

## 出力形式

メッシュを持つ各ノードに、LOD ノードへの参照と切り替え閾値を追加します。

```json
{
  "name": "pole",
  "mesh": 0,
  "extensions": { "MSFT_lod": { "ids": [4, 5] } },
  "extras": { "MSFT_screencoverage": [0.25, 0.1, 0.0] }
},
{ "name": "pole_LOD1", "mesh": 1 },
{ "name": "pole_LOD2", "mesh": 2 }
```

- `MSFT_lod.ids` : LOD1, LOD2, ... に対応するノードのインデックス。これらのノードはシーン階層には含まれません。
- `MSFT_screencoverage[i]` : LOD *i* を使う画面占有率の下限（要素数 = LOD 数）。最後の値を下回ると描画しません（既定値 0 = カリングしない）。
- LOD ノードは元ノードと同じ変換・スキン・モーフウェイトを持ち、メッシュだけが異なります。子ノードは持たないため、描画側では「元ノードのメッシュだけを差し替え、子ノードは元ノードのものを使う」と解釈してください。
- LOD メッシュはメッシュ単位で生成され、同じメッシュを参照するノード間で共有されます。
- 既存の `extras` の内容は保持されます。
- 全てのバイナリデータは 1 つの buffer にまとめ直されます（`.gltf` 出力時は `<出力名>.bin`）。外部ファイル参照の画像は、出力先が別フォルダの場合にコピーされます。

## 使い方

```
mdklod <input.gltf|glb> <output.gltf|glb> [options]
```

| オプション | 説明 |
|---|---|
| `--lod <ratio>,<error>,<coverage>` | LOD レベルを 1 つ追加（LOD1 から順に指定、複数回指定可）。1 つでも指定するとデフォルトの LOD 設定は使わない |
| `--min-reduction <value>` | 前の LOD からインデックス数がこの比率以下にならなければ、以降の LOD を生成しない（0 < value ≤ 1、既定 0.9） |
| `--lock-border` | 開いた境界を固定する（継ぎ目のひび割れ防止、ただし削減率は下がる） |
| `--cull <coverage>` | 画面占有率がこれを下回ると描画しない（既定 0 = カリングしない） |
| `--preview <level>` | 品質確認用モード。`MSFT_lod` を追加せず、各ノードのメッシュを指定レベルの LOD メッシュに差し替えて出力する（1 = LOD1、`--lod` で指定した段数以下） |
| `--separate-vertices` | LOD メッシュの頂点データを元メッシュと共有せず、各 LOD プリミティブが使う頂点だけを専用の accessor にコピーする（Draco 圧縮用） |
| `-h`, `--help` | ヘルプを表示 |

`--lod` の各値:

| 値 | 説明 | 範囲 |
|---|---|---|
| `ratio` | 元の三角形数に対する目標比率 | 0 < ratio < 1、LOD ごとに降順 |
| `error` | 許容誤差（メッシュサイズに対する相対値）。この誤差に達すると目標比率に届かなくても簡略化を止める | ≥ 0 |
| `coverage` | 画面占有率がこれを下回るとこの LOD に切り替わる | 0 < coverage ≤ 1、LOD ごとに降順 |

既定の LOD 設定:

```
--lod 0.5,0.02,0.25 --lod 0.25,0.05,0.1 --lod 0.1,0.2,0.03
```

### 例

```bat
rem 既定の設定で LOD を追加
mdklod model.gltf model_lod.gltf

rem 品質確認用に LOD2 のメッシュだけで表示される glTF を出力
mdklod model.gltf model_lod2.gltf --preview 2

rem 2 段の LOD、画面占有率 1% 未満はカリング、継ぎ目を固定、GLB で出力
mdklod model.gltf model_lod.glb --lod 0.4,0.05,0.2 --lod 0.1,0.3,0.05 --cull 0.01 --lock-border

rem glTF-Toolkit で Draco 圧縮できる形で出力
mdklod model.gltf model_lod.gltf --separate-vertices
WindowsMRAssetConverter.exe model_lod.gltf -o model_lod_draco.glb -min-version 1809 -compress-meshes
```

### 補足

- 三角形リスト（mode 4）以外のプリミティブは簡略化せず、全 LOD でそのまま使います。
- 削減がほとんど進まないメッシュ（箱などの単純な形状）には LOD を付けません。途中で削減が止まったメッシュは LOD の段数が少なくなり、`MSFT_screencoverage` の末尾には `--cull` の値が入ります。
- `--preview` では元のメッシュもファイルに残りますが、ノードからは参照されません。指定レベルまで LOD が作られなかったメッシュは、作られた最後の LOD（1 つも無ければ元のメッシュ）で表示されます。
- `--lock-border` を指定しない場合、マテリアルごとに分かれたプリミティブの境界がわずかにずれ、遠景でひび割れが見えることがあります。
- glTF-Toolkit の Draco 圧縮（`-compress-meshes`）は、2 つ以上のプリミティブが同じ accessor を参照していると失敗します。既定の出力は LOD メッシュが元メッシュの頂点 accessor を共有するため、圧縮する場合は `--separate-vertices` を指定してください。
  - 頂点データが LOD ごとに複製されるため、非圧縮の `.bin` は大きくなります。
  - 入力自体が accessor を共有している場合（xvlgenar を `-draco` なしで出力したものなど）は警告を表示します。この場合は入力側を直さない限り圧縮できません。

## ビルド

### 必要なもの

- Visual Studio 2022（プラットフォームツールセット v143）、x64
- [glTF-SDK](https://github.com/microsoft/glTF-SDK)（CMake でビルド済みのもの）
- [meshoptimizer](https://github.com/zeux/meshoptimizer)（ソースを直接プロジェクトに含めてビルド）

### ディレクトリ構成

プロジェクトは以下の相対パスで依存ライブラリを参照します。

```
<projects>/
├─ mdklod/                    このリポジトリ
├─ glTF-SDK/
│   ├─ GLTFSDK/Inc/           インクルード
│   └─ Build/
│       ├─ RapidJSON-src/include/    CMake 構成時に取得される RapidJSON
│       └─ GLTFSDK/
│           ├─ Debug/GLTFSDK.lib
│           └─ Release/GLTFSDK.lib
└─ thirdparty/
    └─ meshoptimizer/src/     meshoptimizer のソース
```

### 手順

1. glTF-SDK を取得し、`glTF-SDK/Build` に CMake で Visual Studio ソリューションを生成して、`GLTFSDK` を Debug / Release でビルドします。
2. meshoptimizer を `thirdparty/meshoptimizer` に取得します。
   ```
   git clone https://github.com/zeux/meshoptimizer.git thirdparty/meshoptimizer
   ```
3. `mdklod.sln` を開き、`x64` の Debug または Release でビルドします。

## ライセンス

mdklod は [MIT License](LICENSE) で公開しています。

依存ライブラリのライセンス:

- glTF-SDK : MIT License
- RapidJSON : MIT License
- meshoptimizer : MIT License
