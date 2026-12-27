
sampler s0   : register(s0); // input texture
float2 dxdy  : register(c0);
float4 scaleParams : register(c1); // xy = scale, z = arStrength, w = scaleSpace

#include "../resize/convolution_filters.hlsl"
#include "../resize/anti_ringing.hlsl"

#ifndef AXIS
    #define AXIS 0
#endif

static const float support = filter_support * scaleParams[AXIS];
static const float ss = 1.0 / scaleParams[AXIS];

float4 main ( float2 tex : TEXCOORD0 ) : COLOR
{
    tex += 0.5;

    int low = (int)floor(tex[AXIS] - support);
    int high = (int)ceil(tex[AXIS] + support);

    float ww = 0.0;
    float4 avg = 0;
    float4 lo = 1e6;
    float4 hi = -1e6;
    bool haveBounds = false;
    const bool useScaleSpace = (scaleParams.w > 0.5);
    const bool useAR = (scaleParams.z > 0.0);

    if (useScaleSpace) {
        [loop] for (int n = low; n < high; n++) {
            float d = (n - tex[AXIS] + 0.5) * ss;
            float w = filter(d);
            ww += w;
#if (AXIS == 0)
            float4 c = tex2D(s0, (tex + float2(n - tex[AXIS] + 0.5, 0)) * dxdy, 0, 0);
#else
            float4 c = tex2D(s0, (tex + float2(0, n - tex[AXIS] + 0.5)) * dxdy, 0, 0);
#endif
            c.rgb = ToScaleSpace(c.rgb, scaleParams.w);
            avg += w * c;
            if (useAR && abs(d) <= 1.0) {
                lo = haveBounds ? min(lo, c) : c;
                hi = haveBounds ? max(hi, c) : c;
                haveBounds = true;
            }
        }
    } else {
        [loop] for (int n = low; n < high; n++) {
            float d = (n - tex[AXIS] + 0.5) * ss;
            float w = filter(d);
            ww += w;
#if (AXIS == 0)
            float4 c = tex2D(s0, (tex + float2(n - tex[AXIS] + 0.5, 0)) * dxdy, 0, 0);
#else
            float4 c = tex2D(s0, (tex + float2(0, n - tex[AXIS] + 0.5)) * dxdy, 0, 0);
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
        avg = ApplyAntiRinging(avg, lo, hi, scaleParams.z);
    }
    if (useScaleSpace) {
        avg.rgb = FromScaleSpace(avg.rgb, scaleParams.w);
    }

    return avg;
}
