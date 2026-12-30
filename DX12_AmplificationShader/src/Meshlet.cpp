#include "Meshlet.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>

using namespace DirectX;

namespace
{
    XMVECTOR LoadPos(const std::vector<Vertex>& v, uint32_t i) { return XMLoadFloat3(&v[i].position); }

    // メッシュレットごとのバウンディングスフィアと法線コーンを計算する。
    MeshletCullData ComputeCullData(const MeshletMesh& mesh, const Meshlet& m)
    {
        // --- バウンディングスフィア（重心中心 + 最大距離） ---
        XMVECTOR center = XMVectorZero();
        for (uint32_t i = 0; i < m.vertCount; ++i)
        {
            center = XMVectorAdd(center, LoadPos(mesh.vertices, mesh.uniqueVertexIndices[m.vertOffset + i]));
        }
        center = XMVectorScale(center, 1.0f / static_cast<float>(m.vertCount));

        float radius = 0.0f;
        for (uint32_t i = 0; i < m.vertCount; ++i)
        {
            XMVECTOR p = LoadPos(mesh.vertices, mesh.uniqueVertexIndices[m.vertOffset + i]);
            radius = std::max(radius, XMVectorGetX(XMVector3Length(XMVectorSubtract(p, center))));
        }

        // --- 法線コーン（三角形の面法線がすべて収まる円錐） ---
        std::vector<XMVECTOR> normals;
        normals.reserve(m.primCount);
        XMVECTOR axis = XMVectorZero();
        for (uint32_t i = 0; i < m.primCount; ++i)
        {
            uint32_t packed = mesh.primitiveIndices[m.primOffset + i];
            uint32_t l0 = packed & 0x3FF, l1 = (packed >> 10) & 0x3FF, l2 = (packed >> 20) & 0x3FF;
            XMVECTOR p0 = LoadPos(mesh.vertices, mesh.uniqueVertexIndices[m.vertOffset + l0]);
            XMVECTOR p1 = LoadPos(mesh.vertices, mesh.uniqueVertexIndices[m.vertOffset + l1]);
            XMVECTOR p2 = LoadPos(mesh.vertices, mesh.uniqueVertexIndices[m.vertOffset + l2]);
            XMVECTOR n  = XMVector3Cross(XMVectorSubtract(p1, p0), XMVectorSubtract(p2, p0));
            if (XMVectorGetX(XMVector3LengthSq(n)) < 1e-20f) continue; // 縮退三角形は無視
            n = XMVector3Normalize(n);
            normals.push_back(n);
            axis = XMVectorAdd(axis, n);
        }

        MeshletCullData cd{};
        XMStoreFloat4(&cd.boundingSphere, XMVectorSetW(center, radius));

        float axisLen = XMVectorGetX(XMVector3Length(axis));
        if (normals.empty() || axisLen < 1e-6f)
        {
            cd.normalCone = XMFLOAT4(0, 0, 0, 2.0f); // コーンカリング無効
            return cd;
        }
        axis = XMVectorScale(axis, 1.0f / axisLen);

        float minDot = 1.0f;
        for (const XMVECTOR& n : normals)
        {
            minDot = std::min(minDot, XMVectorGetX(XMVector3Dot(axis, n)));
        }

        XMFLOAT3 a;
        XMStoreFloat3(&a, axis);
        // 半頂角が 90 度以上ならどの方向から見ても表面が見えうるので無効化する。
        float cutoff = (minDot <= 0.0f) ? 2.0f : std::sqrt(1.0f - minDot * minDot);
        cd.normalCone = XMFLOAT4(a.x, a.y, a.z, cutoff);
        return cd;
    }
}

MeshletMesh BuildMeshlets(const std::vector<Vertex>& vertices,
                          const std::vector<uint32_t>& indices,
                          uint32_t maxVertices, uint32_t maxPrimitives)
{
    MeshletMesh mesh;
    mesh.vertices      = vertices;
    mesh.triangleCount = static_cast<uint32_t>(indices.size() / 3);

    constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> localIndex(vertices.size(), kInvalid); // 全体頂点 -> 現メッシュレット内ローカル番号

    Meshlet current{ 0, 0, 0, 0 };

    auto flush = [&]()
    {
        if (current.primCount == 0) return;
        // 次のメッシュレットのためにローカル番号をリセット
        for (uint32_t i = 0; i < current.vertCount; ++i)
        {
            localIndex[mesh.uniqueVertexIndices[current.vertOffset + i]] = kInvalid;
        }
        mesh.meshlets.push_back(current);
        current = Meshlet{ 0, static_cast<uint32_t>(mesh.uniqueVertexIndices.size()),
                           0, static_cast<uint32_t>(mesh.primitiveIndices.size()) };
    };

    for (size_t t = 0; t + 2 < indices.size(); t += 3)
    {
        const uint32_t tri[3] = { indices[t], indices[t + 1], indices[t + 2] };

        uint32_t newVerts = 0;
        for (int k = 0; k < 3; ++k)
        {
            bool dup = false;
            for (int j = 0; j < k; ++j) dup |= (tri[j] == tri[k]);
            if (!dup && localIndex[tri[k]] == kInvalid) ++newVerts;
        }

        // 入りきらなければ現在のメッシュレットを確定して新しく始める
        if (current.vertCount + newVerts > maxVertices || current.primCount + 1 > maxPrimitives)
        {
            flush();
        }

        uint32_t local[3];
        for (int k = 0; k < 3; ++k)
        {
            if (localIndex[tri[k]] == kInvalid)
            {
                localIndex[tri[k]] = current.vertCount++;
                mesh.uniqueVertexIndices.push_back(tri[k]);
            }
            local[k] = localIndex[tri[k]];
        }
        mesh.primitiveIndices.push_back(local[0] | (local[1] << 10) | (local[2] << 20));
        ++current.primCount;
    }
    flush();

    mesh.cullData.reserve(mesh.meshlets.size());
    for (const Meshlet& m : mesh.meshlets)
    {
        mesh.cullData.push_back(ComputeCullData(mesh, m));
    }
    return mesh;
}

