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
#include <cstddef>

// Pure D3D-free letterbox/pillarbox detector reusing the 128x72 luma buffer from CFadeDetector.
// Tightens only after AGREE_FRAMES consistent frames (never crops dark scenes or fades),
// and relaxes immediately when content reappears inside previously detected bars (e.g. IMAX switch).
class CActiveAreaDetector {
public:
	static constexpr unsigned WIDTH          = 128;
	static constexpr unsigned HEIGHT         = 72;
	static constexpr float    BAR_THRESH     = 0.015f; // peak luma below this counts as a black bar pixel
	static constexpr float    MIN_FRAC       = 0.45f;  // refuse to crop below 45% of width or height
	static constexpr unsigned MIN_NOISE_PX   = 2;      // require >=2 pixels above BAR_THRESH per row/col
	static constexpr float    LINE_NOISE_PCT = 0.015f; // or >1.5% of row/col length (whichever is larger)
	static constexpr int      AGREE_FRAMES   = 8;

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

	Rect_t Update(const float* luma, const float barThresh = BAR_THRESH)
	{
		if (!luma) {
			return m_active;
		}
		const float thresh = (std::isfinite(barThresh) && barThresh > 0.0f)
			? std::clamp(barThresh, 0.001f, 0.25f) : BAR_THRESH;

		// Require >=2 pixels (or >1.5% of row/col length) above thresh so single-pixel dust/grain
		// inside a letterbox bar does not falsely reset a valid crop.
		const unsigned rowNeed = std::max(MIN_NOISE_PX, static_cast<unsigned>(WIDTH * LINE_NOISE_PCT + 0.999f));
		auto isRowNonBlack = [&](unsigned y) {
			unsigned count = 0;
			for (unsigned x = 0; x < WIDTH; x++) {
				if (luma[size_t(y) * WIDTH + x] >= thresh && ++count >= rowNeed) {
					return true;
				}
			}
			return false;
		};

		// Find tightest bounding rect of non-black rows/columns
		unsigned top = 0;
		while (top < HEIGHT && !isRowNonBlack(top)) {
			top++;
		}
		if (top >= HEIGHT) {
			// Entire frame is black (fade-out / blank): keep previous active area untouched
			return m_active;
		}

		unsigned bottom = HEIGHT;
		while (bottom > top && !isRowNonBlack(bottom - 1)) {
			bottom--;
		}

		const unsigned colLen = bottom - top;
		const unsigned colNeed = std::max(MIN_NOISE_PX, static_cast<unsigned>(colLen * LINE_NOISE_PCT + 0.999f));
		auto isColNonBlack = [&](unsigned x) {
			unsigned count = 0;
			for (unsigned y = top; y < bottom; y++) {
				if (luma[size_t(y) * WIDTH + x] >= thresh && ++count >= colNeed) {
					return true;
				}
			}
			return false;
		};

		unsigned left = 0;
		while (left < WIDTH && !isColNonBlack(left)) {
			left++;
		}

		unsigned right = WIDTH;
		while (right > left && !isColNonBlack(right - 1)) {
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

// A part of the picture, as fractions 0..1 of its width and height.
struct PictureArea_t {
	float left = 0.0f, top = 0.0f, right = 1.0f, bottom = 1.0f;
};

// Where an area of the unrotated picture ends up on screen: flipped first, then rotated clockwise,
// the same order as FillVertices().
inline PictureArea_t MapAreaToOutput(PictureArea_t a, const int rotation, const bool flip)
{
	if (flip) {
		a = { 1.0f - a.right, a.top, 1.0f - a.left, a.bottom };
	}
	switch (rotation) {
	case 90:  return { 1.0f - a.bottom, a.left, 1.0f - a.top, a.right };
	case 180: return { 1.0f - a.right, 1.0f - a.bottom, 1.0f - a.left, 1.0f - a.top };
	case 270: return { a.top, 1.0f - a.right, a.bottom, 1.0f - a.left };
	default:  return a;
	}
}
