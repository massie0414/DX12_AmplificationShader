// メッシュシェーダー (Mesh Shader, ms_6_5) - 増幅シェーダーなし版
//
// 増幅シェーダーは省略可能。その場合は CPU から直接
//   DispatchMesh(MeshletCount, InstanceCount, 1)
// を呼び、SV_GroupID からメッシュレット番号とインスタンス番号を得る。カリングは行われない。
#include "Common.hlsli"

[outputtopology("triangle")]
[numthreads(MS_GROUP_SIZE, 1, 1)]
void main(
    uint  gtid : SV_GroupThreadID,
    uint3 gid  : SV_GroupID,
    out indices  uint3     tris[MAX_PRIMS],
    out vertices VertexOut verts[MAX_VERTS])
{
    uint    meshletIndex = gid.x;
    uint    instance     = gid.y;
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
