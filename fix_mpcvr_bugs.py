#!/usr/bin/env python3
"""
Audit & fix script for MPC Video Renderer fork (VideoRenderer-linear_mode_claude).

- Fixes all fork feature bugs and upstream main-project bugs found during full audit.
- Preserves original CRLF/LF line endings and UTF-8 BOMs.
- Strict & idempotent: fails loudly if an anchor doesn't match either the unpatched
  or already-patched snippet.
- Generates:
    tests/unit_tests.cpp  (standalone C++20 tests, zero Windows/D3D dependency)
    tests/smoke_test.py   (cbuffer/resource/vcxproj parity + auto compiler/fxc/MSBuild runner)

Usage:
    python fix_mpcvr_bugs.py [--repo-path PATH] [--dry-run]
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path
from typing import List, Tuple

PatchOp = Tuple[str, str, str]  # (description, old, new)


class PatchError(RuntimeError):
    pass


def read_text_preserve(path: Path) -> Tuple[str, bool, bool]:
    raw = path.read_bytes()
    has_bom = raw.startswith(b"\xef\xbb\xbf")
    if has_bom:
        raw = raw[3:]
    text = raw.decode("utf-8")
    uses_crlf = "\r\n" in text
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    return normalized, uses_crlf, has_bom


def write_text_preserve(path: Path, normalized: str, uses_crlf: bool, has_bom: bool) -> None:
    out_text = normalized.replace("\n", "\r\n") if uses_crlf else normalized
    data = out_text.encode("utf-8")
    if has_bom:
        data = b"\xef\xbb\xbf" + data
    path.write_bytes(data)


def apply_patches(root: Path, rel_path: str, ops: List[PatchOp], dry_run: bool) -> Tuple[int, int]:
    path = root / rel_path
    if not path.is_file():
        raise PatchError(f"Missing expected file: {path}")

    text, uses_crlf, has_bom = read_text_preserve(path)
    original = text
    applied = 0
    already = 0

    for desc, old, new in ops:
        old_n = old.replace("\r\n", "\n")
        new_n = new.replace("\r\n", "\n")
        count_old = text.count(old_n)
        if count_old == 1:
            text = text.replace(old_n, new_n, 1)
            applied += 1
        elif count_old > 1:
            raise PatchError(f"[{rel_path}] Ambiguous anchor ({count_old} matches) for: {desc}")
        else:
            if new_n in text:
                already += 1
            else:
                raise PatchError(f"[{rel_path}] Anchor not found for: {desc}")

    if text != original and not dry_run:
        write_text_preserve(path, text, uses_crlf, has_bom)

    return applied, already


def write_file_if_changed(path: Path, content: str, dry_run: bool) -> bool:
    normalized = content.replace("\r\n", "\n")
    if path.exists():
        existing, _, _ = read_text_preserve(path)
        if existing == normalized:
            return False
    if not dry_run:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(normalized.encode("utf-8"))
    return True


def build_patches() -> List[Tuple[str, List[PatchOp]]]:
    patches: List[Tuple[str, List[PatchOp]]] = []

    # 1. Source/AutoProfile.h
    patches.append(("Source/AutoProfile.h", [
        (
            "Keep 16F precision when SDR display LUT (WideGamutOklab or Bt1886) is active on non-HDR/non-ACM display",
            r'''		const bool isSdr8BitBypass = (out.scaleMode == AutoScaleMode::Bypass)
			&& !isHdrContent && content.bitDepth <= 8 && disp.bitsPerColor <= 8
			&& !out.useIccLut && !out.useOklabGamut;''',
            r'''		const bool needsDisplayLut = !disp.hdrEnabled && !disp.acmEnabled
			&& (out.useIccLut || out.useOklabGamut
				|| out.colorMgmt == ColorMgmtMode::WideGamutOklab
				|| out.targetGamma == TargetGamma::Bt1886);
		const bool isSdr8BitBypass = (out.scaleMode == AutoScaleMode::Bypass)
			&& !isHdrContent && content.bitDepth <= 8 && disp.bitsPerColor <= 8
			&& !needsDisplayLut;''',
        ),
    ]))

    # 2. Source/Lut3DLoader.h
    patches.append(("Source/Lut3DLoader.h", [
        (
            "Include <locale> for locale-independent float parsing",
            r'''#include <fstream>
#include <sstream>''',
            r'''#include <fstream>
#include <locale>
#include <sstream>''',
        ),
        (
            "LoadCubeText: classic locale, reject trailing garbage, reject DOMAIN_* after data, support LUT_3D_INPUT_RANGE",
            r'''		std::istringstream iss(text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? text.substr(3) : text);
		std::string line;
		while (std::getline(iss, line)) {
			// Strip leading whitespace and ignore empty lines / comments
			size_t first = line.find_first_not_of(" \t\r\n");
			if (first == std::string::npos || line[first] == '#') {
				continue;
			}
			std::istringstream ls(line.substr(first));
			std::string tok;
			ls >> tok;
			if (tok == "TITLE" || tok == "LUT_1D_SIZE") {
				if (tok == "LUT_1D_SIZE") {
					return false; // 1D LUTs not supported here
				}
				continue;
			}
			if (tok == "LUT_3D_SIZE") {
				if (N != 0 || !data.empty() || !(ls >> N) || N < 2 || N > 65) {
					return false;
				}
				data.reserve(size_t(N) * N * N * 4);
				continue;
			}
			if (tok == "DOMAIN_MIN") {
				if (!(ls >> domMin[0] >> domMin[1] >> domMin[2])) return false;
				continue;
			}
			if (tok == "DOMAIN_MAX") {
				if (!(ls >> domMax[0] >> domMax[1] >> domMax[2])) return false;
				continue;
			}
			// Numeric RGB triplet
			std::istringstream ns(line.substr(first));
			float r = 0, g = 0, b = 0;
			if (ns >> r >> g >> b) {
				if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
					return false;
				}
				data.push_back(std::clamp(r, 0.0f, 1.0f));
				data.push_back(std::clamp(g, 0.0f, 1.0f));
				data.push_back(std::clamp(b, 0.0f, 1.0f));
				data.push_back(1.0f);
			}
		}''',
            r'''		std::istringstream iss(text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? text.substr(3) : text);
		iss.imbue(std::locale::classic());
		std::string line;
		while (std::getline(iss, line)) {
			// Strip leading whitespace and ignore empty lines / comments
			size_t first = line.find_first_not_of(" \t\r\n");
			if (first == std::string::npos || line[first] == '#') {
				continue;
			}
			std::istringstream ls(line.substr(first));
			ls.imbue(std::locale::classic());
			std::string tok;
			ls >> tok;
			if (tok == "TITLE" || tok == "LUT_1D_SIZE") {
				if (tok == "LUT_1D_SIZE") {
					return false; // 1D LUTs not supported here
				}
				continue;
			}
			if (tok == "LUT_3D_SIZE") {
				if (N != 0 || !data.empty() || !(ls >> N) || N < 2 || N > 65) {
					return false;
				}
				data.reserve(size_t(N) * N * N * 4);
				continue;
			}
			if (tok == "DOMAIN_MIN") {
				if (!data.empty() || !(ls >> domMin[0] >> domMin[1] >> domMin[2])) return false;
				continue;
			}
			if (tok == "DOMAIN_MAX") {
				if (!data.empty() || !(ls >> domMax[0] >> domMax[1] >> domMax[2])) return false;
				continue;
			}
			if (tok == "LUT_3D_INPUT_RANGE") {
				float lo = 0.0f, hi = 1.0f;
				if (!data.empty() || !(ls >> lo >> hi)) return false;
				domMin[0] = domMin[1] = domMin[2] = lo;
				domMax[0] = domMax[1] = domMax[2] = hi;
				continue;
			}
			// Numeric RGB triplet
			std::istringstream ns(line.substr(first));
			ns.imbue(std::locale::classic());
			float r = 0, g = 0, b = 0;
			if (ns >> r >> g >> b) {
				std::string extra;
				if (ns >> extra && extra[0] != '#') {
					return false;
				}
				if (N == 0 || !std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
					return false;
				}
				data.push_back(std::clamp(r, 0.0f, 1.0f));
				data.push_back(std::clamp(g, 0.0f, 1.0f));
				data.push_back(std::clamp(b, 0.0f, 1.0f));
				data.push_back(1.0f);
			}
		}''',
        ),
        (
            "Load3dlText: classic locale for float parsing",
            r'''		std::istringstream iss(text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? text.substr(3) : text);
		std::string line;
		bool skippedHeader = false;
		while (std::getline(iss, line)) {
			size_t first = line.find_first_not_of(" \t\r\n");
			if (first == std::string::npos || line[first] == '#') {
				continue;
			}
			std::istringstream ns(line.substr(first));''',
            r'''		std::istringstream iss(text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? text.substr(3) : text);
		iss.imbue(std::locale::classic());
		std::string line;
		bool skippedHeader = false;
		while (std::getline(iss, line)) {
			size_t first = line.find_first_not_of(" \t\r\n");
			if (first == std::string::npos || line[first] == '#') {
				continue;
			}
			std::istringstream ns(line.substr(first));
			ns.imbue(std::locale::classic());''',
        ),
    ]))

    # 3. Source/DisplayConfig.h
    patches.append(("Source/DisplayConfig.h", [
        (
            "Fix ACMEnabled() on Win11 22H2/23H2 and avoid reporting ACM active during HDR or inactive policy on 24H2",
            r'''	bool ACMEnabled() const {
		if (IsWindows11_24H2OrGreater()) {
			return windows1124H2Colors.wideColorSupported && windows1124H2Colors.wideColorUserEnabled;
		}

		return false;
	}''',
            r'''	bool ACMEnabled() const {
		if (IsWindows11_24H2OrGreater()) {
			return windows1124H2Colors.activeColorMode == DISPLAYCONFIG_ADVANCED_COLOR_MODE::DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG
				|| (windows1124H2Colors.wideColorSupported && windows1124H2Colors.wideColorUserEnabled
					&& windows1124H2Colors.advancedColorActive
					&& windows1124H2Colors.activeColorMode != DISPLAYCONFIG_ADVANCED_COLOR_MODE::DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR);
		}

		return advancedColor.advancedColorSupported && advancedColor.advancedColorEnabled
			&& advancedColor.wideColorEnforced && !advancedColor.advancedColorForceDisabled;
	}''',
        ),
    ]))

    # 4. Source/DisplayConfig.cpp
    patches.append(("Source/DisplayConfig.cpp", [
        (
            "Define WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE fallback",
            r'''#ifndef WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER
#define WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER static_cast<WCS_PROFILE_MANAGEMENT_SCOPE>(1)
#endif''',
            r'''#ifndef WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE
#define WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE static_cast<WCS_PROFILE_MANAGEMENT_SCOPE>(0)
#endif
#ifndef WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER
#define WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER static_cast<WCS_PROFILE_MANAGEMENT_SCOPE>(1)
#endif''',
        ),
        (
            "Query display user scope with system-wide fallback in QueryDisplayColorProfiles()",
            r'''	using PFN_ColorProfileGetDisplayDefault = HRESULT(WINAPI*)(WCS_PROFILE_MANAGEMENT_SCOPE, LUID, UINT32, COLORPROFILETYPE, COLORPROFILESUBTYPE, LPWSTR*);
	auto pfn = reinterpret_cast<PFN_ColorProfileGetDisplayDefault>(
		GetProcAddress(hMscms, "ColorProfileGetDisplayDefault"));
	auto pfnGetColorDir = reinterpret_cast<PFN_GetColorDirectoryW>(
		GetProcAddress(hMscms, "GetColorDirectoryW"));
	if (pfn) {
		LPWSTR pPath = nullptr;
		if (SUCCEEDED(pfn(WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER, adapterId, sourceId, CPT_ICC, CPST_STANDARD_DISPLAY_COLOR_MODE, &pPath)) && pPath) {
			outSdr = ResolveColorProfilePath(pPath, pfnGetColorDir);
			LocalFree(pPath);
		}
		pPath = nullptr;
		if (SUCCEEDED(pfn(WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER, adapterId, sourceId, CPT_ICC, CPST_EXTENDED_DISPLAY_COLOR_MODE, &pPath)) && pPath) {
			outHdr = ResolveColorProfilePath(pPath, pfnGetColorDir);
			LocalFree(pPath);
		}
	}''',
            r'''	using PFN_ColorProfileGetDisplayUserScope = HRESULT(WINAPI*)(LUID, UINT32, WCS_PROFILE_MANAGEMENT_SCOPE*);
	using PFN_ColorProfileGetDisplayDefault = HRESULT(WINAPI*)(WCS_PROFILE_MANAGEMENT_SCOPE, LUID, UINT32, COLORPROFILETYPE, COLORPROFILESUBTYPE, LPWSTR*);
	auto pfnGetScope = reinterpret_cast<PFN_ColorProfileGetDisplayUserScope>(
		GetProcAddress(hMscms, "ColorProfileGetDisplayUserScope"));
	auto pfn = reinterpret_cast<PFN_ColorProfileGetDisplayDefault>(
		GetProcAddress(hMscms, "ColorProfileGetDisplayDefault"));
	auto pfnGetColorDir = reinterpret_cast<PFN_GetColorDirectoryW>(
		GetProcAddress(hMscms, "GetColorDirectoryW"));
	if (pfn) {
		auto queryDefault = [&](COLORPROFILESUBTYPE subType, std::wstring& outPath) {
			WCS_PROFILE_MANAGEMENT_SCOPE scope = WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER;
			if (pfnGetScope) {
				WCS_PROFILE_MANAGEMENT_SCOPE queriedScope = WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE;
				if (SUCCEEDED(pfnGetScope(adapterId, sourceId, &queriedScope))) {
					scope = queriedScope;
				}
			}
			LPWSTR pPath = nullptr;
			HRESULT hr = pfn(scope, adapterId, sourceId, CPT_ICC, subType, &pPath);
			if ((FAILED(hr) || !pPath || !*pPath) && scope != WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE) {
				if (pPath) {
					LocalFree(pPath);
					pPath = nullptr;
				}
				hr = pfn(WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE, adapterId, sourceId, CPT_ICC, subType, &pPath);
			}
			if (SUCCEEDED(hr) && pPath) {
				outPath = ResolveColorProfilePath(pPath, pfnGetColorDir);
				LocalFree(pPath);
			} else if (pPath) {
				LocalFree(pPath);
			}
		};
		queryDefault(CPST_STANDARD_DISPLAY_COLOR_MODE, outSdr);
		queryDefault(CPST_EXTENDED_DISPLAY_COLOR_MODE, outHdr);
	}''',
        ),
        (
            "Pass targetInfo.adapterId to QueryDisplayColorProfiles() per Win32 spec",
            r'''					QueryDisplayColorProfiles(path.sourceInfo.adapterId, path.sourceInfo.id,
						displayConfig.sdrColorProfilePath, displayConfig.hdrColorProfilePath);''',
            r'''					QueryDisplayColorProfiles(path.targetInfo.adapterId, path.sourceInfo.id,
						displayConfig.sdrColorProfilePath, displayConfig.hdrColorProfilePath);''',
        ),
    ]))

    # 5. Shaders/resize/cas.hlsl
    patches.append(("Shaders/resize/cas.hlsl", [
        (
            "Add ApplyCASClamped() so letterboxed/pillarboxed video never bleeds margin pixels",
            r'''inline float3 ApplyCAS(Texture2D tex, SamplerState samp, float2 uv, float2 dxdy, float sharpness)
{
	float3 result = 0.0;
	if (sharpness <= 0.0) {
		result = tex.SampleLevel(samp, uv, 0).rgb;
	} else {
		float3 b = tex.SampleLevel(samp, uv + float2(0.0, -dxdy.y), 0).rgb;
		float3 d = tex.SampleLevel(samp, uv + float2(-dxdy.x, 0.0), 0).rgb;
		float3 e = tex.SampleLevel(samp, uv, 0).rgb;
		float3 f = tex.SampleLevel(samp, uv + float2(dxdy.x, 0.0), 0).rgb;
		float3 h = tex.SampleLevel(samp, uv + float2(0.0, dxdy.y), 0).rgb;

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
}''',
            r'''inline float3 ApplyCASClamped(Texture2D tex, SamplerState samp, float2 uv, float2 dxdy, float4 uvClamp, float sharpness)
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
}''',
        ),
    ]))

    # 6. Shaders/convert/dither.hlsl
    patches.append(("Shaders/convert/dither.hlsl", [
        (
            "Clamp ApplyTPDFDither() output to [0, 1]",
            r'''	return floor(scaled + dither) / quantization;''',
            r'''	return saturate(floor(scaled + dither) / quantization);''',
        ),
    ]))

    # 7. Shaders/d3d11/ps_final_pass.hlsl
    patches.append(("Shaders/d3d11/ps_final_pass.hlsl", [
        (
            "Add casClamp, replace tiled RGB grain with non-tiling PCG luma grain, and use SampleLevel in dither branch",
            r'''cbuffer PS_CONSTANTS : register(b0)
{
    float2 ditherCoordScale;
    float2 ditherOffset;
    float4 lutParams;    // x = (N-1)/N, y = 0.5/N, z = enabled (>0.5), w = reserved
    float4 effectParams; // x = grainStrength (0 = off), y = reserved (A/B split uses RenderAbOriginal), z = casSharpness (0 = off), w = reserved
    float4 texParams;    // xy = 1 / texSize, zw = reserved
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

float4 main(PS_INPUT input) : SV_Target
{
    float4 pixel = tex.Sample(samp, input.Tex);
    if (effectParams.z > 0.0) {
        pixel.rgb = ApplyCAS(tex, samp, input.Tex, texParams.xy, effectParams.z);
    }

    if (lutParams.z > 0.5) {
        pixel.rgb = Apply3DLut(texLut3D, sampLut3D, pixel.rgb, lutParams.x, lutParams.y);
    }

    float2 baseUv = input.Tex * ditherCoordScale + ditherOffset;

    float3 r1 = float3(
        texDither.Sample(sampDither, baseUv).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_G1).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_B1).r
    );
    float3 r2 = float3(
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_R2).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_G2).r,
        texDither.Sample(sampDither, baseUv + DITHER_OFFSET_B2).r
    );

    // Optional subtle film grain on enhanced side (luminance-masked so pure black/white stay clean)
    // Sampled at decorrelated prime offsets so grain does not correlate with ApplyTPDFDither().
    if (effectParams.x > 0.0) {
        float2 grainUv = baseUv + float2(7.0, 13.0) / 32.0;
        float3 g1 = float3(
            texDither.Sample(sampDither, grainUv).r,
            texDither.Sample(sampDither, grainUv + float2(11.0, 3.0) / 32.0).r,
            texDither.Sample(sampDither, grainUv + float2(17.0, 23.0) / 32.0).r
        );
        float3 g2 = float3(
            texDither.Sample(sampDither, grainUv + float2(29.0, 5.0) / 32.0).r,
            texDither.Sample(sampDither, grainUv + float2(3.0, 19.0) / 32.0).r,
            texDither.Sample(sampDither, grainUv + float2(13.0, 29.0) / 32.0).r
        );
        float luma = dot(pixel.rgb, float3(0.2126, 0.7152, 0.0722));
        float mask = smoothstep(0.02, 0.12, luma) * (1.0 - smoothstep(0.88, 0.98, luma));
        pixel.rgb = saturate(pixel.rgb + (g1 + g2 - 1.0) * effectParams.x * mask);
    }

    if (texParams.z > 0.5) { // dithering is enabled in the settings
        pixel.rgb = ApplyTPDFDither(pixel.rgb, r1, r2, QUANTIZATION);
        pixel.a = floor(pixel.a * QUANTIZATION + r1.r) / QUANTIZATION;
    }

    return pixel;
};''',
            r'''cbuffer PS_CONSTANTS : register(b0)
{
    float2 ditherCoordScale;
    float2 ditherOffset;
    float4 lutParams;    // x = (N-1)/N, y = 0.5/N, z = enabled (>0.5), w = reserved
    float4 effectParams; // x = grainStrength (0 = off), y = frameSeed (exact integer <= 2^23), z = casSharpness (0 = off), w = reserved
    float4 texParams;    // xy = 1 / texSize, z = ditherEnabled (>0.5), w = reserved
    float4 casClamp;     // xy = minUV, zw = maxUV (active video rect bounds inside texture)
};

struct PS_INPUT
{
    float4 Pos : SV_POSITION;
    float2 Tex : TEXCOORD;
};

uint pcgHash(uint x)
{
    x = x * 747796405u + 2891336453u;
    x = ((x >> ((x >> 28u) + 4u)) ^ x) * 277803737u;
    return (x >> 22u) ^ x;
}

float grainRand01(inout uint state)
{
    state = pcgHash(state);
    return (state & 0xFFFFFFu) * (1.0 / 16777216.0);
}

float4 main(PS_INPUT input) : SV_Target
{
    float4 pixel = tex.Sample(samp, input.Tex);
    if (effectParams.z > 0.0) {
        pixel.rgb = ApplyCASClamped(tex, samp, input.Tex, texParams.xy, casClamp, effectParams.z);
    }

    if (lutParams.z > 0.5) {
        pixel.rgb = Apply3DLut(texLut3D, sampLut3D, pixel.rgb, lutParams.x, lutParams.y);
    }

    // Optional non-tiling luma film grain (luminance-masked so pure black/white stay clean)
    if (effectParams.x > 0.0) {
        uint2 gp = uint2(max(input.Pos.xy, 0.0));
        uint gState = pcgHash(gp.x ^ pcgHash(gp.y ^ pcgHash(uint(effectParams.y))));
        float gY = grainRand01(gState) + grainRand01(gState) - 1.0;
        float luma = dot(pixel.rgb, float3(0.2126, 0.7152, 0.0722));
        float mask = smoothstep(0.02, 0.12, luma) * (1.0 - smoothstep(0.88, 0.98, luma));
        pixel.rgb = saturate(pixel.rgb + gY * effectParams.x * mask);
    }

    if (texParams.z > 0.5) { // dithering is enabled and needed (or float FX active)
        float2 baseUv = input.Tex * ditherCoordScale + ditherOffset;

        float3 r1 = float3(
            texDither.SampleLevel(sampDither, baseUv, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_G1, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_B1, 0).r
        );
        float3 r2 = float3(
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_R2, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_G2, 0).r,
            texDither.SampleLevel(sampDither, baseUv + DITHER_OFFSET_B2, 0).r
        );

        pixel.rgb = ApplyTPDFDither(pixel.rgb, r1, r2, QUANTIZATION);
        pixel.a = saturate(floor(pixel.a * QUANTIZATION + r1.r) / QUANTIZATION);
    }

    return pixel;
};''',
        ),
    ]))

    # 8. Shaders/d3d11/ps_deband.hlsl
    patches.append(("Shaders/d3d11/ps_deband.hlsl", [
        (
            "Mask deband grain symmetrically away from pure black/white so black bars are never lifted",
            r'''	float n0 = rand01(state);
	float n1 = rand01(state);
	float n2 = rand01(state);
	// the noise never pushes a value out of 0..1; values that were already outside are kept
	color = clamp(color + (float3(n0, n1, n2) - 0.5) * grain, min(color, 0.0), max(color, 1.0));''',
            r'''	float n0 = rand01(state);
	float n1 = rand01(state);
	float n2 = rand01(state);
	// Add zero-mean noise only strictly inside [0.5 * grain, 1 - 0.5 * grain] so pure black bars
	// and peak white are never biased/lifted (avoiding rectified noise dots after dithering).
	float halfGrain = 0.5 * grain;
	float3 gMask = step(halfGrain, color) * step(color, 1.0 - halfGrain);
	color = clamp(color + (float3(n0, n1, n2) - 0.5) * grain * gMask, min(color, 0.0), max(color, 1.0));''',
        ),
    ]))

    # 9. Shaders/d3d11/cs_hdr_resolve.hlsl
    patches.append(("Shaders/d3d11/cs_hdr_resolve.hlsl", [
        (
            "Guard HDR peak resolver state against NaN/out-of-range values",
            r'''	const bool first = s.z < 0.5f;''',
            r'''	const bool first = !(s.z > 0.5f)
		|| !(s.x >= 0.0f && s.x <= 1.0f)
		|| !(s.y >= 0.0f && s.y <= 1.0f)
		|| !(s.w >= 0.0f && s.w <= 1.0f)
		|| !(win.z >= 0.0f && win.z <= 1.0f);''',
        ),
    ]))

    # 10. Shaders/d3d9/hdr_peak_state.hlsl
    patches.append(("Shaders/d3d9/hdr_peak_state.hlsl", [
        (
            "Guard D3D9 HDR peak state against uninitialized VRAM or NaN latching",
            r'''    const bool first = prev.x <= 0.0f;''',
            r'''    const bool first = !(prev.x > 0.0f && prev.x <= 1.0f)
        || !(prev.y >= 0.0f && prev.y <= 1.0f)
        || !(prev.z >= 0.0f && prev.z <= 1.0f);''',
        ),
    ]))

    # 11. Source/D3D11VP.cpp
    patches.append(("Source/D3D11VP.cpp", [
        (
            "Guard ValueDXVA2toD3D11() against division by zero when Multiplier == 0",
            r'''int ValueDXVA2toD3D11(const DXVA2_Fixed32 fixed, const D3D11_VIDEO_PROCESSOR_FILTER_RANGE& range)
{
	float value = DXVA2FixedToFloat(fixed) / range.Multiplier;''',
            r'''int ValueDXVA2toD3D11(const DXVA2_Fixed32 fixed, const D3D11_VIDEO_PROCESSOR_FILTER_RANGE& range)
{
	if (range.Multiplier == 0.0f) {
		return range.Default;
	}
	float value = DXVA2FixedToFloat(fixed) / range.Multiplier;''',
        ),
        (
            "Only compute ProcAmp filter levels for supported filters",
            r'''void CD3D11VP::SetProcAmpValues(DXVA2_ProcAmpValues *pValues)
{
	m_VPFilters[0].value = ValueDXVA2toD3D11(pValues->Brightness, m_VPFilters[0].range);
	m_VPFilters[1].value = ValueDXVA2toD3D11(pValues->Contrast,   m_VPFilters[1].range);
	m_VPFilters[2].value = ValueDXVA2toD3D11(pValues->Hue,        m_VPFilters[2].range);
	m_VPFilters[3].value = ValueDXVA2toD3D11(pValues->Saturation, m_VPFilters[3].range);
	m_bUpdateFilters = true;
}''',
            r'''void CD3D11VP::SetProcAmpValues(DXVA2_ProcAmpValues *pValues)
{
	if (m_VPFilters[0].support) { m_VPFilters[0].value = ValueDXVA2toD3D11(pValues->Brightness, m_VPFilters[0].range); }
	if (m_VPFilters[1].support) { m_VPFilters[1].value = ValueDXVA2toD3D11(pValues->Contrast,   m_VPFilters[1].range); }
	if (m_VPFilters[2].support) { m_VPFilters[2].value = ValueDXVA2toD3D11(pValues->Hue,        m_VPFilters[2].range); }
	if (m_VPFilters[3].support) { m_VPFilters[3].value = ValueDXVA2toD3D11(pValues->Saturation, m_VPFilters[3].range); }
	m_bUpdateFilters = true;
}''',
        ),
        (
            "Apply m_bUpdateFilters on field 2 too so A/B split resets saturation on interlaced video",
            r'''	if (!second) {
		m_pVideoContext->VideoProcessorSetStreamFrameFormat(m_pVideoProcessor, 0, sampleFormat);

		if (m_bUpdateFilters) {
			for (UINT i = 0; i < std::size(m_VPFilters); i++) {
				auto& filter = m_VPFilters[i];
				if (filter.support) {
					BOOL bEnable = (filter.value != filter.range.Default);
					m_pVideoContext->VideoProcessorSetStreamFilter(m_pVideoProcessor, 0, (D3D11_VIDEO_PROCESSOR_FILTER)i, bEnable, filter.value);
				}
			}
			m_bUpdateFilters = false;
		}
	}''',
            r'''	if (!second) {
		m_pVideoContext->VideoProcessorSetStreamFrameFormat(m_pVideoProcessor, 0, sampleFormat);
	}

	if (m_bUpdateFilters) {
		for (UINT i = 0; i < std::size(m_VPFilters); i++) {
			auto& filter = m_VPFilters[i];
			if (filter.support) {
				BOOL bEnable = (filter.value != filter.range.Default);
				m_pVideoContext->VideoProcessorSetStreamFilter(m_pVideoProcessor, 0, (D3D11_VIDEO_PROCESSOR_FILTER)i, bEnable, filter.value);
			}
		}
		m_bUpdateFilters = false;
	}''',
        ),
    ]))

    # 12. Source/VideoProcessor.h
    patches.append(("Source/VideoProcessor.h", [
        (
            "Add virtual ResetMetadata(bool resetDovi) hook",
            r'''	virtual void Flush() = 0;''',
            r'''	virtual void Flush() = 0;
	virtual void ResetMetadata(bool /*resetDovi*/ = true) {}''',
        ),
    ]))

    # 13. Source/VideoProcessor.cpp
    patches.append(("Source/VideoProcessor.cpp", [
        (
            "Validate DoVi bit depth, coef_log2_denom, poly_order, and mmr_order in CheckDoviMetadata()",
            r'''	for (const auto& curve : pDOVIMetadata->Mapping.curves) {
		if (curve.num_pivots < 2 || curve.num_pivots > 9) {
			return false;
		}
		for (int i = 0; i < int(curve.num_pivots - 1); i++) {
			if (curve.mapping_idc[i] > maxReshapeMethon) { // 0 polynomial, 1 mmr
				return false;
			}
		}
	}''',
            r'''	if (pDOVIMetadata->Header.bl_bit_depth < 8 || pDOVIMetadata->Header.bl_bit_depth > 16
			|| pDOVIMetadata->Header.coef_log2_denom > 30) {
		return false;
	}

	for (const auto& curve : pDOVIMetadata->Mapping.curves) {
		if (curve.num_pivots < 2 || curve.num_pivots > 9) {
			return false;
		}
		for (int i = 0; i < int(curve.num_pivots - 1); i++) {
			if (curve.mapping_idc[i] > maxReshapeMethon) { // 0 polynomial, 1 mmr
				return false;
			}
			if (curve.mapping_idc[i] == 0 && curve.poly_order[i] > 2) {
				return false;
			}
			if (curve.mapping_idc[i] == 1 && (curve.mmr_order[i] < 1 || curve.mmr_order[i] > 3)) {
				return false;
			}
		}
	}''',
        ),
    ]))

    # 14. Source/DX11VideoProcessor.h
    patches.append(("Source/DX11VideoProcessor.h", [
        (
            "Add casClamp to PS_FINAL_PASS_CONSTANTS and update effectParams comment",
            r'''	struct PS_FINAL_PASS_CONSTANTS {
		float ditherCoordScale[2];
		float ditherOffset[2];
		float lutParams[4];    // x = (N-1)/N, y = 0.5/N, z = enabled, w = reserved
		float effectParams[4]; // x = grainStrength, y = reserved (A/B split uses RenderAbOriginal), z = casSharpness, w = reserved
		float texParams[4];    // xy = 1/texSize, zw = reserved
	};''',
            r'''	struct PS_FINAL_PASS_CONSTANTS {
		float ditherCoordScale[2];
		float ditherOffset[2];
		float lutParams[4];    // x = (N-1)/N, y = 0.5/N, z = enabled, w = reserved
		float effectParams[4]; // x = grainStrength, y = frameSeed (exact integer <= 2^23), z = casSharpness, w = reserved
		float texParams[4];    // xy = 1/texSize, z = ditherEnabled, w = reserved
		float casClamp[4];     // xy = minUV, zw = maxUV
	};''',
        ),
        (
            "Track m_fLastSdrPeak for peak-change detection",
            r'''	float m_fHdrMeasuredPeakNits  = 0.0f;
	float m_fHdrSmoothedPeakNits  = 0.0f;''',
            r'''	float m_fHdrMeasuredPeakNits  = 0.0f;
	float m_fHdrSmoothedPeakNits  = 0.0f;
	float m_fLastSdrPeak          = -1.0f;''',
        ),
        (
            "Declare ResetHdrMeasureState()",
            r'''	void ReleaseHdrMeasure();''',
            r'''	void ReleaseHdrMeasure();
	void ResetHdrMeasureState();''',
        ),
        (
            "Include DoVi in IsHdrEncodedOutput(), add EffectiveVPScaling(), and fix NeedsShaderVPForFeatures() for SDR on HDR displays",
            r'''	bool IsHdrEncodedOutput() const {
		const bool passthrough = IsHdrPassthroughActive();
		const bool sdrOut = m_bConvertToSdr && !passthrough;
		const auto tf = m_srcExFmt.VideoTransferFunction;
		return !sdrOut && (tf == MFVideoTransFunc_2084
			|| (tf == MFVideoTransFunc_HLG && (passthrough || m_srcExFmt.VideoPrimaries != MFVideoPrimaries_BT2020)));
	}
	int m_iProfileBitDepth = 8; // bit depth of the media being initialized, for UpdateAutoProfile()

	bool NeedsShaderVPForFeatures() const {
		if ((m_bAutoProfile && m_ResolvedProfile.useD3D11VP) || IsHdrEncodedOutput()) {
			return false;
		}
		const bool passthrough = m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping);
		// RTX Video HDR exists only in the D3D11 VP, keep it and let the driver apply the saturation
		const bool rtxVideoHdr = m_bVPRTXVideoHDR && passthrough && m_iTexFormat != TEXFMT_8INT && !SourceIsHDR();
		// at default saturation the linear and Oklab modes change nothing
		const bool saturation = EffectiveSaturationMode() >= SATMODE_LinearLight && !rtxVideoHdr
			&& std::abs(DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Saturation) - 1.0f) > 1e-4f;
		// same conditions as IsDebandActive()
		const bool deband = (m_iDebandStrength > DEBAND_Off || m_iDebandFadeStrength > 0) && !passthrough
			&& !(!m_bConvertToSdr && (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084
				|| m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG));
		return saturation || deband;
	}''',
            r'''	bool IsHdrEncodedOutput() const {
		const bool passthrough = IsHdrPassthroughActive();
		const bool sdrOut = m_bConvertToSdr && !passthrough;
		const auto tf = m_srcExFmt.VideoTransferFunction;
		return !sdrOut && (tf == MFVideoTransFunc_2084
			|| m_Dovi.bValid
			|| (tf == MFVideoTransFunc_HLG && (passthrough || m_srcExFmt.VideoPrimaries != MFVideoPrimaries_BT2020)));
	}
	bool EffectiveVPScaling() const {
		if (!m_bVPScaling) {
			return false;
		}
		if (m_bAutoProfile && !m_ResolvedProfile.useD3D11VP && !m_bVPUseRTXVideoHDR
				&& m_ResolvedProfile.scaleMode != AutoProfile::AutoScaleMode::Bypass) {
			return false; // let shader scaler run so auto linear/sigmoidal/anti-ringing apply
		}
		return true;
	}
	int m_iProfileBitDepth = 8; // bit depth of the media being initialized, for UpdateAutoProfile()

	bool NeedsShaderVPForFeatures() const {
		if ((m_bAutoProfile && m_ResolvedProfile.useD3D11VP) || IsHdrEncodedOutput()) {
			return false;
		}
		const bool passthrough = m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping);
		// RTX Video HDR exists only in the D3D11 VP, keep it and let the driver apply the saturation
		const bool rtxVideoHdr = m_bVPRTXVideoHDR && passthrough && m_iTexFormat != TEXFMT_8INT && !SourceIsHDR();
		// at default saturation the linear and Oklab modes change nothing
		const bool saturation = EffectiveSaturationMode() >= SATMODE_LinearLight && !rtxVideoHdr
			&& std::abs(DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Saturation) - 1.0f) > 1e-4f;
		// same conditions as IsDebandActive() (IsHdrEncodedOutput() is already false here)
		const bool deband = (m_iDebandStrength > DEBAND_Off || m_iDebandFadeStrength > 0) && !rtxVideoHdr;
		return saturation || deband;
	}''',
        ),
        (
            "Declare ResetMetadata() override",
            r'''	void Flush() override;''',
            r'''	void Flush() override;
	void ResetMetadata(bool resetDovi = true) override;''',
        ),
    ]))

    # 15. Source/DX11VideoProcessor.cpp
    patches.append(("Source/DX11VideoProcessor.cpp", [
        (
            "FillDisplayParams: use MONITOR_DEFAULTTONEAREST",
            r'''	GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), reinterpret_cast<LPMONITORINFO>(&mi));''',
            r'''	GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), reinterpret_cast<LPMONITORINFO>(&mi));''',
        ),
        (
            "FillDisplayParams: verify ICC 'acsp' header signature",
            r'''					if (f.read(reinterpret_cast<char*>(buf.data()), size)) {
						m_DisplayProfile.hasValidIcc = true;
						m_DisplayProfile.iccHasMhc2Conflict = Lut3D::IccBufferHasMhc2Tag(buf.data(), buf.size());
					}''',
            r'''					if (f.read(reinterpret_cast<char*>(buf.data()), size)
							&& buf[36] == 'a' && buf[37] == 'c' && buf[38] == 's' && buf[39] == 'p') {
						m_DisplayProfile.hasValidIcc = true;
						m_DisplayProfile.iccHasMhc2Conflict = Lut3D::IccBufferHasMhc2Tag(buf.data(), buf.size());
					}''',
        ),
        (
            "Init: refresh display LUT via UpdatePostScaleTexures() after swap chain changes",
            r'''			InitSwapChain(bWindowChanged);
			UpdateStatsStatic();
			m_pFilter->OnDisplayModeChange();''',
            r'''			InitSwapChain(bWindowChanged);
			UpdatePostScaleTexures();
			UpdateStatsStatic();
			m_pFilter->OnDisplayModeChange();''',
        ),
        (
            "GetSdrToneMappingPeak: honor MaxCLL even when mastering metadata is absent",
            r'''	const auto& meta = m_hdr10.bValid ? m_hdr10 : m_lastHdr10;
	return SdrToneMappingPeakNits(
		meta.bValid ? static_cast<float>(meta.hdr10.MaxContentLightLevel) : 0.0f,
		meta.bValid ? static_cast<float>(meta.hdr10.MaxMasteringLuminance) : 0.0f, // in nits, as CopySample stores it
		m_Dovi.bValid ? &m_Dovi.msd : nullptr,
		m_iSDRDisplayNits);''',
            r'''	const bool useCur = m_hdr10.bValid || m_hdr10.hdr10.MaxContentLightLevel > 0;
	const float maxCLL = useCur
		? static_cast<float>(m_hdr10.hdr10.MaxContentLightLevel)
		: (m_lastHdr10.bValid ? static_cast<float>(m_lastHdr10.hdr10.MaxContentLightLevel) : 0.0f);
	const float maxMaster = m_hdr10.bValid
		? static_cast<float>(m_hdr10.hdr10.MaxMasteringLuminance)
		: (m_lastHdr10.bValid ? static_cast<float>(m_lastHdr10.hdr10.MaxMasteringLuminance) : 0.0f);
	return SdrToneMappingPeakNits(
		maxCLL,
		maxMaster, // in nits, as CopySample stores it
		m_Dovi.bValid ? &m_Dovi.msd : nullptr,
		m_iSDRDisplayNits);''',
        ),
        (
            "Add ResetHdrMeasureState() implementation",
            r'''	m_pCSHdrResolve.Release();
	m_pCSHdrHist.Release();
}

// Measures the frame the conversion is about to process''',
            r'''	m_pCSHdrResolve.Release();
	m_pCSHdrHist.Release();
}

void CDX11VideoProcessor::ResetHdrMeasureState()
{
	if (m_pHdrStateBuffer && m_pDeviceContext) {
		const float zeros[4] = {};
		const D3D11_BOX box = { 0, 0, 0, sizeof(zeros), 1, 1 }; // clears state[0], setting initialized = 0
		m_pDeviceContext->UpdateSubresource(m_pHdrStateBuffer, 0, &box, zeros, sizeof(zeros), 0);
	}
	m_bHdrStatsCopyPending = false;
	m_fHdrMeasuredPeakNits = 0.0f;
	m_fHdrSmoothedPeakNits = 0.0f;
}

// Measures the frame the conversion is about to process''',
        ),
        (
            "MeasureHdrPeak: only apply SDR peak floor when SDR tone mapping is active",
            r'''		m_iSdrPeakWindowMs / 1000.0f, static_cast<float>(m_iSdrPeakFloorNits)''',
            r'''		m_iSdrPeakWindowMs / 1000.0f, m_bSdrMeasureActive ? static_cast<float>(m_iSdrPeakFloorNits) : 0.0f''',
        ),
        (
            "SetShaderLuminanceParams: record m_fLastSdrPeak",
            r'''void CDX11VideoProcessor::SetShaderLuminanceParams()
{
	FLOAT cbuffer[4] = { 10000.0f / m_iSDRDisplayNits, GetSdrToneMappingPeak(), 0, 0 };''',
            r'''void CDX11VideoProcessor::SetShaderLuminanceParams()
{
	const float peak = GetSdrToneMappingPeak();
	m_fLastSdrPeak = peak;
	FLOAT cbuffer[4] = { 10000.0f / m_iSDRDisplayNits, peak, 0, 0 };''',
        ),
        (
            "CalcStatsParams: increase stats box height for extra fork lines",
            r'''			m_StatsRect.bottom = m_StatsRect.top + 19 * charSize.cy + 5 + 3;''',
            r'''			m_StatsRect.bottom = m_StatsRect.top + 22 * charSize.cy + 5 + 3;''',
        ),
        (
            "SetDevice: null-check ID3D10Multithread",
            r'''	CComQIPtr<ID3D10Multithread> pMultithread(m_pDeviceContext);
	pMultithread->SetMultithreadProtected(TRUE);''',
            r'''	CComQIPtr<ID3D10Multithread> pMultithread(m_pDeviceContext);
	if (pMultithread) {
		pMultithread->SetMultithreadProtected(TRUE);
	}''',
        ),
        (
            "InitSwapChain: validate EDID luminance range and use m_bHdrDisplayModeEnabled for clamping",
            r'''									m_DisplayProfile.hdrEnabled = m_bHdrDisplayModeEnabled; // Windows HDR state, not the swap chain format
									m_DisplayProfile.acmEnabled = m_bACMEnabled;
									m_DisplayProfile.hasLuminanceRange = true;
									m_DisplayProfile.bitsPerColor = static_cast<int>(desc1Out.BitsPerColor);
									m_DisplayProfile.minLuminanceNits = desc1Out.MinLuminance;
									m_DisplayProfile.maxLuminanceNits = bHdrOutput
										? AutoProfile::SanitizeHdrMaxNits(desc1Out.MaxLuminance)
										: AutoProfile::SanitizeFiniteClamp(desc1Out.MaxLuminance > 0.0f ? desc1Out.MaxLuminance : 300.0f, 300.0f, 80.0f, 1000.0f);
									m_DisplayProfile.maxFullFrameNits = bHdrOutput
										? AutoProfile::SanitizeHdrMaxNits(desc1Out.MaxFullFrameLuminance)
										: AutoProfile::SanitizeFiniteClamp(desc1Out.MaxFullFrameLuminance > 0.0f ? desc1Out.MaxFullFrameLuminance : 300.0f, 300.0f, 80.0f, 1000.0f);''',
            r'''									m_DisplayProfile.hdrEnabled = m_bHdrDisplayModeEnabled; // Windows HDR state, not the swap chain format
									m_DisplayProfile.acmEnabled = m_bACMEnabled;
									m_DisplayProfile.hasLuminanceRange = desc1Out.MaxLuminance > 0.0f
										&& std::isfinite(desc1Out.MinLuminance)
										&& desc1Out.MinLuminance >= 0.0f
										&& desc1Out.MinLuminance < desc1Out.MaxLuminance;
									m_DisplayProfile.bitsPerColor = static_cast<int>(desc1Out.BitsPerColor);
									m_DisplayProfile.minLuminanceNits = desc1Out.MinLuminance;
									m_DisplayProfile.maxLuminanceNits = m_bHdrDisplayModeEnabled
										? AutoProfile::SanitizeHdrMaxNits(desc1Out.MaxLuminance)
										: AutoProfile::SanitizeFiniteClamp(desc1Out.MaxLuminance > 0.0f ? desc1Out.MaxLuminance : 300.0f, 300.0f, 80.0f, 1000.0f);
									m_DisplayProfile.maxFullFrameNits = m_bHdrDisplayModeEnabled
										? AutoProfile::SanitizeHdrMaxNits(desc1Out.MaxFullFrameLuminance)
										: AutoProfile::SanitizeFiniteClamp(desc1Out.MaxFullFrameLuminance > 0.0f ? desc1Out.MaxFullFrameLuminance : 300.0f, 300.0f, 80.0f, 1000.0f);''',
        ),
        (
            "InitMediaType: reset HDR measure flags and cached constant buffers",
            r'''	m_pPSHDR10ToneMapping.Release();
	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();''',
            r'''	m_pPSHDR10ToneMapping.Release();
	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();
	m_bSdrMeasureActive = false;
	m_bHdrLocalMeasureActive = false;
	m_lastHDRParamsConstantBuffer = {};
	m_lastDoViDynamicConstantsBuffer = {};
	m_fLastSdrPeak = -1.0f;''',
        ),
        (
            "CopySample: update SDR tone-mapping peak whenever mastering OR MaxCLL changes",
            r'''			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDRContentLightLevel)) {
				m_hdr10.hdr10.MaxContentLightLevel      = hdrCLL->MaxCLL;
				m_hdr10.hdr10.MaxFrameAverageLightLevel = hdrCLL->MaxFALL;
				if (m_bSdrToneMapping) {
					SetShaderLuminanceParams(); // the curve is built from this
				}
			}''',
            r'''			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDRContentLightLevel)) {
				m_hdr10.hdr10.MaxContentLightLevel      = hdrCLL->MaxCLL;
				m_hdr10.hdr10.MaxFrameAverageLightLevel = hdrCLL->MaxFALL;
			}
			if (m_bSdrToneMapping && GetSdrToneMappingPeak() != m_fLastSdrPeak) {
				SetShaderLuminanceParams(); // the curve is built from this
			}''',
        ),
        (
            "CopySample: use IsHdrPassthroughActive() when choosing DoVi L2 trim target",
            r'''						if (!m_bHdrPassthroughSupport) {''',
            r'''						if (!IsHdrPassthroughActive()) {''',
        ),
        (
            "CopySample: avoid premature SetDolbyVisionDynamicParams() before possible InitMediaType() release",
            r'''				SetDolbyVisionDynamicParams();

				m_DoviExtensionMetadata.L5 = {};''',
            r'''				m_DoviExtensionMetadata.L5 = {};''',
        ),
        (
            "CopySample: reorder DoVi re-init before creating curve & L2 constant buffers",
            r'''				if (m_D3D11VP.IsReady()) {
					InitMediaType(&m_pFilter->m_inputMT);
				}
				else if (doviStateChanged) {
					UpdateStatsStatic();
				}

				if (bYCCtoRGBChanged) {
					DLog(L"CDX11VideoProcessor::CopySample() : DoVi ycc_to_rgb_matrix is changed");
					SetShaderConvertColorParams();
				}
				if (bRGBtoLMSChanged || bMMRChanged) {
					DLogIf(bRGBtoLMSChanged, L"CDX11VideoProcessor::CopySample() : DoVi rgb_to_lms_matrix is changed");
					DLogIf(bMMRChanged, L"CDX11VideoProcessor::CopySample() : DoVi has_mmr is changed");
					UpdateConvertColorShader();
				}
				if (bMappingCurvesChanged) {
					if (m_Dovi.bHasMMR) {
						hr = SetShaderDoviCurves();
					} else {
						hr = SetShaderDoviCurvesPoly();
					}
				}

				if (doviStateChanged && !SourceIsHDR10orHLG()) {
					ReleaseSwapChain();
					Init(m_hWnd, false);

					m_srcVideoTransferFunction = 0;
					InitMediaType(&m_pFilter->m_inputMT);
				}''',
            r'''				bool reinitDone = false;
				if (doviStateChanged && !SourceIsHDR10orHLG()) {
					ReleaseSwapChain();
					Init(m_hWnd, false);

					m_srcVideoTransferFunction = 0;
					InitMediaType(&m_pFilter->m_inputMT);
					reinitDone = true;
				}
				else if (m_D3D11VP.IsReady()) {
					InitMediaType(&m_pFilter->m_inputMT);
					reinitDone = true;
				}
				else if (doviStateChanged) {
					UpdateStatsStatic();
				}

				if (reinitDone) {
					SetDolbyVisionDynamicParams();
					if (m_Dovi.bHasMMR) {
						hr = SetShaderDoviCurves();
					} else {
						hr = SetShaderDoviCurvesPoly();
					}
				}
				else {
					SetDolbyVisionDynamicParams();
					if (bYCCtoRGBChanged) {
						DLog(L"CDX11VideoProcessor::CopySample() : DoVi ycc_to_rgb_matrix is changed");
						SetShaderConvertColorParams();
					}
					if (bRGBtoLMSChanged || bMMRChanged) {
						DLogIf(bRGBtoLMSChanged, L"CDX11VideoProcessor::CopySample() : DoVi rgb_to_lms_matrix is changed");
						DLogIf(bMMRChanged, L"CDX11VideoProcessor::CopySample() : DoVi has_mmr is changed");
						UpdateConvertColorShader();
					}
					if (bMappingCurvesChanged) {
						if (m_Dovi.bHasMMR) {
							hr = SetShaderDoviCurves();
						} else {
							hr = SetShaderDoviCurvesPoly();
						}
					}
				}''',
        ),
        (
            "Render: preserve MaxCLL/MaxFALL in fallback m_lastHdr10 when mastering metadata is absent",
            r'''							if (m_DoviMaxContentLightLevel) {
								m_lastHdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
							}
							if (m_DoviMaxFrameAverageLightLevel) {
								m_lastHdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
							}''',
            r'''							if (m_DoviMaxContentLightLevel) {
								m_lastHdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
							}
							if (m_DoviMaxFrameAverageLightLevel) {
								m_lastHdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
							}
							if (!m_lastHdr10.hdr10.MaxContentLightLevel && m_hdr10.hdr10.MaxContentLightLevel) {
								m_lastHdr10.hdr10.MaxContentLightLevel = m_hdr10.hdr10.MaxContentLightLevel;
							}
							if (!m_lastHdr10.hdr10.MaxFrameAverageLightLevel && m_hdr10.hdr10.MaxFrameAverageLightLevel) {
								m_lastHdr10.hdr10.MaxFrameAverageLightLevel = m_hdr10.hdr10.MaxFrameAverageLightLevel;
							}''',
        ),
        (
            "RenderAbOriginal: save/restore m_bDitherUsed, fix HDR/SDR divider color, and use D3D11.0-compatible m_Rect3D",
            r'''	m_bAbBypass = true;
	if (changeSaturation) {
		m_DXVA2ProcAmpValues.Saturation = m_DXVA2ProcAmpRanges[3].DefaultValue;
		applySaturation();
	}
	const HRESULT hr = Process(m_TexAbOriginal.pTexture, m_srcRect, m_videoRect, m_FieldDrawn == 2);
	if (changeSaturation) {
		m_DXVA2ProcAmpValues.Saturation = saturation;
		applySaturation();
	}
	m_bAbBypass = false;
	if (FAILED(hr)) {
		return;
	}

	const LONG split = std::clamp<LONG>(m_videoRect.left + std::lround(m_videoRect.Width() * m_fAbSplitX), 0, desc.Width);
	if (split > 0) {
		const D3D11_BOX box = { 0, 0, 0, static_cast<UINT>(split), desc.Height, 1 };
		m_pDeviceContext->CopySubresourceRegion(pBackBuffer, 0, 0, 0, 0, m_TexAbOriginal.pTexture, 0, &box);
	}

	CComPtr<ID3D11RenderTargetView> pBackView;
	if (SUCCEEDED(m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pBackView))) {
		const float v = m_bHdrDisplayModeEnabled ? 0.58f : 1.0f; // PQ 0.58 is about 200 nits
		const FLOAT line[4] = { v, v, v, 1.0f };
		const D3D11_RECT rect = { std::max<LONG>(split - 1, 0), std::max<LONG>(m_videoRect.top, 0), std::min<LONG>(split + 1, desc.Width),
			std::min<LONG>(m_videoRect.bottom, desc.Height) };
		if (rect.left < rect.right && rect.top < rect.bottom) {
			m_pDeviceContext->ClearView(pBackView, line, &rect, 1);
		}
	}''',
            r'''	const bool prevDitherUsed = m_bDitherUsed;
	m_bAbBypass = true;
	if (changeSaturation) {
		m_DXVA2ProcAmpValues.Saturation = m_DXVA2ProcAmpRanges[3].DefaultValue;
		applySaturation();
	}
	const HRESULT hr = Process(m_TexAbOriginal.pTexture, m_srcRect, m_videoRect, m_FieldDrawn == 2);
	if (changeSaturation) {
		m_DXVA2ProcAmpValues.Saturation = saturation;
		applySaturation();
	}
	m_bAbBypass = false;
	m_bDitherUsed = prevDitherUsed;
	if (FAILED(hr)) {
		return;
	}

	const LONG split = std::clamp<LONG>(m_videoRect.left + std::lround(m_videoRect.Width() * m_fAbSplitX), 0, desc.Width);
	if (split > 0) {
		const D3D11_BOX box = { 0, 0, 0, static_cast<UINT>(split), desc.Height, 1 };
		m_pDeviceContext->CopySubresourceRegion(pBackBuffer, 0, 0, 0, 0, m_TexAbOriginal.pTexture, 0, &box);
	}

	CComPtr<ID3D11RenderTargetView> pBackView;
	if (SUCCEEDED(m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pBackView))) {
		const BYTE v = (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ? 148 : 255; // PQ ~190 nits
		const RECT rect = { std::max<LONG>(split - 1, 0), std::max<LONG>(m_videoRect.top, 0),
			std::min<LONG>(split + 1, static_cast<LONG>(desc.Width)),
			std::min<LONG>(m_videoRect.bottom, static_cast<LONG>(desc.Height)) };
		if (rect.left < rect.right && rect.top < rect.bottom) {
			const SIZE rtSize = { static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height) };
			m_Rect3D.Set(rect, rtSize, D3DCOLOR_XRGB(v, v, v));
			m_Rect3D.Draw(pBackView, rtSize);
		}
	}''',
        ),
        (
            "UpdateTexures: honor EffectiveVPScaling()",
            r'''	if (m_D3D11VP.IsReady()) {
		if (m_bVPScaling) {''',
            r'''	if (m_D3D11VP.IsReady()) {
		if (EffectiveVPScaling()) {''',
        ),
        (
            "UpdateDisplayLut: fall back to primaries gamut mapping if ICC build fails on wide-gamut display",
            r'''	if (useIcc && DisplayLut::BuildFromIcc(m_sDisplayIccPath, gamma, data, blackRatio)) {
		m_strDisplayLut = gamma != 2.2f ? L"ICC profile, BT.1886" : L"ICC profile";
	}
	else if ((mapGamut || gamma != 2.2f) && DisplayLut::BuildFromPrimaries(p, mapGamut, gamma, data, blackRatio)) {
		m_strDisplayLut = !mapGamut ? L"BT.1886" : gamma != 2.2f ? L"display gamut, BT.1886" : L"display gamut";
	}''',
            r'''	const bool fallbackMapGamut = mapGamut || (useIcc && AutoProfile::IsWideGamutPrimaries(p));
	if (useIcc && DisplayLut::BuildFromIcc(m_sDisplayIccPath, gamma, data, blackRatio)) {
		m_strDisplayLut = gamma != 2.2f ? L"ICC profile, BT.1886" : L"ICC profile";
	}
	else if ((fallbackMapGamut || gamma != 2.2f) && DisplayLut::BuildFromPrimaries(p, fallbackMapGamut, gamma, data, blackRatio)) {
		m_strDisplayLut = !fallbackMapGamut ? L"BT.1886" : gamma != 2.2f ? L"display gamut, BT.1886" : L"display gamut";
	}''',
        ),
        (
            "LoadLut3DFile: cap file size at 64 MB before reading into memory",
            r'''	std::ifstream file(path, std::ios::binary);
	if (!file) {
		return E_FAIL;
	}
	std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());''',
            r'''	std::ifstream file(path, std::ios::binary | std::ios::ate);
	if (!file) {
		return E_FAIL;
	}
	const auto fileSize = file.tellg();
	if (fileSize <= 0 || fileSize > 64 * 1024 * 1024) {
		return E_INVALIDARG;
	}
	std::string text(static_cast<size_t>(fileSize), '\0');
	file.seekg(0, std::ios::beg);
	if (!file.read(text.data(), fileSize)) {
		return E_FAIL;
	}''',
        ),
        (
            "UpdateAutoProfile: compute scaleRatio across both axes and use IsVideoDeviceOk()",
            r'''	if (m_srcRectWidth > 0 && !m_videoRect.IsRectEmpty()) {
		const UINT shownSrcWidth = (m_iRotation == 90 || m_iRotation == 270) ? m_srcRectHeight : m_srcRectWidth;
		content.scaleRatio = static_cast<float>(m_videoRect.Width()) / static_cast<float>(std::max(1u, shownSrcWidth));
	}

	AutoProfile::GpuProfile_t gpu = {};
	gpu.supportsD3D11VP = m_D3D11VP.IsReady();''',
            r'''	if (m_srcRectWidth > 0 && m_srcRectHeight > 0 && !m_videoRect.IsRectEmpty()) {
		const UINT shownSrcW = (m_iRotation == 90 || m_iRotation == 270) ? m_srcRectHeight : m_srcRectWidth;
		const UINT shownSrcH = (m_iRotation == 90 || m_iRotation == 270) ? m_srcRectWidth : m_srcRectHeight;
		const float sx = static_cast<float>(m_videoRect.Width()) / static_cast<float>(std::max(1u, shownSrcW));
		const float sy = static_cast<float>(m_videoRect.Height()) / static_cast<float>(std::max(1u, shownSrcH));
		content.scaleRatio = (sx > 0.0f && sy > 0.0f && std::fabs(std::log(sy)) > std::fabs(std::log(sx))) ? sy : sx;
	}

	AutoProfile::GpuProfile_t gpu = {};
	gpu.supportsD3D11VP = m_D3D11VP.IsVideoDeviceOk();''',
        ),
        (
            "FinalPass: pass casClamp, PCG frame seed, gate dithering on needDither || hasFloatFx, and allow grain without texDither",
            r'''	PS_FINAL_PASS_CONSTANTS constants = {
		{ (float)Tex.desc.Width / dither_size, (float)Tex.desc.Height / dither_size },
		{ 0.0f, 0.0f },
		{ useLut ? (lutSize - 1.0f) / lutSize : 0.0f, useLut ? 0.5f / lutSize : 0.0f, useLut ? 1.0f : 0.0f, 0.0f },
		{ (allowFx && m_TexDither.pTexture) ? m_fFilmGrainStrength : 0.0f, 0.0f, allowFx ? m_fCasSharpness : 0.0f, 0.0f },
		{ 1.0f / Tex.desc.Width, 1.0f / Tex.desc.Height, (m_bUseDither && m_TexDither.pTexture) ? 1.0f : 0.0f, 0.0f }
	};''',
            r'''	const bool needDither =
		(m_SwapChainFmt == DXGI_FORMAT_B8G8R8A8_UNORM && m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM
		|| m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM && m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
	const bool hasFloatFx = useLut || (allowFx && (m_fFilmGrainStrength > 0.0f || m_fCasSharpness > 0.0f));
	const bool applyDither = m_bUseDither && m_TexDither.pTexture && (needDither || hasFloatFx);
	const float invW = 1.0f / Tex.desc.Width;
	const float invH = 1.0f / Tex.desc.Height;
	PS_FINAL_PASS_CONSTANTS constants = {
		{ (float)Tex.desc.Width / dither_size, (float)Tex.desc.Height / dither_size },
		{ 0.0f, 0.0f },
		{ useLut ? (lutSize - 1.0f) / lutSize : 0.0f, useLut ? 0.5f / lutSize : 0.0f, useLut ? 1.0f : 0.0f, 0.0f },
		{ allowFx ? m_fFilmGrainStrength : 0.0f, static_cast<float>(m_SampleCounter & 0x7FFFFFu), allowFx ? m_fCasSharpness : 0.0f, 0.0f },
		{ invW, invH, applyDither ? 1.0f : 0.0f, 0.0f },
		{
			(static_cast<float>(srcRect.left) + 0.5f) * invW,
			(static_cast<float>(srcRect.top) + 0.5f) * invH,
			(static_cast<float>(std::max(srcRect.left, srcRect.right - 1)) + 0.5f) * invW,
			(static_cast<float>(std::max(srcRect.top, srcRect.bottom - 1)) + 0.5f) * invH
		}
	};
	m_bDitherUsed = applyDither;''',
        ),
        (
            "FinalPass: bind texDither only when SRV is valid",
            r'''	// Set resources
	m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexDither.pShaderResource.p);
	m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerDither.p);''',
            r'''	// Set resources
	if (m_TexDither.pShaderResource) {
		m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexDither.pShaderResource.p);
		m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerDither.p);
	}''',
        ),
        (
            "IsDebandActive: allow SDR debanding when Windows HDR is enabled",
            r'''	// not for HDR that stays PQ/HLG encoded: the thresholds are meant for SDR gamma encoded values
	if (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
		return false;
	}
	if (!m_bConvertToSdr
			&& (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 || m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG)) {
		return false;
	}''',
            r'''	// not for HDR that stays PQ/HLG encoded or RTX Video HDR: the thresholds are meant for SDR gamma encoded values
	if (IsHdrEncodedOutput() || m_bVPUseRTXVideoHDR) {
		return false;
	}''',
        ),
        (
            "UpdateFadeDetection: use PQ bar threshold whenever input texture is still PQ-encoded",
            r'''	// PQ stays PQ-encoded when not converted to SDR; 0.022 covers mastering black (~0.01 nits) without cropping shadow detail.
	const float barThresh = (!m_bConvertToSdr && m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084)
		? 0.022f : CActiveAreaDetector::BAR_THRESH;''',
            r'''	// On D3D11VP, UpdateFadeDetection runs before PQ->SDR correction, so the input texture is still PQ-encoded.
	const bool inputIsPQ = m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084
		&& (m_D3D11VP.IsReady() || !m_bConvertToSdr || IsHdrPassthroughActive());
	const float barThresh = inputIsPQ ? 0.022f : CActiveAreaDetector::BAR_THRESH;''',
        ),
        (
            "Process: skip fade/active-area detection during screenshot render",
            r'''	if (m_bAbBypass) {
		// the normal pass has done the detection for this frame
	}''',
            r'''	if (m_bAbBypass || m_bSkipDisplayLut) {
		// the normal pass has done the detection for this frame
	}''',
        ),
        (
            "Process: fix m_bFlip and HalfOverUnder subtitle loss when rSrc == dstRect",
            r'''		const bool resized = rSrc != dstRect || rotation != 0;
		m_measurePicture = dstRect;
		m_measureRotation = resized ? rotation : 0;
		m_measureFlip = resized && m_bFlip;''',
            r'''		const bool halfOUIsFirst = m_pPSHalfOUtoInterlace && !m_pPSCorrection && !m_pPSHDR10ToneMapping && m_pPostScaleShaders.empty();
		const bool resized = rSrc != dstRect || rotation != 0 || m_bFlip || halfOUIsFirst;
		m_measurePicture = dstRect;
		m_measureRotation = resized ? rotation : 0;
		m_measureFlip = resized && m_bFlip;''',
        ),
        (
            "Process: avoid advancing HDR peak measurement during screenshot (m_pPSCorrection)",
            r'''			const bool bMeasured = m_bSdrMeasureActive && (m_bAbBypass || MeasureHdrPeak(*pInputTexture, rect) == S_OK);
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSCorrection, m_pCorrectionConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				if (!m_bAbBypass) {
					ReadHdrMeasureStats();
				}
			}''',
            r'''			const bool bMeasured = m_bSdrMeasureActive && (m_bAbBypass || m_bSkipDisplayLut || MeasureHdrPeak(*pInputTexture, rect) == S_OK);
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSCorrection, m_pCorrectionConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				if (!m_bAbBypass && !m_bSkipDisplayLut) {
					ReadHdrMeasureStats();
				}
			}''',
        ),
        (
            "Process: avoid advancing HDR peak measurement during screenshot (m_pPSHDR10ToneMapping)",
            r'''			const bool bMeasured = m_bHdrLocalMeasureActive && (m_bAbBypass || MeasureHdrPeak(*pInputTexture, rect) == S_OK);
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSHDR10ToneMapping, m_pHDR10ToneMappingConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				if (!m_bAbBypass) {
					ReadHdrMeasureStats();
				}
			}''',
            r'''			const bool bMeasured = m_bHdrLocalMeasureActive && (m_bAbBypass || m_bSkipDisplayLut || MeasureHdrPeak(*pInputTexture, rect) == S_OK);
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSHDR10ToneMapping, m_pHDR10ToneMappingConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				if (!m_bAbBypass && !m_bSkipDisplayLut) {
					ReadHdrMeasureStats();
				}
			}''',
        ),
        (
            "Process: let FinalPass() own m_bDitherUsed",
            r'''		if (m_bFinalPass) {
			StepSetting();
			hr = FinalPass(*pTex, pRT, rect, rect);
			m_bDitherUsed = m_bUseDither && m_TexDither.pTexture;
		}''',
            r'''		if (m_bFinalPass) {
			StepSetting();
			hr = FinalPass(*pTex, pRT, rect, rect);
		}''',
        ),
        (
            "SetVideoRect: upgrade internal texture to 16F when Auto Profile leaves 1:1 bypass",
            r'''void CDX11VideoProcessor::SetVideoRect(const CRect& videoRect)
{
	m_videoRect = videoRect;
	UpdateAutoProfile();
	UpdateRenderRect();
	UpdateTexures();
}''',
            r'''void CDX11VideoProcessor::SetVideoRect(const CRect& videoRect)
{
	m_videoRect = videoRect;
	UpdateAutoProfile();
	UpdateRenderRect();
	if (m_bAutoProfile && m_iTexFormat == TEXFMT_AUTOINT && m_srcParams.cformat != CF_NONE) {
		const bool want16F = NeedsHighPrecisionInternalTex();
		const bool is16F = (m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
		if (want16F && !is16F) {
			UpdateTexParams(m_srcParams.CDepth);
			UpdatePostScaleTexures();
		}
	}
	UpdateTexures();
}''',
        ),
        (
            "GetCurentImage: pick FIXCONVERT when !IsPqSupported(), force ConvertToSdr on TexVP screenshot, reset peak caches",
            r'''	const bool bSavedHdrPassthrough = m_bHdrPassthrough;
	const bool bSavedHdrLocalToneMapping = m_bHdrLocalToneMapping;

	if (bHdrPassthrough) {
		m_pPSHDR10ToneMapping.Release();
		m_pHDR10ToneMappingConstants.Release();

		if (m_D3D11VP.IsReady()) {
			m_pPSCorrection.Release();

			auto resId = (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 || m_bVPUseRTXVideoHDR) ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
			SetShaderLuminanceParams();
		} else {
			m_bHdrPassthrough = false;
			m_bHdrLocalToneMapping = false;
			UpdateConvertColorShader();
		}
	}''',
            r'''	const bool bSavedHdrPassthrough = m_bHdrPassthrough;
	const bool bSavedHdrLocalToneMapping = m_bHdrLocalToneMapping;
	const bool bSavedConvertToSdr = m_bConvertToSdr;

	if (bHdrPassthrough) {
		m_pPSHDR10ToneMapping.Release();
		m_pHDR10ToneMappingConstants.Release();
		m_lastHDRParamsConstantBuffer = {};

		if (m_D3D11VP.IsReady()) {
			m_pPSCorrection.Release();

			UINT resId = 0;
			if (m_bVPUseRTXVideoHDR) {
				resId = IDF_PS_11_CONVERT_PQ_TO_SDR;
			} else if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084) {
				resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_PQ_TO_SDR;
			} else {
				resId = IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
			}
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
			SetShaderLuminanceParams();
		} else {
			m_bHdrPassthrough = false;
			m_bHdrLocalToneMapping = false;
			m_bConvertToSdr = true;
			UpdateConvertColorShader();
		}
	}''',
        ),
        (
            "GetCurentImage: restore m_bConvertToSdr and clear m_fLastSdrPeak on release",
            r'''		if (m_D3D11VP.IsReady()) {
			m_pCorrectionConstants.Release();
			m_pPSCorrection.Release();

			if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, IDF_PS_11_CONVERT_HLG_TO_PQ));
			}
		} else {
			m_bHdrPassthrough = bSavedHdrPassthrough;
			m_bHdrLocalToneMapping = bSavedHdrLocalToneMapping;
			UpdateConvertColorShader();
		}''',
            r'''		if (m_D3D11VP.IsReady()) {
			m_pCorrectionConstants.Release();
			m_pPSCorrection.Release();
			m_fLastSdrPeak = -1.0f;

			if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, IDF_PS_11_CONVERT_HLG_TO_PQ));
			}
		} else {
			m_bHdrPassthrough = bSavedHdrPassthrough;
			m_bHdrLocalToneMapping = bSavedHdrLocalToneMapping;
			m_bConvertToSdr = bSavedConvertToSdr;
			UpdateConvertColorShader();
		}''',
        ),
        (
            "Configure: reset GPU governor when enabling Auto Profile",
            r'''	if (config.bAutoProfile != m_bAutoProfile) {
		m_bAutoProfile = config.bAutoProfile;
		UpdateAutoProfile();''',
            r'''	if (config.bAutoProfile != m_bAutoProfile) {
		m_bAutoProfile = config.bAutoProfile;
		if (m_bAutoProfile) {
			m_GpuGovernor.Reset();
		}
		UpdateAutoProfile();''',
        ),
        (
            "Flush: clear HDR peak measurement state on seek; implement ResetMetadata()",
            r'''	m_rtStart = 0;
	ResetFadeDetection();

	m_DoviExtensionMetadata = {};
	m_lastDoViDynamicConstantsBuffer = {};
#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}''',
            r'''	m_rtStart = 0;
	ResetFadeDetection();
	ResetHdrMeasureState();

	m_DoviExtensionMetadata = {};
	m_lastDoViDynamicConstantsBuffer = {};
#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}

void CDX11VideoProcessor::ResetMetadata(bool resetDovi)
{
	m_hdr10 = {};
	m_lastHdr10 = {};
	if (resetDovi) {
		m_Dovi = {};
	}
	m_DoviExtensionMetadata = {};
	m_DoviMaxMasteringLuminance = 0;
	m_DoviMinMasteringLuminance = 0;
	m_DoviMaxContentLightLevel = 0;
	m_DoviMaxFrameAverageLightLevel = 0;
	m_lastHDRParamsConstantBuffer = {};
	m_lastDoViDynamicConstantsBuffer = {};
	m_fLastSdrPeak = -1.0f;
	m_GpuGovernor.Reset();
	ResetHdrMeasureState();
}''',
        ),
        (
            "DrawStats: use EffectiveVPScaling() for scaling label",
            r'''		if (m_D3D11VP.IsReady() && m_bVPScaling && !m_bVPScalingUseShaders) {''',
            r'''		if (m_D3D11VP.IsReady() && EffectiveVPScaling() && !m_bVPScalingUseShaders) {''',
        ),
        (
            "DrawStats: show metadata fallback when SDRTM_Measured runs on Shader VP",
            r'''	if ((m_bSdrMeasureActive || m_bHdrLocalMeasureActive) && m_fHdrMeasuredPeakNits > 0.0f) {
		// the SDR shader keeps the peak above the display's own, so show what it actually used
		const float usedNits = m_bSdrMeasureActive
			? std::clamp(m_fHdrSmoothedPeakNits, static_cast<float>(m_iSDRDisplayNits) + 1.0f, 10000.0f)
			: std::min(m_fHdrSmoothedPeakNits, 10000.0f);
		str += std::format(L"\nHDR measured  : frame peak {:.0f}, used {:.0f} nits", m_fHdrMeasuredPeakNits, usedNits);
	}''',
            r'''	if ((m_bSdrMeasureActive || m_bHdrLocalMeasureActive) && m_fHdrMeasuredPeakNits > 0.0f) {
		// the SDR shader keeps the peak above the display's own, so show what it actually used
		const float usedNits = m_bSdrMeasureActive
			? std::clamp(m_fHdrSmoothedPeakNits, static_cast<float>(m_iSDRDisplayNits) + 1.0f, 10000.0f)
			: std::min(m_fHdrSmoothedPeakNits, 10000.0f);
		str += std::format(L"\nHDR measured  : frame peak {:.0f}, used {:.0f} nits", m_fHdrMeasuredPeakNits, usedNits);
	}
	else if (m_bSdrMeasurePeak && m_bConvertToSdr && SourceIsHDR10orHLG() && !IsHdrPassthroughActive() && !m_bSdrMeasureActive) {
		str.append(L"\nHDR measured  : metadata fallback (shader VP)");
	}''',
        ),
    ]))

    # 16. Source/DX9VideoProcessor.h
    patches.append(("Source/DX9VideoProcessor.h", [
        (
            "Include DoVi in DX9 IsHdrEncodedOutput()",
            r'''	bool IsHdrEncodedOutput() const {
		return !m_bConvertToSdr && (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084
			|| (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG && m_srcExFmt.VideoPrimaries != MFVideoPrimaries_BT2020));
	}''',
            r'''	bool IsHdrEncodedOutput() const {
		return !m_bConvertToSdr && (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084
			|| m_Dovi.bValid
			|| (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG && m_srcExFmt.VideoPrimaries != MFVideoPrimaries_BT2020));
	}''',
        ),
        (
            "Declare ResetMetadata() override in DX9 processor",
            r'''	void Flush() override;''',
            r'''	void Flush() override;
	void ResetMetadata(bool resetDovi = true) override;''',
        ),
        (
            "Declare ResetHdrMeasureState() in DX9 processor",
            r'''	void ReleaseHdrMeasure();''',
            r'''	void ReleaseHdrMeasure();
	void ResetHdrMeasureState();''',
        ),
    ]))

    # 17. Source/DX9VideoProcessor.cpp
    patches.append(("Source/DX9VideoProcessor.cpp", [
        (
            "InitInternal: clear g_bInitVP on early failure returns so MinHook never sticks active",
            r'''	if (S_OK == hr && !bTryToReset) {
		hr = m_pD3DDeviceManager->ResetDevice(m_pD3DDevEx, m_nResetTocken);
		if (FAILED(hr)) {
			DLog(L"CDX9VideoProcessor::InitInternal() : ResetDevice() failed with error {}", HR2Str(hr));
			return E_FAIL;
		}

		hr = m_DXVA2VP.InitVideoService(m_pD3DDevEx, m_VendorId);
		if (FAILED(hr)) {
			DLog(L"CDX9VideoProcessor::InitInternal() : m_DXVA2VP.InitVideoService() failed with error {}", HR2Str(hr));
			return E_FAIL;
		}

		if (m_pFilter->m_inputMT.IsValid()) {
			if (!InitMediaType(&m_pFilter->m_inputMT)) { // restore DXVA2VideoProcessor after m_DXVA2VP.InitVideoService()
				ReleaseDevice();
				return E_FAIL;
			}
		}''',
            r'''	if (S_OK == hr && !bTryToReset) {
		hr = m_pD3DDeviceManager->ResetDevice(m_pD3DDevEx, m_nResetTocken);
		if (FAILED(hr)) {
			DLog(L"CDX9VideoProcessor::InitInternal() : ResetDevice() failed with error {}", HR2Str(hr));
			g_bInitVP = false;
			return E_FAIL;
		}

		hr = m_DXVA2VP.InitVideoService(m_pD3DDevEx, m_VendorId);
		if (FAILED(hr)) {
			DLog(L"CDX9VideoProcessor::InitInternal() : m_DXVA2VP.InitVideoService() failed with error {}", HR2Str(hr));
			g_bInitVP = false;
			return E_FAIL;
		}

		if (m_pFilter->m_inputMT.IsValid()) {
			if (!InitMediaType(&m_pFilter->m_inputMT)) { // restore DXVA2VideoProcessor after m_DXVA2VP.InitVideoService()
				ReleaseDevice();
				g_bInitVP = false;
				return E_FAIL;
			}
		}''',
        ),
        (
            "CalcStatsParams: bump stats height to 20 lines",
            r'''			m_StatsRect.bottom = m_StatsRect.top + 19 * charSize.cy + 5 + 3;''',
            r'''			m_StatsRect.bottom = m_StatsRect.top + 20 * charSize.cy + 5 + 3;''',
        ),
        (
            "Render: call EndScene() before returning on GetBackBuffer() failure",
            r'''	CComPtr<IDirect3DSurface9> pBackBuffer;
	hr = m_pD3DDevEx->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer);
	if (FAILED(hr)) {
		DLog(L"CDX9VideoProcessor::Render() : GetBackBuffer() failed with error {}", HR2Str(hr));
		return hr;
	}''',
            r'''	CComPtr<IDirect3DSurface9> pBackBuffer;
	hr = m_pD3DDevEx->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer);
	if (FAILED(hr)) {
		DLog(L"CDX9VideoProcessor::Render() : GetBackBuffer() failed with error {}", HR2Str(hr));
		m_pD3DDevEx->EndScene();
		return hr;
	}''',
        ),
        (
            "FillBlack: call EndScene() before returning on GetBackBuffer() failure",
            r'''	if (FAILED(hr)) {
		DLog(L"CDX9VideoProcessor::Render() : FillBlack() failed with error {}", HR2Str(hr));
		return hr;
	}''',
            r'''	if (FAILED(hr)) {
		DLog(L"CDX9VideoProcessor::Render() : FillBlack() failed with error {}", HR2Str(hr));
		m_pD3DDevEx->EndScene();
		return hr;
	}''',
        ),
        (
            "Flush: clear HDR peak measurement state; implement ResetMetadata()",
            r'''	m_rtStart = 0;
}''',
            r'''	m_rtStart = 0;
	ResetHdrMeasureState();
}

void CDX9VideoProcessor::ResetMetadata(bool resetDovi)
{
	m_fSdrMetaMaxCLL = 0.0f;
	m_fSdrMetaMaxMasteringNits = 0.0f;
	if (resetDovi) {
		m_Dovi = {};
	}
	ResetHdrMeasureState();
}''',
        ),
        (
            "InitHdrMeasure: zero float32 state textures reliably via UpdateSurface() with ColorFill fallback",
            r'''	for (auto& tex : m_TexHdrState) {
		HRESULT hr = tex.Create(m_pD3DDevEx, D3DFMT_A32B32G32R32F, 2, 1, D3DUSAGE_RENDERTARGET);
		if (FAILED(hr)) {
			ReleaseHdrMeasure();
			return hr;
		}
		// zero means nothing has been measured yet, which the state shader starts from
		m_pD3DDevEx->ColorFill(tex.pSurface, nullptr, D3DCOLOR_ARGB(0, 0, 0, 0));
	}
	m_pD3DDevEx->CreateOffscreenPlainSurface(2, 1, D3DFMT_A32B32G32R32F, D3DPOOL_SYSTEMMEM, &m_pHdrStateStaging, nullptr);''',
            r'''	m_pD3DDevEx->CreateOffscreenPlainSurface(2, 1, D3DFMT_A32B32G32R32F, D3DPOOL_SYSTEMMEM, &m_pHdrStateStaging, nullptr);
	for (auto& tex : m_TexHdrState) {
		HRESULT hr = tex.Create(m_pD3DDevEx, D3DFMT_A32B32G32R32F, 2, 1, D3DUSAGE_RENDERTARGET);
		if (FAILED(hr)) {
			ReleaseHdrMeasure();
			return hr;
		}
	}
	ResetHdrMeasureState();''',
        ),
        (
            "Add ResetHdrMeasureState() implementation in DX9 processor",
            r'''	m_nHdrStateWrite = 0;
	m_bHdrStatsCopyPending = false;
	m_fHdrMeasuredPeakNits = 0.0f;
}

HRESULT CDX9VideoProcessor::MeasureHdrPeak(''',
            r'''	m_nHdrStateWrite = 0;
	m_bHdrStatsCopyPending = false;
	m_fHdrMeasuredPeakNits = 0.0f;
}

void CDX9VideoProcessor::ResetHdrMeasureState()
{
	if (m_pD3DDevEx) {
		bool stagingZeroed = false;
		if (m_pHdrStateStaging) {
			D3DLOCKED_RECT lr = {};
			if (S_OK == m_pHdrStateStaging->LockRect(&lr, nullptr, 0)) {
				memset(lr.pBits, 0, 2 * 4 * sizeof(float));
				m_pHdrStateStaging->UnlockRect();
				stagingZeroed = true;
			}
		}
		for (auto& tex : m_TexHdrState) {
			if (!tex.pSurface) {
				continue;
			}
			if (!stagingZeroed || FAILED(m_pD3DDevEx->UpdateSurface(m_pHdrStateStaging, nullptr, tex.pSurface, nullptr))) {
				m_pD3DDevEx->ColorFill(tex.pSurface, nullptr, D3DCOLOR_ARGB(0, 0, 0, 0));
			}
		}
	}
	m_nHdrStateWrite = 0;
	m_bHdrStatsCopyPending = false;
	m_fHdrMeasuredPeakNits = 0.0f;
}

HRESULT CDX9VideoProcessor::MeasureHdrPeak(''',
        ),
        (
            "DrawStats: show metadata fallback when SDRTM_Measured runs on DX9 Shader VP",
            r'''	if (m_bSdrMeasureActive && m_fHdrMeasuredPeakNits > 0.0f) {
		str += std::format(L"\nHDR measured  : used {:.0f} nits", m_fHdrMeasuredPeakNits);
	}''',
            r'''	if (m_bSdrMeasureActive && m_fHdrMeasuredPeakNits > 0.0f) {
		str += std::format(L"\nHDR measured  : used {:.0f} nits", m_fHdrMeasuredPeakNits);
	}
	else if (m_bSdrMeasurePeak && m_bConvertToSdr && SourceIsHDR10orHLG() && !m_bSdrMeasureActive) {
		str.append(L"\nHDR measured  : metadata fallback (shader VP)");
	}''',
        ),
    ]))

    # 18. Source/PropPage.cpp
    patches.append(("Source/PropPage.cpp", [
        (
            "EnableControls: gate RTX Video HDR on non-8-bit format and gate IDC_EDIT_DISPLAYMAX on D3D11 + Win10+",
            r'''#ifdef _WIN64
		GetDlgItem(IDC_CHECK19).EnableWindow(bEnable && (m_SetsPP.bHdrPassthrough || m_SetsPP.bHdrLocalToneMapping));
#endif
	}

	GetDlgItem(IDC_STATIC_DEBAND).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_COMBO_DEBAND).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_STATIC_DEBAND_FADE).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_COMBO_DEBAND_FADE).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_CHECK_AUTOPROFILE).EnableWindow(m_SetsPP.bUseD3D11);
	for (const int id : { IDC_COMBO_CAS, IDC_COMBO_GRAIN, IDC_CHECK_ABSPLIT, IDC_EDIT_LUT, IDC_BUTTON_LUT }) {
		GetDlgItem(id).EnableWindow(m_SetsPP.bUseD3D11);
	}
	GetDlgItem(IDC_STATIC_SDRTM).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_COMBO_SDRTM).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_STATIC8).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_EDIT1).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_SLIDER2).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_EDIT_DISPLAYMAX).EnableWindow(m_SetsPP.bHdrLocalToneMapping);
	const BOOL bLocal = m_SetsPP.bUseD3D11 && m_SetsPP.bHdrLocalToneMapping && IsWindows10OrGreater();''',
            r'''#ifdef _WIN64
		GetDlgItem(IDC_CHECK19).EnableWindow(bEnable && (m_SetsPP.bHdrPassthrough || m_SetsPP.bHdrLocalToneMapping) && m_SetsPP.iTexFormat != TEXFMT_8INT);
#endif
	}

	GetDlgItem(IDC_STATIC_DEBAND).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_COMBO_DEBAND).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_STATIC_DEBAND_FADE).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_COMBO_DEBAND_FADE).EnableWindow(m_SetsPP.bUseD3D11);
	GetDlgItem(IDC_CHECK_AUTOPROFILE).EnableWindow(m_SetsPP.bUseD3D11);
	for (const int id : { IDC_COMBO_CAS, IDC_COMBO_GRAIN, IDC_CHECK_ABSPLIT, IDC_EDIT_LUT, IDC_BUTTON_LUT }) {
		GetDlgItem(id).EnableWindow(m_SetsPP.bUseD3D11);
	}
	GetDlgItem(IDC_STATIC_SDRTM).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_COMBO_SDRTM).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_STATIC8).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_EDIT1).EnableWindow(m_SetsPP.bConvertToSdr);
	GetDlgItem(IDC_SLIDER2).EnableWindow(m_SetsPP.bConvertToSdr);
	const BOOL bLocal = m_SetsPP.bUseD3D11 && m_SetsPP.bHdrLocalToneMapping && IsWindows10OrGreater();
	GetDlgItem(IDC_EDIT_DISPLAYMAX).EnableWindow(bLocal);''',
        ),
        (
            "OnApplyChanges: fix off-by-one HDR_NITS_MIN check",
            r'''	else if (displayMaxNits <= HDR_NITS_MIN || displayMaxNits > HDR_NITS_MAX) {''',
            r'''	else if (displayMaxNits < HDR_NITS_MIN || displayMaxNits > HDR_NITS_MAX) {''',
        ),
    ]))

    # 19. Source/VideoRenderer.cpp
    patches.append(("Source/VideoRenderer.cpp", [
        (
            "SetMediaType: clear stale HDR/SDR metadata and peak window on new media connection",
            r'''	if (mt != m_inputMT && !m_VideoProcessor->InitMediaType(&mt)) {
		return VFW_E_UNSUPPORTED_VIDEO;
	}''',
            r'''	m_VideoProcessor->ResetMetadata(mt != m_inputMT);

	if (mt != m_inputMT && !m_VideoProcessor->InitMediaType(&mt)) {
		return VFW_E_UNSUPPORTED_VIDEO;
	}''',
        ),
        (
            "Flt_GetBin: validate output pointers",
            r'''STDMETHODIMP CMpcVideoRenderer::Flt_GetBin(LPCSTR field, LPVOID* value, unsigned* size)
{
	if (!strcmp(field, "displayedImage")) {''',
            r'''STDMETHODIMP CMpcVideoRenderer::Flt_GetBin(LPCSTR field, LPVOID* value, unsigned* size)
{
	CheckPointer(value, E_POINTER);
	CheckPointer(size, E_POINTER);
	if (!strcmp(field, "displayedImage")) {''',
        ),
        (
            "Flt_SetBin: null check and overflow-safe chunk bounds check",
            r'''STDMETHODIMP CMpcVideoRenderer::Flt_SetBin(LPCSTR field, LPVOID value, int size)
{
	if (size > 0) {
		auto ReadShaderData = [&](std::wstring& shaderName, std::string& shaderCode) {
			BYTE* p = (BYTE*)value;
			const BYTE* end = p + size;
			uint32_t chunkcode;
			int32_t chunksize;

			while (p + 8 < end) {
				memcpy(&chunkcode, p, 4);
				p += 4;
				memcpy(&chunksize, p, 4);
				p += 4;
				if (chunksize <= 0 || p + chunksize > end) {
					break;
				}''',
            r'''STDMETHODIMP CMpcVideoRenderer::Flt_SetBin(LPCSTR field, LPVOID value, int size)
{
	CheckPointer(value, E_POINTER);
	if (size > 0) {
		auto ReadShaderData = [&](std::wstring& shaderName, std::string& shaderCode) {
			BYTE* p = (BYTE*)value;
			const BYTE* end = p + size;
			uint32_t chunkcode;
			int32_t chunksize;

			while (end - p > 8) {
				memcpy(&chunkcode, p, 4);
				p += 4;
				memcpy(&chunksize, p, 4);
				p += 4;
				if (chunksize <= 0 || chunksize > end - p) {
					break;
				}''',
        ),
    ]))

    # 20. Source/Helper.cpp (upstream bug)
    patches.append(("Source/Helper.cpp", [
        (
            "set_colorspace: handle MFVideoTransferMatrix_BT2020_12",
            r'''	case MFVideoTransferMatrix_BT2020_10:     colorspace.space = MP_CSP_BT_2020_NC; break;''',
            r'''	case MFVideoTransferMatrix_BT2020_10:
	case MFVideoTransferMatrix_BT2020_12:     colorspace.space = MP_CSP_BT_2020_NC; break;''',
        ),
    ]))

    # 21. Source/Utils/CPUInfo.cpp (upstream bug)
    patches.append(("Source/Utils/CPUInfo.cpp", [
        (
            "Fix bAVX testing CPU_AVX2 instead of CPU_AVX",
            r'''static const bool bAVX   = !!(nCPUFeatures & CPUInfo::CPU_AVX2);''',
            r'''static const bool bAVX   = !!(nCPUFeatures & CPUInfo::CPU_AVX);''',
        ),
    ]))

    # 22. Source/SubPic/SubPicImpl.cpp (upstream bugs)
    patches.append(("Source/SubPic/SubPicImpl.cpp", [
        (
            "CSubPicImpl::SetSize: fix swapped X/Y scaling axes for m_vidrect",
            r'''	if (m_size.cx != size.cx || m_size.cy != size.cy) {
		m_vidrect.top    = MulDiv(m_vidrect.top,    m_size.cx, size.cx);
		m_vidrect.bottom = MulDiv(m_vidrect.bottom, m_size.cx, size.cx);
		m_vidrect.left   = MulDiv(m_vidrect.left,   m_size.cy, size.cy);
		m_vidrect.right  = MulDiv(m_vidrect.right,  m_size.cy, size.cy);
	}''',
            r'''	if (m_size.cx != size.cx || m_size.cy != size.cy) {
		m_vidrect.top    = MulDiv(m_vidrect.top,    m_size.cy, size.cy);
		m_vidrect.bottom = MulDiv(m_vidrect.bottom, m_size.cy, size.cy);
		m_vidrect.left   = MulDiv(m_vidrect.left,   m_size.cx, size.cx);
		m_vidrect.right  = MulDiv(m_vidrect.right,  m_size.cx, size.cx);
	}''',
        ),
        (
            "CSubPicAllocatorImpl::GetStatic: fix boolean grouping parentheses",
            r'''		if (m_pStatic && (FAILED(m_pStatic->GetSize(&size)) || size.cx != m_cursize.cx) || (size.cy != m_cursize.cy)) {''',
            r'''		if (m_pStatic && (FAILED(m_pStatic->GetSize(&size)) || size.cx != m_cursize.cx || size.cy != m_cursize.cy)) {''',
        ),
    ]))

    # 23. Source/SubPic/SubPicQueueImpl.cpp (upstream bug)
    patches.append(("Source/SubPic/SubPicQueueImpl.cpp", [
        (
            "CSubPicQueueNoThread::LookupSubPic: unlock pSubPicProvider if AllocDynamic() fails",
            r'''						if (FAILED(m_pAllocator->AllocDynamic(&m_pSubPic))) {
							return false;
						}''',
            r'''						if (FAILED(m_pAllocator->AllocDynamic(&m_pSubPic))) {
							pSubPicProvider->Unlock();
							return false;
						}''',
        ),
    ]))

    # 24. Source/DXVA2VP.cpp (upstream bug)
    patches.append(("Source/DXVA2VP.cpp", [
        (
            "Free guids array before returning on CreateSurface failure",
            r'''	if (FAILED(hr)) {
		DLog(L"CDXVA2VP::InitVideoProcessor() : Create test input surface failed with error {}", HR2Str(hr));
		return hr;
	}''',
            r'''	if (FAILED(hr)) {
		DLog(L"CDXVA2VP::InitVideoProcessor() : Create test input surface failed with error {}", HR2Str(hr));
		CoTaskMemFree(guids);
		return hr;
	}''',
        ),
    ]))

    # 25. Source/D3DUtil/D3D11Font.cpp (upstream bug)
    patches.append(("Source/D3DUtil/D3D11Font.cpp", [
        (
            "Check Map() HRESULT on mid-loop vertex buffer relock in Draw2DText()",
            r'''					hr = m_pDeviceContext->Map(m_pVertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
					pVertices = static_cast<Font11Vertex*>(mappedResource.pData);
					nVertices = 0;''',
            r'''					hr = m_pDeviceContext->Map(m_pVertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
					if (FAILED(hr)) {
						return hr;
					}
					pVertices = static_cast<Font11Vertex*>(mappedResource.pData);
					nVertices = 0;''',
        ),
    ]))

    # 26. Project files
    patches.append(("Source/MpcVideoRenderer.vcxproj", [
        (
            "Add DisplayLut.h to MpcVideoRenderer.vcxproj",
            r'''    <ClInclude Include="Lut3DLoader.h" />''',
            r'''    <ClInclude Include="DisplayLut.h" />
    <ClInclude Include="Lut3DLoader.h" />''',
        ),
    ]))
    patches.append(("Source/MpcVideoRenderer.vcxproj.filters", [
        (
            "Add DisplayLut.h to MpcVideoRenderer.vcxproj.filters",
            r'''    <ClInclude Include="Lut3DLoader.h">
      <Filter>Header Files</Filter>
    </ClInclude>''',
            r'''    <ClInclude Include="DisplayLut.h">
      <Filter>Header Files</Filter>
    </ClInclude>
    <ClInclude Include="Lut3DLoader.h">
      <Filter>Header Files</Filter>
    </ClInclude>''',
        ),
    ]))
    patches.append(("Shaders/Shaders.vcxproj", [
        (
            "Add d3d9/interpolation_ewajinc3.hlsl to Shaders.vcxproj",
            r'''    <FxCompile Include="d3d9\interpolation_lanczos3.hlsl">
      <ShaderModel>3.0</ShaderModel>
      <ShaderType>Pixel</ShaderType>
    </FxCompile>''',
            r'''    <FxCompile Include="d3d9\interpolation_lanczos3.hlsl">
      <ShaderModel>3.0</ShaderModel>
      <ShaderType>Pixel</ShaderType>
    </FxCompile>
    <FxCompile Include="d3d9\interpolation_ewajinc3.hlsl">
      <ShaderModel>3.0</ShaderModel>
      <ShaderType>Pixel</ShaderType>
    </FxCompile>''',
        ),
    ]))
    patches.append(("Shaders/Shaders.vcxproj.filters", [
        (
            "Add d3d9/interpolation_ewajinc3.hlsl to Shaders.vcxproj.filters",
            r'''    <FxCompile Include="d3d9\interpolation_lanczos3.hlsl">
      <Filter>d3d9</Filter>
    </FxCompile>''',
            r'''    <FxCompile Include="d3d9\interpolation_lanczos3.hlsl">
      <Filter>d3d9</Filter>
    </FxCompile>
    <FxCompile Include="d3d9\interpolation_ewajinc3.hlsl">
      <Filter>d3d9</Filter>
    </FxCompile>''',
        ),
    ]))

    return patches


UNIT_TESTS_CPP = r"""// Standalone pure C++20 unit tests for MPC Video Renderer fork.
// Zero Windows/D3D dependencies. Compile with:
//   g++ -std=c++20 -O2 -Wall -Wextra -I../Source unit_tests.cpp -o unit_tests
//   clang++ -std=c++20 -O2 -Wall -Wextra -I../Source unit_tests.cpp -o unit_tests
//   cl /std:c++20 /EHsc /O2 /W4 /I..\Source unit_tests.cpp /Fe:unit_tests.exe

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale>
#include <vector>

