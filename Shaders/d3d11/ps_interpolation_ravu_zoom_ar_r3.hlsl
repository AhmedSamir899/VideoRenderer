// Generated from bjin/mpv-prescalers (ravu-zoom-ar-r3-rgb.hook) by install_ravu_zoom_ar_r3.py
// Original shader license (LGPL-3.0) preserved below.
//
// Operates in perceptual gamma-encoded RGB with RAVU-Zoom-AR's native libplacebo
// anti-ringing; intentionally ignores scaleSpace/arStrength from PS_CONSTANTS.

#pragma warning(disable: 3571 4122)

Texture2D<float4> tex      : register(t0);
Texture2D<float4> ravuLut0 : register(t1); // ravu_zoom_lut3 (LINEAR)
Texture2D<float4> ravuLut1 : register(t2); // ravu_zoom_lut3_ar (LINEAR)
SamplerState samp          : register(s0);
SamplerState sampLut0      : register(s1);
SamplerState sampLut1      : register(s2);

cbuffer PS_CONSTANTS : register(b0)
{
    float2 wh;
    float2 dxdy;
    float2 scale;
    float  arStrength;
    float  scaleSpace;
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

// GLSL compatibility helpers
inline float2 glsl_vec2(float x) { return float2(x, x); }
inline float2 glsl_vec2(float x, float y) { return float2(x, y); }
inline float2 glsl_vec2(float2 v) { return v; }

inline float3 glsl_vec3(float x) { return float3(x, x, x); }
inline float3 glsl_vec3(float x, float y, float z) { return float3(x, y, z); }
inline float3 glsl_vec3(float2 xy, float z) { return float3(xy, z); }
inline float3 glsl_vec3(float x, float2 yz) { return float3(x, yz); }
inline float3 glsl_vec3(float3 v) { return v; }

inline float4 glsl_vec4(float x) { return float4(x, x, x, x); }
inline float4 glsl_vec4(float x, float y, float z, float w) { return float4(x, y, z, w); }
inline float4 glsl_vec4(float2 xy, float z, float w) { return float4(xy, z, w); }
inline float4 glsl_vec4(float x, float2 yz, float w) { return float4(x, yz, w); }
inline float4 glsl_vec4(float x, float y, float2 zw) { return float4(x, y, zw); }
inline float4 glsl_vec4(float2 xy, float2 zw) { return float4(xy, zw); }
inline float4 glsl_vec4(float3 xyz, float w) { return float4(xyz, w); }
inline float4 glsl_vec4(float x, float3 yzw) { return float4(x, yzw); }
inline float4 glsl_vec4(float4 v) { return v; }

inline int2 glsl_ivec2(int x) { return int2(x, x); }
inline int2 glsl_ivec2(int x, int y) { return int2(x, y); }
inline int3 glsl_ivec3(int x) { return int3(x, x, x); }
inline int3 glsl_ivec3(int x, int y, int z) { return int3(x, y, z); }
inline int4 glsl_ivec4(int x) { return int4(x, x, x, x); }
inline int4 glsl_ivec4(int x, int y, int z, int w) { return int4(x, y, z, w); }

inline float  glsl_mix(float  x, float  y, float  a) { return lerp(x, y, a); }
inline float2 glsl_mix(float2 x, float2 y, float2 a) { return lerp(x, y, a); }
inline float3 glsl_mix(float3 x, float3 y, float3 a) { return lerp(x, y, a); }
inline float4 glsl_mix(float4 x, float4 y, float4 a) { return lerp(x, y, a); }
inline float2 glsl_mix(float2 x, float2 y, float  a) { return lerp(x, y, a); }
inline float3 glsl_mix(float3 x, float3 y, float  a) { return lerp(x, y, a); }
inline float4 glsl_mix(float4 x, float4 y, float  a) { return lerp(x, y, a); }
inline float  glsl_mix(float  x, float  y, bool   a) { return a ? y : x; }
inline float2 glsl_mix(float2 x, float2 y, bool   a) { return a ? y : x; }
inline float3 glsl_mix(float3 x, float3 y, bool   a) { return a ? y : x; }
inline float4 glsl_mix(float4 x, float4 y, bool   a) { return a ? y : x; }

inline float  glsl_mod(float  x, float  y) { return x - y * floor(x / y); }
inline float2 glsl_mod(float2 x, float2 y) { return x - y * floor(x / y); }
inline float2 glsl_mod(float2 x, float  y) { return x - y * floor(x / y); }
inline float3 glsl_mod(float3 x, float  y) { return x - y * floor(x / y); }

inline float  glsl_atan(float y)          { return atan(y); }
inline float  glsl_atan(float y, float x) { return atan2(y, x); }

inline float2x2 glsl_matrixCompMult(float2x2 a, float2x2 b) { return a * b; }
inline float3x3 glsl_matrixCompMult(float3x3 a, float3x3 b) { return a * b; }
inline float4x4 glsl_matrixCompMult(float4x4 a, float4x4 b) { return a * b; }
inline float4x3 glsl_matrixCompMult(float4x3 a, float4x3 b) { return a * b; }
inline float3x4 glsl_matrixCompMult(float3x4 a, float3x4 b) { return a * b; }

#define HOOKED_tex(uv)    saturate(tex.SampleLevel(samp, (uv), 0))
#define HOOKED_texOff(of) saturate(tex.SampleLevel(samp, input.Tex + (of) * dxdy, 0))

// 
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Lesser General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
// 
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Lesser General Public License for more details.
// 
// You should have received a copy of the GNU Lesser General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.

static const float3 color_primary = float3(0.2126, 0.7152, 0.0722);
#define LUTPOS(x, lut_size) glsl_mix(0.5 / (lut_size), 1.0 - 0.5 / (lut_size), (x))
float4 main(PS_INPUT input) : SV_Target {
float2 pos = input.Tex * wh;
float2 subpix = frac(pos - 0.5);
pos -= subpix;
subpix = LUTPOS(subpix, glsl_vec2(9.0));
float2 subpix_inv = 1.0 - subpix;
float2 subpix_ar = subpix / glsl_vec2(2.0, 288.0);
float2 subpix_inv_ar = subpix_inv / glsl_vec2(2.0, 288.0);
subpix /= glsl_vec2(5.0, 288.0);
subpix_inv /= glsl_vec2(5.0, 288.0);
float3 sample0 = HOOKED_tex((pos + glsl_vec2(-2.0,-2.0)) * dxdy).xyz;
float3 sample1 = HOOKED_tex((pos + glsl_vec2(-2.0,-1.0)) * dxdy).xyz;
float3 sample2 = HOOKED_tex((pos + glsl_vec2(-2.0,0.0)) * dxdy).xyz;
float3 sample3 = HOOKED_tex((pos + glsl_vec2(-2.0,1.0)) * dxdy).xyz;
float3 sample4 = HOOKED_tex((pos + glsl_vec2(-2.0,2.0)) * dxdy).xyz;
float3 sample5 = HOOKED_tex((pos + glsl_vec2(-2.0,3.0)) * dxdy).xyz;
float3 sample6 = HOOKED_tex((pos + glsl_vec2(-1.0,-2.0)) * dxdy).xyz;
float3 sample7 = HOOKED_tex((pos + glsl_vec2(-1.0,-1.0)) * dxdy).xyz;
float3 sample8 = HOOKED_tex((pos + glsl_vec2(-1.0,0.0)) * dxdy).xyz;
float3 sample9 = HOOKED_tex((pos + glsl_vec2(-1.0,1.0)) * dxdy).xyz;
float3 sample10 = HOOKED_tex((pos + glsl_vec2(-1.0,2.0)) * dxdy).xyz;
float3 sample11 = HOOKED_tex((pos + glsl_vec2(-1.0,3.0)) * dxdy).xyz;
float3 sample12 = HOOKED_tex((pos + glsl_vec2(0.0,-2.0)) * dxdy).xyz;
float3 sample13 = HOOKED_tex((pos + glsl_vec2(0.0,-1.0)) * dxdy).xyz;
float3 sample14 = HOOKED_tex((pos + glsl_vec2(0.0,0.0)) * dxdy).xyz;
float3 sample15 = HOOKED_tex((pos + glsl_vec2(0.0,1.0)) * dxdy).xyz;
float3 sample16 = HOOKED_tex((pos + glsl_vec2(0.0,2.0)) * dxdy).xyz;
float3 sample17 = HOOKED_tex((pos + glsl_vec2(0.0,3.0)) * dxdy).xyz;
float3 sample18 = HOOKED_tex((pos + glsl_vec2(1.0,-2.0)) * dxdy).xyz;
float3 sample19 = HOOKED_tex((pos + glsl_vec2(1.0,-1.0)) * dxdy).xyz;
float3 sample20 = HOOKED_tex((pos + glsl_vec2(1.0,0.0)) * dxdy).xyz;
float3 sample21 = HOOKED_tex((pos + glsl_vec2(1.0,1.0)) * dxdy).xyz;
float3 sample22 = HOOKED_tex((pos + glsl_vec2(1.0,2.0)) * dxdy).xyz;
float3 sample23 = HOOKED_tex((pos + glsl_vec2(1.0,3.0)) * dxdy).xyz;
float3 sample24 = HOOKED_tex((pos + glsl_vec2(2.0,-2.0)) * dxdy).xyz;
float3 sample25 = HOOKED_tex((pos + glsl_vec2(2.0,-1.0)) * dxdy).xyz;
float3 sample26 = HOOKED_tex((pos + glsl_vec2(2.0,0.0)) * dxdy).xyz;
float3 sample27 = HOOKED_tex((pos + glsl_vec2(2.0,1.0)) * dxdy).xyz;
float3 sample28 = HOOKED_tex((pos + glsl_vec2(2.0,2.0)) * dxdy).xyz;
float3 sample29 = HOOKED_tex((pos + glsl_vec2(2.0,3.0)) * dxdy).xyz;
float3 sample30 = HOOKED_tex((pos + glsl_vec2(3.0,-2.0)) * dxdy).xyz;
float3 sample31 = HOOKED_tex((pos + glsl_vec2(3.0,-1.0)) * dxdy).xyz;
float3 sample32 = HOOKED_tex((pos + glsl_vec2(3.0,0.0)) * dxdy).xyz;
float3 sample33 = HOOKED_tex((pos + glsl_vec2(3.0,1.0)) * dxdy).xyz;
float3 sample34 = HOOKED_tex((pos + glsl_vec2(3.0,2.0)) * dxdy).xyz;
float3 sample35 = HOOKED_tex((pos + glsl_vec2(3.0,3.0)) * dxdy).xyz;
float luma1 = dot(sample1, color_primary);
float luma2 = dot(sample2, color_primary);
float luma3 = dot(sample3, color_primary);
float luma4 = dot(sample4, color_primary);
float luma6 = dot(sample6, color_primary);
float luma7 = dot(sample7, color_primary);
float luma8 = dot(sample8, color_primary);
float luma9 = dot(sample9, color_primary);
float luma10 = dot(sample10, color_primary);
float luma11 = dot(sample11, color_primary);
float luma12 = dot(sample12, color_primary);
float luma13 = dot(sample13, color_primary);
float luma14 = dot(sample14, color_primary);
float luma15 = dot(sample15, color_primary);
float luma16 = dot(sample16, color_primary);
float luma17 = dot(sample17, color_primary);
float luma18 = dot(sample18, color_primary);
float luma19 = dot(sample19, color_primary);
float luma20 = dot(sample20, color_primary);
float luma21 = dot(sample21, color_primary);
float luma22 = dot(sample22, color_primary);
float luma23 = dot(sample23, color_primary);
float luma24 = dot(sample24, color_primary);
float luma25 = dot(sample25, color_primary);
float luma26 = dot(sample26, color_primary);
float luma27 = dot(sample27, color_primary);
float luma28 = dot(sample28, color_primary);
float luma29 = dot(sample29, color_primary);
float luma31 = dot(sample31, color_primary);
float luma32 = dot(sample32, color_primary);
float luma33 = dot(sample33, color_primary);
float luma34 = dot(sample34, color_primary);
float3 abd = glsl_vec3(0.0);
float gx, gy;
gx = (luma13-luma1)/2.0;
gy = (luma8-luma6)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.04792235409415088;
gx = (luma14-luma2)/2.0;
gy = (-luma10+8.0*luma9-8.0*luma7+luma6)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (luma15-luma3)/2.0;
gy = (-luma11+8.0*luma10-8.0*luma8+luma7)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (luma16-luma4)/2.0;
gy = (luma11-luma9)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.04792235409415088;
gx = (-luma25+8.0*luma19-8.0*luma7+luma1)/12.0;
gy = (luma14-luma12)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (-luma26+8.0*luma20-8.0*luma8+luma2)/12.0;
gy = (-luma16+8.0*luma15-8.0*luma13+luma12)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.07901060453704994;
gx = (-luma27+8.0*luma21-8.0*luma9+luma3)/12.0;
gy = (-luma17+8.0*luma16-8.0*luma14+luma13)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.07901060453704994;
gx = (-luma28+8.0*luma22-8.0*luma10+luma4)/12.0;
gy = (luma17-luma15)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (-luma31+8.0*luma25-8.0*luma13+luma7)/12.0;
gy = (luma20-luma18)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (-luma32+8.0*luma26-8.0*luma14+luma8)/12.0;
gy = (-luma22+8.0*luma21-8.0*luma19+luma18)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.07901060453704994;
gx = (-luma33+8.0*luma27-8.0*luma15+luma9)/12.0;
gy = (-luma23+8.0*luma22-8.0*luma20+luma19)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.07901060453704994;
gx = (-luma34+8.0*luma28-8.0*luma16+luma10)/12.0;
gy = (luma23-luma21)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (luma31-luma19)/2.0;
gy = (luma26-luma24)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.04792235409415088;
gx = (luma32-luma20)/2.0;
gy = (-luma28+8.0*luma27-8.0*luma25+luma24)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (luma33-luma21)/2.0;
gy = (-luma29+8.0*luma28-8.0*luma26+luma25)/12.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.06153352068439959;
gx = (luma34-luma22)/2.0;
gy = (luma29-luma27)/2.0;
abd += glsl_vec3(gx * gx, gx * gy, gy * gy) * 0.04792235409415088;
float a = abd.x, b = abd.y, d = abd.z;
float T = a + d, D = a * d - b * b;
float delta = sqrt(max(T * T / 4.0 - D, 0.0));
float L1 = T / 2.0 + delta, L2 = T / 2.0 - delta;
float sqrtL1 = sqrt(L1), sqrtL2 = sqrt(L2);
float theta = glsl_mix(glsl_mod(glsl_atan(L1 - a, b) + 3.141592653589793, 3.141592653589793), 0.0, abs(b) < 1.192092896e-7);
float lambda = sqrtL1;
float mu = glsl_mix((sqrtL1 - sqrtL2) / (sqrtL1 + sqrtL2), 0.0, sqrtL1 + sqrtL2 < 1.192092896e-7);
float angle = floor(theta * 24.0 / 3.141592653589793);
float strength = glsl_mix(glsl_mix(0.0, 1.0, lambda >= 0.004), glsl_mix(2.0, 3.0, lambda >= 0.05), lambda >= 0.016);
float coherence = glsl_mix(glsl_mix(0.0, 1.0, mu >= 0.25), 2.0, mu >= 0.5);
float coord_y = ((angle * 4.0 + strength) * 3.0 + coherence) / 288.0;
float3 res = glsl_vec3(0.0);
float4 w;
float4x3 cg, cg1;
float3 lo = glsl_vec3(0.0), hi = glsl_vec3(0.0);
float3 lo2 = glsl_vec3(0.0), hi2 = glsl_vec3(0.0);
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.0, coord_y) + subpix, 0);
res += sample0 * w[0];
res += sample1 * w[1];
res += sample2 * w[2];
res += sample3 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.2, coord_y) + subpix, 0);
res += sample4 * w[0];
res += sample5 * w[1];
res += sample6 * w[2];
res += sample7 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.4, coord_y) + subpix, 0);
res += sample8 * w[0];
res += sample9 * w[1];
res += sample10 * w[2];
res += sample11 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.6, coord_y) + subpix, 0);
res += sample12 * w[0];
res += sample13 * w[1];
res += sample14 * w[2];
res += sample15 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.8, coord_y) + subpix, 0);
res += sample16 * w[0];
res += sample17 * w[1];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.0, coord_y) + subpix_inv, 0);
res += sample35 * w[0];
res += sample34 * w[1];
res += sample33 * w[2];
res += sample32 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.2, coord_y) + subpix_inv, 0);
res += sample31 * w[0];
res += sample30 * w[1];
res += sample29 * w[2];
res += sample28 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.4, coord_y) + subpix_inv, 0);
res += sample27 * w[0];
res += sample26 * w[1];
res += sample25 * w[2];
res += sample24 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.6, coord_y) + subpix_inv, 0);
res += sample23 * w[0];
res += sample22 * w[1];
res += sample21 * w[2];
res += sample20 * w[3];
w = ravuLut0.SampleLevel(sampLut0, glsl_vec2(0.8, coord_y) + subpix_inv, 0);
res += sample19 * w[0];
res += sample18 * w[1];
w = ravuLut1.SampleLevel(sampLut1, glsl_vec2(0.0, coord_y) + subpix_ar, 0);
cg = float4x3(0.1 + sample7, 1.1 - sample7, 0.1 + sample8, 1.1 - sample8);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[0] + cg[2] * w[1];
lo += cg[1] * w[0] + cg[3] * w[1];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[0] + cg[2] * w[1];
lo2 += cg[1] * w[0] + cg[3] * w[1];
cg = float4x3(0.1 + sample9, 1.1 - sample9, 0.1 + sample10, 1.1 - sample10);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[2] + cg[2] * w[3];
lo += cg[1] * w[2] + cg[3] * w[3];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[2] + cg[2] * w[3];
lo2 += cg[1] * w[2] + cg[3] * w[3];
w = ravuLut1.SampleLevel(sampLut1, glsl_vec2(0.5, coord_y) + subpix_ar, 0);
cg = float4x3(0.1 + sample13, 1.1 - sample13, 0.1 + sample14, 1.1 - sample14);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[0] + cg[2] * w[1];
lo += cg[1] * w[0] + cg[3] * w[1];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[0] + cg[2] * w[1];
lo2 += cg[1] * w[0] + cg[3] * w[1];
cg = float4x3(0.1 + sample15, 1.1 - sample15, 0.1 + sample16, 1.1 - sample16);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[2] + cg[2] * w[3];
lo += cg[1] * w[2] + cg[3] * w[3];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[2] + cg[2] * w[3];
lo2 += cg[1] * w[2] + cg[3] * w[3];
w = ravuLut1.SampleLevel(sampLut1, glsl_vec2(0.0, coord_y) + subpix_inv_ar, 0);
cg = float4x3(0.1 + sample28, 1.1 - sample28, 0.1 + sample27, 1.1 - sample27);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[0] + cg[2] * w[1];
lo += cg[1] * w[0] + cg[3] * w[1];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[0] + cg[2] * w[1];
lo2 += cg[1] * w[0] + cg[3] * w[1];
cg = float4x3(0.1 + sample26, 1.1 - sample26, 0.1 + sample25, 1.1 - sample25);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[2] + cg[2] * w[3];
lo += cg[1] * w[2] + cg[3] * w[3];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[2] + cg[2] * w[3];
lo2 += cg[1] * w[2] + cg[3] * w[3];
w = ravuLut1.SampleLevel(sampLut1, glsl_vec2(0.5, coord_y) + subpix_inv_ar, 0);
cg = float4x3(0.1 + sample22, 1.1 - sample22, 0.1 + sample21, 1.1 - sample21);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[0] + cg[2] * w[1];
lo += cg[1] * w[0] + cg[3] * w[1];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[0] + cg[2] * w[1];
lo2 += cg[1] * w[0] + cg[3] * w[1];
cg = float4x3(0.1 + sample20, 1.1 - sample20, 0.1 + sample19, 1.1 - sample19);
cg1 = cg;
cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);cg = glsl_matrixCompMult(cg, cg);
hi += cg[0] * w[2] + cg[2] * w[3];
lo += cg[1] * w[2] + cg[3] * w[3];
cg = glsl_matrixCompMult(cg, cg1);
hi2 += cg[0] * w[2] + cg[2] * w[3];
lo2 += cg[1] * w[2] + cg[3] * w[3];
hi = hi2 / hi - 0.1;
lo = 1.1 - lo2 / lo;
res = glsl_mix(res, clamp(res, lo, hi), 0.800000);
return glsl_vec4(res, 1.0);
}
