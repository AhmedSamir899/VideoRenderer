#include "../convert/st2084.hlsl"
#include "../convert/hdr_tone_mapping.hlsl"
#include "../convert/hdr_tone_mapping_spline.hlsl"

Texture2D tex : register(t0);
SamplerState samp : register(s0);

#ifdef MEASURED
// [1].z is the peak the measurement settled on, in nits, windowed and floored
// (cs_hdr_resolve.hlsl).  It is 0 until a frame has been measured, and maxCLL
// stands in until then.
StructuredBuffer<float4> measured : register(t1);
#endif

struct PS_INPUT
{
	float4 Pos : SV_POSITION;
	float2 Tex : TEXCOORD;
};

cbuffer HDRParamsConstantBuffer : register(b0)
{
	float MasteringMinLuminanceNits;
	float MasteringMaxLuminanceNits;
	float maxCLL;
	float maxFALL;
	float displayMaxNits;
	uint selection; // 1 = ACES, 2 = Reinhard, 3 = Habel, 4 = Möbius, 5 = BT2390, 6 = ST 2094-10, 7 = Spline
	float padding[2];
};

cbuffer DolbyConstants : register(b1)
{
	float ChromaWeight;
	float SaturationGain;
	float TrimSlope;
	float TrimOffset;
	float TrimPower;
	uint L2Enabled;
	float L2Padding[2];
};

// The content peak every method maps from: maxCLL, or the measured peak when there is one.
static float contentNits;

float3 ACESFilmTonemap(float3 color)
{
	// Constants used in the ACES Filmic tone mapping
	static float A = 2.51f;
	static float B = 0.03f;
	static float C = 2.43f;
	static float D = 0.59f;
	static float E = 0.14f;

	// Apply the ACES RRT + ODT
	color = (color * (A * color + B)) / (color * (C * color + D) + E);

	return color;
}

float3 ReinhardTonemap(float3 color)
{
	return color / (1.0 + color);
}

float3 HabelTonemap(float3 color)
{
	float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;
	return ((color * (A * color + C * B) + D * E) / (color * (A * color + B) + D * F)) - E / F;
}

// Linear up to the knee j, then a soft roll-off that reaches 1.0 exactly at x = W.
float3 MobiusTonemap(float3 x, float W)
{
	const float j = 0.3f;
	float a = -j * j * (W - 1.0f) / (j * j - 2.0f * j + W);
	float b = (j * j - 2.0f * j * W + W) / max(W - 1.0f, 1e-6f);
	float3 rolled = (b * b + 2.0f * b * j + j * j) / (b - a) * (x + a) / (x + b);
	return (x <= j) ? x : rolled;
}

float3 RGB_to_ICTCP(float3 rgb_nits)
{
	float3 lms;
	lms.x = (1688.0f * rgb_nits.x + 2146.0f * rgb_nits.y + 262.0f * rgb_nits.z) / 4096.0f;
	lms.y = (683.0f * rgb_nits.x + 2951.0f * rgb_nits.y + 462.0f * rgb_nits.z) / 4096.0f;
	lms.z = (99.0f * rgb_nits.x + 309.0f * rgb_nits.y + 3688.0f * rgb_nits.z) / 4096.0f;

	lms.x = LinearToST2084(lms.x, 10000.0f).x;
	lms.y = LinearToST2084(lms.y, 10000.0f).x;
	lms.z = LinearToST2084(lms.z, 10000.0f).x;

	float3 ictcp;
	ictcp.x = (2048.0f * lms.x + 2048.0f * lms.y) / 4096.0f;
	ictcp.y = (6610.0f * lms.x - 13613.0f * lms.y + 7003.0f * lms.z) / 4096.0f;
	ictcp.z = (17933.0f * lms.x - 17390.0f * lms.y - 543.0f * lms.z) / 4096.0f;

	return ictcp;
}

float3 ICTCP_to_RGB(float3 ictcp)
{
	float3 lms;
	lms.x = 1.0f * ictcp.x + 0.00860904f * ictcp.y + 0.11102963f * ictcp.z;
	lms.y = 1.0f * ictcp.x - 0.00860904f * ictcp.y - 0.11102963f * ictcp.z;
	lms.z = 1.0f * ictcp.x + 0.56003134f * ictcp.y - 0.32062717f * ictcp.z;

	lms.x = ST2084ToLinear(lms.x, 10000.0f).x;
	lms.y = ST2084ToLinear(lms.y, 10000.0f).x;
	lms.z = ST2084ToLinear(lms.z, 10000.0f).x;

	float3 rgb_nits;
	rgb_nits.x = 3.43660669f * lms.x - 2.50645212f * lms.y + 0.06984542f * lms.z;
	rgb_nits.y = -0.79132956f * lms.x + 1.98360045f * lms.y - 0.19227090f * lms.z;
	rgb_nits.z = -0.02594990f * lms.x - 0.09891371f * lms.y + 1.12486361f * lms.z;

	return rgb_nits;
}