MeshletMesh CreateSphereMeshlets(float radius, uint32_t faceSegments, uint32_t tile)
{
    // 立方体の各面を faceSegments x faceSegments の格子に分け、球面へ投影する (キューブスフィア)。
    // 緯度経度分割と違い、極に細長い三角形や縮退三角形ができない。
    std::vector<Vertex> vertices;
    std::map<std::array<uint32_t, 3>, uint32_t> vertexMap; // 立方体表面の格子点 -> 頂点番号

    // 隣り合う面の境界の頂点は共有し、面の継ぎ目に隙間ができないようにする。
    auto getVertex = [&](const std::array<uint32_t, 3>& grid)
    {
        auto [it, inserted] = vertexMap.try_emplace(grid, static_cast<uint32_t>(vertices.size()));
        if (inserted)
        {
            // tan で等角度に割り振り、三角形の大きさをそろえる
            auto coord = [&](uint32_t g)
            {
                return std::tan(XM_PIDIV4 * (2.0f * static_cast<float>(g) / static_cast<float>(faceSegments) - 1.0f));
            };
            XMVECTOR n = XMVector3Normalize(XMVectorSet(coord(grid[0]), coord(grid[1]), coord(grid[2]), 0.0f));
            Vertex v;
            XMStoreFloat3(&v.normal, n);
            XMStoreFloat3(&v.position, XMVectorScale(n, radius));
            vertices.push_back(v);
        }
        return it->second;
    };

    // 左手座標系 + 時計回りが表 (D3D 既定) になるよう、
    // cross(p1 - p0, p2 - p0) が外向き法線と同じ向きになる順で三角形を並べる。
    std::vector<uint32_t> indices;
    auto addTri = [&](uint32_t a, uint32_t b, uint32_t c)
    {
        XMVECTOR p0 = XMLoadFloat3(&vertices[a].position);
        XMVECTOR p1 = XMLoadFloat3(&vertices[b].position);
        XMVECTOR p2 = XMLoadFloat3(&vertices[c].position);
        XMVECTOR fn = XMVector3Cross(XMVectorSubtract(p1, p0), XMVectorSubtract(p2, p0));
        XMVECTOR vn = XMVectorAdd(XMVectorAdd(XMLoadFloat3(&vertices[a].normal),
                                              XMLoadFloat3(&vertices[b].normal)),
                                  XMLoadFloat3(&vertices[c].normal));
        if (XMVectorGetX(XMVector3Dot(fn, vn)) < 0.0f) std::swap(b, c);
        indices.push_back(a);
        indices.push_back(b);
        indices.push_back(c);
    };

    // tile x tile の四角形パッチごとに三角形を並べる。
    // tile = 7 なら 8x8 = 64 頂点 / 98 三角形で、ちょうど 1 メッシュレットに収まる。
    for (uint32_t face = 0; face < 6; ++face)
    {
        const uint32_t axis = face / 2;                            // 面に垂直な軸 (0: X, 1: Y, 2: Z)
        const uint32_t side = (face % 2 == 0) ? 0 : faceSegments; // 負側 / 正側の面
        auto idx = [&](uint32_t i, uint32_t j)
        {
            std::array<uint32_t, 3> grid{};
            grid[axis]           = side;
            grid[(axis + 1) % 3] = i;
            grid[(axis + 2) % 3] = j;
            return getVertex(grid);
        };

        for (uint32_t ti = 0; ti < faceSegments; ti += tile)
        {
            for (uint32_t tj = 0; tj < faceSegments; tj += tile)
            {
                for (uint32_t i = ti; i < std::min(ti + tile, faceSegments); ++i)
                {
                    for (uint32_t j = tj; j < std::min(tj + tile, faceSegments); ++j)
                    {
                        uint32_t a = idx(i, j), b = idx(i + 1, j), c = idx(i + 1, j + 1), d = idx(i, j + 1);
                        addTri(a, b, c);
                        addTri(a, c, d);
                    }
                }
            }
        }
    }

    return BuildMeshlets(vertices, indices);
}
