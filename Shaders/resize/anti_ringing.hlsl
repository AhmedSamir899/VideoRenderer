// Shared anti-ringing and optional scaling-space transforms for D3D9 (ps_3_0) and D3D11 (ps_4_0+).
// scaleSpace values:
//   0.0 = gamma / unchanged (default)
//   1.0 = linear-light (gamma 2.2 decode/encode, SDR downscaling)
//   2.0 = sigmoidal (libplacebo center=0.75, slope=6.5, SDR upscaling)

static const float SIGMOID_CENTER = 0.75;
static const float SIGMOID_SLOPE  = 6.5;
static const float SIGMOID_LO     = 0.007577241; // 1 / (1 + exp(6.5 * 0.75))
static const float SIGMOID_HI     = 0.835483537; // 1 / (1 + exp(6.5 * (0.75 - 1.0)))
static const float SIGMOID_SCALE  = 1.207866162; // 1 / (SIGMOID_HI - SIGMOID_LO)

inline float3 ToScaleSpace(float3 rgb, float scaleSpace)
{
	if (scaleSpace < 0.5) {
		return rgb;
	}
	float3 lin = pow(max(rgb, 0.0), 2.2);
	if (scaleSpace > 1.5) {
		float3 sig = (1.0 / (1.0 + exp(SIGMOID_SLOPE * (SIGMOID_CENTER - saturate(lin)))) - SIGMOID_LO) * SIGMOID_SCALE;
		return sig;
	}
	return lin;
}

inline float3 FromScaleSpace(float3 rgb, float scaleSpace)
{
	if (scaleSpace < 0.5) {
		return rgb;
	}
	float3 lin = rgb;
	if (scaleSpace > 1.5) {
		// Clamp strictly into (0, 1) before inverting so negative-lobe overshoot cannot produce NaN/Inf.
		float3 t = clamp(rgb / SIGMOID_SCALE + SIGMOID_LO, SIGMOID_LO, SIGMOID_HI);
		lin = SIGMOID_CENTER - log(1.0 / t - 1.0) / SIGMOID_SLOPE;
	}
	return pow(max(lin, 0.0), 1.0 / 2.2);
}

// Softened local-extrema anti-ringing clamp. Returns res unchanged when strength <= 0.
inline float4 ApplyAntiRinging(float4 res, float4 lo, float4 hi, float strength)
{
	return (strength > 0.0) ? lerp(res, clamp(res, lo, hi), strength) : res;
}
