// 増幅シェーダー (Amplification Shader, as_6_5)
//
// 1 スレッド = 1 メッシュレットを担当し、視錐台カリングと法線コーン (背面) カリングで
// 「描画するメッシュレット」だけを選び出してペイロードに詰め、DispatchMesh でメッシュシェーダーを起動する。
//
// ディスパッチ: DispatchMesh(ceil(MeshletCount / AS_GROUP_SIZE), InstanceCount, 1)
#include "Common.hlsli"

groupshared Payload s_Payload;
groupshared uint    s_VisibleCount;

bool IsMeshletVisible(uint meshletIndex, InstanceTransform xf)
{
    CullData cd     = MeshletCullData[meshletIndex];
    float3   center = mul(xf.Rotation, cd.BoundingSphere.xyz) + xf.Translation;
    float    radius = cd.BoundingSphere.w;

    // 視錐台カリング: どれか 1 平面の完全に外側なら不可視
    if (Flags & FLAG_FRUSTUM_CULL)
    {
        [unroll]
        for (uint i = 0; i < 6; ++i)
        {
            if (dot(Planes[i].xyz, center) + Planes[i].w < -radius)
            {
                return false;
            }
        }
    }

    // 法線コーンカリング: メッシュレット内の全三角形がカメラに背を向けていれば不可視
    if (Flags & FLAG_CONE_CULL)
    {
        float3 axis   = mul(xf.Rotation, cd.NormalCone.xyz);
        float  cutoff = cd.NormalCone.w;
        float3 view   = center - CullCameraPos;
        if (dot(view, axis) >= cutoff * length(view) + radius)
        {
            return false;
        }
    }

    return true;
}

[numthreads(AS_GROUP_SIZE, 1, 1)]
void main(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    if (gtid == 0)
    {
        s_VisibleCount          = 0;
        s_Payload.InstanceIndex = gid.y;
    }
    GroupMemoryBarrierWithGroupSync();

    uint meshletIndex = gid.x * AS_GROUP_SIZE + gtid;
    if (meshletIndex < MeshletCount)
    {
        InstanceTransform xf = GetInstanceTransform(gid.y);
        if (IsMeshletVisible(meshletIndex, xf))
        {
            uint slot;
            InterlockedAdd(s_VisibleCount, 1, slot);
            s_Payload.MeshletIndices[slot] = meshletIndex;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // 可視メッシュレットの数だけメッシュシェーダーのグループを起動する (0 なら何も描かない)。
    DispatchMesh(s_VisibleCount, 1, 1, s_Payload);
}