float3 BT2390Tonemap(float3 color)
{
	// Safe Metadata Fallbacks (Fixes black screens on bad video files)
	float safeMaxCLL = contentNits;
	if (safeMaxCLL <= 10.0f)
		safeMaxCLL = MasteringMaxLuminanceNits;
	if (safeMaxCLL <= 10.0f)
		safeMaxCLL = 1000.0f; // Ultimate safety fallback
	// Optimization: Skip processing if display is brighter than the content
	if (displayMaxNits >= safeMaxCLL)
		return max(color, 0.0f);

	// Operate in perceptual ICtCp space with highlight chroma rolloff to avoid luma-ratio hue clipping.
	float3 ictcp = RGB_to_ICTCP(max(color, 0.0f));
	float E1 = ictcp.x;
	if (E1 <= 0.000001f)
		return max(color, 0.0f);

	float maxCLL_PQ = LinearToST2084(safeMaxCLL, 10000.0f).x;
	float target_PQ = LinearToST2084(displayMaxNits, 10000.0f).x;

	// Calculate BT.2390 Knee Start (KS) point
	float KS = max(0.0f, 1.5f * target_PQ - 0.5f * maxCLL_PQ);
	float3 rgb = max(color, 0.0f);
	if (E1 > KS)
	{
		float T = saturate((E1 - KS) / max(1e-6f, maxCLL_PQ - KS));
		float T2 = T * T;
		float T3 = T2 * T;
		float E2 = (2.0f * T3 - 3.0f * T2 + 1.0f) * KS +
		           (T3 - 2.0f * T2 + T) * (maxCLL_PQ - KS) +
		           (-2.0f * T3 + 3.0f * T2) * target_PQ;

		// Scale chroma proportionally as highlight intensity compresses
		float chromaScale = min(E2 / E1, 1.0f);
		ictcp.x = E2;
		ictcp.yz *= chromaScale;
		rgb = max(ICTCP_to_RGB(ictcp), 0.0f);
	}

	// Enforce max(R, G, B) <= displayMaxNits unconditionally (even when ICtCp I <= KS for pure blue)
	// by desaturating toward rolled-off neutral luminance without hard channel-clipping hue shifts.
	float m = max(rgb.r, max(rgb.g, rgb.b));
	if (m > displayMaxNits)
	{
		float Y_out = min(0.2627f * rgb.r + 0.6780f * rgb.g + 0.0593f * rgb.b, displayMaxNits);
		float denom = m - Y_out;
		float t = (denom > 1e-6f) ? saturate((displayMaxNits - Y_out) / denom) : 0.0f;
		rgb = lerp(float3(Y_out, Y_out, Y_out), rgb, t);
	}

	return rgb;
}

