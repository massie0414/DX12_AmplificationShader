#pragma once

#include <DirectXMath.h>
#include <cstdint>
#include <vector>

// メッシュシェーダーの1グループ（= 1メッシュレット）が出力できる上限。
// HLSL 側（Shaders/Common.hlsli）の MAX_VERTS / MAX_PRIMS と一致させること。
constexpr uint32_t kMeshletMaxVertices   = 64;
constexpr uint32_t kMeshletMaxPrimitives = 126;

struct Vertex
{
    DirectX::XMFLOAT3 position;
    DirectX::XMFLOAT3 normal;
};

// メッシュレット本体: 「どの頂点インデックス列」と「どの三角形列」を使うかの範囲情報。
struct Meshlet
{
    uint32_t vertCount;
    uint32_t vertOffset; // uniqueVertexIndices 内の開始位置
    uint32_t primCount;
    uint32_t primOffset; // primitiveIndices 内の開始位置
};

// 増幅シェーダーでのカリングに使う情報（メッシュのローカル空間）。
struct MeshletCullData
{
    DirectX::XMFLOAT4 boundingSphere; // xyz: 中心, w: 半径
    DirectX::XMFLOAT4 normalCone;     // xyz: 法線コーンの軸, w: カットオフ (sin(半頂角))。>=1 で無効
};

struct MeshletMesh
{
    std::vector<Vertex>          vertices;
    std::vector<Meshlet>         meshlets;
    std::vector<uint32_t>        uniqueVertexIndices; // メッシュレット内ローカル頂点 -> 全体頂点インデックス
    std::vector<uint32_t>        primitiveIndices;    // 10bit x 3 にパックしたローカル頂点インデックス
    std::vector<MeshletCullData> cullData;
    uint32_t                     triangleCount = 0;
};

// 任意のインデックス付き三角形リストを、上限を超えないように貪欲法でメッシュレットへ分割する。
MeshletMesh BuildMeshlets(const std::vector<Vertex>& vertices,
                          const std::vector<uint32_t>& indices,
                          uint32_t maxVertices   = kMeshletMaxVertices,
                          uint32_t maxPrimitives = kMeshletMaxPrimitives);

// デモ用のトーラスを生成してメッシュレット化する。
// 三角形を tile x tile の四角形パッチ順に並べるので、まとまりの良いメッシュレットになる。
MeshletMesh CreateTorusMeshlets(float majorRadius, float minorRadius,
                                uint32_t majorSegments, uint32_t minorSegments,
                                uint32_t tile);
