# DX12 Amplification Shader サンプル

DirectX 12 の **増幅シェーダー (Amplification Shader, AS)** と **メッシュシェーダー (Mesh Shader, MS)** を使った描画サンプルです。

![screenshot](docs/screenshot.png)

メッシュを小さなまとまり（**メッシュレット**）に分け、

1. **AS** がメッシュレット単位でカリング（視錐台・背面）を行い、描画するまとまりだけを選ぶ
2. **MS** が選ばれたメッシュレットの頂点と三角形を出力する
3. **PS** でライティングして描画する

というパイプラインを構成しています。**AS は省略可能**で、実行中に `A` キーで「AS + MS」と「MS のみ」を切り替えて違いを確認できます。

球（2,352 三角形 / 24 メッシュレット）を 10×10×10 = 1,000 個（`+`/`-` で 1〜4,096 個）並べて描画し、ウィンドウタイトルに FPS と「MS が実際に出力した三角形数 / 総三角形数」を表示します。

## 動作環境

| 項目 | 内容 |
| --- | --- |
| OS | Windows 10 (20H1 以降) / Windows 11 |
| IDE | **Visual Studio 2026**（「C++ によるデスクトップ開発」ワークロード, プラットフォームツールセット **v145**） |
| SDK | Windows 10/11 SDK 10.0.22621.0 以降（DXC が同梱されているもの） |
| GPU | メッシュシェーダー対応 GPU（Shader Model 6.5 / Mesh Shader Tier 1）<br>例: NVIDIA GeForce RTX 20 シリーズ以降、AMD Radeon RX 6000 シリーズ以降、Intel Arc |

非対応の GPU で実行するとメッセージボックスを表示して終了します。

## ビルドと実行

1. `DX12_AmplificationShader.sln` を Visual Studio 2026 で開く
2. 構成 `Debug` または `Release`、プラットフォーム `x64` を選ぶ
3. `F5`（デバッグ実行）または `Ctrl+F5`

コマンドラインからビルドする場合（Developer PowerShell for VS 2026）:

```powershell
msbuild DX12_AmplificationShader.sln /p:Configuration=Release /p:Platform=x64
```

実行ファイルは `bin\x64\<構成>\DX12_AmplificationShader.exe` に出力されます。

### 録画モード

次のように起動すると、決まった台本どおりに設定とカメラを切り替えながら 30fps 固定で 36 秒間描画し、H.264 の MP4 に保存して終了します（Windows 標準の Media Foundation を使用。外部ツール不要）。左下には今の設定と、MS が出力した三角形の割合が表示されます。`--stills` を付けると、途中の 6 場面をキャプションなしの BMP としても保存します。

```powershell
.\bin\x64\Release\DX12_AmplificationShader.exe --record demo.mp4 --stills .\stills
```

HLSL はビルド時に Visual Studio の **FxCompile（Shader Model 6.5, DXC）** でコンパイルされ、バイトコードは C++ ヘッダー（`obj\x64\<構成>\CompiledShaders\*.h`）として exe に埋め込まれます。実行時にシェーダーファイルは不要です。

## 操作方法

| 入力 | 動作 |
| --- | --- |
| `A` | 増幅シェーダーの ON / OFF（OFF = MS のみのパイプライン, カリングなし） |
| `F` | 視錐台カリングの ON / OFF |
| `B` | 法線コーン（背面）カリングの ON / OFF |
| `L` | カリング用カメラをロック（ロック後にカメラを動かすと、視野外が描かれていないことを確認できる） |
| `C` | メッシュレットの濃淡表示 ON / OFF（各メッシュレットの明るさを少しずつ変えて境界を見えるようにする） |
| `+` / `-` | インスタンス格子のサイズ変更（N×N×N, N = 1〜16） |
| `Space` | アニメーション一時停止 |
| 左ドラッグ / 矢印キー | カメラ回転 |
| マウスホイール / `W` `S` | ズーム |
| `Esc` | 終了 |

## ファイル構成

