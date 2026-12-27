// compensated Lanczos3
#include "../resize/anti_ringing.hlsl"

#ifndef AXIS
    #define AXIS 0
#endif

#define PI acos(-1.)

sampler s0 : register(s0);
float2 dxdy : register(c0);
float4 scaleParams : register(c1); // xy = scale, z = arStrength, w = scaleSpace

float4 main(float2 tex : TEXCOORD0) : COLOR
{
    float t = frac(tex[AXIS]);
#if (AXIS == 0)
    float2 pos = tex - float2(t, 0.);
#elif (AXIS == 1)
    float2 pos = tex-float2(0., t);
#else
    #error ERROR: incorrect AXIS.
#endif

    float4 Q2 = tex2D(s0, (pos+.5)*dxdy); // nearest original pixel to the left
    if (t <= 0.0 || t >= 1.0) return Q2; // case t == 0. is required to return sample Q2, because of a possible division by 0.
    else {
        // original pixels
#if (AXIS == 0)
        float4 Q0 = tex2D(s0, (pos+float2(-1.5, .5))*dxdy);
        float4 Q1 = tex2D(s0, (pos+float2(-.5, .5))*dxdy);
        float4 Q3 = tex2D(s0, (pos+float2(1.5, .5))*dxdy);
        float4 Q4 = tex2D(s0, (pos+float2(2.5, .5))*dxdy);
        float4 Q5 = tex2D(s0, (pos+float2(3.5, .5))*dxdy);
#elif (AXIS == 1)
        float4 Q0 = tex2D(s0, (pos+float2(.5, -1.5))*dxdy);
        float4 Q1 = tex2D(s0, (pos+float2(.5, -.5))*dxdy);
        float4 Q3 = tex2D(s0, (pos+float2(.5, 1.5))*dxdy);
        float4 Q4 = tex2D(s0, (pos+float2(.5, 2.5))*dxdy);
        float4 Q5 = tex2D(s0, (pos+float2(.5, 3.5))*dxdy);
#endif
        Q0.rgb = ToScaleSpace(Q0.rgb, scaleParams.w);
        Q1.rgb = ToScaleSpace(Q1.rgb, scaleParams.w);
        Q2.rgb = ToScaleSpace(Q2.rgb, scaleParams.w);
        Q3.rgb = ToScaleSpace(Q3.rgb, scaleParams.w);
        Q4.rgb = ToScaleSpace(Q4.rgb, scaleParams.w);
        Q5.rgb = ToScaleSpace(Q5.rgb, scaleParams.w);

        float3 wset0 = float3(2., 1., 0.)*PI+t*PI;
        float3 wset1 = float3(1., 2., 3.)*PI-t*PI;
        float3 wset0s = wset0/3.;
        float3 wset1s = wset1/3.;
        float3 w0 = sin(wset0)*sin(wset0s)/(wset0*wset0s);
        float3 w1 = sin(wset1)*sin(wset1s)/(wset1*wset1s);

        float wc = 1.-dot(1., w0+w1); // compensate truncated window factor by linear factoring on the two nearest samples
        w0.z += wc*(1.-t);
        w1.x += wc*t;

        float4 res = w0.x*Q0+w0.y*Q1+w0.z*Q2+w1.x*Q3+w1.y*Q4+w1.z*Q5; // interpolation output
        res = ApplyAntiRinging(res, min(Q2, Q3), max(Q2, Q3), scaleParams.z);
        res.rgb = FromScaleSpace(res.rgb, scaleParams.w);
        return res;
    }
}
