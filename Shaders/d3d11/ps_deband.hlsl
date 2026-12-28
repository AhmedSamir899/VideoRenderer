// Debanding (f3kdb / libplacebo-grade).
// Smooths the small steps (banding) in gradients. Applied after color conversion and before scaling.
// Each iteration samples 4 symmetric taps on a disk-uniform jittered cross and combines three smooth
// edge/detail guards: avgdiff (mean difference), maxdiff (largest single-tap difference), and
// opposite-pair midpoint check (cancels on smooth linear ramps, triggers on edges and 1-px detail).
// Luma and chroma use separate thresholds so coarse chroma banding can be removed without softening luma detail.

Texture2D tex : register(t0);

cbuffer PS_DEBAND : register(b0)
{
	float4 clampRect;       // min x, min y, max x, max y (pixels, inclusive): samples never leave the picture
	float  threshold;       // luma avgdiff threshold, first iteration (0..1)
	float  radius;          // search distance in pixels, first iteration
	float  grain;           // noise amplitude (0..1)
	uint   seed;            // changes every frame
	int    iterations;      // 1..3
	float  thresholdChroma; // chroma avgdiff threshold, first iteration (0..1)
	float  maxDiffScale;    // maxdiff threshold multiplier relative to avgdiff threshold
	float  midDiffScale;    // midpoint check threshold multiplier relative to avgdiff threshold
};

struct PS_INPUT
{
	float4 Pos : SV_POSITION;
	float2 Tex : TEXCOORD;
};

static const float3 LUMA_W = float3(0.2126, 0.7152, 0.0722);
static const float  MAX_DEBAND_RADIUS = 36.0;

uint pcgHash(uint x)
{
	// PCG-style integer hash
	x = x * 747796405u + 2891336453u;
	x = ((x >> ((x >> 28u) + 4u)) ^ x) * 277803737u;
	return (x >> 22u) ^ x;
}

float rand01(inout uint state)
{
	state = pcgHash(state);
	return (state & 0xFFFFFFu) * (1.0 / 16777216.0);
}

float3 loadPx(int2 p)
{
	p = clamp(p, int2(clampRect.xy), int2(clampRect.zw));
	return tex.Load(int3(p, 0)).rgb;
}

float4 main(PS_INPUT input) : SV_Target
{
	int2 p = int2(input.Pos.xy);
	float4 src = tex.Load(int3(p, 0));
	float3 color = src.rgb;

	uint state = pcgHash(uint(p.x) ^ pcgHash(uint(p.y) ^ pcgHash(seed)));
	float baseAng = rand01(state) * 6.2831853;

	[unroll]
	for (int i = 1; i <= 3; i++) {
		if (i <= iterations) {
			// Gentler radius progression capped to avoid blurring across object boundaries.
			float r    = min(radius * sqrt(float(i)), MAX_DEBAND_RADIUS);
			float dist = sqrt(rand01(state)) * r; // area-uniform disk sampling
			float ang  = baseAng + (i - 1) * 2.3999632 + (rand01(state) - 0.5) * 0.7;
			float2 o   = dist * float2(cos(ang), sin(ang));
			int2 o0 = int2(round(o));
			int2 o1 = int2(round(float2(-o.y, o.x)));

			float3 a = loadPx(p + o0);
			float3 b = loadPx(p - o0);
			float3 c = loadPx(p + o1);
			float3 d = loadPx(p - o1);
			float3 avg = 0.25 * (a + b + c + d);

			// avgdiff (mean difference from color) split into luma and chroma
			float3 dAvg = color - avg;
			float dAvgY = dot(dAvg, LUMA_W);
			float dY = abs(dAvgY);
			float3 dAvgC = abs(dAvg - dAvgY);
			float dC = max(max(dAvgC.r, dAvgC.g), dAvgC.b);

			// midpoint check: opposite-pair deviation cancels on linear ramps, spikes on edges/detail
			float3 mid0 = a + b - 2.0 * color;
			float3 mid1 = c + d - 2.0 * color;
			float mid0Y = dot(mid0, LUMA_W);
			float mid1Y = dot(mid1, LUMA_W);
			float mY = 0.5 * (abs(mid0Y) + abs(mid1Y));
			float3 mid0C = abs(mid0 - mid0Y);
			float3 mid1C = abs(mid1 - mid1Y);
			float mC = 0.5 * (max(max(mid0C.r, mid0C.g), mid0C.b) + max(max(mid1C.r, mid1C.g), mid1C.b));

			// maxdiff: guards against straddling a sharp high-contrast edge whose average matches color
			float3 da = abs(color - a);
			float3 db = abs(color - b);
			float3 dc = abs(color - c);
			float3 dd = abs(color - d);
			float maxY = max(max(abs(dot(color - a, LUMA_W)), abs(dot(color - b, LUMA_W))),
			                 max(abs(dot(color - c, LUMA_W)), abs(dot(color - d, LUMA_W))));
			float3 maxRGB = max(max(da, db), max(dc, dd));
			float maxC = max(max(maxRGB.r, maxRGB.g), maxRGB.b);

			float invI = 1.0 / float(i);
			float tY = max(threshold * invI, 1e-6);
			float tC = max(thresholdChroma * invI, 1e-6);

			float wAvg = (1.0 - smoothstep(0.0, tY, dY)) * (1.0 - smoothstep(0.0, tC, dC));
			float wMax = (1.0 - smoothstep(0.0, tY * maxDiffScale, maxY)) * (1.0 - smoothstep(0.0, tC * maxDiffScale, maxC));
			float wMid = (1.0 - smoothstep(0.0, tY * midDiffScale, mY)) * (1.0 - smoothstep(0.0, tC * midDiffScale, mC));
			float w = wAvg * wMax * wMid;

			color = lerp(color, avg, w);
		}
	}

	float n0 = rand01(state);
	float n1 = rand01(state);
	float n2 = rand01(state);
	// Add zero-mean noise only strictly inside [0.5 * grain, 1 - 0.5 * grain] so pure black bars
	// and peak white are never biased/lifted (avoiding rectified noise dots after dithering).
	float halfGrain = 0.5 * grain;
	float3 gMask = step(halfGrain, color) * step(color, 1.0 - halfGrain);
	color = clamp(color + (float3(n0, n1, n2) - 0.5) * grain * gMask, min(color, 0.0), max(color, 1.0));

	return float4(color, src.a);
}
