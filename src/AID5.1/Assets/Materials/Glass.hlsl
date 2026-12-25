cbuffer ObjectConstants : register(b0)
{
    float4x4 gWorldViewProj;
    float4x4 gWorld;
    float4 gObjectColor;
    float gLighting;
    float gUvScale;
    float gUseVertexColor;
    float4 gTint;
    float RimWidth = 0.15;
};

Texture2D gTexture : register(t0);
SamplerState gSampler : register(s0);
#include "AIDSurface.hlsli"

struct Surface
{
    float4 position : SV_Position;
    float4 color : COLOR;
    float2 uv : TEXCOORD;
    float3 worldPosition : TEXCOORD1;
};

Surface VS(float3 position : POSITION, float4 color : COLOR, float2 uv : TEXCOORD)
{
    Surface output;
    output.position = mul(float4(position, 1), gWorldViewProj);
    output.worldPosition = mul(float4(position, 1), gWorld).xyz;
    output.color = lerp(1.0f, color, gUseVertexColor) * gObjectColor * gTint;
    output.uv = uv * gUvScale;
    return output;
}

float4 PS(Surface input) : SV_Target
{
    // Keep the original unlit glass and its rim until a surface lighting input is set.
    bool lit = gMetallic > 0 || gRoughness != 0.5 || gAmbientOcclusion != 1 || (gMapMask & 23) != 0;
    float4 surface = ShadeSurface(gTexture.Sample(gSampler, input.uv) * input.color,
        input.uv, input.worldPosition, 0, lit ? gLighting : 0);
    float2 edge = abs(frac(input.uv) - 0.5) * 2;
    float rim = smoothstep(1.0 - clamp(RimWidth, 0.01, 1.0), 1.0, max(edge.x, edge.y));
    surface.rgb += rim * gLighting;
    return surface;
}
