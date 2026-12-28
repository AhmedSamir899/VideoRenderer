/*
 * (C) 2026 see Authors.txt
 *
 * This file is part of MPC-BE.
 *
 * MPC-BE is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * MPC-BE is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// Pure D3D-free automatic display intelligence & single-source pipeline resolver.
// No Windows/D3D headers here so it can be unit-tested standalone with g++/cl.
namespace AutoProfile {

	enum class ColorMgmtMode : int {
		None = 0,          // standard SDR BT.709/sRGB output, no extra LUT/gamut pass
		HdrDirect,         // Windows HDR ON: use DXGI_OUTPUT_DESC1 luminance/primaries, skip SDR ICC
		OsAcmManaged,      // Windows 11 ACM ON: let OS manage display gamut, skip ICC 3D LUT
		Icc3dLut,          // SDR + ACM OFF + valid non-conflicting ICC profile: bake 3D LUT
		WideGamutOklab,    // SDR + ACM OFF + wide-gamut primaries + no ICC: auto 3D LUT primaries gamut map
	};

	enum class TargetGamma : int {
		Gamma22 = 0,
		Srgb,
		Bt1886,
	};

	enum class AutoScaleMode : int {
		Bypass = 0,        // scale ~ 1.0: skip spatial scaler completely
		Upscale,
		Downscale,
	};

	enum class ContentType : int {
		Sdr = 0,
		Hdr10,
		Hlg,
		DoVi,
	};

	struct Primaries_t {
		float rx = 0.640f, ry = 0.330f;
		float gx = 0.300f, gy = 0.600f;
		float bx = 0.150f, by = 0.060f;
		float wx = 0.3127f, wy = 0.3290f;
	};

	struct DisplayProfile_t {
		bool  hdrEnabled          = false;
		bool  acmEnabled          = false;
		bool  hasValidIcc         = false;
		bool  iccHasMhc2Conflict  = false;
		bool  hasLuminanceRange   = false; // true when minLuminanceNits/maxLuminanceNits came from DXGI_OUTPUT_DESC1
		bool  hasGamutMapMatrix   = false; // true only when a real source->disp.primaries 3x3 matrix is wired
		bool  preferBt1886        = false; // opt-in for dark-room mastering; false keeps desktop gamma 2.2
		int   bitsPerColor        = 8;
		float minLuminanceNits    = 0.1f;
		float maxLuminanceNits    = 300.0f;
		float maxFullFrameNits    = 300.0f;
		float sdrWhiteNits        = 80.0f;
		Primaries_t primaries     = {};
	};

	struct ContentProfile_t {
		ContentType type      = ContentType::Sdr;
		int   bitDepth        = 8;
		float scaleRatio      = 1.0f;  // dst / src (>1 upscale, <1 downscale)
		bool  hdrPassthrough  = false; // HDR output stays PQ/HLG encoded
	};

	struct GpuProfile_t {
		bool supportsD3D11VP = true;
		bool supportsSM5     = true;
		int  qualityTier     = 2; // 0 = low, 1 = balanced, 2 = reference
		bool onBattery       = false;
	};

	struct ResolvedPipeline_t {
		ColorMgmtMode colorMgmt          = ColorMgmtMode::None;
		TargetGamma   targetGamma        = TargetGamma::Gamma22;
		AutoScaleMode scaleMode          = AutoScaleMode::Bypass;
		bool          useIccLut          = false;
		bool          useOklabGamut      = false;
		bool          useD3D11VP         = true;
		bool          useHighPrecision   = false;
		bool          useLinearDownscale = false;
		bool          useSigmoidalUp     = false;
		bool          useAntiRinging     = false;
		bool          powerSaving        = false;
		float         effectiveMaxNits   = 1000.0f;
		float         effectiveSdrWhite  = 80.0f; // reserved for future SDR-in-HDR / OSD luminance scaling
	};

	inline float SanitizeFiniteClamp(float v, float fallback, float lo, float hi)
	{
		return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
	}

	// Safe EDID peak luminance fallback when HDR is active and EDID reports bogus values.
	inline float SanitizeHdrMaxNits(float reportedMaxNits, float fallbackNits = 1000.0f)
	{
		if (!std::isfinite(reportedMaxNits) || reportedMaxNits < 200.0f || reportedMaxNits >= 9999.0f) {
			return fallbackNits;
		}
		return reportedMaxNits;
	}

	inline bool IsWideGamutPrimaries(const Primaries_t& p)
	{
		// Triangle area in CIE 1931 xy; BT.709 area is ~0.1121, P3 is ~0.1516, BT.2020 is ~0.2119.
		const float area = 0.5f * std::fabs(
			(p.gx - p.rx) * (p.by - p.ry) - (p.bx - p.rx) * (p.gy - p.ry));
		return area > 0.128f;
	}

	inline ResolvedPipeline_t ResolveAutoProfile(
		const DisplayProfile_t& disp,
		const ContentProfile_t& content,
		const GpuProfile_t& gpu)
	{
		ResolvedPipeline_t out;
		out.effectiveSdrWhite = SanitizeFiniteClamp(disp.sdrWhiteNits, 80.0f, 80.0f, 480.0f);

		// Anti-double-color-management matrix: strictly mutually exclusive paths.
		if (disp.hdrEnabled) {
			out.colorMgmt = ColorMgmtMode::HdrDirect;
			out.effectiveMaxNits = SanitizeHdrMaxNits(disp.maxLuminanceNits);
		} else if (disp.acmEnabled) {
			out.colorMgmt = ColorMgmtMode::OsAcmManaged;
			out.effectiveMaxNits = SanitizeFiniteClamp(disp.maxLuminanceNits, 300.0f, 80.0f, 1000.0f);
		} else if (disp.hasValidIcc && !disp.iccHasMhc2Conflict) {
			out.colorMgmt = ColorMgmtMode::Icc3dLut;
			out.useIccLut = true;
			out.effectiveMaxNits = SanitizeFiniteClamp(disp.maxLuminanceNits, 300.0f, 80.0f, 1000.0f);
		} else if (disp.hasValidIcc && disp.iccHasMhc2Conflict) {
			out.colorMgmt = ColorMgmtMode::OsAcmManaged;
			out.effectiveMaxNits = SanitizeFiniteClamp(disp.maxLuminanceNits, 300.0f, 80.0f, 1000.0f);
		} else if (IsWideGamutPrimaries(disp.primaries)) {
			out.colorMgmt = ColorMgmtMode::WideGamutOklab;
			// Display primaries gamut mapping uses the 3D LUT in UpdateDisplayLut(); keep Oklab saturation mode gated on hasGamutMapMatrix.
			out.useOklabGamut = disp.hasGamutMapMatrix;
			out.effectiveMaxNits = SanitizeFiniteClamp(disp.maxLuminanceNits, 300.0f, 80.0f, 1000.0f);
		} else {
			out.colorMgmt = ColorMgmtMode::None;
			out.effectiveMaxNits = SanitizeFiniteClamp(disp.maxLuminanceNits, 300.0f, 80.0f, 1000.0f);
		}

		// Target gamma: standard desktop gamma 2.2 by default to avoid shadow crush on OLED/SDR monitors.
		// BT.1886 (2.4) is used only when explicitly opted in (preferBt1886) for dark-room viewing.
		const bool isLowBlackFloor = disp.hasLuminanceRange
			? (disp.minLuminanceNits >= 0.0f && disp.minLuminanceNits < 0.05f)
			: (disp.minLuminanceNits > 0.0f && disp.minLuminanceNits < 0.05f);
		out.targetGamma = (disp.preferBt1886 && isLowBlackFloor)
			? TargetGamma::Bt1886
			: TargetGamma::Gamma22;

		// Scale routing: bypass spatial scaler when ratio is invalid or effectively 1:1.
		if (!std::isfinite(content.scaleRatio) || content.scaleRatio <= 0.0f
			|| std::fabs(content.scaleRatio - 1.0f) < 0.005f) {
			out.scaleMode = AutoScaleMode::Bypass;
		} else if (content.scaleRatio > 1.0f) {
			out.scaleMode = AutoScaleMode::Upscale;
		} else {
			out.scaleMode = AutoScaleMode::Downscale;
		}

		const bool isHdrContent = (content.type != ContentType::Sdr);
		const bool hdrEncodedOut = isHdrContent && content.hdrPassthrough && disp.hdrEnabled;

		// Preserve D3D11VP whenever HDR stays PQ/HLG encoded; otherwise allow shader VP.
		out.useD3D11VP = gpu.supportsD3D11VP && hdrEncodedOut;

		// High precision & scaling-space features only on non-HDR-encoded paths, AC power, and tier >= 1.
		// Keep 8-bit SDR 1:1 bypass at 8-bit unless a display LUT requires float.
		const int effectiveTier = gpu.onBattery ? 0 : gpu.qualityTier;
		out.powerSaving = gpu.onBattery;
		const bool canUseHighQuality = !hdrEncodedOut && effectiveTier >= 1;
		const bool needsDisplayLut = !disp.hdrEnabled && !disp.acmEnabled
			&& (out.useIccLut || out.useOklabGamut
				|| out.colorMgmt == ColorMgmtMode::WideGamutOklab
				|| out.targetGamma == TargetGamma::Bt1886);
		const bool isSdr8BitBypass = (out.scaleMode == AutoScaleMode::Bypass)
			&& !isHdrContent && content.bitDepth <= 8 && disp.bitsPerColor <= 8
			&& !needsDisplayLut;
		out.useHighPrecision   = !isSdr8BitBypass && (canUseHighQuality || isHdrContent || content.bitDepth > 8 || disp.bitsPerColor >= 10);
		out.useAntiRinging     = (out.scaleMode != AutoScaleMode::Bypass) && effectiveTier >= 1;
		out.useLinearDownscale = canUseHighQuality && (out.scaleMode == AutoScaleMode::Downscale);
		out.useSigmoidalUp     = canUseHighQuality && (out.scaleMode == AutoScaleMode::Upscale);

		return out;
	}

	// Hysteretic GPU frame-budget governor (EMA of query timestamps; zero mid-scene flicker).
	class CGpuFrameGovernor {
	public:
		static constexpr int DOWNGRADE_FRAMES = 20;
		static constexpr int UPGRADE_FRAMES   = 120;

		void Reset(int initialTier = 2)
		{
			m_tier = std::clamp(initialTier, 0, 2);
			m_emaMs = 0.0f;
			m_hasSample = false;
			m_overCount = 0;
			m_underCount = 0;
		}

		int Tier() const { return m_tier; }

		int Update(float gpuMs, float budgetMs)
		{
			if (budgetMs <= 0.0f || !std::isfinite(budgetMs) || gpuMs < 0.0f || !std::isfinite(gpuMs)) {
				return m_tier;
			}
			gpuMs = std::min(gpuMs, budgetMs * 4.0f); // one long stall (seek, shader compile) must not cost a tier
			m_emaMs = m_hasSample ? (m_emaMs * 0.9f + gpuMs * 0.1f) : gpuMs;
			m_hasSample = true;

			if (m_emaMs > budgetMs * 0.95f) {
				m_underCount = 0;
				if (++m_overCount >= DOWNGRADE_FRAMES && m_tier > 0) {
					m_tier--;
					m_overCount = 0;
				}
			} else if (m_emaMs < budgetMs * 0.50f) {
				m_overCount = 0;
				if (++m_underCount >= UPGRADE_FRAMES && m_tier < 2) {
					m_tier++;
					m_underCount = 0;
				}
			} else {
				m_overCount = 0;
				m_underCount = 0;
			}
			return m_tier;
		}

	private:
		int   m_tier       = 2;
		float m_emaMs      = 0.0f;
		bool  m_hasSample  = false;
		int   m_overCount  = 0;
		int   m_underCount = 0;
	};
}
