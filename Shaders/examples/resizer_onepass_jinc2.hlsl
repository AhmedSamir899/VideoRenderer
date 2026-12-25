// jinc 2
#include "../resize/anti_ringing.hlsl"

sampler s0          : register(s0); // input texture
float2 dxdy         : register(c0);
float4 scaleParams  : register(c1); // xy = scale, z = arStrength, w = scaleSpace

#define JINC2_WINDOW_SINC 0.416
#define JINC2_SINC        0.985

static const float pi = acos(-1);
static const float wa = JINC2_WINDOW_SINC * pi;
static const float wb = JINC2_SINC * pi;

#define min4(a, b, c, d) min(min(min(a, b), c), d)
#define max4(a, b, c, d) max(max(max(a, b), c), d)

// Calculates the distance between two points
float d(float2 pt1, float2 pt2)
{
    float2 v = pt2 - pt1;
    return sqrt(dot(v, v));
}

float4 resampler(float4 x)
{
    return (x == float4(0, 0, 0, 0))
        ? float4(wa * wb, wa * wb, wa * wb, wa * wb)
        : sin(x * wa) * sin(x * wb) / (x * x);
}

float4 main(float2 tex : TEXCOORD0) : COLOR
{
    float2 dx = float2(1, 0);
    float2 dy = float2(0, 1);

    float2 pc = tex+0.5;
    float2 tc = floor(tex) + 0.5;

    float4x4 weights = {
        resampler(float4(d(pc, tc - dx - dy  ), d(pc, tc - dy  ), d(pc, tc + dx - dy  ), d(pc, tc + 2*dx - dy  ))),
        resampler(float4(d(pc, tc - dx       ), d(pc, tc       ), d(pc, tc + dx       ), d(pc, tc + 2*dx       ))),
        resampler(float4(d(pc, tc - dx + dy  ), d(pc, tc + dy  ), d(pc, tc + dx + dy  ), d(pc, tc + 2*dx + dy  ))),
        resampler(float4(d(pc, tc - dx + 2*dy), d(pc, tc + 2*dy), d(pc, tc + dx + 2*dy), d(pc, tc + 2*dx + 2*dy)))
    };

    dx *= dxdy;
    dy *= dxdy;
    tc *= dxdy;

    // Accumulate row-by-row so DX9 ps_3_0 stays well within its 32 temp register limit.
    const bool useScaleSpace = (scaleParams.w > 0.5);
    float3 c0, c1, c2, c3;

    c0 = tex2D(s0, tc - dx   - dy).rgb;
    c1 = tex2D(s0, tc        - dy).rgb;
    c2 = tex2D(s0, tc + dx   - dy).rgb;
    c3 = tex2D(s0, tc + 2*dx - dy).rgb;
    if (useScaleSpace) { c0 = ToScaleSpace(c0, scaleParams.w); c1 = ToScaleSpace(c1, scaleParams.w); c2 = ToScaleSpace(c2, scaleParams.w); c3 = ToScaleSpace(c3, scaleParams.w); }
    float3 color = mul(weights[0], float4x3(c0, c1, c2, c3));

    c0 = tex2D(s0, tc - dx  ).rgb;
    c1 = tex2D(s0, tc       ).rgb;
    c2 = tex2D(s0, tc + dx  ).rgb;
    c3 = tex2D(s0, tc + 2*dx).rgb;
    if (useScaleSpace) { c0 = ToScaleSpace(c0, scaleParams.w); c1 = ToScaleSpace(c1, scaleParams.w); c2 = ToScaleSpace(c2, scaleParams.w); c3 = ToScaleSpace(c3, scaleParams.w); }
    float3 min_sample = min(c1, c2);
    float3 max_sample = max(c1, c2);
    color += mul(weights[1], float4x3(c0, c1, c2, c3));

    c0 = tex2D(s0, tc - dx   + dy).rgb;
    c1 = tex2D(s0, tc        + dy).rgb;
    c2 = tex2D(s0, tc + dx   + dy).rgb;
    c3 = tex2D(s0, tc + 2*dx + dy).rgb;
    if (useScaleSpace) { c0 = ToScaleSpace(c0, scaleParams.w); c1 = ToScaleSpace(c1, scaleParams.w); c2 = ToScaleSpace(c2, scaleParams.w); c3 = ToScaleSpace(c3, scaleParams.w); }
    min_sample = min(min_sample, min(c1, c2));
    max_sample = max(max_sample, max(c1, c2));
    color += mul(weights[2], float4x3(c0, c1, c2, c3));

    c0 = tex2D(s0, tc - dx   + 2*dy).rgb;
    c1 = tex2D(s0, tc        + 2*dy).rgb;
    c2 = tex2D(s0, tc + dx   + 2*dy).rgb;
    c3 = tex2D(s0, tc + 2*dx + 2*dy).rgb;
    if (useScaleSpace) { c0 = ToScaleSpace(c0, scaleParams.w); c1 = ToScaleSpace(c1, scaleParams.w); c2 = ToScaleSpace(c2, scaleParams.w); c3 = ToScaleSpace(c3, scaleParams.w); }
    color += mul(weights[3], float4x3(c0, c1, c2, c3));

    color /= dot(mul(weights, float4(1, 1, 1, 1)), 1);
    color = ApplyAntiRinging(float4(color, 1), float4(min_sample, 1), float4(max_sample, 1), scaleParams.z).rgb;

    if (useScaleSpace) {
        color = FromScaleSpace(color, scaleParams.w);
    }

    return float4(color, 1);
}