#include "AutoProfile.h"
#include "ActiveAreaDetector.h"
#include "FadeDetector.h"
#include "EwaJincLut.h"
#include "Lut3DLoader.h"
#include "DisplayLut.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); } \
} while (0)

#define CHECK_NEAR(a, b, eps) do { \
    double _a = (a), _b = (b); \
    if (std::isfinite(_a) && std::isfinite(_b) && std::fabs(_a - _b) <= (eps)) { g_pass++; } \
    else { g_fail++; std::fprintf(stderr, "FAIL line %d: |%g - %g| > %g\n", __LINE__, _a, _b, double(eps)); } \
} while (0)

static void TestAutoProfile()
{
    using namespace AutoProfile;

    // 1. SDR 8-bit 1:1 bypass on plain BT.709 non-OLED stays 8-bit
    {
        DisplayProfile_t d;
        d.hasLuminanceRange = true;
        d.minLuminanceNits = 0.2f;
        d.maxLuminanceNits = 250.0f;
        ContentProfile_t c;
        c.scaleRatio = 1.0f;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::None);
        CHECK(r.targetGamma == TargetGamma::Gamma22);
        CHECK(r.scaleMode == AutoScaleMode::Bypass);
        CHECK(!r.useHighPrecision);
        CHECK(!r.useD3D11VP);
    }

    // 2. SDR 8-bit 1:1 on OLED (0-nit black) enables BT.1886 and 16F high precision
    {
        DisplayProfile_t d;
        d.hasLuminanceRange = true;
        d.minLuminanceNits = 0.0f;
        d.maxLuminanceNits = 400.0f;
        ContentProfile_t c;
        c.scaleRatio = 1.0f;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.targetGamma == TargetGamma::Bt1886);
        CHECK(r.useHighPrecision);
    }

    // 3. Generic SDR monitor reporting Max=0, Min=0 (hasLuminanceRange=false) stays Gamma22
    {
        DisplayProfile_t d;
        d.hasLuminanceRange = false;
        d.minLuminanceNits = 0.0f;
        d.maxLuminanceNits = 300.0f;
        ContentProfile_t c;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.targetGamma == TargetGamma::Gamma22);
        CHECK(!r.useHighPrecision);
    }

    // 4. Wide-gamut P3 SDR 1:1 bypass enables WideGamutOklab and 16F precision
    {
        DisplayProfile_t d;
        d.primaries = { 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f };
        CHECK(IsWideGamutPrimaries(d.primaries));
        ContentProfile_t c;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::WideGamutOklab);
        CHECK(r.useHighPrecision);
    }

    // 5. Mutual exclusivity: HDR beats ACM beats ICC beats WideGamut
    {
        DisplayProfile_t d;
        d.hdrEnabled = true;
        d.acmEnabled = true;
        d.hasValidIcc = true;
        d.primaries = { 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f };
        ContentProfile_t c;
        c.type = ContentType::Hdr10;
        c.hdrPassthrough = true;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::HdrDirect);
        CHECK(!r.useIccLut);
        CHECK(r.useD3D11VP);
        CHECK(!r.useLinearDownscale);
        CHECK(!r.useSigmoidalUp);
    }

    // 6. HDR display with 8-bit SDR bypass does not force 16F just for disabled BT.1886 LUT
    {
        DisplayProfile_t d;
        d.hdrEnabled = true;
        d.hasLuminanceRange = true;
        d.minLuminanceNits = 0.0f;
        d.maxLuminanceNits = 1000.0f;
        ContentProfile_t c;
        c.type = ContentType::Sdr;
        c.scaleRatio = 1.0f;
        GpuProfile_t g;
        g.qualityTier = 0;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::HdrDirect);
        CHECK(!r.useHighPrecision);
    }

    // 7. Upscale & downscale routing
    {
        DisplayProfile_t d;
        GpuProfile_t g;
        ContentProfile_t c;
        c.scaleRatio = 2.0f;
        auto up = ResolveAutoProfile(d, c, g);
        CHECK(up.scaleMode == AutoScaleMode::Upscale);
        CHECK(up.useSigmoidalUp && !up.useLinearDownscale && up.useAntiRinging);
        c.scaleRatio = 0.5f;
        auto dn = ResolveAutoProfile(d, c, g);
        CHECK(dn.scaleMode == AutoScaleMode::Downscale);
        CHECK(dn.useLinearDownscale && !dn.useSigmoidalUp && dn.useAntiRinging);
    }

    // 8. GPU governor hysteresis & spike clamp
    {
        CGpuFrameGovernor gov;
        gov.Reset(2);
        // Single huge spike must not downgrade
        gov.Update(1000.0f, 41.6f);
        CHECK(gov.Tier() == 2);
        // Sustained overload downgrades after DOWNGRADE_FRAMES once EMA > 0.95*budget
        for (int i = 0; i < 60; i++) gov.Update(45.0f, 41.6f);
        CHECK(gov.Tier() < 2);
        // Sustained headroom upgrades back up
        for (int i = 0; i < 300; i++) gov.Update(5.0f, 41.6f);
        CHECK(gov.Tier() == 2);
    }
}

