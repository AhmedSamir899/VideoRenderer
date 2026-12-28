// Shared Oklab perceptual color space and gamut-mapping helpers.
// Compatible with both D3D9 (ps_3_0) and D3D11 (ps_4_0+).

inline float SignedCbrt(float x)
{
	if (abs(x) < 1e-12) {
		return 0.0;
	}
	return (x > 0.0) ? pow(x, 1.0 / 3.0) : -pow(-x, 1.0 / 3.0);
}

inline float3 LinearBT709ToOklab(float3 c)
{
	float l = 0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b;
	float m = 0.2119034982 * c.r + 0.6806995451 * c.g + 0.1073969566 * c.b;
	float s = 0.0883024619 * c.r + 0.2817188376 * c.g + 0.6299787005 * c.b;

	float l_ = SignedCbrt(l);
	float m_ = SignedCbrt(m);
	float s_ = SignedCbrt(s);

	return float3(
		0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_,
		1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_,
		0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_
	);
}

inline float3 OklabToLinearBT709(float3 lab)
{
	float l_ = lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z;
	float m_ = lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z;
	float s_ = lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z;

	float l = l_ * l_ * l_;
	float m = m_ * m_ * m_;
	float s = s_ * s_ * s_;

	return float3(
		 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
		-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
		-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s
	);
}

inline bool InBT709Gamut(float3 rgb)
{
	const float eps = 1e-5;
	return rgb.r >= -eps && rgb.r <= 1.0 + eps
	    && rgb.g >= -eps && rgb.g <= 1.0 + eps
	    && rgb.b >= -eps && rgb.b <= 1.0 + eps;
}

// Perceptual saturation scaling in Oklab with lightness- and hue-preserving binary-search
// gamut mapping back into linear BT.709 [0, 1]^3.
inline float3 SaturateOklab(float3 rgb, float s)
{
	if (abs(s - 1.0) <= 1e-4) {
		return rgb;
	}
	float3 lab = LinearBT709ToOklab(rgb);
	float2 ab = lab.yz * s;
	float3 mapped = OklabToLinearBT709(float3(lab.x, ab));
	const bool srcInGamut = InBT709Gamut(rgb);
	if (InBT709Gamut(mapped) || (s < 1.0 && srcInGamut)) {
		return saturate(mapped);
	}

	float lo = (s > 1.0 && srcInGamut) ? (1.0 / s) : 0.0;
	float hi = 1.0;
	// Use a dynamic loop under D3D9 ps_3_0 (strict 512 arithmetic instruction limit)
#ifdef OKLAB_PS3
	[loop]
	for (int i = 0; i < 10; i++) { // [loop] keeps the instruction count the same
#else
	[unroll]
	for (int i = 0; i < 10; i++) {
#endif
		float mid = 0.5 * (lo + hi);
		float3 testRgb = OklabToLinearBT709(float3(lab.x, ab * mid));
		if (InBT709Gamut(testRgb)) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return saturate(OklabToLinearBT709(float3(lab.x, ab * lo)));
}
