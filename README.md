# mdklod

LOD（Level of Detail）を持たない glTF モデルを読み込み、ポリゴン数を減らした LOD メッシュを追加して書き出すコマンドラインツールです。

LOD は [`MSFT_lod`](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Vendor/MSFT_lod) 拡張としてノード単位で付与されるため、描画側ではインスタンスごとに異なる LOD レベルを選択できます。

## 特徴

- 入力・出力とも `.gltf` / `.glb` に対応（出力形式は拡張子で決定）
- [meshoptimizer](https://github.com/zeux/meshoptimizer) による簡略化
  - 頂点データ（POSITION / NORMAL / TEXCOORD / JOINTS / WEIGHTS / モーフターゲット）は元メッシュと共有し、LOD ごとにインデックスだけを追加（`--draco-ready` 指定時はプリミティブごとに使う頂点だけをコピー）
  - UV シームなどの属性の継ぎ目を保ったまま簡略化
  - LOD ごとに頂点キャッシュ最適化を実施
- LOD の段数・削減率・許容誤差・切り替えの画面占有率をコマンドラインで指定可能
- 既に `MSFT_lod` を持つノードはそのまま保持
- glTF-Toolkit で Draco 圧縮できない glTF を、圧縮できる形に直す前処理（`--draco-ready`）。LOD の追加と同時にも、前処理だけでも実行可能
- [Draco](https://github.com/google/draco) によるメッシュ圧縮（`--draco`、`KHR_draco_mesh_compression`）。マルチスレッドで符号化するため、大規模データでも glTF-Toolkit より大幅に高速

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
| `--draco-ready` | glTF-Toolkit で Draco 圧縮（`-compress-meshes`）できる形に直す（下記「Draco 圧縮の前処理」参照）。別名 `--separate-vertices` |
| `--draco` | メッシュを Draco 圧縮して出力する（下記「Draco 圧縮」参照）。`--draco-ready` の前処理も自動で行う |
| `--no-lod` | LOD を追加せず、前処理（と Draco 圧縮）だけを行う（`--draco-ready` か `--draco` と一緒に指定。`--lod` / `--preview` とは併用不可） |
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

rem LOD を追加し、Draco 圧縮した GLB で出力
mdklod model.gltf model_lod_draco.glb --draco

rem LOD は追加せず、Draco 圧縮だけを行う
mdklod model.gltf model_draco.glb --draco --no-lod

rem LOD を追加し、glTF-Toolkit で Draco 圧縮できる形で出力
mdklod model.gltf model_lod.gltf --draco-ready
WindowsMRAssetConverter.exe model_lod.gltf -o model_lod_draco.glb -min-version 1809 -compress-meshes

rem LOD は追加せず、Draco 圧縮の前処理だけを行う（他のツールで作った glTF など）
mdklod other.gltf other_ready.gltf --draco-ready --no-lod
WindowsMRAssetConverter.exe other_ready.gltf -o other_draco.glb -min-version 1809 -compress-meshes
```

### 補足

- 三角形リスト（mode 4）以外のプリミティブは簡略化せず、全 LOD でそのまま使います。
- 削減がほとんど進まないメッシュ（箱などの単純な形状）には LOD を付けません。途中で削減が止まったメッシュは LOD の段数が少なくなり、`MSFT_screencoverage` の末尾には `--cull` の値が入ります。
- `--preview` では元のメッシュもファイルに残りますが、ノードからは参照されません。指定レベルまで LOD が作られなかったメッシュは、作られた最後の LOD（1 つも無ければ元のメッシュ）で表示されます。
- `--lock-border` を指定しない場合、マテリアルごとに分かれたプリミティブの境界がわずかにずれ、遠景でひび割れが見えることがあります。
- 三角形リスト以外のプリミティブを LOD で簡略化しない点は `--draco-ready` 指定時も同じです（ストリップ / ファンは三角形リストに変換したうえで全 LOD で使います）。
- GLB の JSON チャンクは空白を含まない形で、`.gltf` は読みやすいように整形して書き出します。
- 終了時に、処理段階ごとの所要時間（`Time: load=… write=…`）を表示します。
- GLB はファイル全体を 4 GiB 未満にする必要があります（ヘッダーの長さが 32 ビットのため）。超える場合はエラーになるので、`.gltf` で出力してください。

### Draco 圧縮の前処理（`--draco-ready`）

glTF-Toolkit（WindowsMRAssetConverter）の Draco 圧縮（`-compress-meshes`）は、次のような glTF で失敗するか、正しく圧縮できません。

- 2 つ以上のプリミティブが同じ accessor を参照している（mdklod の既定の出力も LOD メッシュが元メッシュの頂点 accessor を共有する）
- 全ての三角形が縮退しているプリミティブがある（"Failed to encode geometry data"）
- インデックスを持たないプリミティブがある
- 三角形ストリップ / ファンのプリミティブがある（三角形リストとして圧縮されてしまう）

`--draco-ready` を指定すると、元のメッシュと LOD メッシュの全てのプリミティブを次のように直します。入力はどのツールで作った glTF でも構いません。

- 各プリミティブが使う頂点だけを、そのプリミティブ専用の accessor にコピーする（モーフターゲットも同様）
- 縮退した三角形（2 つの頂点の位置がビット単位で同じもの。Draco が符号化時に取り除くものと同じ）と、範囲外のインデックスを持つ三角形を取り除く
- 三角形が残らなかったプリミティブは削除する。プリミティブが残らなかったメッシュは削除し、それを使っていたノードからメッシュ（とスキン・モーフウェイト）を外す（警告を表示）
- インデックスを持たないプリミティブにインデックスを付け、ストリップ / ファンは三角形リストに変換する
- どこからも使われなくなった accessor と bufferView を削除する。ただし、accessor などをインデックスで参照する可能性のある拡張（不明な拡張を含む）を使っている場合は削除しない（警告を表示）

注意:

- 頂点データがプリミティブごと・LOD ごとに複製されるため、非圧縮の `.bin` は大きくなることがあります。また、異なるメッシュ間で共有されていた頂点データも別々になります。
- 点・線のプリミティブはそのまま残し、警告を表示します。glTF-Toolkit はこれらを正しく圧縮できません（インデックスを持たない場合は圧縮が失敗します）。
- 既に Draco 圧縮されている（`KHR_draco_mesh_compression` を使っている）入力はエラーになります。

### Draco 圧縮（`--draco`）

`--draco-ready` の前処理を行ったうえで、各プリミティブを Draco で圧縮し、glTF-Toolkit の `-compress-meshes` と同じ形の `KHR_draco_mesh_compression` として出力します。

- 圧縮パラメータは glTF-Toolkit と同じ固定値です（量子化ビット数 POSITION 14 / NORMAL 10 / TEXCOORD 12 / COLOR 8 / その他 12、速度 3（符号化・復号とも）、重複頂点の統合あり）。
- 元の accessor は `bufferView` を持たなくなり、`count` は Draco で符号化した後の頂点数・インデックス数になります。`KHR_draco_mesh_compression` は `extensionsUsed` と `extensionsRequired` に追加されます。
- 符号化はプリミティブ単位で CPU のスレッド数だけ並列に行います。出力の順序は入力と同じです。
- モーフターゲットを持つプリミティブは、ターゲットとの頂点の対応を保つため、重複頂点を統合しない sequential 方式で圧縮します。ターゲット自体は圧縮しません。
- 点・線のプリミティブと、符号化に失敗したプリミティブは圧縮せずに残し、警告を表示します。
- 圧縮するのはメッシュだけです。テクスチャの変換など、glTF-Toolkit のその他の変換は行いません。
- 出力は `.glb` を推奨しますが、`.gltf` + `.bin` でも出力できます。

## ビルド

### 必要なもの

- Visual Studio 2022（プラットフォームツールセット v143）、x64
- [glTF-SDK](https://github.com/microsoft/glTF-SDK)（CMake でビルド済みのもの）
- [meshoptimizer](https://github.com/zeux/meshoptimizer)（ソースを直接プロジェクトに含めてビルド）
- [Draco](https://github.com/google/draco) 1.5.9（CMake でビルド済みのもの）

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
    ├─ meshoptimizer/src/     meshoptimizer のソース
    └─ draco/
        ├─ src/               インクルード
        └─ build/             CMake のビルドディレクトリ（draco/draco_features.h を含む）
            ├─ Debug/draco.lib
            └─ Release/draco.lib
```

### 手順

1. glTF-SDK を取得し、`glTF-SDK/Build` に CMake で Visual Studio ソリューションを生成して、`GLTFSDK` を Debug / Release でビルドします。
2. meshoptimizer を `thirdparty/meshoptimizer` に取得します。
   ```
   git clone https://github.com/zeux/meshoptimizer.git thirdparty/meshoptimizer
   ```
3. Draco 1.5.9 を `thirdparty/draco` に取得し、`thirdparty/draco/build` に CMake で Visual Studio ソリューションを生成して、`draco` を Debug / Release でビルドします。
   ```
   git clone -b 1.5.9 https://github.com/google/draco.git thirdparty/draco
   cmake -S thirdparty/draco -B thirdparty/draco/build
   cmake --build thirdparty/draco/build --config Release --target draco
   ```
4. `mdklod.sln` を開き、`x64` の Debug または Release でビルドします。

## ライセンス

mdklod は [MIT License](LICENSE) で公開しています。

依存ライブラリのライセンス:

- glTF-SDK : MIT License
- RapidJSON : MIT License
- meshoptimizer : MIT License
- Draco : Apache License 2.0
