// 増幅シェーダー / メッシュシェーダー / ピクセルシェーダーで共有する定義。
#ifndef COMMON_HLSLI
#define COMMON_HLSLI

#define AS_GROUP_SIZE 32   // 増幅シェーダー 1 グループが判定するメッシュレット数
#define MS_GROUP_SIZE 128  // メッシュシェーダーのスレッド数
#define MAX_VERTS     64   // 1 メッシュレットの最大頂点数 (C++ 側 kMeshletMaxVertices と一致)
#define MAX_PRIMS     126  // 1 メッシュレットの最大三角形数 (C++ 側 kMeshletMaxPrimitives と一致)

#define FLAG_FRUSTUM_CULL  0x1
#define FLAG_CONE_CULL     0x2
#define FLAG_MESHLET_COLOR 0x4

struct Vertex
{
    float3 Position;
    float3 Normal;
};

struct Meshlet
{
    uint VertCount;
    uint VertOffset;
    uint PrimCount;
    uint PrimOffset;
};

struct CullData
{
    float4 BoundingSphere; // xyz: 中心, w: 半径
    float4 NormalCone;     // xyz: 軸, w: カットオフ
};

cbuffer SceneConstants : register(b0)
{
    float4x4 ViewProj;
    float4   Planes[6];       // カリング用視錐台 (ワールド空間, 内向き法線)
    float3   CullCameraPos;   // カリング用カメラ位置 (L キーで固定できる)
    float    Time;
    float3   CameraPos;
    uint     MeshletCount;    // 1 インスタンスあたりのメッシュレット数
    uint     GridSize;        // インスタンスを GridSize^3 の格子に並べる
    uint     InstanceCount;
    uint     Flags;
    uint     _Pad;
};

StructuredBuffer<Vertex>   Vertices            : register(t0);
StructuredBuffer<Meshlet>  Meshlets            : register(t1);
StructuredBuffer<uint>     UniqueVertexIndices : register(t2);
StructuredBuffer<uint>     PrimitiveIndices    : register(t3);
StructuredBuffer<CullData> MeshletCullData     : register(t4);

// 増幅シェーダー -> メッシュシェーダーへ渡すペイロード
struct Payload
{
    uint MeshletIndices[AS_GROUP_SIZE];
    uint InstanceIndex;
};

struct VertexOut
{
    float4 PositionHS : SV_Position;
    float3 NormalWS   : NORMAL;
    float3 Color      : COLOR0;
};

struct InstanceTransform
{
    float3x3 Rotation;
    float3   Translation;
};

float3x3 AxisAngle(float3 a, float angle)
{
    float s = sin(angle);
    float c = cos(angle);
    float t = 1.0 - c;
    return float3x3(
        t * a.x * a.x + c,       t * a.x * a.y - s * a.z, t * a.x * a.z + s * a.y,
        t * a.x * a.y + s * a.z, t * a.y * a.y + c,       t * a.y * a.z - s * a.x,
        t * a.x * a.z - s * a.y, t * a.y * a.z + s * a.x, t * a.z * a.z + c);
}

// インスタンス番号から格子上の位置と回転を求める（CPU からインスタンスバッファを送らずに済ませる）。
InstanceTransform GetInstanceTransform(uint instance)
{
    const float kSpacing = 3.0;
    uint  n = GridSize;
    uint3 c = uint3(instance % n, (instance / n) % n, instance / (n * n));

    InstanceTransform xf;
    xf.Translation = (float3(c) - (float(n) - 1.0) * 0.5) * kSpacing;

    float  f     = float(instance);
    float3 axis  = normalize(float3(sin(f * 1.7) + 0.2, cos(f * 0.9) + 0.3, sin(f * 2.3 + 1.0)));
    float  speed = 0.3 + frac(f * 0.618) * 0.7;
    xf.Rotation  = AxisAngle(axis, Time * speed + f);
    return xf;
}

uint3 UnpackPrimitive(uint packed)
{
    return uint3(packed & 0x3FF, (packed >> 10) & 0x3FF, (packed >> 20) & 0x3FF);
}

float3 HashColor(uint x)
{
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return float3(x & 0xFF, (x >> 8) & 0xFF, (x >> 16) & 0xFF) / 255.0 * 0.75 + 0.25;
}

VertexOut GetVertexAttributes(uint meshletIndex, InstanceTransform xf, uint instance, uint vertexIndex)
{
    Vertex v = Vertices[vertexIndex];
    float3 positionWS = mul(xf.Rotation, v.Position) + xf.Translation;

    VertexOut o;
    o.PositionHS = mul(float4(positionWS, 1.0), ViewProj);
    o.NormalWS   = mul(xf.Rotation, v.Normal);
    o.Color      = (Flags & FLAG_MESHLET_COLOR) ? HashColor(meshletIndex + instance * 7919) : float3(0.80, 0.82, 0.88);
    return o;
}

#endif // COMMON_HLSLI
