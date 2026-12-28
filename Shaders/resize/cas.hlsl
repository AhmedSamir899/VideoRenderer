// Lightweight AMD FidelityFX CAS (Contrast Adaptive Sharpening) helper.
// Designed for soft upscales when sharpeningStrength in (0, 1].

inline float3 ApplyCASClamped(Texture2D tex, SamplerState samp, float2 uv, float2 dxdy, float4 uvClamp, float sharpness)
{
	float3 result = 0.0;
	if (sharpness <= 0.0) {
		result = tex.SampleLevel(samp, uv, 0).rgb;
	} else {
		float2 uvB = clamp(uv + float2(0.0, -dxdy.y), uvClamp.xy, uvClamp.zw);
		float2 uvD = clamp(uv + float2(-dxdy.x, 0.0), uvClamp.xy, uvClamp.zw);
		float2 uvF = clamp(uv + float2(dxdy.x, 0.0), uvClamp.xy, uvClamp.zw);
		float2 uvH = clamp(uv + float2(0.0, dxdy.y), uvClamp.xy, uvClamp.zw);
		float3 b = tex.SampleLevel(samp, uvB, 0).rgb;
		float3 d = tex.SampleLevel(samp, uvD, 0).rgb;
		float3 e = tex.SampleLevel(samp, uv, 0).rgb;
		float3 f = tex.SampleLevel(samp, uvF, 0).rgb;
		float3 h = tex.SampleLevel(samp, uvH, 0).rgb;

		float3 mn = min(min(min(d, e), min(f, b)), h);
		float3 mx = max(max(max(d, e), max(f, b)), h);

		float3 rcpMx = 1.0 / max(mx, 1e-5);
		float3 amp = sqrt(saturate(min(mn, 1.0 - mx) * rcpMx));

		// Map sharpness [0, 1] -> peak weight [-1/8, -1/5]
		float peak = -1.0 / lerp(8.0, 5.0, saturate(sharpness));
		float3 w = amp * peak;

		float3 rcpW = 1.0 / (1.0 + 4.0 * w);
		result = saturate((b * w + d * w + f * w + h * w + e) * rcpW);
	}
	return result;
}

inline float3 ApplyCAS(Texture2D tex, SamplerState samp, float2 uv, float2 dxdy, float sharpness)
{
	return ApplyCASClamped(tex, samp, uv, dxdy, float4(0.0, 0.0, 1.0, 1.0), sharpness);
}