static void TestActiveAreaDetector()
{
    CActiveAreaDetector det;
    std::vector<float> frame(CActiveAreaDetector::WIDTH * CActiveAreaDetector::HEIGHT, 0.0f);

    // Paint letterboxed content y in [10, 62)
    for (unsigned y = 10; y < 62; y++)
        for (unsigned x = 0; x < CActiveAreaDetector::WIDTH; x++)
            frame[y * CActiveAreaDetector::WIDTH + x] = 0.5f;

    // Single stray dust pixel in bar must not defeat crop
    frame[2 * CActiveAreaDetector::WIDTH + 10] = 0.9f;

    // Tightening requires AGREE_FRAMES consistent frames
    for (int i = 0; i < CActiveAreaDetector::AGREE_FRAMES - 1; i++) {
        auto r = det.Update(frame.data());
        CHECK(r.IsFull());
    }
    auto tightened = det.Update(frame.data());
    CHECK(tightened.top == 10 && tightened.bottom == 62);
    CHECK(tightened.left == 0 && tightened.right == CActiveAreaDetector::WIDTH);

    // Fade-to-black preserves previous crop
    std::vector<float> black(frame.size(), 0.0f);
    auto kept = det.Update(black.data());
    CHECK(kept == tightened);

    // IMAX switch expands immediately on single frame
    std::vector<float> full(frame.size(), 0.5f);
    auto expanded = det.Update(full.data());
    CHECK(expanded.IsFull());

    // Orientation mapping round-trip
    PictureArea_t a{ 0.1f, 0.2f, 0.9f, 0.8f };
    auto r90 = MapAreaToOutput(a, 90, false);
    auto r180 = MapAreaToOutput(r90, 90, false);
    auto direct180 = MapAreaToOutput(a, 180, false);
    CHECK_NEAR(r180.left, direct180.left, 1e-5);
    CHECK_NEAR(r180.top, direct180.top, 1e-5);
    CHECK_NEAR(r180.right, direct180.right, 1e-5);
    CHECK_NEAR(r180.bottom, direct180.bottom, 1e-5);
}

