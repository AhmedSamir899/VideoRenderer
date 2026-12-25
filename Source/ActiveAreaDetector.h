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
#include <cstddef>

// Pure D3D-free letterbox/pillarbox detector reusing the 128x72 luma buffer from CFadeDetector.
// Tightens only after AGREE_FRAMES consistent frames (never crops dark scenes or fades),
// and relaxes immediately when content reappears inside previously detected bars (e.g. IMAX switch).
class CActiveAreaDetector {
public:
	static constexpr unsigned WIDTH        = 128;
	static constexpr unsigned HEIGHT       = 72;
	static constexpr float    BAR_THRESH   = 0.015f; // peak luma below this counts as a black bar row/col
	static constexpr float    MIN_FRAC     = 0.45f;  // refuse to crop below 45% of width or height
	static constexpr int      AGREE_FRAMES = 8;

	struct Rect_t {
		unsigned left   = 0;
		unsigned top    = 0;
		unsigned right  = WIDTH;
		unsigned bottom = HEIGHT;

		bool IsFull() const { return left == 0 && top == 0 && right == WIDTH && bottom == HEIGHT; }
		bool operator==(const Rect_t& o) const {
			return left == o.left && top == o.top && right == o.right && bottom == o.bottom;
		}
	};

	void Reset()
	{
		m_active = {};
		m_candidate = {};
		m_agreeCount = 0;
	}

	Rect_t Current() const { return m_active; }

	Rect_t Update(const float* luma)
	{
		if (!luma) {
			return m_active;
		}

		// Find tightest bounding rect of pixels >= BAR_THRESH
		unsigned top = 0;
		while (top < HEIGHT) {
			bool nonBlack = false;
			for (unsigned x = 0; x < WIDTH; x++) {
				if (luma[size_t(top) * WIDTH + x] >= BAR_THRESH) { nonBlack = true; break; }
			}
			if (nonBlack) break;
			top++;
		}
		if (top >= HEIGHT) {
			// Entire frame is black (fade-out / blank): keep previous active area untouched
			return m_active;
		}

		unsigned bottom = HEIGHT;
		while (bottom > top) {
			bool nonBlack = false;
			for (unsigned x = 0; x < WIDTH; x++) {
				if (luma[size_t(bottom - 1) * WIDTH + x] >= BAR_THRESH) { nonBlack = true; break; }
			}
			if (nonBlack) break;
			bottom--;
		}

		unsigned left = 0;
		while (left < WIDTH) {
			bool nonBlack = false;
			for (unsigned y = top; y < bottom; y++) {
				if (luma[size_t(y) * WIDTH + left] >= BAR_THRESH) { nonBlack = true; break; }
			}
			if (nonBlack) break;
			left++;
		}

		unsigned right = WIDTH;
		while (right > left) {
			bool nonBlack = false;
			for (unsigned y = top; y < bottom; y++) {
				if (luma[size_t(y) * WIDTH + (right - 1)] >= BAR_THRESH) { nonBlack = true; break; }
			}
			if (nonBlack) break;
			right--;
		}

		const unsigned activeW = right - left;
		const unsigned activeH = bottom - top;
		if (activeW < static_cast<unsigned>(WIDTH * MIN_FRAC)
			|| activeH < static_cast<unsigned>(HEIGHT * MIN_FRAC)) {
			// Refuse extreme crops (very dark / vignette scenes)
			return m_active;
		}

		const Rect_t detected{ left, top, right, bottom };

		// Immediate outward relaxation if content appears outside the current crop (e.g. IMAX switch)
		bool expanded = false;
		if (detected.left < m_active.left)     { m_active.left = detected.left; expanded = true; }
		if (detected.top < m_active.top)       { m_active.top = detected.top; expanded = true; }
		if (detected.right > m_active.right)   { m_active.right = detected.right; expanded = true; }
		if (detected.bottom > m_active.bottom) { m_active.bottom = detected.bottom; expanded = true; }
		if (expanded) {
			m_candidate = m_active;
			m_agreeCount = 0;
			return m_active;
		}

		// Tightening requires AGREE_FRAMES consistent frames
		if (detected == m_candidate) {
			if (++m_agreeCount >= AGREE_FRAMES) {
				m_active = detected;
				m_agreeCount = AGREE_FRAMES;
			}
		} else {
			m_candidate = detected;
			m_agreeCount = 1;
		}
		return m_active;
	}

private:
	Rect_t m_active     = {};
	Rect_t m_candidate  = {};
	int    m_agreeCount = 0;
};
