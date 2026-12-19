// ピクセルシェーダー (ps_6_5): 簡単な平行光源ライティング
#include "Common.hlsli"

float4 main(VertexOut input) : SV_Target
{
    float3 n       = normalize(input.NormalWS);
    float3 l       = normalize(float3(0.4, 0.8, -0.5));
    float  diffuse = saturate(dot(n, l));
    float  sky     = 0.5 + 0.5 * n.y; // 上向きほど明るい簡易環境光
    float3 color   = input.Color * (0.15 + 0.15 * sky + 0.7 * diffuse);
    return float4(color, 1.0);
}
