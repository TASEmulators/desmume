/*
	Copyright (C) 2026 DeSmuME team

	This file is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 2 of the License, or
	(at your option) any later version.

	This file is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with the this software.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef _WGPU_PRESENT_LAYOUT_H_
#define _WGPU_PRESENT_LAYOUT_H_

// Layout math for the frontends that present through WGPUPresent.
//
// The numbers here decide two things at once: where a screen is drawn on the
// glass, and what widget coordinate maps to which NDS pixel (touch input).
// Keeping them in one place is what lets a presenter be handed destination
// rectangles that agree with the widget's own hit testing -- if the two ever
// disagree, the picture is fine but taps land in the wrong place.
//
// Header-only on purpose: it is pure arithmetic over plain structs, it is used
// from two frontends (and, later, from the overlay path that presents straight
// into a child surface), and it must stay trivially testable.
//
// The formulas are lifted verbatim from gtk4/display.cpp, which itself follows
// gtk/main.cpp's draw_params / ExposeDrawingArea / drawTopScreen /
// drawBottomScreen. Do not "improve" them here: the two frontends have to stay
// pixel-equivalent.

enum WGPUPresentLayoutKind
{
	WGPU_PRESENT_LAYOUT_VERTICAL = 0, // stacked, the default
	WGPU_PRESENT_LAYOUT_HORIZONTAL,   // side by side
	WGPU_PRESENT_LAYOUT_SINGLE,       // one screen only
	WGPU_PRESENT_LAYOUT_HYBRID_EQUAL, // big screen + small one beside it
	WGPU_PRESENT_LAYOUT_HYBRID_VERTICAL
};

struct WGPUPresentLayoutInput
{
	// One screen, in framebuffer pixels (a caller with no frame yet passes the
	// native 256x192).
	int frameWidth;
	int frameHeight;

	int layout;      // WGPUPresentLayoutKind
	int rotation;    // degrees; anything outside 0/90/180/270 is normalised
	int gap;         // native (256-wide) framebuffer pixels, 0 for none
	bool swap;       // draw the touch screen first
	double hybridScale; // <= 0: derive it, like GTK3

	// Widget size in the same units the caller wants the result in (logical
	// pixels for a GTK widget). Ignored by WGPUPresentLayoutScreenRect().
	int widgetWidth;
	int widgetHeight;
};

struct WGPUPresentLayoutMetrics
{
	double bw, bh;       // unrotated image size, framebuffer pixels
	double fit_w, fit_h; // the same size after 90/270 rotation
	double scale;        // widget pixels per framebuffer pixel
	double hs;           // hybrid big-screen scale; 0 outside hybrid layouts
	double gap;          // effective gap, framebuffer pixels
	int rotation;
	bool quarter;
	bool hybrid;
};

struct WGPUPresentLayoutRect
{
	double x, y, w, h;
};

inline double
WGPUPresentLayoutMin(double a, double b)
{
	return (a < b) ? a : b;
}

// Fills bw/bh/fit/scale for one widget size.
inline void
WGPUPresentLayoutCompute(const WGPUPresentLayoutInput &in, WGPUPresentLayoutMetrics *out)
{
	const double w = (double)in.frameWidth;
	const double h = (double)in.frameHeight;

	// `gap` arrives in native (256-wide) framebuffer pixels. GTK3 scales it by
	// the presented frame's own scale factor (gap_size * dstScale / 2), which
	// keeps it looking the same when a CPU video filter or the WebGPU upscaler
	// enlarges the frame. At 1x this is a no-op.
	const double hybrid_gap = (in.gap > 0)
		? (double)in.gap * w / 256.0
		: 0.0;

	out->rotation = ((in.rotation % 360) + 360) % 360;
	out->quarter = (out->rotation == 90) || (out->rotation == 270);
	out->hybrid = (in.layout == WGPU_PRESENT_LAYOUT_HYBRID_EQUAL) ||
	              (in.layout == WGPU_PRESENT_LAYOUT_HYBRID_VERTICAL);

	// GTK3 only applies the gap to vertical and hybrid layouts.
	out->gap = (in.layout == WGPU_PRESENT_LAYOUT_VERTICAL || out->hybrid)
	         ? hybrid_gap : 0.0;

	out->hs = 0.0;
	switch (in.layout)
	{
	case WGPU_PRESENT_LAYOUT_HORIZONTAL:
		out->bw = 2.0 * w;
		out->bh = h;
		break;

	case WGPU_PRESENT_LAYOUT_SINGLE:
		out->bw = w;
		out->bh = h;
		break;

	case WGPU_PRESENT_LAYOUT_HYBRID_EQUAL:
	case WGPU_PRESENT_LAYOUT_HYBRID_VERTICAL:
	{
		double hs = in.hybridScale;

		if (hs <= 0.0)
		{
			if (in.layout == WGPU_PRESENT_LAYOUT_HYBRID_EQUAL)
			{
				// gtk/main.cpp:3168 -- (dstH + gap) / (dstH / 2)
				hs = (2.0 * h + out->gap) / h;
			}
			else
			{
				// gtk/main.cpp:2444 calc_hybrid_vertical_params(). GTK3 swaps
				// daW/daH for quarter turns before computing.
				const double avail_w = out->quarter ? (double)in.widgetHeight : (double)in.widgetWidth;
				const double avail_h = out->quarter ? (double)in.widgetWidth : (double)in.widgetHeight;
				const double ratio1 = WGPUPresentLayoutMin(avail_w / w, avail_h / (2.0 * h + out->gap));

				if (ratio1 > 0.0)
				{
					const double rem = avail_w - w * ratio1;
					const double ratio2 = WGPUPresentLayoutMin(rem / w, avail_h / h);
					hs = ratio2 / ratio1;
				}
				else
				{
					hs = (2.0 * h + out->gap) / h;
				}
			}
		}

		// A degenerate allocation (measure phase, zero-size widget) must not
		// produce a negative or zero big screen.
		if (hs < 1.0)
		{
			hs = 1.0;
		}

		out->hs = hs;
		out->bw = w * (hs + 1.0);
		out->bh = 2.0 * h + out->gap;
		break;
	}

	case WGPU_PRESENT_LAYOUT_VERTICAL:
	default:
		out->bw = w;
		out->bh = 2.0 * h + out->gap;
		break;
	}

	out->fit_w = out->quarter ? out->bh : out->bw;
	out->fit_h = out->quarter ? out->bw : out->bh;

	out->scale = WGPUPresentLayoutMin((double)in.widgetWidth / out->fit_w,
	                                  (double)in.widgetHeight / out->fit_h);
	if (!(out->scale > 0.0))
	{
		out->scale = 1.0;
	}
}

// Position of one screen in unrotated base coordinates. false means hidden
// (single-screen mode), which also makes touch mapping fail.
inline bool
WGPUPresentLayoutScreenRect(const WGPUPresentLayoutInput &in,
                            const WGPUPresentLayoutMetrics &m,
                            bool bottom,
                            WGPUPresentLayoutRect *rect)
{
	const double w = (double)in.frameWidth;
	const double h = (double)in.frameHeight;

	switch (in.layout)
	{
	case WGPU_PRESENT_LAYOUT_VERTICAL:
		rect->x = 0.0;
		rect->y = (bottom == in.swap) ? 0.0 : h + m.gap;
		rect->w = w;
		rect->h = h;
		return true;

	case WGPU_PRESENT_LAYOUT_HORIZONTAL:
		rect->x = (bottom == in.swap) ? 0.0 : w;
		rect->y = 0.0;
		rect->w = w;
		rect->h = h;
		return true;

	case WGPU_PRESENT_LAYOUT_SINGLE:
		// GTK3: the top screen is hidden when swapped, the bottom one
		// otherwise. Only the visible screen can receive touch input.
		if (bottom != in.swap)
		{
			return false;
		}
		rect->x = 0.0;
		rect->y = 0.0;
		rect->w = w;
		rect->h = h;
		return true;

	case WGPU_PRESENT_LAYOUT_HYBRID_EQUAL:
	case WGPU_PRESENT_LAYOUT_HYBRID_VERTICAL:
		if (bottom == in.swap)
		{
			// Big screen: gtk/main.cpp:2392 / 2426 scale it in place.
			rect->x = 0.0;
			rect->y = 0.0;
			rect->w = w * m.hs;
			rect->h = h * m.hs;
		}
		else
		{
			// Small screen: drawTopScreen() puts it at (w*hs, 0),
			// drawBottomScreen() at (w*hs, h+gap).
			rect->x = w * m.hs;
			rect->y = bottom ? h + m.gap : 0.0;
			rect->w = w;
			rect->h = h;
		}
		return true;

	default:
		return false;
	}
}

// Map a rectangle from framebuffer space into the space the presenter draws in
// (centred and scaled): p' = (p - fit/2) * scale. Rotation is applied by the
// caller, which is why it does not appear here.
inline void
WGPUPresentLayoutScaleRect(const WGPUPresentLayoutMetrics &m, WGPUPresentLayoutRect *rect)
{
	rect->x = (rect->x - m.fit_w / 2.0) * m.scale;
	rect->y = (rect->y - m.fit_h / 2.0) * m.scale;
	rect->w = rect->w * m.scale;
	rect->h = rect->h * m.scale;
}

#endif // _WGPU_PRESENT_LAYOUT_H_