static void TestFadeDetector()
{
    CFadeDetector det;
    std::vector<float> base(CFadeDetector::COUNT);
    for (unsigned y = 0; y < CFadeDetector::HEIGHT; y++)
        for (unsigned x = 0; x < CFadeDetector::WIDTH; x++)
            base[y * CFadeDetector::WIDTH + x] = 0.2f + 0.6f * ((x + y) % 17) / 16.0f;

    std::vector<float> cur(CFadeDetector::COUNT);
    bool triggered = false;
    for (int f = 0; f < 10; f++) {
        float scale = 1.0f - f * 0.06f;
        for (size_t i = 0; i < cur.size(); i++) cur[i] = base[i] * scale;
        if (det.Update(cur.data(), 1.0)) triggered = true;
    }
    CHECK(triggered);

    // Static frames stop the fade
    for (int f = 0; f < 4; f++) det.Update(cur.data(), 1.0);
    CHECK(!det.IsActive());
}

static void TestEwaJincLut()
{
    auto lut = EwaJinc::BuildLut(EwaJinc::BLUR_LANCZOS, EwaJinc::LUT_SIZE);
    CHECK(lut.size() == EwaJinc::LUT_SIZE);
    CHECK_NEAR(lut.front(), 1.0, 1e-5);
    CHECK_NEAR(lut.back(), 0.0, 1e-4);
    auto sharp = EwaJinc::BuildLut(EwaJinc::BLUR_LANCZOSSHARP, EwaJinc::LUT_SIZE);
    CHECK(sharp.size() == EwaJinc::LUT_SIZE);
    CHECK_NEAR(sharp.front(), 1.0, 1e-5);
    CHECK(std::isfinite(sharp[100]));
    CHECK(EwaJinc::Weight(EwaJinc::JINC_ZERO3 + 0.1) == 0.0);
    CHECK(EwaJinc::Weight(1.0, 0.0) == 0.0);
}

