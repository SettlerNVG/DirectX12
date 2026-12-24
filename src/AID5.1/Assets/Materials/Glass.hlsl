cbuffer ObjectConstants : register(b0)
{
    float4x4 gWorldViewProj;
    float4x4 gWorld;
    float4 gObjectColor;
    float gLighting;
    float gUvScale;
    float4 gTint;
    float RimWidth = 0.15;
};

Texture2D gTexture : register(t0);
SamplerState gSampler : register(s0);

struct Surface
{
    float4 position : SV_Position;
    float4 color : COLOR;
    float2 uv : TEXCOORD;
};

Surface VS(float3 position : POSITION, float4 color : COLOR, float2 uv : TEXCOORD)
{
    Surface output;
    output.position = mul(float4(position, 1), gWorldViewProj);
    output.color = color * gObjectColor * gTint;
    output.uv = uv * gUvScale;
    return output;
}

float4 PS(Surface input) : SV_Target
{
    float4 surface = gTexture.Sample(gSampler, input.uv) * input.color;
    float2 edge = abs(frac(input.uv) - 0.5) * 2;
    float rim = smoothstep(1.0 - clamp(RimWidth, 0.01, 1.0), 1.0, max(edge.x, edge.y));
    surface.rgb += rim * gLighting;
    return surface;
}
