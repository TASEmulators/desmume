/*
	display.h - GTK4 video widget for DeSmuME

	Copyright (C) 2026 DeSmuME team

	This file is free software: you can redistribute it and/or modify it
	under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 2 of the License, or
	(at your option) any later version.
*/

#ifndef DESMUME_GTK4_DISPLAY_H_
#define DESMUME_GTK4_DISPLAY_H_

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DESMUME_TYPE_DISPLAY (desmume_display_get_type())
G_DECLARE_FINAL_TYPE(DesmumeDisplay, desmume_display, DESMUME, DISPLAY, GtkWidget)

typedef enum
{
	DESMUME_LAYOUT_VERTICAL = 0,
	DESMUME_LAYOUT_HORIZONTAL,
	DESMUME_LAYOUT_SINGLE,
	DESMUME_LAYOUT_HYBRID_EQUAL,
	DESMUME_LAYOUT_HYBRID_VERTICAL
} DesmumeLayout;

GtkWidget *desmume_display_new(void);

/* `frame` is an opaque BGRA8888 GBytes of width x height pixels: the top
 * screen occupies the first height/2 rows and the bottom screen the rest.
 * Ownership transfers to the widget: it wraps the bytes in two zero-copy
 * GdkMemoryTextures and releases its reference when they are replaced or
 * the widget is disposed.  The caller must NOT unref `frame` after this
 * call.  An unmapped widget drops the frame (no texture creation, no draw). */
void desmume_display_push_frame(DesmumeDisplay *display, GBytes *frame,
                                int width, int height);

void desmume_display_set_layout(DesmumeDisplay *display, DesmumeLayout layout);
void desmume_display_set_rotation(DesmumeDisplay *display, int degrees);

/* `gap` is in native (256-wide) framebuffer pixels: the widget scales it by
 * the presented frame's own scale factor, so it keeps its apparent size when
 * a CPU video filter or the WebGPU upscaler enlarges the frame. */
void desmume_display_set_gap(DesmumeDisplay *display, int gap);
void desmume_display_set_swap(DesmumeDisplay *display, gboolean swap);

/* GTK3's "Secondary Video Filter" (View menu, config [View] SecondaryFilter):
 * how the frame texture is sampled when it is scaled to the widget.  `filter`
 * is a cairo_filter_t value, the same integers GTK3 stores, so the shared
 * config keeps its meaning: NEAREST(3) samples the closest texel, BEST(2)
 * becomes GSK's mipmapped trilinear filter, and FAST/GOOD/BILINEAR/GAUSSIAN
 * all become linear, because GSK only offers linear/nearest/trilinear.
 * The default is NEAREST, matching GTK3. */
void desmume_display_set_secondary_filter(DesmumeDisplay *display, int filter);

/* The size, in device pixels, that one screen currently occupies on the
 * glass: the framebuffer size multiplied by the widget's zoom and the
 * display's scale factor.  The WebGPU filter chain aims at this size, so
 * what it produces lands on screen at (nearly) 1:1 instead of being
 * upscaled by GSK afterwards -- which is what made the GPU filters look so
 * much weaker here than in GTK3, where the presenter is handed the same
 * number as its destination rectangles.
 *
 * Both screens travel in one frame buffer, so hybrid layouts report the
 * larger of the two and the small screen is scaled back down by GSK.
 * FALSE means nothing is laid out yet (no frame, or an unmapped widget);
 * the caller then keeps its own default. */
gboolean desmume_display_get_target_size(DesmumeDisplay *display,
                                         int *width, int *height);

/* Set while a WebGPU GPU filter is producing the frames.  The widget then
 * samples the frame linearly whatever "Secondary Video Filter" says:
 * nearest-neighbour would re-harden the edges the filter just smoothed,
 * which costs most of the visible effect at small frame sizes. */
void desmume_display_set_gpu_filter_active(DesmumeDisplay *display,
                                           gboolean active);

/* Override the big-screen scale of the hybrid layouts.  Values <= 0 (the
 * default) let the widget compute it exactly like GTK3: 2 + gap/h for
 * hybrid-equal, and the window-aspect-driven ratio for hybrid-vertical. */
void desmume_display_set_hybrid_scale(DesmumeDisplay *display, double scale);

/* Map widget-local coordinates into NDS screen coordinates (0..255,
 * 0..191), which is what NDS_setTouchPos / the HUD editor expect.  FALSE
 * means the point is outside that screen (single-screen mode hides one).
 * `bottom == FALSE` is the top screen, `bottom == TRUE` the touch screen. */
gboolean desmume_display_map_screen(DesmumeDisplay *display,
                                    double x, double y, gboolean bottom,
                                    double *out_x, double *out_y);

/* Touch-screen convenience wrapper around desmume_display_map_screen(). */
gboolean desmume_display_map_touch(DesmumeDisplay *display,
                                   double x, double y,
                                   double *out_x, double *out_y);

/* The "key-event" signal has no return value, so the handler reports whether
 * the emulation bridge consumed the key through this setter.  It is reset
 * before every emission. */
void desmume_display_set_key_handled(DesmumeDisplay *display, gboolean handled);

G_END_DECLS

#endif /* DESMUME_GTK4_DISPLAY_H_ */