```
DX12_AmplificationShader.sln
DX12_AmplificationShader/
├─ DX12_AmplificationShader.vcxproj
├─ src/
│  ├─ main.cpp       … D3D12 初期化, PSO 作成, 描画ループ, 入力
│  ├─ Meshlet.h
│  ├─ Meshlet.cpp    … メッシュレット分割, カリング用データ (バウンディングスフィア / 法線コーン) 計算
│  ├─ VideoRecorder.h
│  └─ VideoRecorder.cpp … 録画モード (Media Foundation で MP4 に書き出し)
└─ Shaders/
   ├─ Common.hlsli             … 共有定義 (定数バッファ, バッファ, ペイロード, インスタンス変換)
   ├─ AmplificationShader.hlsl … AS: メッシュレットのカリングと DispatchMesh
   ├─ MeshShader.hlsl          … MS: AS のペイロードからメッシュレットを受け取り頂点/三角形を出力
   ├─ MeshShaderNoAS.hlsl      … MS: AS を省略した場合の版 (SV_GroupID からメッシュレットを決定)
   └─ PixelShader.hlsl         … PS: ライティング (リニア空間, スペキュラー, リム, 距離フォグ)
```

## 仕組み

### 1. メッシュレット分割（CPU, `Meshlet.cpp`）

インデックス付き三角形リストを先頭から順に見て、**頂点 64 個 / 三角形 126 個** を超えない範囲で貪欲に詰めていきます（`BuildMeshlets`）。結果として次のバッファができます。

| バッファ | 内容 |
| --- | --- |
| `Vertices` | 頂点（位置・法線） |
| `Meshlets` | 各メッシュレットの `{頂点数, 頂点オフセット, 三角形数, 三角形オフセット}` |
| `UniqueVertexIndices` | メッシュレット内ローカル頂点番号 → 全体の頂点番号 |
| `PrimitiveIndices` | 三角形ごとのローカル頂点番号 3 つを 10bit ずつパックした値 |
| `MeshletCullData` | バウンディングスフィアと法線コーン（AS のカリング用） |

デモ用の球は、立方体の 6 面をそれぞれ 14×14 に分割して球面へ投影したもの（キューブスフィア）です。三角形を 7×7 の四角形パッチ順に並べているため、1 パッチ（8×8 = 64 頂点, 98 三角形）がちょうど 1 メッシュレットになります。

これらはすべてデスクリプターヒープを使わず、**ルート SRV**（`StructuredBuffer`）としてシェーダーに渡しています。

### 2. 増幅シェーダー（`AmplificationShader.hlsl`）

```
DispatchMesh(ceil(メッシュレット数 / 32), インスタンス数, 1)
```

- 1 グループ 32 スレッド、**1 スレッド = 1 メッシュレット** を担当
- 視錐台の 6 平面とバウンディングスフィアを比較 → 完全に外側なら除外
- 法線コーンで「メッシュレット内の全三角形がカメラに背を向けているか」を判定 → 背面なら除外
- 残ったメッシュレット番号を `groupshared` のペイロードに詰め、`DispatchMesh(可視数, 1, 1, payload)` で MS を起動

### 3. メッシュシェーダー（`MeshShader.hlsl`）

- 1 グループ 128 スレッド、**1 グループ = 1 メッシュレット**
- `SetMeshOutputCounts(頂点数, 三角形数)` で出力数を宣言
- スレッドごとに頂点 1 つ（座標変換）と三角形 1 つ（インデックス展開）を出力

### 4. AS を省略する場合（`MeshShaderNoAS.hlsl`）

PSO に AS を含めず、CPU から直接 `DispatchMesh(メッシュレット数, インスタンス数, 1)` を呼びます。MS は `SV_GroupID` からメッシュレット番号とインスタンス番号を求めます。カリングは行われないので、すべての三角形が出力されます。

### 5. PSO の作成

メッシュシェーダーを含む PSO は `D3D12_GRAPHICS_PIPELINE_STATE_DESC` では作れないため、`ID3D12Device2::CreatePipelineState` に **パイプラインステートストリーム**（`D3D12_PIPELINE_STATE_STREAM_DESC`）を渡して作成します。入力レイアウトや頂点シェーダーは不要です。

## 統計表示について

GPU が `D3D12_FEATURE_D3D12_OPTIONS9::MeshShaderPipelineStatsSupported` に対応している場合、`D3D12_QUERY_TYPE_PIPELINE_STATISTICS1` クエリで MS が出力したプリミティブ数を取得し、タイトルバーに表示します。非対応の場合は総三角形数のみ表示します。

## 参考

- [Mesh Shader (DirectX-Specs)](https://microsoft.github.io/DirectX-Specs/d3d/MeshShader.html)
- [Coming to DirectX 12: Mesh Shaders and Amplification Shaders](https://devblogs.microsoft.com/directx/coming-to-directx-12-mesh-shaders-and-amplification-shaders-reinventing-the-geometry-pipeline/)
