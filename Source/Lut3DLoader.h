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
#include <fstream>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

// Pure D3D-free 3D LUT (.cube / .3dl) loader and ICC MHC2 conflict detector.
namespace Lut3D {

	struct LutData_t {
		uint32_t size = 0;            // edge length N (2..65), N^3 texels total
		std::vector<float> rgba;      // size^3 * 4 floats (R-fastest, G, B-slowest)
		bool Valid() const { return size >= 2 && size <= 65 && rgba.size() == size_t(size) * size * size * 4; }
	};

	inline LutData_t Identity(uint32_t size)
	{
		LutData_t out;
		if (size < 2 || size > 65) {
			return out;
		}
		out.size = size;
		out.rgba.resize(size_t(size) * size * size * 4);
		const float inv = 1.0f / static_cast<float>(size - 1);
		size_t idx = 0;
		for (uint32_t b = 0; b < size; b++) {
			for (uint32_t g = 0; g < size; g++) {
				for (uint32_t r = 0; r < size; r++) {
					out.rgba[idx++] = r * inv;
					out.rgba[idx++] = g * inv;
					out.rgba[idx++] = b * inv;
					out.rgba[idx++] = 1.0f;
				}
			}
		}
		return out;
	}

	inline void SampleTrilinear(const LutData_t& lut, float r, float g, float b, float outRgb[3]);

	inline bool LoadCubeText(const std::string& text, LutData_t& out)
	{
		out = {};
		uint32_t N = 0;
		float domMin[3] = { 0.0f, 0.0f, 0.0f };
		float domMax[3] = { 1.0f, 1.0f, 1.0f };
		std::vector<float> data;

		// Windows editors often save a UTF-8 byte order mark, it would hide the first keyword or number
		std::istringstream iss(text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? text.substr(3) : text);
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
		}

		if (N < 2 || N > 65 || data.size() != size_t(N) * N * N * 4) {
			return false;
		}
		out.size = N;
		out.rgba.swap(data);

