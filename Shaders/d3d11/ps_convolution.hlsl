#ifndef AXIS
    #define AXIS 0
#endif

#include "../resize/convolution_filters.hlsl"
#include "../resize/anti_ringing.hlsl"

Texture2D tex : register(t0);
SamplerState samp : register(s0);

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

static const float support = filter_support * scale[AXIS];
static const float ss = 1.0 / scale[AXIS];

#pragma warning(disable: 3595) // disable warning X3595: gradient instruction used in a loop with varying iteration; partial derivatives may have undefined value

float4 main(PS_INPUT input) : SV_Target
{
    float pos = input.Tex[AXIS] * wh[AXIS] + 0.5;

    int low = (int)floor(pos - support);
    int high = (int)ceil(pos + support);

    float ww = 0.0;
    float4 avg = 0;
    float4 lo = 1e6;
    float4 hi = -1e6;
    bool haveBounds = false;
    const bool useScaleSpace = (scaleSpace > 0.5);
    const bool useAR = (arStrength > 0.0);

    if (useScaleSpace) {
        [loop] for (int n = low; n < high; n++) {
            float d = (n - pos + 0.5) * ss;
            float w = filter(d);
            ww += w;
#if (AXIS == 0)
            float4 c = tex.Sample(samp, float2((n + 0.5) * dxdy.x, input.Tex.y));
#else
            float4 c = tex.Sample(samp, float2(input.Tex.x, (n + 0.5) * dxdy.y));
#endif
            c.rgb = ToScaleSpace(c.rgb, scaleSpace);
            avg += w * c;
            if (useAR && abs(d) <= 1.0) {
                lo = haveBounds ? min(lo, c) : c;
                hi = haveBounds ? max(hi, c) : c;
                haveBounds = true;
            }
        }
    } else {
        [loop] for (int n = low; n < high; n++) {
            float d = (n - pos + 0.5) * ss;
            float w = filter(d);
            ww += w;
#if (AXIS == 0)
            float4 c = tex.Sample(samp, float2((n + 0.5) * dxdy.x, input.Tex.y));
#else
            float4 c = tex.Sample(samp, float2(input.Tex.x, (n + 0.5) * dxdy.y));
#endif
            avg += w * c;
            if (useAR && abs(d) <= 1.0) {
                lo = haveBounds ? min(lo, c) : c;
                hi = haveBounds ? max(hi, c) : c;
                haveBounds = true;
            }
        }
    }
    avg = (abs(ww) > 1e-6) ? (avg / ww) : avg;
    if (haveBounds) {
        avg = ApplyAntiRinging(avg, lo, hi, arStrength);
    }
    if (useScaleSpace) {
        avg.rgb = FromScaleSpace(avg.rgb, scaleSpace);
    }

    return avg;
}
