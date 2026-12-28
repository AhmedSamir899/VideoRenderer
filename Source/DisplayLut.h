// 3D LUT that maps BT.709 video to the measured display, built from the monitor's ICC profile
// or, without one, from the primaries the display reports.
#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <icm.h>
#pragma comment(lib, "mscms.lib")
#endif
#include "AutoProfile.h"

namespace DisplayLut
{
	constexpr unsigned SIZE = 33;

	// RGB to XYZ for the given primaries and white point
	inline bool RgbToXyz(const AutoProfile::Primaries_t& p, double m[3][3])
	{
		for (const float v : { p.rx, p.ry, p.gx, p.gy, p.bx, p.by, p.wx, p.wy }) {
			if (!std::isfinite(v)) {
				return false;
			}
		}
		if (!(p.ry > 0 && p.gy > 0 && p.by > 0 && p.wy > 0)) {
			return false;
		}
		const double c[3][3] = {
			{ p.rx / p.ry, p.gx / p.gy, p.bx / p.by },
			{ 1.0, 1.0, 1.0 },
			{ (1 - p.rx - p.ry) / p.ry, (1 - p.gx - p.gy) / p.gy, (1 - p.bx - p.by) / p.by }
		};
		const double w[3] = { p.wx / p.wy, 1.0, (1 - p.wx - p.wy) / p.wy };
		auto det = [](const double a[3][3]) {
			return a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1])
				 - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
				 + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
		};
		const double d = det(c);
		if (std::fabs(d) < 1e-9) {
			return false;
		}
		for (int k = 0; k < 3; k++) {
			double t[3][3];
			for (int i = 0; i < 3; i++) {
				for (int j = 0; j < 3; j++) {
					t[i][j] = (j == k) ? w[i] : c[i][j];
				}
			}
			const double s = det(t) / d;
			if (!std::isfinite(s) || !(s > 0.0)) {
				return false;
			}
			for (int i = 0; i < 3; i++) {
				m[i][k] = c[i][k] * s;
			}
		}
		return true;
	}

	// linear BT.709 to linear display RGB. White stays white (the display white is not recalibrated).
	inline bool Bt709ToDisplay(const AutoProfile::Primaries_t& display, double out[3][3])
	{
		double s[3][3], d[3][3], inv[3][3];
		if (!RgbToXyz(AutoProfile::Primaries_t{}, s) || !RgbToXyz(display, d)) {
			return false;
		}
		const double det = d[0][0] * (d[1][1] * d[2][2] - d[1][2] * d[2][1])
						 - d[0][1] * (d[1][0] * d[2][2] - d[1][2] * d[2][0])
						 + d[0][2] * (d[1][0] * d[2][1] - d[1][1] * d[2][0]);
		if (std::fabs(det) < 1e-9) {
			return false;
		}
		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				const int r0 = (j + 1) % 3, r1 = (j + 2) % 3, c0 = (i + 1) % 3, c1 = (i + 2) % 3;
				inv[i][j] = (d[r0][c0] * d[r1][c1] - d[r0][c1] * d[r1][c0]) / det;
			}
		}
		for (int i = 0; i < 3; i++) {
			double sum = 0;
			for (int j = 0; j < 3; j++) {
				out[i][j] = inv[i][0] * s[0][j] + inv[i][1] * s[1][j] + inv[i][2] * s[2][j];
				sum += out[i][j];
			}
			if (!std::isfinite(sum) || sum <= 1e-9) {
				return false;
			}
			for (int j = 0; j < 3; j++) {
				out[i][j] /= sum;
			}
		}
		return true;
	}

	// Video code value to light, relative to the display's own black. With gamma 2.4 this is BT.1886,
	// blackRatio = black level / white level of the display; 0 gives a plain 2.4 power curve.
	inline double Linearize(const double v, const float gamma, const double blackRatio)
	{
		if (gamma < 2.3f || !(blackRatio > 0.0 && blackRatio < 0.5)) {
			return std::pow(v, double(gamma));
		}
		const double k = std::pow(blackRatio, 1.0 / 2.4);
		const double light = std::pow(1.0 - k, 2.4) * std::pow(v + k / (1.0 - k), 2.4);
		return std::clamp((light - blackRatio) / (1.0 - blackRatio), 0.0, 1.0);
	}

	// RGBA, red changes fastest. The video is taken as gamma 'gamma' (2.2, or BT.1886 for dark-black displays).
	inline bool BuildFromPrimaries(const AutoProfile::Primaries_t& display, const bool mapGamut, const float gamma, std::vector<float>& rgba, const double blackRatio = 0.0)
	{
		double m[3][3] = { {1,0,0}, {0,1,0}, {0,0,1} };
		if (mapGamut && !Bt709ToDisplay(display, m)) {
			return false;
		}
		rgba.resize(static_cast<size_t>(SIZE) * SIZE * SIZE * 4);
		size_t n = 0;
		for (unsigned b = 0; b < SIZE; b++) {
			for (unsigned g = 0; g < SIZE; g++) {
				for (unsigned r = 0; r < SIZE; r++) {
					const unsigned idx[3] = { r, g, b };
					double lin[3];
					for (int i = 0; i < 3; i++) {
						lin[i] = Linearize(idx[i] / double(SIZE - 1), gamma, blackRatio);
					}
					for (int i = 0; i < 3; i++) {
						const double v = m[i][0] * lin[0] + m[i][1] * lin[1] + m[i][2] * lin[2];
						rgba[n++] = static_cast<float>(std::pow(std::clamp(v, 0.0, 1.0), 1.0 / 2.2));
					}
					rgba[n++] = 1.0f;
				}
			}
		}
		return true;
	}

