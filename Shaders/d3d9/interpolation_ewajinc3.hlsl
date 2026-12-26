// EWA Jinc3 for Direct3D 9. Same kernel as ps_interpolation_ewajinc3.hlsl,
// the 512x1 weight table (R32F) is bound at s1 and read with point sampling.
#include "../resize/anti_ringing.hlsl"

sampler s0 : register(s0);
sampler sLut : register(s1);
float2 dxdy : register(c0);
float4 scaleParams : register(c1); // xy = scale, z = arStrength, w = scaleSpace

#define JINC_ZERO3 3.2383154841662362
#define LUT_SIZE   512.0

float Weight(float u)
{
    float p = saturate(u) * (LUT_SIZE - 1.0);
    float i = floor(p);
    float a = tex2Dlod(sLut, float4((i + 0.5) / LUT_SIZE, 0.5, 0, 0)).r;
    float b = tex2Dlod(sLut, float4((i + 1.5) / LUT_SIZE, 0.5, 0, 0)).r;
    return lerp(a, b, p - i);
}

float4 main(float2 tex : TEXCOORD0) : COLOR
{
    float2 pos = floor(tex);
    float2 f = tex - pos;
    float scaleSpace = scaleParams.w;

    float3 sum = 0.0;
    float  wsum = 0.0;
    float3 lo = 1e6;
    float3 hi = -1e6;

    [loop]
    for (int y = -3; y <= 4; y++) {
        [loop]
        for (int x = -3; x <= 4; x++) {
            float2 off = float2(x, y) - f;
            float r = length(off);
            if (r < JINC_ZERO3) {
                float w = Weight(r / JINC_ZERO3);
                float3 c = tex2Dlod(s0, float4((pos + float2(x, y) + 0.5) * dxdy, 0, 0)).rgb;
                c = ToScaleSpace(c, scaleSpace);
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
    color = ApplyAntiRinging(float4(color, 1.0), float4(lo, 1.0), float4(hi, 1.0), scaleParams.z).rgb;
    color = FromScaleSpace(color, scaleSpace);
    return float4(color, 1.0);
}
