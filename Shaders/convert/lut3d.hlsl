// Shared 3D LUT lookup helper with half-texel domain scaling for exact trilinear interpolation.

inline float3 Apply3DLut(Texture3D<float4> lutTex, SamplerState lutSamp, float3 rgb, float lutScale, float lutOffset)
{
	float3 coord = saturate(rgb) * lutScale + lutOffset;
	return lutTex.SampleLevel(lutSamp, coord, 0).rgb;
}
