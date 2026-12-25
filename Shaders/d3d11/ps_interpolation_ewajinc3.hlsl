// True Bessel EWA Jinc3 (libplacebo ewa_lanczos / ewa_lanczossharp).
// Uses a precomputed 512x1 R32_FLOAT weight LUT bound at t1 (zero runtime Bessel cost).
#include "../resize/anti_ringing.hlsl"

Texture2D tex : register(t0);
Texture2D<float> jincLut : register(t1);
SamplerState samp : register(s0);
SamplerState sampLut : register(s1);

cbuffer PS_CONSTANTS : register(b0)
{
    float2 wh;
    float2 dxdy;
    float2 scale;
    float  arStrength;
    float  scaleSpace;
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

static const float JINC_ZERO3    = 3.2383154841662362;
static const float JINC_ZERO3_SQ = JINC_ZERO3 * JINC_ZERO3;
static const float LUT_SIZE      = 512.0;

#pragma warning(disable: 3595) // gradient instruction in dynamic branch

float4 main(PS_INPUT input) : SV_Target
{
    float2 pc = input.Tex * wh;
    float2 tc = floor(pc - 0.5) + 0.5;
    float2 f  = pc - tc;

    const bool useScaleSpace = (scaleSpace > 0.5);
    const float invMaxR = 1.0 / JINC_ZERO3;

    float3 sum = 0.0;
    float  wsum = 0.0;
    float3 lo = 1e6;
    float3 hi = -1e6;

    [loop]
    for (int y = -3; y <= 4; y++) {
        [loop]
        for (int x = -3; x <= 4; x++) {
            float2 off = float2(x, y) - f;
            float r2 = dot(off, off);
            if (r2 < JINC_ZERO3_SQ) {
                float u = sqrt(r2) * invMaxR;
                float lutU = (u * (LUT_SIZE - 1.0) + 0.5) / LUT_SIZE;
                float w = jincLut.SampleLevel(sampLut, float2(lutU, 0.5), 0);

                float3 c = tex.SampleLevel(samp, (tc + float2(x, y)) * dxdy, 0).rgb;
                if (useScaleSpace) {
                    c = ToScaleSpace(c, scaleSpace);
                }
                sum += w * c;
                wsum += w;

                if (x >= 0 && x <= 1 && y >= 0 && y <= 1) {
                    lo = min(lo, c);
                    hi = max(hi, c);
                }
            }
        }
    }

    float3 color = (abs(wsum) > 1e-6) ? (sum / wsum) : sum;
    color = ApplyAntiRinging(float4(color, 1.0), float4(lo, 1.0), float4(hi, 1.0), arStrength).rgb;
    if (useScaleSpace) {
        color = FromScaleSpace(color, scaleSpace);
    }
    return float4(color, 1.0);
}
