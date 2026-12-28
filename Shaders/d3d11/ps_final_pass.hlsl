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
    float4 effectParams; // x = grainStrength (0 = off), y = frameSeed (exact integer <= 2^23), z = casSharpness (0 = off), w = reserved
    float4 texParams;    // xy = 1 / texSize, z = ditherEnabled (>0.5), w = reserved
    float4 casClamp;     // xy = minUV, zw = maxUV (active video rect bounds inside texture)
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

uint pcgHash(uint x)
{
    x = x * 747796405u + 2891336453u;
    x = ((x >> ((x >> 28u) + 4u)) ^ x) * 277803737u;
    return (x >> 22u) ^ x;
}

float grainRand01(inout uint state)
{
    state = pcgHash(state);
    return (state & 0xFFFFFFu) * (1.0 / 16777216.0);
}

float4 main(PS_INPUT input) : SV_Target
{
    float4 pixel = tex.Sample(samp, input.Tex);
    if (effectParams.z > 0.0) {
        pixel.rgb = ApplyCASClamped(tex, samp, input.Tex, texParams.xy, casClamp, effectParams.z);
    }

    if (lutParams.z > 0.5) {
        pixel.rgb = Apply3DLut(texLut3D, sampLut3D, pixel.rgb, lutParams.x, lutParams.y);
    }

    // Optional non-tiling luma film grain (luminance-masked so pure black/white stay clean)
    if (effectParams.x > 0.0) {
        uint2 gp = uint2(max(input.Pos.xy, 0.0));
        uint gState = pcgHash(gp.x ^ pcgHash(gp.y ^ pcgHash(uint(effectParams.y))));
        float gY = grainRand01(gState) + grainRand01(gState) - 1.0;
        float luma = dot(pixel.rgb, float3(0.2126, 0.7152, 0.0722));
        float mask = smoothstep(0.02, 0.12, luma) * (1.0 - smoothstep(0.88, 0.98, luma));
        pixel.rgb = saturate(pixel.rgb + gY * effectParams.x * mask);
    }

    if (texParams.z > 0.5) { // dithering is enabled and needed (or float FX active)
        float2 baseUv = input.Tex * ditherCoordScale + ditherOffset;

        float3 r1 = float3(
            texDither.SampleLevel(sampDither, baseUv, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_G1, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_B1, 0).r
        );
        float3 r2 = float3(
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_R2, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_G2, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_B2, 0).r
        );

        pixel.rgb = ApplyTPDFDither(pixel.rgb, r1, r2, QUANTIZATION);
        pixel.a = saturate(floor(pixel.a * QUANTIZATION + r1.r) / QUANTIZATION);
    }

    return pixel;
};
