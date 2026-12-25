#include "../convert/dither.hlsl"

#ifndef QUANTIZATION
    // 255 or 1023 (Maximum quantized integer value)
    #define QUANTIZATION 255
#endif

Texture2D tex : register(t0);
Texture2D texDither : register(t1);
SamplerState samp : register(s0);
SamplerState sampDither : register(s1);

cbuffer PS_CONSTANTS : register(b0)
{
    float2 ditherCoordScale;
    float2 ditherOffset;
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

float4 main(PS_INPUT input) : SV_Target
{
    float4 pixel = tex.Sample(samp, input.Tex);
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

    pixel.rgb = ApplyTPDFDither(pixel.rgb, r1, r2, QUANTIZATION);
    pixel.a = floor(pixel.a * QUANTIZATION + r1.r) / QUANTIZATION;

    return pixel;
};
