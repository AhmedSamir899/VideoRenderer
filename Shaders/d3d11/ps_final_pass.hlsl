#include "../convert/dither.hlsl"
#include "../convert/lut3d.hlsl"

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
    float4 lutParams; // x = (N-1)/N, y = 0.5/N, z = enabled (>0.5), w = reserved
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

float4 main(PS_INPUT input) : SV_Target
{
    float4 pixel = tex.Sample(samp, input.Tex);
    if (lutParams.z > 0.5) {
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

    pixel.rgb = ApplyTPDFDither(pixel.rgb, r1, r2, QUANTIZATION);
    pixel.a = floor(pixel.a * QUANTIZATION + r1.r) / QUANTIZATION;

    return pixel;
};