#ifdef _WIN32
	enum class IccResult {
		Failed,
		Identity,
		Built,
	};

	// Uses the Windows color engine: BT.709 (through sRGB) to the display profile.
	// Returns Identity if the profile is a no-op relative to sRGB (< 1 LSB at 8-bit) and
	// Failed if the profile fails to load or fails endpoint/monotonicity sanity checks.
	inline IccResult BuildFromIccEx(const std::wstring& path, const float gamma, std::vector<float>& rgba, const double blackRatio = 0.0)
	{
		wchar_t srgb[MAX_PATH] = {};
		DWORD srgbSize = sizeof(srgb);
		if (path.empty() || !GetStandardColorSpaceProfileW(nullptr, LCS_sRGB, srgb, &srgbSize)) {
			return IccResult::Failed;
		}
		auto open = [](const wchar_t* file) {
			PROFILE profile = { PROFILE_FILENAME, const_cast<wchar_t*>(file),
				static_cast<DWORD>((wcslen(file) + 1) * sizeof(wchar_t)) };
			return OpenColorProfileW(&profile, PROFILE_READ, FILE_SHARE_READ, OPEN_EXISTING);
		};
		HPROFILE profiles[2] = { open(srgb), open(path.c_str()) };
		IccResult result = IccResult::Failed;
		if (profiles[0] && profiles[1]) {
			DWORD intents[2] = { INTENT_RELATIVE_COLORIMETRIC, INTENT_RELATIVE_COLORIMETRIC };
			HTRANSFORM transform = CreateMultiProfileTransform(profiles, 2, intents, 2, BEST_MODE, INDEX_DONT_CARE);
			if (transform) {
				std::vector<COLOR> in(static_cast<size_t>(SIZE) * SIZE * SIZE), out(in.size());
				// Pass video code values directly as sRGB in default mode (gamma == 2.2) so sRGB-TRC
				// profiles are an exact identity with zero shadow crush; only apply BT.1886 when opted in.
				auto encode = [gamma, blackRatio](unsigned i) {
					const double code = i / double(SIZE - 1);
					double v = code;
					if (gamma >= 2.3f) {
						const double lin = Linearize(code, gamma, blackRatio);
						v = lin <= 0.0031308 ? lin * 12.92 : 1.055 * std::pow(lin, 1.0 / 2.4) - 0.055;
					}
					return static_cast<WORD>(std::lround(std::clamp(v, 0.0, 1.0) * 65535.0));
				};
				size_t n = 0;
				for (unsigned b = 0; b < SIZE; b++) {
					for (unsigned g = 0; g < SIZE; g++) {
						for (unsigned r = 0; r < SIZE; r++, n++) {
							in[n].rgb.red   = encode(r);
							in[n].rgb.green = encode(g);
							in[n].rgb.blue  = encode(b);
						}
					}
				}
				if (TranslateColors(transform, in.data(), static_cast<DWORD>(in.size()), COLOR_RGB, out.data(), COLOR_RGB)) {
					rgba.resize(in.size() * 4);
					for (size_t i = 0; i < out.size(); i++) {
						rgba[i * 4 + 0] = out[i].rgb.red   / 65535.0f;
						rgba[i * 4 + 1] = out[i].rgb.green / 65535.0f;
						rgba[i * 4 + 2] = out[i].rgb.blue  / 65535.0f;
						rgba[i * 4 + 3] = 1.0f;
					}
					auto lum = [](const float* p) { return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]; };
					const size_t lastIdx = (out.size() - 1) * 4;
					const size_t midIdx = (size_t(SIZE / 2) * SIZE * SIZE + size_t(SIZE / 2) * SIZE + (SIZE / 2)) * 4;
					const float lBlack = lum(&rgba[0]);
					const float lMid   = lum(&rgba[midIdx]);
					const float lWhite = lum(&rgba[lastIdx]);
					if (!std::isfinite(lBlack) || !std::isfinite(lMid) || !std::isfinite(lWhite)
							|| lBlack > 0.12f || lWhite < 0.80f || !(lMid > lBlack && lMid < lWhite)) {
						rgba.clear();
						result = IccResult::Failed;
					} else {
						float maxDiff = 0.0f;
						const float inv = 1.0f / static_cast<float>(SIZE - 1);
						size_t k = 0;
						for (unsigned b = 0; b < SIZE; b++) {
							for (unsigned g = 0; g < SIZE; g++) {
								for (unsigned r = 0; r < SIZE; r++, k += 4) {
									maxDiff = std::max(maxDiff, std::fabs(rgba[k + 0] - r * inv));
									maxDiff = std::max(maxDiff, std::fabs(rgba[k + 1] - g * inv));
									maxDiff = std::max(maxDiff, std::fabs(rgba[k + 2] - b * inv));
								}
							}
						}
						if (maxDiff < 0.004f) {
							rgba.clear();
							result = IccResult::Identity;
						} else {
							result = IccResult::Built;
						}
					}
				}
				DeleteColorTransform(transform);
			}
		}
		for (auto profile : profiles) {
			if (profile) {
				CloseColorProfile(profile);
			}
		}
		return result;
	}

	inline bool BuildFromIcc(const std::wstring& path, const float gamma, std::vector<float>& rgba, const double blackRatio = 0.0)
	{
		return BuildFromIccEx(path, gamma, rgba, blackRatio) == IccResult::Built;
	}
#endif
}
