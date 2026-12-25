#include "../convert/dither.hlsl"

#ifndef QUANTIZATION
	// 255 or 1023 (Maximum quantized integer value)
	#define QUANTIZATION 255
#endif

sampler image : register(s0);
sampler ditherMatrix : register(s1);
float4 ditherParams : register(c0); // xy = coord scale, zw = temporal R2 offset

float4 main(float2 imageCoord : TEXCOORD0) : COLOR
{
	float4 pixel = tex2D(image, imageCoord);
	float2 baseUv = imageCoord * ditherParams.xy + ditherParams.zw;

	float3 r1 = float3(
		tex2D(ditherMatrix, baseUv).r,
		tex2D(ditherMatrix, baseUv + DITHER_OFFSET_G1).r,
		tex2D(ditherMatrix, baseUv + DITHER_OFFSET_B1).r
	);
	float3 r2 = float3(
		tex2D(ditherMatrix, baseUv + DITHER_OFFSET_R2).r,
		tex2D(ditherMatrix, baseUv + DITHER_OFFSET_G2).r,
		tex2D(ditherMatrix, baseUv + DITHER_OFFSET_B2).r
	);

	pixel.rgb = ApplyTPDFDither(pixel.rgb, r1, r2, QUANTIZATION);
	pixel.a = floor(pixel.a * QUANTIZATION + r1.r) / QUANTIZATION;

	return pixel;
};
