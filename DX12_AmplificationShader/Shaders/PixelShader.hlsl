// ピクセルシェーダー (ps_6_5)
// リニア空間でライティング (キーライト + 半球環境光 + スペキュラー + リム) し、
// 距離フォグで背景色に溶け込ませてから sRGB (ガンマ 2.2) に変換して出力する。
#include "Common.hlsli"

// main.cpp のクリアカラーと同じ値 (sRGB)
static const float3 kBackgroundSrgb = float3(0.035, 0.045, 0.070);

float4 main(VertexOut input) : SV_Target
{
    float3 n = normalize(input.NormalWS);
    float3 v = normalize(CameraPos - input.PositionWS);

    // キーライト (やや暖色)
    const float3 lightDir   = normalize(float3(0.45, 0.80, -0.40));
    const float3 lightColor = float3(1.00, 0.95, 0.88) * 2.2;
    float  ndl     = saturate(dot(n, lightDir));

    // 半球環境光 (上: 寒色の空, 下: 暗い地面の照り返し)
    float3 ambient = lerp(float3(0.025, 0.022, 0.030), float3(0.10, 0.12, 0.16), n.y * 0.5 + 0.5);

    // Blinn-Phong スペキュラー + フレネル寄りのリムライト
    float3 h       = normalize(lightDir + v);
    float  spec    = pow(saturate(dot(n, h)), 48.0) * ndl;
    float  fresnel = pow(1.0 - saturate(dot(n, v)), 4.0);

    float3 albedo = input.Color;
    float3 color  = albedo * (lightColor * ndl + ambient)
                  + lightColor * spec * 0.12
                  + float3(0.35, 0.45, 0.65) * fresnel * 0.20;

    // 簡易トーンマッピング (Reinhard) → sRGB
    color = color / (1.0 + color);
    color = pow(color, 1.0 / 2.2);

    // 距離フォグ: 奥のトーラスを背景になじませて奥行きを出す
    float dist = length(CameraPos - input.PositionWS);
    float fog  = saturate((dist - 25.0) / 110.0);
    color = lerp(color, kBackgroundSrgb, fog * fog);

    return float4(color, 1.0);
}