static void TestLut3DLoader()
{
    using namespace Lut3D;

    // Identity .cube with UTF-8 BOM + LUT_3D_INPUT_RANGE
    const std::string cube =
        "\xEF\xBB\xBF"
        "TITLE \"id\"\n"
        "LUT_3D_SIZE 2\n"
        "LUT_3D_INPUT_RANGE 0.0 1.0\n"
        "0 0 0\n1 0 0\n0 1 0\n1 1 0\n"
        "0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
    LutData_t lut;
    CHECK(LoadCubeText(cube, lut));
    CHECK(lut.Valid() && lut.size == 2);
    float rgb[3] = {};
    SampleTrilinear(lut, 0.25f, 0.5f, 0.75f, rgb);
    CHECK_NEAR(rgb[0], 0.25f, 1e-5);
    CHECK_NEAR(rgb[1], 0.50f, 1e-5);
    CHECK_NEAR(rgb[2], 0.75f, 1e-5);

    // Reject DOMAIN_MIN after data rows
    const std::string badDomain =
        "LUT_3D_SIZE 2\n0 0 0\nDOMAIN_MIN 0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
    CHECK(!LoadCubeText(badDomain, lut));

    // Reject trailing junk on RGB line
    const std::string badJunk =
        "LUT_3D_SIZE 2\n0 0 0 junk\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
    CHECK(!LoadCubeText(badJunk, lut));

    // .3dl ordering (B-fastest -> R-fastest)
    const std::string t3dl =
        "0 1023\n"
        "0 0 0\n0 0 1023\n0 1023 0\n0 1023 1023\n"
        "1023 0 0\n1023 0 1023\n1023 1023 0\n1023 1023 1023\n";
    CHECK(Load3dlText(t3dl, lut));
    SampleTrilinear(lut, 1.0f, 0.0f, 0.0f, rgb);
    CHECK_NEAR(rgb[0], 1.0f, 1e-4);
    CHECK_NEAR(rgb[1], 0.0f, 1e-4);
    CHECK_NEAR(rgb[2], 0.0f, 1e-4);

    // MHC2 tag detection
    std::vector<uint8_t> icc(144, 0);
    icc[131] = 1; // 1 tag
    icc[132] = 'M'; icc[133] = 'H'; icc[134] = 'C'; icc[135] = '2';
    CHECK(IccBufferHasMhc2Tag(icc.data(), icc.size()));
    icc[135] = '3';
    CHECK(!IccBufferHasMhc2Tag(icc.data(), icc.size()));
}

