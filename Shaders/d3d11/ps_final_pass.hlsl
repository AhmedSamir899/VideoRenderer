#include "../convert/dither.hlsl"
#include "../convert/lut3d.hlsl"
#include "../resize/cas.hlsl"

#ifndef QUANTIZATION
    // 255 or 1023 (Maximum quantized integer value)
    #define QUANTIZATION 255
#endif

Texture2D tex : register(t0);
Texture2D texDither : register(t1);
Texture3D<float4> texLut3D : register(t2);
SamplerState samp : register(s0);
SamplerState sampDither : register(s1);
SamplerState sampLut3D : register(s2);

cbuffer PS_CONSTANTS : register(b0)
{
    float2 ditherCoordScale;
    float2 ditherOffset;
    float4 lutParams;    // x = (N-1)/N, y = 0.5/N, z = enabled (>0.5), w = reserved
    float4 effectParams; // x = grainStrength (0 = off), y = abSplitX (0 = off, (0,1) = divider), z = casSharpness (0 = off), w = reserved
    float4 texParams;    // xy = 1 / texSize, zw = reserved
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

float4 main(PS_INPUT input) : SV_Target
{
    float4 pixel = tex.Sample(samp, input.Tex);
    const bool showEnhanced = (effectParams.y <= 0.0) || (input.Tex.x >= effectParams.y);

    if (showEnhanced && effectParams.z > 0.0) {
        pixel.rgb = ApplyCAS(tex, samp, input.Tex, texParams.xy, effectParams.z);
    }

    if (showEnhanced && lutParams.z > 0.5) {
        pixel.rgb = Apply3DLut(texLut3D, sampLut3D, pixel.rgb, lutParams.x, lutParams.y);
    }

    float2 baseUv = input.Tex * ditherCoordScale + ditherOffset;

    float3 r1 = float3(
        texDither.Sample(sampDither, baseUv).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_G1).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_B1).r
    );
    float3 r2 = float3(
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_R2).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_G2).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_B2).r
    );

    // Optional subtle film grain on enhanced side (luminance-masked so pure black/white stay clean)
    // Sampled at decorrelated prime offsets so grain does not correlate with ApplyTPDFDither().
    if (showEnhanced && effectParams.x > 0.0) {
        float2 grainUv = baseUv + float2(7.0, 13.0) / 32.0;
        float3 g1 = float3(
            texDither.Sample(sampDither, grainUv).r,
            texDither.Sample(sampDither, grainUv + float2(11.0, 3.0) / 32.0).r,
            texDither.Sample(sampDither, grainUv + float2(17.0, 23.0) / 32.0).r
        );
        float3 g2 = float3(
            texDither.Sample(sampDither, grainUv + float2(29.0, 5.0) / 32.0).r,
            texDither.Sample(sampDither, grainUv + float2(3.0, 19.0) / 32.0).r,
            texDither.Sample(sampDither, grainUv + float2(13.0, 29.0) / 32.0).r
        );
        float luma = dot(pixel.rgb, float3(0.2126, 0.7152, 0.0722));
        float mask = smoothstep(0.02, 0.12, luma) * (1.0 - smoothstep(0.88, 0.98, luma));
        pixel.rgb = saturate(pixel.rgb + (g1 + g2 - 1.0) * effectParams.x * mask);
    }

    if (texParams.z > 0.5) { // dithering is enabled in the settings
        pixel.rgb = ApplyTPDFDither(pixel.rgb, r1, r2, QUANTIZATION);
        pixel.a = floor(pixel.a * QUANTIZATION + r1.r) / QUANTIZATION;
    }

    // 1 px divider line when split-screen A/B comparison is enabled
    if (effectParams.y > 0.0 && abs(input.Tex.x - effectParams.y) < 0.5 * texParams.x) {
        pixel.rgb = float3(1.0, 1.0, 1.0);
    }

    return pixel;
};
