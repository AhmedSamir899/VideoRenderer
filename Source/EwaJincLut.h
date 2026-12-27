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

#include <cmath>
#include <vector>

// Pure D3D-free 1D weight LUT generator for Bessel EWA Jinc3 (libplacebo ewa_lanczos / ewa_lanczossharp).
namespace EwaJinc {
	constexpr double PI                = 3.14159265358979323846;
	constexpr double JINC_ZERO3        = 3.2383154841662362;  // 3rd positive zero of J1(pi * x)
	constexpr double EWA_LANCZOS_SCALE = 1.2196698912665045;  // JINC_ZERO1 (1st zero of J1(pi * x))
	constexpr double BLUR_LANCZOS      = 1.0;
	constexpr double BLUR_LANCZOSSHARP = 0.9812505644269356;
	constexpr unsigned LUT_SIZE        = 512;

	inline double Jinc(double x)
	{
		if (std::fabs(x) < 1e-12) {
			return 1.0;
		}
		const double px = PI * x;
		return 2.0 * std::cyl_bessel_j(1, px) / px;
	}

	inline double Weight(double r, double blur = BLUR_LANCZOS)
	{
		if (blur <= 0.0 || !std::isfinite(blur) || !std::isfinite(r) || r < 0.0) {
			return 0.0;
		}
		const double scaledR = r / blur;
		if (scaledR >= JINC_ZERO3) {
			return 0.0;
		}
		const double win = Jinc(scaledR * (EWA_LANCZOS_SCALE / JINC_ZERO3));
		return Jinc(scaledR) * win;
	}

	inline std::vector<float> BuildLut(double blur = BLUR_LANCZOS, unsigned size = LUT_SIZE)
	{
		if (size < 2) {
			return {};
		}
		std::vector<float> lut(size);
		// Both variants share domain [0, JINC_ZERO3] so one shader handles both LUTs.
		for (unsigned i = 0; i < size; i++) {
			const double r = (static_cast<double>(i) / static_cast<double>(size - 1)) * JINC_ZERO3;
			lut[i] = static_cast<float>(Weight(r, blur));
		}
		return lut;
	}
}