static void TestDisplayLut()
{
    double id[3][3] = {};
    CHECK(DisplayLut::Bt709ToDisplay(AutoProfile::Primaries_t{}, id));
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            CHECK_NEAR(id[i][j], (i == j) ? 1.0 : 0.0, 1e-6);

    // Display P3: row sums stay 1.0 (white stays white) and pure BT.709 red pulls inward (g, b > 0)
    AutoProfile::Primaries_t p3{ 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f };
    double m[3][3] = {};
    CHECK(DisplayLut::Bt709ToDisplay(p3, m));
    for (int i = 0; i < 3; i++)
        CHECK_NEAR(m[i][0] + m[i][1] + m[i][2], 1.0, 1e-6);
    CHECK(m[0][0] < 0.9f && m[1][0] > 0.01f && m[2][0] > 0.01f);

    // BT.1886 endpoints and monotonicity
    CHECK_NEAR(DisplayLut::Linearize(0.0, 2.4f, 0.001), 0.0, 1e-9);
    CHECK_NEAR(DisplayLut::Linearize(1.0, 2.4f, 0.001), 1.0, 1e-9);
    CHECK(DisplayLut::Linearize(0.5, 2.4f, 0.001) > DisplayLut::Linearize(0.25, 2.4f, 0.001));

    // Full 33^3 build succeeds and maps black->black, white->white
    std::vector<float> rgba;
    CHECK(DisplayLut::BuildFromPrimaries(p3, true, 2.2f, rgba, 0.0));
    CHECK(rgba.size() == size_t(DisplayLut::SIZE) * DisplayLut::SIZE * DisplayLut::SIZE * 4);
    CHECK_NEAR(rgba[0], 0.0f, 1e-6);
    size_t last = rgba.size() - 4;
    CHECK_NEAR(rgba[last], 1.0f, 1e-5);
    CHECK_NEAR(rgba[last + 1], 1.0f, 1e-5);
    CHECK_NEAR(rgba[last + 2], 1.0f, 1e-5);
}

