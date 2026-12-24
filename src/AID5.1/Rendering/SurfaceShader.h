#pragma once

// Shared by the built-in shader and material shaders that include AIDSurface.hlsli.
inline constexpr char SurfaceShader[] = R"(
    cbuffer SurfaceConstants : register(b1)
    {
        float gMetallic;
        float gRoughness;
        float gNormalStrength;
        float gAmbientOcclusion;
        float3 gEmissiveColor;
        float gOpacity;
        float3 gEye;
        float gOpacityCutoff;
        uint gMapMask;
        uint gBlendMode;
        float gLayerOpacity;
        uint gIsLayer;
    };

    Texture2D gMetallicMap : register(t2);
    Texture2D gRoughnessMap : register(t3);
    Texture2D gNormalMap : register(t4);
    Texture2D gEmissiveMap : register(t5);
    Texture2D gAmbientOcclusionMap : register(t6);
    Texture2D gOpacityMap : register(t7);

    float3 ToLinear(float3 color)
    {
        return color <= 0.04045 ? color / 12.92 : pow((color + 0.055) / 1.055, 2.4);
    }

    float3 ToDisplay(float3 color)
    {
        color = max(0, color);
        return color <= 0.0031308 ? color * 12.92 : 1.055 * pow(color, 1.0 / 2.4) - 0.055;
    }

    float3 SurfaceNormal(float3 position, float3 vertexNormal, float2 uv)
    {
        float3 dx = ddx(position), dy = ddy(position);
        float3 face = cross(dx, dy);
        float3 n = dot(vertexNormal, vertexNormal) > 1e-10 ? normalize(vertexNormal) : normalize(face);
        if (!(gMapMask & 4) || gNormalStrength == 0) return n;

        float2 du = ddx(uv), dv = ddy(uv);
        float det = du.x * dv.y - du.y * dv.x;
        if (abs(det) < 1e-12) return n;
        float3 t = (dx * dv.y - dy * du.y) * sign(det);
        t = normalize(t - n * dot(t, n));
        float3 b = cross(n, t) * sign(det);
        // Normal maps are linear. Reconstruct Z so two-channel BC5 textures also work.
        float2 xy = gNormalMap.Sample(gSampler, uv).rg * 2 - 1;
        float z = sqrt(saturate(1 - dot(xy, xy)));
        return normalize(n * z + (t * xy.x + b * xy.y) * gNormalStrength);
    }

    float3 SurfaceLighting(float3 base, float3 position, float3 normal, float metal, float roughness, float ao)
    {
        float3 view = normalize(gEye - position);
        float3 reflected = reflect(-view, normal);
        float3 key = normalize(float3(-0.62, 0.86, -0.5));
        float3 fill = normalize(float3(0.55, 0.32, 0.76));
        float3 sky = lerp(float3(0.08, 0.11, 0.16), float3(0.32, 0.42, 0.54), saturate(normal.y * 0.5 + 0.5));
        float3 diffuse = sky * ao + saturate(dot(normal, key)) * float3(0.85, 0.76, 0.66)
            + saturate(dot(normal, fill)) * float3(0.15, 0.24, 0.36);

        // A studio environment gives polished surfaces a reflection even in an empty level.
        float width = lerp(360, 3, roughness * roughness);
        float highlight = pow(saturate(dot(reflected, key)), width);
        float softbox = pow(saturate(dot(reflected, fill)), width * 0.5);
        float horizon = smoothstep(-0.15 - roughness, 0.2 + roughness, reflected.y);
        float3 environment = lerp(float3(0.045, 0.055, 0.075), float3(0.58, 0.68, 0.82), horizon);
        float3 f0 = lerp(float3(0.04, 0.04, 0.04), base, metal);
        float3 fresnel = f0 + (1 - f0) * pow(1 - saturate(dot(normal, view)), 5);
        float3 reflection = environment * ao * (1 - 0.6 * roughness)
            + (highlight * 2.2 + softbox * 0.85) * (1 - 0.85 * roughness);
        return base * (1 - metal) * diffuse + fresnel * reflection;
    }

    float4 ShadeSurface(float4 surface, float2 uv, float3 position, float3 vertexNormal, float lighting)
    {
        float metal = gMetallic;
        float roughness = gRoughness;
        float ao = gAmbientOcclusion;
        float3 emission = gEmissiveColor;
        float alpha = surface.a * gOpacity;
        if (gMapMask & 1) metal *= gMetallicMap.Sample(gSampler, uv).r;
        if (gMapMask & 2) roughness *= gRoughnessMap.Sample(gSampler, uv).r;
        if (gMapMask & 8) emission *= ToLinear(gEmissiveMap.Sample(gSampler, uv).rgb);
        if (gMapMask & 16) ao *= gAmbientOcclusionMap.Sample(gSampler, uv).r;
        if (gMapMask & 32) alpha *= gOpacityMap.Sample(gSampler, uv).r;
        float3 normal = SurfaceNormal(position, vertexNormal, uv);
        float3 base = ToLinear(saturate(surface.rgb));
        float3 lit = SurfaceLighting(base, position, normal, metal, roughness, ao);
        if (gBlendMode == 1) {
            clip(alpha - gOpacityCutoff);
            alpha = 1;
        } else if (gBlendMode == 0 && !gIsLayer) alpha = 1;
        return float4(ToDisplay(lerp(base, lit, lighting) + emission), alpha * gLayerOpacity);
    }
)";
