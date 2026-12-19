// メッシュシェーダー (Mesh Shader, ms_6_5) - 増幅シェーダーあり版
//
// 1 グループ = 1 メッシュレット。増幅シェーダーが選んだメッシュレット番号をペイロードから受け取り、
// 頂点と三角形 (インデックス) を出力する。
#include "Common.hlsli"

[outputtopology("triangle")]
[numthreads(MS_GROUP_SIZE, 1, 1)]
void main(
    uint gtid : SV_GroupThreadID,
    uint gid  : SV_GroupID,
    in payload Payload payload,
    out indices  uint3     tris[MAX_PRIMS],
    out vertices VertexOut verts[MAX_VERTS])
{
    uint    meshletIndex = payload.MeshletIndices[gid];
    uint    instance     = payload.InstanceIndex;
    Meshlet m            = Meshlets[meshletIndex];

    SetMeshOutputCounts(m.VertCount, m.PrimCount);

    if (gtid < m.PrimCount)
    {
        tris[gtid] = UnpackPrimitive(PrimitiveIndices[m.PrimOffset + gtid]);
    }

    if (gtid < m.VertCount)
    {
        InstanceTransform xf = GetInstanceTransform(instance);
        uint vertexIndex = UniqueVertexIndices[m.VertOffset + gtid];
        verts[gtid] = GetVertexAttributes(meshletIndex, xf, instance, vertexIndex);
    }
}