static uint32_t PcgHash(uint32_t x)
{
    x = x * 747796405u + 2891336453u;
    x = ((x >> ((x >> 28u) + 4u)) ^ x) * 277803737u;
    return (x >> 22u) ^ x;
}

static void TestShaderMathInvariants()
{
    // Deband grain boundary mask leaves exact 0.0 and 1.0 strictly unchanged
    const float grain = 0.5f / 255.0f;
    const float halfGrain = 0.5f * grain;
    auto mask = [&](float c) { return (c >= halfGrain && c <= 1.0f - halfGrain) ? 1.0f : 0.0f; };
    CHECK(mask(0.0f) == 0.0f);
    CHECK(mask(1.0f) == 0.0f);
    CHECK(mask(0.5f) == 1.0f);

    // PCG triangular film grain: zero mean, bounded in [-1, 1], non-periodic across 32 px
    double sum = 0.0;
    int matches32 = 0;
    for (int y = 0; y < 128; y++) {
        for (int x = 0; x < 128; x++) {
            uint32_t s = PcgHash(uint32_t(x) ^ PcgHash(uint32_t(y) ^ PcgHash(1u)));
            float r1 = ((s = PcgHash(s)) & 0xFFFFFFu) / 16777216.0f;
            float r2 = ((s = PcgHash(s)) & 0xFFFFFFu) / 16777216.0f;
            float g = r1 + r2 - 1.0f;
            CHECK(g >= -1.0f && g <= 1.0f);
            sum += g;
            if (x < 96) {
                uint32_t s2 = PcgHash(uint32_t(x + 32) ^ PcgHash(uint32_t(y) ^ PcgHash(1u)));
                if (s2 == PcgHash(uint32_t(x) ^ PcgHash(uint32_t(y) ^ PcgHash(1u)))) matches32++;
            }
        }
    }
    CHECK(std::fabs(sum / (128.0 * 128.0)) < 0.02);
    CHECK(matches32 == 0);
}