		// DOMAIN_MIN/MAX describe the INPUT range. The shader always looks up with 0..1,
		// so for any other domain resample the table to a 0..1 input grid.
		bool unitDomain = true;
		for (int c = 0; c < 3; c++) {
			if (!std::isfinite(domMin[c]) || !std::isfinite(domMax[c]) || !(domMax[c] > domMin[c])) {
				out = {};
				return false;
			}
			unitDomain = unitDomain && domMin[c] == 0.0f && domMax[c] == 1.0f;
		}
		if (!unitDomain) {
			LutData_t res = Identity(65);
			for (size_t i = 0; i < res.rgba.size(); i += 4) {
				float in[3];
				for (int c = 0; c < 3; c++) {
					in[c] = (res.rgba[i + c] - domMin[c]) / (domMax[c] - domMin[c]);
				}
				SampleTrilinear(out, in[0], in[1], in[2], &res.rgba[i]);
			}
			out = std::move(res);
		}
		return true;
	}

	// bitDepthHint: 0 = auto-detect from maxVal (legacy heuristic: >1023 -> 12-bit, >1 -> 10-bit, else float),
	//               10 = force 10-bit (0..1023), 12 = force 12-bit (0..4095) for dark LUTs whose maxVal <= 1023.
	inline bool Load3dlText(const std::string& text, LutData_t& out, uint32_t bitDepthHint = 0)
	{
		out = {};
		std::vector<float> raw;
		float maxVal = 0.0f;

		// Windows editors often save a UTF-8 byte order mark, it would hide the first keyword or number
		std::istringstream iss(text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? text.substr(3) : text);
		iss.imbue(std::locale::classic());
		std::string line;
		bool skippedHeader = false;
		while (std::getline(iss, line)) {
			size_t first = line.find_first_not_of(" \t\r\n");
			if (first == std::string::npos || line[first] == '#') {
				continue;
			}
			std::istringstream ns(line.substr(first));
			ns.imbue(std::locale::classic());
			std::vector<float> vals;
			float v = 0;
			while (ns >> v) {
				if (!std::isfinite(v)) return false;
				vals.push_back(v);
			}
			if (!skippedHeader && vals.size() > 3) {
				skippedHeader = true; // .3dl shaper mesh header line
				continue;
			}
			if (vals.size() == 3) {
				skippedHeader = true;
				maxVal = std::max(maxVal, std::max(vals[0], std::max(vals[1], vals[2])));
				raw.push_back(vals[0]);
				raw.push_back(vals[1]);
				raw.push_back(vals[2]);
			}
		}

		const size_t count = raw.size() / 3;
		const uint32_t N = static_cast<uint32_t>(std::llround(std::cbrt(static_cast<double>(count))));
		if (N < 2 || N > 65 || size_t(N) * N * N != count) {
			return false;
		}
		float inv = 1.0f;
		if (bitDepthHint == 16) {
			inv = 1.0f / 65535.0f;
		}
		else if (bitDepthHint == 14) {
			inv = 1.0f / 16383.0f;
		}
		else if (bitDepthHint == 12) {
			inv = 1.0f / 4095.0f;
		} else if (bitDepthHint == 10) {
			inv = 1.0f / 1023.0f;
		} else {
			// Auto-detect: standard .3dl output range is usually 12-bit (0..4095) or 10-bit (0..1023)
			inv = (maxVal > 16383.0f) ? (1.0f / 65535.0f)
				: (maxVal > 4095.0f) ? (1.0f / 16383.0f)
				: (maxVal > 1023.0f) ? (1.0f / 4095.0f)
				: (maxVal > 1.0f) ? (1.0f / 1023.0f) : 1.0f;
		}

		// Convert .3dl ordering (B-fastest, G, R-slowest) to R-fastest GPU layout
		out.size = N;
		out.rgba.resize(size_t(N) * N * N * 4);
		for (uint32_t r = 0; r < N; r++) {
			for (uint32_t g = 0; g < N; g++) {
				for (uint32_t b = 0; b < N; b++) {
					const size_t srcIdx = (size_t(r) * N * N + size_t(g) * N + b) * 3;
					const size_t dstIdx = (size_t(b) * N * N + size_t(g) * N + r) * 4;
					out.rgba[dstIdx + 0] = std::clamp(raw[srcIdx + 0] * inv, 0.0f, 1.0f);
					out.rgba[dstIdx + 1] = std::clamp(raw[srcIdx + 1] * inv, 0.0f, 1.0f);
					out.rgba[dstIdx + 2] = std::clamp(raw[srcIdx + 2] * inv, 0.0f, 1.0f);
					out.rgba[dstIdx + 3] = 1.0f;
				}
			}
		}
		return true;
	}

	// Checks raw ICC profile bytes for the Windows MHC2 tag ('MHC2' = 0x4D484332),
	// which indicates OS-managed calibration that would conflict with an ICC 3D LUT.
	inline bool IccBufferHasMhc2Tag(const uint8_t* data, size_t len)
	{
		if (!data || len < 132) {
			return false;
		}
		auto readBE32 = [](const uint8_t* p) -> uint32_t {
			return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
		};
		const uint32_t tagCount = readBE32(data + 128);
		if (tagCount > (len - 132) / 12) {
			return false;
		}
		for (uint32_t i = 0; i < tagCount; i++) {
			const uint32_t sig = readBE32(data + 132 + size_t(i) * 12);
			if (sig == 0x4D484332u) { // 'MHC2'
				return true;
			}
		}
		return false;
	}

	inline void SampleTrilinear(const LutData_t& lut, float r, float g, float b, float outRgb[3])
	{
		if (lut.size < 2 || lut.rgba.size() < static_cast<size_t>(lut.size) * lut.size * lut.size * 4) {
			outRgb[0] = outRgb[1] = outRgb[2] = 0.0f;
			return;
		}
		r = std::isfinite(r) ? r : 0.0f;
		g = std::isfinite(g) ? g : 0.0f;
		b = std::isfinite(b) ? b : 0.0f;
		const float maxIdx = static_cast<float>(lut.size - 1);
		const float rf = std::clamp(r, 0.0f, 1.0f) * maxIdx;
		const float gf = std::clamp(g, 0.0f, 1.0f) * maxIdx;
		const float bf = std::clamp(b, 0.0f, 1.0f) * maxIdx;
		const uint32_t r0 = std::min(static_cast<uint32_t>(rf), lut.size - 1);
		const uint32_t g0 = std::min(static_cast<uint32_t>(gf), lut.size - 1);
		const uint32_t b0 = std::min(static_cast<uint32_t>(bf), lut.size - 1);
		const uint32_t r1 = std::min(r0 + 1, lut.size - 1);
		const uint32_t g1 = std::min(g0 + 1, lut.size - 1);
		const uint32_t b1 = std::min(b0 + 1, lut.size - 1);
		const float dr = rf - r0, dg = gf - g0, db = bf - b0;
		const uint32_t N = lut.size;
		auto at = [&](uint32_t x, uint32_t y, uint32_t z, int c) {
			return lut.rgba[(size_t(z) * N * N + size_t(y) * N + x) * 4 + c];
		};
		for (int c = 0; c < 3; c++) {
			const float c000 = at(r0, g0, b0, c), c100 = at(r1, g0, b0, c);
			const float c010 = at(r0, g1, b0, c), c110 = at(r1, g1, b0, c);
			const float c001 = at(r0, g0, b1, c), c101 = at(r1, g0, b1, c);
			const float c011 = at(r0, g1, b1, c), c111 = at(r1, g1, b1, c);
			const float c00 = c000 + (c100 - c000) * dr;
			const float c10 = c010 + (c110 - c010) * dr;
			const float c01 = c001 + (c101 - c001) * dr;
			const float c11 = c011 + (c111 - c011) * dr;
			const float c0 = c00 + (c10 - c00) * dg;
			const float c1 = c01 + (c11 - c01) * dg;
			outRgb[c] = c0 + (c1 - c0) * db;
		}
	}
}