float pl_smoothstep(float edge0, float edge1, float x)
{
	float t = clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

// --- ST 2094-10 EETF Tone Mapping Function
float3 ST209410Tonemap(float3 color)
{
	// Safe Metadata Fallbacks (matches BT2390Tonemap)
	float safeMaxCLL = contentNits;
	if (safeMaxCLL <= 10.0f)
		safeMaxCLL = MasteringMaxLuminanceNits;
	if (safeMaxCLL <= 10.0f)
		safeMaxCLL = 1000.0f;

	if (displayMaxNits >= safeMaxCLL)
		return max(color, 0.0f);

	float src_min = LinearToST2084(MasteringMinLuminanceNits, 10000.0f).x;
	float src_max = LinearToST2084(safeMaxCLL, 10000.0f).x;
	float src_avg = LinearToST2084(maxFALL, 10000.0f).x;
	float dst_min = LinearToST2084(0.0f, 10000.0f).x;
	float dst_max = LinearToST2084(displayMaxNits, 10000.0f).x;

	const float min_knee = 0.1f;
	const float max_knee = 0.8f;
	const float def_knee = 0.4f;
	const float knee_adaptation = 0.4f;

	const float src_knee_min = lerp(src_min, src_max, min_knee);
	const float src_knee_max = lerp(src_min, src_max, max_knee);
	const float dst_knee_min = lerp(dst_min, dst_max, min_knee);
	const float dst_knee_max = lerp(dst_min, dst_max, max_knee);

	float src_knee = (maxFALL > 0.0f) ? src_avg : lerp(src_min, src_max, def_knee);
	src_knee = clamp(src_knee, src_knee_min, src_knee_max);

	const float denom = src_max - src_min;
	if (abs(denom) < 1e-6f)
		return color;
	float target = (src_knee - src_min) / denom;
	float adapted = lerp(dst_min, dst_max, target);

	float tuning = 1.0f - pl_smoothstep(max_knee, def_knee, target) * pl_smoothstep(min_knee, def_knee, target);
	float adaptation = lerp(knee_adaptation, 1.0f, tuning);

	float dst_knee = lerp(src_knee, adapted, adaptation);
	dst_knee = clamp(dst_knee, dst_knee_min, dst_knee_max);

	float out_src_knee = ST2084ToLinear(src_knee, 10000.0f).x;
	float out_dst_knee = ST2084ToLinear(dst_knee, 10000.0f).x;

	float x1 = MasteringMinLuminanceNits;
	float x3 = safeMaxCLL;
	float x2 = out_src_knee;

	float y1 = 0.0f;
	float y3 = displayMaxNits;
	float y2 = out_dst_knee;

	// Build the 3x3 cmat array
	float m00 = x2 * x3 * (y2 - y3);
	float m01 = x1 * x3 * (y3 - y1);
	float m02 = x1 * x2 * (y1 - y2);
	float m10 = x3 * y3 - x2 * y2;
	float m11 = x1 * y1 - x3 * y3;
	float m12 = x2 * y2 - x1 * y1;
	float m20 = x3 - x2;
	float m21 = x1 - x3;
	float m22 = x2 - x1;

	float coef0 = m00 * y1 + m01 * y2 + m02 * y3;
	float coef1 = m10 * y1 + m11 * y2 + m12 * y3;
	float coef2 = m20 * y1 + m21 * y2 + m22 * y3;

	const float det = x3 * y3 * (x1 - x2) + x2 * y2 * (x3 - x1) + x1 * y1 * (x2 - x3);
	if (abs(det) < 1e-6f)
		return color;
	float k = 1.0f / det;

	float c1 = k * coef0;
	float c2 = k * coef1;
	float c3 = k * coef2;

	float x_nits = 0.2627 * color.r + 0.6780 * color.g + 0.0593 * color.b;

	float curve_denom = 1.0f + c3 * x_nits;
	float y_nits = (abs(curve_denom) > 1e-6f) ? (c1 + c2 * x_nits) / curve_denom : min(x_nits, displayMaxNits);

	color.rgb *= (x_nits > 0.0f) ? (y_nits / x_nits) : 1.0f;

	// the curve maps luminance, saturated colors can still exceed the display peak: desaturate them into range
	color = max(color, 0.0f);
	float peak = max(color.r, max(color.g, color.b));
	if (peak > displayMaxNits) {
		float Y = min(0.2627f * color.r + 0.6780f * color.g + 0.0593f * color.b, displayMaxNits);
		float t = (displayMaxNits - Y) / max(1e-6f, peak - Y);
		color = Y + (color - Y) * t;
	}

	return color;
}

float3 ApplyL2Trim(float3 linearRGB)
{
	float3 ictcp = RGB_to_ICTCP(linearRGB);
	float originalI = ictcp.x;

	ictcp.x = max(ictcp.x * TrimSlope + TrimOffset, 0.0f);
	ictcp.x = pow(ictcp.x, max(TrimPower, 0.1f));

	float saturationFactor = max(SaturationGain, 0.0f);
	float highlightWeight = saturate(originalI * 2.0f);

	float targetSaturationForHighlights = 1.0;
	float effectiveSaturation = lerp(saturationFactor, targetSaturationForHighlights, highlightWeight * (1.0 - ChromaWeight));

	ictcp.yz *= effectiveSaturation;

	return ICTCP_to_RGB(ictcp);
}

float4 DolbyVisionTrims(float4 color)
{
	float4 pq = LinearToST2084(float4(max(color.rgb, 0.0f), 1.0f), 10000.0f);
	float3 rgb = pow(max((pq.rgb * TrimSlope) + TrimOffset, 0.0f), max(TrimPower, 0.1f));
	rgb = max(rgb, 0.00001f);

	float Y = 0.2627f * rgb.r + 0.6780f * rgb.g + 0.0593f * rgb.b;
	rgb = rgb * pow(max((1.0f + ChromaWeight) * rgb / Y, 0.0f), SaturationGain);
	rgb = saturate(rgb);

	rgb = ST2084ToLinear(float4(rgb, 1.0f), 10000.0f).rgb;
	return float4(rgb, color.a);
}

// Nothing may leave the shader above the display peak: too bright pixels are desaturated into range.
// Also covers video whose metadata understates its real peak.
float3 LimitToDisplayPeak(float3 nits)
{
	nits = max(nits, 0.0f);
	float peak = max(nits.r, max(nits.g, nits.b));
	if (peak > displayMaxNits)
	{
		float Y = min(dot(nits, float3(0.2627f, 0.6780f, 0.0593f)), displayMaxNits);
		float t = (displayMaxNits - Y) / max(1e-6f, peak - Y);
		nits = Y + (nits - Y) * t;
	}
	return nits;
}

// Curves 1 to 4. x and W are in units of the display white, W is the content peak.
float3 ToneCurve(float3 x, float W)
{
	if (selection == 2)
		return ReinhardTonemap(x) / ReinhardTonemap(float3(W, W, W)).x;
	if (selection == 3)
		return HabelTonemap(x * 2.0f) / HabelTonemap(float3(W, W, W) * 2.0f).x;
	if (selection == 4)
		return MobiusTonemap(x, W);
	return ACESFilmTonemap(x) / ACESFilmTonemap(float3(W, W, W)).x;
}

float4 main(PS_INPUT input) : SV_Target
{
	// Sample texture and convert from PQ to linear
	float4 color = tex.Sample(samp, input.Tex);
    color = saturate(color);
	color = ST2084ToLinear(color, 10000.0f); // Convert PQ to Linear space

	if (L2Enabled)
	{
		color = DolbyVisionTrims(color);
	}

	// maxCLL already falls back to the mastering peak and then 1000 nits, and with Dolby
	// Vision it carries the L1 peak of the scene.
	contentNits = maxCLL;
#ifdef MEASURED
	const float peak = measured[1].z;
	if (peak > 0.0f)
		contentNits = min(peak, 10000.0f);
#endif

	if (selection == 7)
	{
		// the curve of the Metadata and Measured methods of the SDR conversion, onto the display peak
		static const float3x3 identity = float3x3(1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f);
		color.rgb = ToneMappingSpline(color.rgb, displayMaxNits, contentNits, identity);
		color.rgb = LimitToDisplayPeak(color.rgb);
		color.rgb = LinearToST2084(float4(color.rgb, 1.0f), 10000.0f).rgb;
		return float4(color.rgb, color.a);
	}

	if (selection == 5)
	{
		color.rgb = BT2390Tonemap(color.rgb); // Apply BT.2390 EETF Tone Mapping
		color.rgb = LimitToDisplayPeak(color.rgb);
		color.rgb = LinearToST2084(float4(color.rgb, 1.0f), 10000.0f).rgb;
		return float4(color.rgb, color.a);
	}

	if (selection == 6)
	{
		color.rgb = ST209410Tonemap(color.rgb); // Apply ST.2094-10 EETF Tone Mapping
		color.rgb = LimitToDisplayPeak(color.rgb);
		color.rgb = LinearToST2084(float4(color.rgb, 1.0f), 10000.0f).rgb;
		return float4(color.rgb, color.a);
	}

	float safeContent = (contentNits > 10.0f) ? contentNits : ((MasteringMaxLuminanceNits > 10.0f) ? MasteringMaxLuminanceNits : 1000.0f);

	// content that already fits the display is left alone
	if (safeContent > displayMaxNits)
	{
		float W = safeContent / max(displayMaxNits, 1.0f);
		float3 x = clamp(color.rgb / max(displayMaxNits, 1.0f), 0.0f, W);
		color.rgb = saturate(ToneCurve(x, W)) * displayMaxNits;
	}
	color.rgb = LimitToDisplayPeak(color.rgb);

	// Convert back from linear to PQ color space
	color.rgb = LinearToST2084(float4(color.rgb, 1.0f), 10000.0f).rgb; // Convert Linear to PQ

	return float4(color.rgb, color.a); // Final output
}
