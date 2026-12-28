// Shared temporal per-channel decorrelated triangular-PDF (TPDF) dithering helper.
// Compatible with both D3D9 (ps_3_0) and D3D11 (ps_4_0+).

// Fixed prime texel offsets in normalized UV space for the 32x32 wrapped blue-noise texture.
static const float2 DITHER_OFFSET_G1 = float2(13.0,  7.0) / 32.0;
static const float2 DITHER_OFFSET_B1 = float2(23.0, 19.0) / 32.0;
static const float2 DITHER_OFFSET_R2 = float2( 5.0, 17.0) / 32.0;
static const float2 DITHER_OFFSET_G2 = float2(19.0, 29.0) / 32.0;
static const float2 DITHER_OFFSET_B2 = float2(29.0, 11.0) / 32.0;

// Quantizes rgb to [0, quantization] using unbiased TPDF dithering (mean = 0.5, range [-0.5, 1.5))
// for interior values to eliminate noise-floor modulation, falling back to unbiased uniform [0, 1)
// near exact black/white boundaries (<= 0.5 LSB from 0 or quantization) so pure black bars and
// peak white are never lifted or speckled.
inline float3 ApplyTPDFDither(float3 rgb, float3 r1, float3 r2, float quantization)
{
	float3 scaled = rgb * quantization;
	float3 tpdf = r1 + r2 - 0.5;
	float3 useUniform = step(scaled, 0.5) + step(quantization - 0.5, scaled);
	float3 dither = (useUniform > 0.0) ? r1 : tpdf;
	return saturate(floor(scaled + dither) / quantization);
}