int main()
{
    TestAutoProfile();
    TestActiveAreaDetector();
    TestFadeDetector();
    TestEwaJincLut();
    TestLut3DLoader();
    TestDisplayLut();
    TestShaderMathInvariants();

    std::printf("Unit tests complete: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
"""

SMOKE_TEST_PY = r"""#!/usr/bin/env python3
""" + '"""' + r"""
Static & build smoke test for MPC Video Renderer fork.
Checks:
  1. C++ <-> HLSL cbuffer byte-size / field parity (ps_final_pass, ps_deband, cs_hdr_resolve, resize)
  2. Resource ID & vcxproj / Shaders.vcxproj / compile_shaders.cmd parity
  3. Presence of every critical bug fix from fix_mpcvr_bugs.py
  4. Compiles and runs tests/unit_tests.cpp if g++, clang++, or cl is found
  5. Compiles modified HLSL shaders with fxc.exe if found (Windows)
""" + '"""' + r"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8-sig")


def check(cond: bool, msg: str, failures: list[str]) -> None:
    if cond:
        print(f"  [OK]   {msg}")
    else:
        print(f"  [FAIL] {msg}")
        failures.append(msg)


def run_static_checks() -> list[str]:
    failures: list[str] = []
    print("=== Static parity & regression checks ===")

    # 1. Cbuffer parity: PS_FINAL_PASS_CONSTANTS
    dx11_h = read("Source/DX11VideoProcessor.h")
    final_ps = read("Shaders/d3d11/ps_final_pass.hlsl")
    check("float casClamp[4];" in dx11_h, "DX11VideoProcessor.h has casClamp[4]", failures)
    check("float4 casClamp;" in final_ps, "ps_final_pass.hlsl has float4 casClamp", failures)
    check("SampleLevel(sampDither" in final_ps, "ps_final_pass.hlsl avoids Sample() inside branch", failures)
    check("ApplyCASClamped(" in final_ps, "ps_final_pass.hlsl calls ApplyCASClamped()", failures)
    check("pcgHash(" in final_ps, "ps_final_pass.hlsl uses non-tiling PCG grain", failures)

    # 2. Deband black-bar mask
    deband_ps = read("Shaders/d3d11/ps_deband.hlsl")
    check("step(halfGrain, color)" in deband_ps, "ps_deband.hlsl masks grain symmetrically at boundaries", failures)

    # 3. HDR peak NaN guards
    check("!(s.z > 0.5f)" in read("Shaders/d3d11/cs_hdr_resolve.hlsl"), "cs_hdr_resolve.hlsl guards NaN state", failures)
    check("!(prev.x > 0.0f && prev.x <= 1.0f)" in read("Shaders/d3d9/hdr_peak_state.hlsl"), "hdr_peak_state.hlsl guards NaN state", failures)

    # 4. Key C++ fixes
    dx11_cpp = read("Source/DX11VideoProcessor.cpp")
    dx9_cpp = read("Source/DX9VideoProcessor.cpp")
    check("EffectiveVPScaling()" in dx11_h and "EffectiveVPScaling()" in dx11_cpp, "Auto Profile EffectiveVPScaling() wired", failures)
    check("IsHdrEncodedOutput() || m_bVPUseRTXVideoHDR" in dx11_cpp, "IsDebandActive() allows SDR on HDR displays", failures)
    check("ResetHdrMeasureState()" in dx11_cpp and "ResetHdrMeasureState()" in dx9_cpp, "ResetHdrMeasureState() in DX11 and DX9", failures)
    check("ResetMetadata(" in read("Source/VideoRenderer.cpp"), "SetMediaType() calls ResetMetadata()", failures)
    check("CPUInfo::CPU_AVX)" in read("Source/Utils/CPUInfo.cpp"), "CPUInfo bAVX checks CPU_AVX", failures)
    check("CoTaskMemFree(guids);\n\t\treturn hr;" in read("Source/DXVA2VP.cpp").replace("\r\n", "\n"), "DXVA2VP frees guids on error", failures)
    check("DisplayLut.h" in read("Source/MpcVideoRenderer.vcxproj"), "DisplayLut.h listed in MpcVideoRenderer.vcxproj", failures)
    check("interpolation_ewajinc3.hlsl" in read("Shaders/Shaders.vcxproj"), "d3d9/interpolation_ewajinc3.hlsl listed in Shaders.vcxproj", failures)
    check("displayMaxNits < HDR_NITS_MIN" in read("Source/PropPage.cpp"), "PropPage accepts HDR_NITS_MIN (100 nits)", failures)
    check("MONITOR_DEFAULTTONEAREST" in dx11_cpp.split("FillDisplayParams()")[1].split("if (GetDisplayConfig")[0], "FillDisplayParams uses MONITOR_DEFAULTTONEAREST", failures)

    # 5. Resource ID parity (IDF_* defined in resource.h exist in MpcVideoRenderer.rc2)
    res_h = read("Source/resource.h")
    rc2 = read("Source/res/MpcVideoRenderer.rc2")
    for line in rc2.splitlines():
        m = re.match(r"^\s*(IDF_\w+)\s+FILE\s+", line)
        if m:
            idf = m.group(1)
            check(f"#define {idf} " in res_h or f"#define {idf}\t" in res_h, f"resource.h defines {idf}", failures)

    return failures


def run_unit_tests() -> list[str]:
    print("\n=== C++20 unit tests ===")
    src = ROOT / "tests" / "unit_tests.cpp"
    inc = ROOT / "Source"
    with tempfile.TemporaryDirectory() as tmp:
        out_bin = Path(tmp) / ("unit_tests.exe" if os.name == "nt" else "unit_tests")
        for compiler in ("g++", "clang++", "cl"):
            exe = shutil.which(compiler)
            if not exe:
                continue
            if compiler == "cl":
                cmd = [exe, "/nologo", "/std:c++20", "/EHsc", "/O2", "/W3", f"/I{inc}", str(src), f"/Fe:{out_bin}"]
            else:
                cmd = [exe, "-std=c++20", "-O2", "-Wall", "-Wextra", f"-I{inc}", str(src), "-o", str(out_bin)]
            print(f"  Compiling with {compiler}...")
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode != 0:
                print(res.stdout, res.stderr)
                return [f"unit_tests.cpp failed to compile with {compiler}"]
            run_res = subprocess.run([str(out_bin)], capture_output=True, text=True)
            print("  " + run_res.stdout.strip())
            if run_res.returncode != 0:
                print(run_res.stderr)
                return ["unit_tests execution failed"]
            return []
    print("  [SKIP] No C++20 compiler (g++/clang++/cl) in PATH.")
    return []


def run_fxc_smoke() -> list[str]:
    print("\n=== HLSL shader compile smoke test ===")
    fxc = shutil.which("fxc.exe")
    if not fxc:
        print("  [SKIP] fxc.exe not in PATH.")
        return []
    targets = [
        ("ps_4_0", "Shaders/d3d11/ps_final_pass.hlsl"),
        ("ps_4_0", "Shaders/d3d11/ps_deband.hlsl"),
        ("cs_5_0", "Shaders/d3d11/cs_hdr_resolve.hlsl"),
        ("ps_3_0", "Shaders/d3d9/hdr_peak_state.hlsl"),
        ("ps_3_0", "Shaders/d3d9/interpolation_ewajinc3.hlsl"),
    ]
    failures: list[str] = []
    with tempfile.TemporaryDirectory() as tmp:
        for profile, rel in targets:
            out_cso = Path(tmp) / (Path(rel).stem + ".cso")
            cmd = [fxc, "/nologo", "/O2", "/T", profile, "/Fo", str(out_cso), str(ROOT / rel)]
            res = subprocess.run(cmd, capture_output=True, text=True)
            check(res.returncode == 0, f"fxc {profile} {rel}", failures)
            if res.returncode != 0:
                print(res.stdout, res.stderr)
    return failures


def main() -> int:
    failures = []
    failures.extend(run_static_checks())
    failures.extend(run_unit_tests())
    failures.extend(run_fxc_smoke())
    if failures:
        print(f"\nSmoke test FAILED ({len(failures)} issue(s)).")
        return 1
    print("\nSmoke test PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
"""


def main() -> int:
    parser = argparse.ArgumentParser(description="Apply all MPC Video Renderer fork and upstream bug fixes.")
    parser.add_argument("--repo-path", type=Path, default=Path("."), help="Path to repository root")
    parser.add_argument("--dry-run", action="store_true", help="Validate anchors and report changes without writing files")
    args = parser.parse_args()

    root = args.repo_path.resolve()
    if not (root / "MpcVideoRenderer.sln").is_file():
        print(f"ERROR: {root} does not look like the MpcVideoRenderer repo root (missing MpcVideoRenderer.sln).", file=sys.stderr)
        return 2

    patches = build_patches()
    total_applied = 0
    total_already = 0

    try:
        for rel_path, ops in patches:
            applied, already = apply_patches(root, rel_path, ops, args.dry_run)
            total_applied += applied
            total_already += already
            status = "DRY-RUN" if args.dry_run else "OK"
            print(f"[{status}] {rel_path}: {applied} applied, {already} already present")
    except PatchError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    tests_cpp_changed = write_file_if_changed(root / "tests" / "unit_tests.cpp", UNIT_TESTS_CPP, args.dry_run)
    smoke_py_changed = write_file_if_changed(root / "tests" / "smoke_test.py", SMOKE_TEST_PY, args.dry_run)
    print(f"[{'DRY-RUN' if args.dry_run else 'OK'}] tests/unit_tests.cpp: {'write' if tests_cpp_changed else 'up-to-date'}")
    print(f"[{'DRY-RUN' if args.dry_run else 'OK'}] tests/smoke_test.py: {'write' if smoke_py_changed else 'up-to-date'}")

    print(f"\nDone: {total_applied} patch(es) applied, {total_already} already applied.")
    if not args.dry_run:
        print("Next step: run `python tests/smoke_test.py` and rebuild via `build_mpcvr.cmd`.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())