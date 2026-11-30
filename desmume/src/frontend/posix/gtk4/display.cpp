/*
	display.cpp - GTK4 video widget for DeSmuME

	The widget owns a small pool of alpha-fixed BGRX buffers which it wraps in
	two GdkMemoryTextures (top and bottom screen) and draws with gtk_snapshot_*
	in a custom snapshot() vfunc.  GTK3's Cairo expose path had its own
	GdkWindow; here the display is part of the single toplevel surface, so
	resizing needs no reinitialisation.

	Layout, rotation, gap and hybrid scaling follow gtk/main.cpp exactly
	(draw_params / ExposeDrawingArea / drawTopScreen / drawBottomScreen), so
	the GTK4 texture path is pixel-equivalent to the GTK3 Cairo path for the
	same framebuffer.  Input arrives through GTK4 event controllers; mapping
	ends in NDS screen coordinates (0..255, 0..191), ready for P3 to feed
	NDS_setTouchPos() and the HUD editor.

	The frame buffer itself is produced by the emulation layer as a pooled,
	opaque BGRA8888 GBytes. GTK4's Wayland/X11 native presenters can upload it
	directly to WebGPU; other backends wrap it in two zero-copy GdkMemoryTexture
	views and let GSK scale it. Neither path needs a CPU memcpy or alpha fixup.
*/

#include "display.h"
#include "../shared/wgpu_present_layout.h"
#include "../shared/wgpu_display_linux.h"
#include "emulation.h"

#include <math.h>
#include <string.h>

#if defined(HAVE_GTK4_WAYLAND)
#include <gdk/wayland/gdkwayland.h>
#endif
#if defined(HAVE_GTK4_X11)
#include <gdk/x11/gdkx.h>
#endif

#if defined(ENABLE_WGPU) && \
	(defined(HAVE_GTK4_WAYLAND) || \
	 (defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE)))
#define DESMUME_GTK4_WGPU_NATIVE 1
#endif

#define DESMUME_PI 3.14159265358979323846
#define DESMUME_NDS_W 256.0
#define DESMUME_NDS_H 192.0


/* ------------------------------------------------- §6.3 presentation timing */
/* DESMUME_GTK4_TIMING=1 records the two costs the migration can actually
 * influence -- texture upload in push_frame() and GSK snapshot preparation --
 * and prints mean/p50/p95/max every TIMING_WINDOW presented frames to stderr.
 * Disabled by default: no clock reads, no samples, no allocation on the hot
 * path. */
#define TIMING_WINDOW 120

typedef struct
{
	gint64 samples[TIMING_WINDOW];
	guint count;
	gint64 total;
} TimingSeries;

typedef struct
{
	gboolean enabled;
	TimingSeries upload;
	TimingSeries snapshot;
	guint frames;
} TimingState;

static TimingState sTiming;

static gboolean
timing_init(void)
{
	static gint initialized = 0;
	if (!initialized)
	{
		initialized = 1;
		const char *env = g_getenv("DESMUME_GTK4_TIMING");
		sTiming.enabled = (env != NULL) &&
		                  ((g_strcmp0(env, "1") == 0) ||
		                   (g_ascii_strcasecmp(env, "true") == 0));
	}
	return sTiming.enabled;
}

static void
timing_add(TimingSeries *series, gint64 usec)
{
	if (series->count < TIMING_WINDOW)
	{
		series->samples[series->count++] = usec;
		series->total += usec;
	}
}

static gint
compare_gint64(gconstpointer a, gconstpointer b)
{
	const gint64 va = *(const gint64 *)a;
	const gint64 vb = *(const gint64 *)b;
	return (va < vb) ? -1 : (va > vb) ? 1 : 0;
}

static void
timing_report(const TimingSeries *series, const char *name)
{
	if (series->count == 0)
	{
		return;
	}
	gint64 sorted[TIMING_WINDOW];
	memcpy(sorted, series->samples, series->count * (gsize)sizeof(gint64));
	qsort(sorted, series->count, sizeof(gint64), compare_gint64);
	const gdouble mean = (gdouble)series->total / (gdouble)series->count;
	const gint64 p50 = sorted[series->count / 2];
	const gint64 p95 = sorted[(series->count * 95) / 100];
	const gint64 max = sorted[series->count - 1];
	g_printerr("[gtk4-timing] %-8s n=%3u mean=%6.1fus p50=%5" G_GINT64_FORMAT
	           "us p95=%5" G_GINT64_FORMAT "us max=%5" G_GINT64_FORMAT "us\n",
	           name, series->count, mean, p50, p95, max);
}

static void
timing_flush_if_due(void)
{
	/* Driven by presented frames (push_frame), after both series for this
	 * frame have been recorded.  GTK may call snapshot() a different number
	 * of times, so each report uses its own sample count. */
	if (++sTiming.frames < TIMING_WINDOW)
	{
		return;
	}
	sTiming.frames = 0;
	g_printerr("[gtk4-timing] ---- %d presented frames ----\n", TIMING_WINDOW);
	timing_report(&sTiming.upload, "upload");
	timing_report(&sTiming.snapshot, "snapshot");
	sTiming.upload.count = 0;
	sTiming.upload.total = 0;
	sTiming.snapshot.count = 0;
	sTiming.snapshot.total = 0;
}

struct _DesmumeDisplay
{
	GtkWidget parent_instance;

	GdkTexture *tex_top;
	GdkTexture *tex_bottom;
	int frame_w;
	int frame_h; /* one screen; the caller's buffer is frame_h * 2 tall */

	DesmumeLayout layout;
	int rotation;
	int gap;
	gboolean swap;
	double hybrid_scale; /* <= 0: compute like GTK3 */

	/* GTK3's "Secondary Video Filter": a cairo_filter_t value that selects how
	 * the frame texture is sampled when it is scaled to the widget.  Kept as
	 * the cairo enum so the config key means the same thing in both
	 * frontends; scaled_filter caches the GskScalingFilter it maps to. */
	int secondary_filter;
	GskScalingFilter scaled_filter;

	/* A WebGPU GPU filter is producing the frames: sample them linearly no
	 * matter what the Secondary Video Filter asks for.  Nearest-neighbour
	 * on top of a filtered frame puts the hard edges back. */
	gboolean gpu_filter_active;

	gboolean stylus_active;
	/* Primary button is held down over the touch screen.  Motion only feeds
	 * the stylus position while this is set, matching GTK3's `click` latch. */
	gboolean touch_active;

	/* §6.2: presentation throttle while the toplevel is not active. */
	gint64 last_present_us;
	gboolean inactive;
	gboolean active_signal_connected;

	WGPULinuxDisplay *wgpu_display;
	gboolean wgpu_overlay;
	gboolean wgpu_overlay_x11;
	gboolean wgpu_overlay_failed;
	gboolean wgpu_overlay_ready;
	GdkFrameClock *wgpu_wait_clock;
	gulong wgpu_wait_handler;
	guint32 wgpu_backend;
	void *wgpu_native_display;
	void *wgpu_parent_surface;
	unsigned long wgpu_parent_window;
	int wgpu_overlay_x;
	int wgpu_overlay_y;

#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
	guint mapped_popovers;
	guint popover_map_signal;
	guint popover_unmap_signal;
	gulong popover_map_hook;
	gulong popover_unmap_hook;
	gboolean popover_hooks_ready;
#endif

	/* Set by the key-event handler when the emulation bridge consumed the
	 * key.  Signals cannot return a value through g_signal_emit(), so the
	 * handler reports it here. */
	gboolean key_handled;
};

G_DEFINE_TYPE(DesmumeDisplay, desmume_display, GTK_TYPE_WIDGET)

GtkWidget *
desmume_display_new(void)
{
	return GTK_WIDGET(g_object_new(DESMUME_TYPE_DISPLAY, NULL));
}

enum
{
	SIG_TOUCH_PRESS,
	SIG_TOUCH_RELEASE,
	SIG_TOUCH_MOVE,
	SIG_KEY_EVENT,
	SIG_LAST
};

static guint display_signals[SIG_LAST];

/* ---------------------------------------------------------------- layout */

/* The layout itself lives in shared/wgpu_present_layout.h: the presenter has to
 * be handed rectangles that agree with this widget's hit testing, so the two
 * cannot each own a copy of the arithmetic. `Geometry` is the metrics struct
 * that comes out of it. */
typedef WGPUPresentLayoutMetrics Geometry;

static double
frame_width(const DesmumeDisplay *self)
{
	return self->frame_w > 0 ? (double)self->frame_w : DESMUME_NDS_W;
}

static double
frame_height(const DesmumeDisplay *self)
{
	return self->frame_h > 0 ? (double)self->frame_h : DESMUME_NDS_H;
}

/* The integer buffer scale a native child surface is sized with. GDK knows the
 * real scale of the surface, which can be fractional (1.25, 1.5, ...), while
 * the protocol only takes integers for wl_surface.set_buffer_scale(). Round
 * that up: a 1.5x output gets a 2x buffer that the compositor downsamples,
 * which keeps the overlay on the native path and gives the filter chain a
 * sharper source than rendering at 1x and letting the compositor upscale.
 * Rendering below the output scale is what the fallback used to avoid; the
 * supersampled buffer is the deliberate trade instead. */
static int
display_scale_factor(GtkWidget *widget)
{
	int scale = MAX(1, gtk_widget_get_scale_factor(widget));

#if GTK_CHECK_VERSION(4, 12, 0)
	GtkRoot *root = gtk_widget_get_root(widget);

	if ((root != NULL) && GTK_IS_NATIVE(root))
	{
		GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(root));

		if (surface != NULL)
		{
			/* The epsilon keeps a 2.0 that arrived as 2.0000001 from
			 * rounding up to 3. Take the larger of the two: if GDK's
			 * integer factor is ahead of the surface scale (a scale
			 * transition in flight), staying at the larger buffer avoids
			 * rendering below the output resolution. */
			const double surface_scale = gdk_surface_get_scale(surface);
			if (surface_scale > 0.0)
			{
				scale = MAX(scale, (int)ceil(surface_scale - 1e-6));
			}
		}
	}
#endif

	return scale;
}

/* The shared layout code speaks its own enum so it does not have to know about
 * GTK; the two have to stay in lockstep. */
static_assert((int)DESMUME_LAYOUT_VERTICAL == (int)WGPU_PRESENT_LAYOUT_VERTICAL &&
              (int)DESMUME_LAYOUT_HORIZONTAL == (int)WGPU_PRESENT_LAYOUT_HORIZONTAL &&
              (int)DESMUME_LAYOUT_SINGLE == (int)WGPU_PRESENT_LAYOUT_SINGLE &&
              (int)DESMUME_LAYOUT_HYBRID_EQUAL == (int)WGPU_PRESENT_LAYOUT_HYBRID_EQUAL &&
              (int)DESMUME_LAYOUT_HYBRID_VERTICAL == (int)WGPU_PRESENT_LAYOUT_HYBRID_VERTICAL,
              "DesmumeLayout and WGPUPresentLayoutKind must share their values");

static WGPUPresentLayoutInput
layout_input(const DesmumeDisplay *self, int widget_w, int widget_h)
{
	WGPUPresentLayoutInput in;

	in.frameWidth = (int)frame_width(self);
	in.frameHeight = (int)frame_height(self);
	in.layout = (int)self->layout;
	in.rotation = self->rotation;
	in.gap = self->gap;
	in.swap = (self->swap != FALSE);
	in.hybridScale = self->hybrid_scale;
	in.widgetWidth = widget_w;
	in.widgetHeight = widget_h;

	return in;
}

static void
compute_geometry(DesmumeDisplay *self, int widget_w, int widget_h, Geometry *g)
{
	const WGPUPresentLayoutInput in = layout_input(self, widget_w, widget_h);
	WGPUPresentLayoutCompute(in, g);
}

/* Position of one screen in unrotated base coordinates.  FALSE means hidden
 * (single-screen mode), which also makes touch mapping return FALSE. */
static gboolean
screen_rect(DesmumeDisplay *self, const Geometry *g, gboolean bottom,
            double *out_x, double *out_y, double *out_w, double *out_h)
{
	const WGPUPresentLayoutInput in = layout_input(self, 0, 0);
	WGPUPresentLayoutRect rect;

	if (!WGPUPresentLayoutScreenRect(in, *g, (bottom != FALSE), &rect))
	{
		return FALSE;
	}

	*out_x = rect.x;
	*out_y = rect.y;
	*out_w = rect.w;
	*out_h = rect.h;

	return TRUE;
}

/* Same matrix the snapshot() transform builds, so inverse mapping is exact. */
static void
compute_transform_matrix(const Geometry *g, int width, int height,
                         cairo_matrix_t *matrix)
{
	cairo_matrix_init_identity(matrix);
	cairo_matrix_translate(matrix, width / 2.0, height / 2.0);
	cairo_matrix_rotate(matrix, (double)g->rotation * DESMUME_PI / 180.0);
	cairo_matrix_scale(matrix, g->scale, g->scale);
	cairo_matrix_translate(matrix, -g->fit_w / 2.0, -g->fit_h / 2.0);
}

/* --------------------------------------------------------------- snapshot */

/* Map a rectangle from framebuffer space into the space the snapshot builds
 * (centred, rotated, scaled): p' = (p - fit/2) * scale.  This is the same
 * transform compute_transform_matrix() applies for hit testing, minus the
 * rotation and the centre translation, which stay in the snapshot itself. */
static void
scale_rect(const Geometry *g, double *x, double *y, double *w, double *h)
{
	WGPUPresentLayoutRect rect;

	rect.x = *x;
	rect.y = *y;
	rect.w = *w;
	rect.h = *h;

	WGPUPresentLayoutScaleRect(*g, &rect);

	*x = rect.x;
	*y = rect.y;
	*w = rect.w;
	*h = rect.h;
}

/* Map GTK3's cairo_filter_t onto what GSK can do.  GskTextureNode (from
 * gtk_snapshot_append_texture) has no filter control and always samples
 * linearly, which is why the display used to be linear-only; GskTextureScaleNode
 * (GTK 4.10) takes a GskScalingFilter instead.  GSK only offers linear,
 * nearest and trilinear, so Cairo's FAST/GOOD/BILINEAR/GAUSSIAN all collapse
 * to LINEAR and BEST (which asks cairo for the best available, i.e. mipmapped
 * filtering) maps to TRILINEAR. */
static GskScalingFilter
scaling_filter_for_cairo(int cairo_filter)
{
	switch (cairo_filter)
	{
	case CAIRO_FILTER_NEAREST:
		return GSK_SCALING_FILTER_NEAREST;

	case CAIRO_FILTER_BEST:
		return GSK_SCALING_FILTER_TRILINEAR;

	case CAIRO_FILTER_FAST:
	case CAIRO_FILTER_GOOD:
	case CAIRO_FILTER_BILINEAR:
	case CAIRO_FILTER_GAUSSIAN:
	default:
		return GSK_SCALING_FILTER_LINEAR;
	}
}

static void
append_screen(GtkSnapshot *snapshot, GdkTexture *texture,
              double x, double y, double w, double h,
              GskScalingFilter filter)
{
	const graphene_rect_t rect = GRAPHENE_RECT_INIT((float)x, (float)y,
	                                                (float)w, (float)h);
	GskRenderNode *node = gsk_texture_scale_node_new(texture, &rect, filter);
	gtk_snapshot_append_node(snapshot, node);
	gsk_render_node_unref(node);
}

static void
desmume_display_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(widget);
	if (self->wgpu_overlay && self->wgpu_overlay_ready)
	{
		return;
	}

	const int width = gtk_widget_get_width(widget);
	const int height = gtk_widget_get_height(widget);
	const GdkRGBA black = { 0.0, 0.0, 0.0, 1.0 };
	const graphene_rect_t whole = GRAPHENE_RECT_INIT(0, 0,
	                                                 (float)width, (float)height);

	gtk_snapshot_append_color(snapshot, &black, &whole);

	if ((self->tex_top == NULL) || (width <= 0) || (height <= 0))
	{
		return;
	}

	/* §6.3: timing starts only once there is a real frame to compose. */
	const gint64 snapshot_start = sTiming.enabled ? g_get_monotonic_time() : 0;

	Geometry g;
	compute_geometry(self, width, height, &g);

	const graphene_point_t center = GRAPHENE_POINT_INIT(width / 2.0f,
	                                                    height / 2.0f);

	/* The widget scale is applied to the rectangles instead of the snapshot
	 * transform.  GSK only honours the filter of a texture scale node when the
	 * node's bounds differ from the texture: with 1:1 bounds it renders the
	 * node like a plain GskTextureNode (always linear) and a scale in an
	 * ancestor transform cannot bring the filter back.  Scaling the bounds is
	 * mathematically the same transform (rotate stays, see
	 * compute_transform_matrix() used for the touch mapping). */
	gtk_snapshot_save(snapshot);
	gtk_snapshot_translate(snapshot, &center);
	gtk_snapshot_rotate(snapshot, (float)g.rotation);

	double x, y, w, h;
	const GskScalingFilter screen_filter = self->gpu_filter_active
	                                     ? GSK_SCALING_FILTER_LINEAR
	                                     : self->scaled_filter;

	if (screen_rect(self, &g, FALSE, &x, &y, &w, &h))
	{
		scale_rect(&g, &x, &y, &w, &h);
		append_screen(snapshot, self->tex_top, x, y, w, h, screen_filter);
	}
	if (screen_rect(self, &g, TRUE, &x, &y, &w, &h))
	{
		scale_rect(&g, &x, &y, &w, &h);
		append_screen(snapshot, self->tex_bottom, x, y, w, h, screen_filter);
	}

	/* gtk/main.cpp:3219 draws the gap last, in the same unrotated space. */
	if (g.gap > 0.0)
	{
		const GdkRGBA gap_color = { 0.3, 0.3, 0.3, 1.0 };
		double gap_x = g.hybrid ? frame_width(self) * g.hs : 0.0;
		double gap_y = frame_height(self);
		double gap_w = frame_width(self);
		double gap_h = g.gap;
		scale_rect(&g, &gap_x, &gap_y, &gap_w, &gap_h);
		const graphene_rect_t gap = GRAPHENE_RECT_INIT(
			(float)gap_x, (float)gap_y, (float)gap_w, (float)gap_h);
		gtk_snapshot_append_color(snapshot, &gap_color, &gap);
	}

	gtk_snapshot_restore(snapshot);

	if (sTiming.enabled)
	{
		timing_add(&sTiming.snapshot, g_get_monotonic_time() - snapshot_start);
	}
}

static void
desmume_display_measure(GtkWidget *widget, GtkOrientation orientation,
                        int for_size, int *minimum, int *natural,
                        int *minimum_baseline, int *natural_baseline)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(widget);
	Geometry g;
	compute_geometry(self, 0, 0, &g);

	const int size = (orientation == GTK_ORIENTATION_HORIZONTAL)
	               ? (int)g.fit_w : (int)g.fit_h;

	(void)for_size;
	*minimum = 1;
	*natural = size;
	*minimum_baseline = -1;
	*natural_baseline = -1;
}

/* ------------------------------------------------------------ frame input */

/* ------------------------------------------------- §6.2 inactive throttling */
/* §6.2 item 2: when the toplevel loses focus, presentation drops to ~10 fps
 * while emulation and audio keep running at full speed.  The connection is
 * lazy -- on the first presented frame -- so a WM-less X server (where
 * gtk_window_is_active() may report FALSE forever) still renders normally
 * until GTK actually reports an is-active transition. */
#define INACTIVE_PRESENT_INTERVAL_US 100000 /* 10 fps */

static void
on_toplevel_is_active_changed(GObject *toplevel, GParamSpec *pspec,
                              gpointer user_data)
{
	(void)pspec;
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	self->inactive = !gtk_window_is_active(GTK_WINDOW(toplevel));
}

static gboolean
should_present(DesmumeDisplay *self)
{
	GtkWidget *widget = GTK_WIDGET(self);

	if (!self->active_signal_connected)
	{
		GtkRoot *root = gtk_widget_get_root(widget);
		if (GTK_IS_WINDOW(root))
		{
			self->inactive = !gtk_window_is_active(GTK_WINDOW(root));
			g_signal_connect_object(root, "notify::is-active",
			                        G_CALLBACK(on_toplevel_is_active_changed),
			                        self, (GConnectFlags)0);
			self->active_signal_connected = TRUE;
		}
	}

	if (!self->inactive)
	{
		return TRUE;
	}

	const gint64 now = g_get_monotonic_time();
	if ((self->last_present_us != 0) &&
	    ((now - self->last_present_us) < INACTIVE_PRESENT_INTERVAL_US))
	{
		return FALSE;
	}
	self->last_present_us = now;
	return TRUE;
}

static int
round_pixel(double value)
{
	return (int)lround(value);
}

static gboolean
transform_layout_rect(const Geometry *g, const WGPUPresentLayoutRect *rect,
                     int width, int height, int scale,
                     WGPUPresentRect *out)
{
	WGPUPresentLayoutRect scaled = *rect;
	WGPUPresentLayoutScaleRect(*g, &scaled);

	const double center_x = width / 2.0;
	const double center_y = height / 2.0;
	const double radians = (double)g->rotation * DESMUME_PI / 180.0;
	const double cosine = cos(radians);
	const double sine = sin(radians);
	const double xs[4] = { scaled.x, scaled.x + scaled.w,
	                       scaled.x + scaled.w, scaled.x };
	const double ys[4] = { scaled.y, scaled.y,
	                       scaled.y + scaled.h, scaled.y + scaled.h };
	double left = 0.0, top = 0.0, right = 0.0, bottom = 0.0;

	for (int i = 0; i < 4; ++i)
	{
		const double x = (center_x + xs[i] * cosine - ys[i] * sine) * scale;
		const double y = (center_y + xs[i] * sine + ys[i] * cosine) * scale;
		if (i == 0)
		{
			left = right = x;
			top = bottom = y;
		}
		else
		{
			if (x < left) left = x;
			if (x > right) right = x;
			if (y < top) top = y;
			if (y > bottom) bottom = y;
		}
	}

	out->left = round_pixel(left);
	out->top = round_pixel(top);
	out->right = round_pixel(right);
	out->bottom = round_pixel(bottom);
	return (out->right > out->left) && (out->bottom > out->top);
}

#if defined(DESMUME_GTK4_WGPU_NATIVE)
static gboolean
get_overlay_position(DesmumeDisplay *self, int *x, int *y)
{
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
	if ((root == NULL) || !GTK_IS_NATIVE(root))
	{
		return FALSE;
	}

	graphene_point_t origin = GRAPHENE_POINT_INIT(0.0f, 0.0f);
	graphene_point_t position;
	if (!gtk_widget_compute_point(GTK_WIDGET(self), GTK_WIDGET(root),
	                              &origin, &position))
	{
		return FALSE;
	}

	*x = (int)floor(position.x + 0.5f);
	*y = (int)floor(position.y + 0.5f);
	return TRUE;
}

#if defined(HAVE_GTK4_WAYLAND)
#if GTK_CHECK_VERSION(4, 18, 0)
static void
on_overlay_parent_painted(GdkFrameClock *clock, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	g_signal_handler_disconnect(clock, self->wgpu_wait_handler);
	self->wgpu_wait_handler = 0;
	g_clear_object(&self->wgpu_wait_clock);
	self->wgpu_overlay_ready = TRUE;
	desmume_emu_set_native_gpu_filter_presenter(TRUE);
	gtk_widget_queue_draw(GTK_WIDGET(self));
}
#endif

static gboolean
begin_wayland_overlay(DesmumeDisplay *self)
{
#if !GTK_CHECK_VERSION(4, 18, 0)
	(void)self;
	g_printerr("GTK4: native Wayland presentation requires GTK 4.18; using GSK presentation\n");
	return FALSE;
#else
	GtkWidget *widget = GTK_WIDGET(self);
	GdkDisplay *display = gtk_widget_get_display(widget);
	GtkRoot *root = gtk_widget_get_root(widget);
	int x = 0;
	int y = 0;

	if ((display == NULL) || !GDK_IS_WAYLAND_DISPLAY(display) ||
	    (root == NULL) || !GTK_IS_NATIVE(root) ||
	    !get_overlay_position(self, &x, &y))
	{
		return FALSE;
	}

	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(root));
	if (surface == NULL)
	{
		return FALSE;
	}

	const guint32 backend = desmume_emu_get_presentation_backend();
	if (!self->wgpu_display->beginWayland(
	        gdk_wayland_display_get_wl_display(display),
	        gdk_wayland_surface_get_wl_surface(surface), x, y, backend))
	{
		return FALSE;
	}

	self->wgpu_backend = backend;
	self->wgpu_native_display = gdk_wayland_display_get_wl_display(display);
	self->wgpu_parent_surface = gdk_wayland_surface_get_wl_surface(surface);
	self->wgpu_parent_window = 0;
	self->wgpu_overlay = TRUE;
	self->wgpu_overlay_x11 = FALSE;
	self->wgpu_overlay_failed = FALSE;
	self->wgpu_overlay_ready = FALSE;
	self->wgpu_overlay_x = x;
	self->wgpu_overlay_y = y;
	/* Wait for the parent commit before presenting a buffer, otherwise the
	 * child appears at (0, 0) until its position takes effect. */
	self->wgpu_wait_clock = GDK_FRAME_CLOCK(g_object_ref(gdk_surface_get_frame_clock(surface)));
	self->wgpu_wait_handler = g_signal_connect(self->wgpu_wait_clock, "after-paint",
	                                           G_CALLBACK(on_overlay_parent_painted), self);
	gdk_wayland_surface_force_next_commit(surface);
	gtk_widget_queue_draw(widget);
	gdk_surface_queue_render(surface);
	return TRUE;
#endif
}
#endif

#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
static gboolean
begin_x11_overlay(DesmumeDisplay *self)
{
	GtkWidget *widget = GTK_WIDGET(self);
	GdkDisplay *display = gtk_widget_get_display(widget);
	GtkRoot *root = gtk_widget_get_root(widget);
	int x = 0;
	int y = 0;

	if ((display == NULL) || !GDK_IS_X11_DISPLAY(display) ||
	    (root == NULL) || !GTK_IS_NATIVE(root) ||
	    !self->popover_hooks_ready ||
	    !get_overlay_position(self, &x, &y))
	{
		return FALSE;
	}

	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(root));
	if (surface == NULL)
	{
		return FALSE;
	}

	const int scale = display_scale_factor(widget);
	// gdk_x11_display_get_xdisplay() / gdk_x11_surface_get_xid() are deprecated
	// in GTK 4.18 (the X11 accessors moved), but the project still supports
	// GTK 4.10 and the functions are fully functional; keep the warnings out of
	// the build without adding a version gate at every call site.
	G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	Display *xdisplay = gdk_x11_display_get_xdisplay(display);
	const unsigned long parent = (unsigned long)gdk_x11_surface_get_xid(surface);
	G_GNUC_END_IGNORE_DEPRECATIONS
	if (!self->wgpu_display->beginX11Child(
	        xdisplay, parent, x * scale, y * scale,
	        desmume_emu_get_presentation_backend()))
	{
		return FALSE;
	}

	self->wgpu_backend = desmume_emu_get_presentation_backend();
	self->wgpu_native_display = xdisplay;
	self->wgpu_parent_surface = NULL;
	self->wgpu_parent_window = parent;
	self->wgpu_overlay = TRUE;
	self->wgpu_overlay_x11 = TRUE;
	self->wgpu_overlay_failed = FALSE;
	self->wgpu_overlay_ready = TRUE;
	self->wgpu_display->setVisible(self->mapped_popovers == 0);
	desmume_emu_set_native_gpu_filter_presenter(TRUE);
	return TRUE;
}
#endif

static void
end_native_overlay(DesmumeDisplay *self, gboolean disable_for_map,
                  gboolean restore_filter)
{
	if (self->wgpu_wait_clock != NULL)
	{
		g_signal_handler_disconnect(self->wgpu_wait_clock, self->wgpu_wait_handler);
		self->wgpu_wait_handler = 0;
		g_clear_object(&self->wgpu_wait_clock);
	}
	if (self->wgpu_display != NULL)
	{
		self->wgpu_display->kill();
	}
	if (self->wgpu_overlay)
	{
		self->wgpu_overlay = FALSE;
		self->wgpu_overlay_x11 = FALSE;
		self->wgpu_overlay_ready = FALSE;
		if (restore_filter)
		{
			desmume_emu_set_native_gpu_filter_presenter(FALSE);
		}
	}
	self->wgpu_native_display = NULL;
	self->wgpu_parent_surface = NULL;
	self->wgpu_parent_window = 0;
	if (disable_for_map)
	{
		self->wgpu_overlay_failed = TRUE;
	}
}

static gboolean
update_native_overlay(DesmumeDisplay *self, int width, int height,
                      WGPUPresentLayoutMetrics *metrics, int *scale)
{
	const char *presentation = g_getenv("DESMUME_GTK4_PRESENTATION");
	if ((presentation != NULL) &&
	    (g_ascii_strcasecmp(presentation, "offscreen") == 0))
	{
		if (self->wgpu_overlay)
		{
			end_native_overlay(self, TRUE, TRUE);
		}
		self->wgpu_overlay_failed = TRUE;
		return FALSE;
	}

	// The user's "Screen presentation" choice: the software row means GSK
	// draws the frames. Stop an overlay that a previous setting started, but
	// do not make it sticky, so switching back to a WebGPU backend restores
	// the native path on the next frame.
	if (!desmume_emu_presentation_enabled())
	{
		if (self->wgpu_overlay)
		{
			end_native_overlay(self, FALSE, TRUE);
		}
		return FALSE;
	}

	if (self->wgpu_overlay_failed)
	{
		return FALSE;
	}
	if ((width <= 0) || (height <= 0))
	{
		if (self->wgpu_overlay)
		{
			end_native_overlay(self, FALSE, TRUE);
		}
		return FALSE;
	}

	GtkWidget *widget = GTK_WIDGET(self);
	GdkDisplay *display = gtk_widget_get_display(widget);
	GtkRoot *root = gtk_widget_get_root(widget);
	GdkSurface *surface = (root != NULL && GTK_IS_NATIVE(root))
	                    ? gtk_native_get_surface(GTK_NATIVE(root)) : NULL;
	if ((display == NULL) || (root == NULL) || (surface == NULL))
	{
		if (self->wgpu_overlay)
		{
			end_native_overlay(self, TRUE, TRUE);
		}
		return FALSE;
	}

	gboolean wayland = FALSE;
	gboolean x11 = FALSE;
	void *native_display = NULL;
	void *parent_surface = NULL;
	unsigned long parent_window = 0;
#if defined(HAVE_GTK4_WAYLAND)
	if (GDK_IS_WAYLAND_DISPLAY(display))
	{
		wayland = TRUE;
		native_display = gdk_wayland_display_get_wl_display(display);
		parent_surface = gdk_wayland_surface_get_wl_surface(surface);
	}
#endif
#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
	if (GDK_IS_X11_DISPLAY(display))
	{
		x11 = TRUE;
		G_GNUC_BEGIN_IGNORE_DEPRECATIONS
		native_display = gdk_x11_display_get_xdisplay(display);
		parent_window = (unsigned long)gdk_x11_surface_get_xid(surface);
		G_GNUC_END_IGNORE_DEPRECATIONS
	}
#endif

	if (!wayland && !x11)
	{
		if (self->wgpu_overlay)
		{
			end_native_overlay(self, TRUE, TRUE);
		}
		return FALSE;
	}
#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
	if (x11 && !self->popover_hooks_ready)
	{
		self->wgpu_overlay_failed = TRUE;
		return FALSE;
	}
#endif

	const guint32 backend = desmume_emu_get_presentation_backend();
	if (self->wgpu_overlay &&
	    ((backend != self->wgpu_backend) ||
	     (x11 != self->wgpu_overlay_x11) ||
	     (native_display != self->wgpu_native_display) ||
	     (parent_surface != self->wgpu_parent_surface) ||
	     (parent_window != self->wgpu_parent_window)))
	{
		end_native_overlay(self, FALSE, FALSE);
	}

	if (!self->wgpu_overlay)
	{
		gboolean started = FALSE;
#if defined(HAVE_GTK4_WAYLAND)
		if (wayland)
		{
			started = begin_wayland_overlay(self);
		}
#endif
#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
		if (x11)
		{
			started = begin_x11_overlay(self);
		}
#endif
		if (!started)
		{
			desmume_emu_set_native_gpu_filter_presenter(FALSE);
			self->wgpu_overlay_failed = TRUE;
			g_printerr("GTK4: native WebGPU overlay unavailable; using GSK presentation\n");
			return FALSE;
		}
	}

	int x = 0;
	int y = 0;
	if (!get_overlay_position(self, &x, &y))
	{
		end_native_overlay(self, TRUE, TRUE);
		g_printerr("GTK4: could not locate native overlay; using GSK presentation\n");
		return FALSE;
	}

	/* Integer buffer scale; a fractional output is rounded up and the
	 * compositor downsamples the supersampled buffer (display_scale_factor). */
	*scale = display_scale_factor(widget);
	self->wgpu_display->setClientSize(width * *scale, height * *scale, *scale);
	self->wgpu_display->setClientPosition(
		x11 ? x * *scale : x, x11 ? y * *scale : y);
	if (wayland && ((x != self->wgpu_overlay_x) || (y != self->wgpu_overlay_y)))
	{
		self->wgpu_overlay_x = x;
		self->wgpu_overlay_y = y;
#if defined(HAVE_GTK4_WAYLAND) && GTK_CHECK_VERSION(4, 18, 0)
		gdk_wayland_surface_force_next_commit(surface);
#endif
		gtk_widget_queue_draw(widget);
		gdk_surface_queue_render(surface);
	}
#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
	if (x11)
	{
		self->wgpu_display->setVisible(self->mapped_popovers == 0);
	}
#endif

	const WGPUPresentLayoutInput input =
		layout_input(self, width, height);
	WGPUPresentLayoutCompute(input, metrics);
	return self->wgpu_overlay_ready;
}

#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
static gboolean
popover_map_hook(GSignalInvocationHint *, guint n_values,
                 const GValue *values, gpointer user_data)
{
	if (n_values == 0)
	{
		return TRUE;
	}

	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	GtkWidget *widget = GTK_WIDGET(g_value_get_object(&values[0]));
	if (!GTK_IS_POPOVER(widget) ||
	    (gtk_widget_get_root(widget) != gtk_widget_get_root(GTK_WIDGET(self))))
	{
		return TRUE;
	}

	if (self->mapped_popovers < G_MAXUINT)
	{
		self->mapped_popovers++;
	}
	if (self->wgpu_overlay && self->wgpu_overlay_x11)
	{
		self->wgpu_display->setVisible(FALSE);
	}
	return TRUE;
}

static gboolean
popover_unmap_hook(GSignalInvocationHint *, guint n_values,
                   const GValue *values, gpointer user_data)
{
	if (n_values == 0)
	{
		return TRUE;
	}

	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	GtkWidget *widget = GTK_WIDGET(g_value_get_object(&values[0]));
	if (!GTK_IS_POPOVER(widget) ||
	    (gtk_widget_get_root(widget) != gtk_widget_get_root(GTK_WIDGET(self))))
	{
		return TRUE;
	}

	if (self->mapped_popovers > 0)
	{
		self->mapped_popovers--;
	}
	if (self->wgpu_overlay && self->wgpu_overlay_x11)
	{
		self->wgpu_display->setVisible(self->mapped_popovers == 0);
	}
	return TRUE;
}
#endif

static void
on_display_map(GtkWidget *widget, gpointer user_data)
{
	(void)user_data;
	DesmumeDisplay *self = DESMUME_DISPLAY(widget);
	self->wgpu_overlay_failed = FALSE;

	WGPUPresentLayoutMetrics metrics;
	int scale = 1;
	update_native_overlay(self, gtk_widget_get_width(widget),
	                      gtk_widget_get_height(widget), &metrics, &scale);
}

static void
on_display_unmap(GtkWidget *widget, gpointer user_data)
{
	(void)user_data;
	DesmumeDisplay *self = DESMUME_DISPLAY(widget);
	/* The native parent surface is unmapped together with the widget. Keep the
	 * WGPU device alive across temporary unmaps; destroy it on surface change
	 * or widget disposal instead of during GTK renderer teardown. */
	self->wgpu_overlay_failed = FALSE;
}
#endif

void
desmume_display_push_frame(DesmumeDisplay *self, GBytes *frame,
                           int width, int height)
{
	g_return_if_fail(DESMUME_IS_DISPLAY(self));
	g_return_if_fail(frame != NULL);
	g_return_if_fail(width > 0 && height >= 2 && (height % 2) == 0);
	g_return_if_fail(g_bytes_get_size(frame) >= (gsize)width * height * 4);
	self->frame_w = width;
	self->frame_h = height / 2;

	/* §6.2: an unmapped window needs no texture upload or redraw; emulation
	 * continues independently of presentation.  An unfocused toplevel is
	 * throttled to ~10 fps by should_present().  We still own `frame` on the
	 * early path and must release it so its buffer returns to the pool. */
	if (!gtk_widget_get_mapped(GTK_WIDGET(self)) || !should_present(self))
	{
		g_bytes_unref(frame);
		return;
	}

#if defined(DESMUME_GTK4_WGPU_NATIVE)
	if (self->wgpu_display != NULL)
	{
		WGPUPresentLayoutMetrics metrics;
		int scale = 1;
		if (update_native_overlay(self, gtk_widget_get_width(GTK_WIDGET(self)),
		                          gtk_widget_get_height(GTK_WIDGET(self)),
		                          &metrics, &scale))
		{
			const int screen_h = height / 2;
			WGPUPresentRect src_rects[2] =
			{
				{ 0, 0, width, screen_h },
				{ 0, screen_h, width, height }
			};
			WGPUPresentRect dst_rects[2];
			const gboolean swap_order =
				(metrics.rotation == 90) || (metrics.rotation == 180);
			gboolean rects_valid = TRUE;

			for (int i = 0; i < 2; ++i)
			{
				const gboolean bottom = swap_order ? (i == 0) : (i == 1);
				WGPUPresentLayoutRect rect;
				if (!WGPUPresentLayoutScreenRect(
				        layout_input(self, width, screen_h), metrics, bottom, &rect))
				{
					dst_rects[i] = { 0, 0, 0, 0 };
					continue;
				}
				if (!transform_layout_rect(&metrics, &rect,
				                           gtk_widget_get_width(GTK_WIDGET(self)),
				                           gtk_widget_get_height(GTK_WIDGET(self)),
				                           scale, &dst_rects[i]))
				{
					rects_valid = FALSE;
				}
			}

			WGPUPresentLayoutRect local_gap =
			{
				metrics.hybrid ? frame_width(self) * metrics.hs : 0.0,
				frame_height(self),
				frame_width(self),
				metrics.gap
			};
			WGPUPresentRect gap_rect;
			const gboolean has_gap = (metrics.gap > 0.0) &&
				transform_layout_rect(&metrics, &local_gap,
				                     gtk_widget_get_width(GTK_WIDGET(self)),
				                     gtk_widget_get_height(GTK_WIDGET(self)),
				                     scale, &gap_rect);

			self->wgpu_display->setUpscaler(desmume_emu_get_gpu_filter());
			const guchar *pixels = (const guchar *)g_bytes_get_data(frame, NULL);
			const gboolean profile_present = desmume_emu_profile_enabled();
			const gint64 present_start =
				profile_present ? g_get_monotonic_time() : 0;
			const gboolean presented = rects_valid &&
				self->wgpu_display->present(
					(const u32 *)pixels, width, height, src_rects, dst_rects,
					has_gap ? &gap_rect : NULL, metrics.rotation,
					0x004D4D4D);

			if (presented)
			{
				if (profile_present)
				{
					desmume_emu_profile_native_present(
						g_get_monotonic_time() - present_start);
				}
				g_bytes_unref(frame);
				return;
			}

			end_native_overlay(self, TRUE, TRUE);
			g_printerr("GTK4: native WebGPU frame presentation failed; using GSK presentation\n");
		}
	}
#endif

	/* §6.3: time the upload path (two zero-copy GBytes views and two
	 * GdkMemoryTextures) on presented frames only.  The color conversion and
	 * pooling happen in the emulation layer and are timed there. */
	const gint64 upload_start = sTiming.enabled ? g_get_monotonic_time() : 0;

	const int screen_h = height / 2;
	const gsize stride = (gsize)width * 4;
	const gsize screen_bytes = stride * (gsize)screen_h;

	/* Both screen textures are zero-copy views over the pooled frame. The
	 * child GBytes hold a ref to `frame`, and each GdkMemoryTexture holds a
	 * ref to its child, so the buffers stay alive until GSK is done with
	 * them. The converters already wrote alpha=0xFF, matching
	 * GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, so no alpha fixup is needed. */
	GBytes *top_bytes = g_bytes_new_from_bytes(frame, 0, screen_bytes);
	GBytes *bottom_bytes = g_bytes_new_from_bytes(frame, screen_bytes, screen_bytes);

	GdkTexture *top = gdk_memory_texture_new(width, screen_h,
	                                         GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
	                                         top_bytes, stride);
	GdkTexture *bottom = gdk_memory_texture_new(width, screen_h,
	                                            GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
	                                            bottom_bytes, stride);

	g_bytes_unref(top_bytes);
	g_bytes_unref(bottom_bytes);
	g_bytes_unref(frame);

	g_clear_object(&self->tex_top);
	g_clear_object(&self->tex_bottom);
	self->tex_top = top;
	self->tex_bottom = bottom;
	self->frame_w = width;
	self->frame_h = screen_h;

	gtk_widget_queue_draw(GTK_WIDGET(self));

	if (sTiming.enabled)
	{
		timing_add(&sTiming.upload, g_get_monotonic_time() - upload_start);
		timing_flush_if_due();
	}
}

#define DEFINE_SETTER(name, type, field)                                     \
	void desmume_display_set_##name(DesmumeDisplay *self, type value)         \
	{                                                                        \
		g_return_if_fail(DESMUME_IS_DISPLAY(self));                           \
		self->field = value;                                                 \
		gtk_widget_queue_resize(GTK_WIDGET(self));                           \
	}

DEFINE_SETTER(layout, DesmumeLayout, layout)
DEFINE_SETTER(rotation, int, rotation)
DEFINE_SETTER(gap, int, gap)
DEFINE_SETTER(swap, gboolean, swap)
DEFINE_SETTER(hybrid_scale, double, hybrid_scale)

#undef DEFINE_SETTER

/* GTK3 re-draws with a different cairo filter without redoing the layout, and
 * so does this: only the sampling of the two textures changes. */
void
desmume_display_set_secondary_filter(DesmumeDisplay *self, int cairo_filter)
{
	g_return_if_fail(DESMUME_IS_DISPLAY(self));

	self->secondary_filter = cairo_filter;
	self->scaled_filter = scaling_filter_for_cairo(cairo_filter);

	gtk_widget_queue_draw(GTK_WIDGET(self));
}

void
desmume_display_set_gpu_filter_active(DesmumeDisplay *self, gboolean active)
{
	g_return_if_fail(DESMUME_IS_DISPLAY(self));

	active = (active != FALSE);

	if (self->gpu_filter_active == active)
	{
		return;
	}

	self->gpu_filter_active = active;
	gtk_widget_queue_draw(GTK_WIDGET(self));
}

/* The size one screen is drawn at, in device pixels.  This is the number the
 * WebGPU filter chain has to aim at: GTK3 hands its presenter the drawing
 * area's own device-pixel rectangles, so its chain runs at the on-screen
 * resolution and its output goes out 1:1.  Here the frame is sampled by GSK,
 * so a chain that stops at the frame size only upscales a 256x192 result --
 * at which point the filters have nothing to work with. */
gboolean
desmume_display_get_target_size(DesmumeDisplay *self, int *width, int *height)
{
	g_return_val_if_fail(DESMUME_IS_DISPLAY(self), FALSE);
	g_return_val_if_fail(width != NULL && height != NULL, FALSE);

	GtkWidget *widget = GTK_WIDGET(self);
	const int widget_w = gtk_widget_get_width(widget);
	const int widget_h = gtk_widget_get_height(widget);

	if ((self->tex_top == NULL) || (widget_w <= 0) || (widget_h <= 0))
	{
		return FALSE;
	}

	Geometry g;
	compute_geometry(self, widget_w, widget_h, &g);

	/* Widget sizes are logical pixels; the frame lands on the surface, whose
	 * buffers are device pixels. A fractional output uses the rounded-up
	 * integer scale, matching the native overlay's buffer. */
	const int scale_factor = display_scale_factor(widget);
	const double device_scale = (scale_factor > 0) ? (double)scale_factor : 1.0;

	double best_w = 0.0;
	double best_h = 0.0;

	for (int i = 0; i < 2; i++)
	{
		double x, y, w, h;

		if (!screen_rect(self, &g, (i == 1) ? TRUE : FALSE, &x, &y, &w, &h))
		{
			continue;
		}

		/* Both screens share one frame buffer, so the bigger of the two is
		 * what the buffer has to hold; GSK scales the other back down. */
		w *= g.scale * device_scale;
		h *= g.scale * device_scale;

		if (w > best_w) { best_w = w; }
		if (h > best_h) { best_h = h; }
	}

	if ((best_w < 1.0) || (best_h < 1.0))
	{
		return FALSE;
	}

	*width = (int)(best_w + 0.5);
	*height = (int)(best_h + 0.5);

	return TRUE;
}

/* ----------------------------------------------------------------- mapping */

gboolean
desmume_display_map_screen(DesmumeDisplay *self, double x, double y,
                           gboolean bottom, double *out_x, double *out_y)
{
	g_return_val_if_fail(DESMUME_IS_DISPLAY(self), FALSE);
	g_return_val_if_fail(out_x != NULL && out_y != NULL, FALSE);

	GtkWidget *widget = GTK_WIDGET(self);
	Geometry g;
	compute_geometry(self, gtk_widget_get_width(widget),
	                 gtk_widget_get_height(widget), &g);

	cairo_matrix_t transform, inverse;
	compute_transform_matrix(&g, gtk_widget_get_width(widget),
	                         gtk_widget_get_height(widget), &transform);
	inverse = transform;
	if (cairo_matrix_invert(&inverse) != CAIRO_STATUS_SUCCESS)
	{
		return FALSE;
	}

	cairo_matrix_transform_point(&inverse, &x, &y);

	double rx, ry, rw, rh;
	if (!screen_rect(self, &g, bottom, &rx, &ry, &rw, &rh))
	{
		return FALSE;
	}
	(void)rw;
	(void)rh;

	if ((g.hs > 0.0) && (bottom == (gboolean)self->swap))
	{
		/* The big screen has its own scale and, in hybrid-vertical mode,
		 * an extra translate -- gtk/main.cpp:2428. */
		const double offset = (self->layout == DESMUME_LAYOUT_HYBRID_VERTICAL)
		                    ? frame_height(self) * (2.0 - g.hs) + g.gap : 0.0;
		x = (x - rx) / g.hs;
		y = (y - ry - offset) / g.hs;
	}
	else
	{
		x -= rx;
		y -= ry;
	}

	const double w = frame_width(self);
	const double h = frame_height(self);
	if ((x < 0.0) || (y < 0.0) || (x >= w) || (y >= h))
	{
		return FALSE;
	}

	*out_x = CLAMP(x * DESMUME_NDS_W / w, 0.0, DESMUME_NDS_W - 1.0);
	*out_y = CLAMP(y * DESMUME_NDS_H / h, 0.0, DESMUME_NDS_H - 1.0);
	return TRUE;
}

gboolean
desmume_display_map_touch(DesmumeDisplay *self, double x, double y,
                          double *out_x, double *out_y)
{
	return desmume_display_map_screen(self, x, y, TRUE, out_x, out_y);
}

/* --------------------------------------------------------------- controllers */

static gboolean
emit_touch(DesmumeDisplay *self, guint signal, double x, double y)
{
	double nx, ny;
	if (desmume_display_map_touch(self, x, y, &nx, &ny))
	{
		g_signal_emit(self, display_signals[signal], 0, nx, ny);
		return TRUE;
	}
	return FALSE;
}

static void
on_click_pressed(GtkGestureClick *gesture, int n_press,
                 double x, double y, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	(void)gesture;
	(void)n_press;

	/* A stylus also produces a click gesture; the stylus handler owns the
	 * touch while it is down. */
	if (self->stylus_active)
	{
		return;
	}

	gtk_widget_grab_focus(GTK_WIDGET(self));
	self->touch_active = emit_touch(self, SIG_TOUCH_PRESS, x, y);
}

static void
on_click_released(GtkGestureClick *gesture, int n_press,
                  double x, double y, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	(void)gesture;
	(void)n_press;
	(void)x;
	(void)y;

	if (self->stylus_active || !self->touch_active)
	{
		return;
	}

	self->touch_active = FALSE;
	g_signal_emit(self, display_signals[SIG_TOUCH_RELEASE], 0);
}

static void
on_motion(GtkEventControllerMotion *controller,
          double x, double y, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	(void)controller;

	/* Hovering must not touch the screen: only drag the stylus while the
	 * primary button (or a pen, via the stylus gesture) is down. */
	if (self->stylus_active || !self->touch_active)
	{
		return;
	}

	emit_touch(self, SIG_TOUCH_MOVE, x, y);
}

static gboolean
get_stylus_point(GtkGestureStylus *stylus, double *x, double *y)
{
	/* get_coordinates() is gone from the current GTK4 API; the axis
	 * accessors work on every 4.10+ release. */
	return gtk_gesture_stylus_get_axis(stylus, GDK_AXIS_X, x) &&
	       gtk_gesture_stylus_get_axis(stylus, GDK_AXIS_Y, y);
}

static void
on_stylus_down(GtkGestureStylus *stylus, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	double x, y;

	self->stylus_active = TRUE;
	/* The pen owns the touch until it lifts, so a pending mouse press must
	 * not keep motion active afterwards. */
	self->touch_active = FALSE;
	gtk_widget_grab_focus(GTK_WIDGET(self));
	if (get_stylus_point(stylus, &x, &y))
	{
		emit_touch(self, SIG_TOUCH_PRESS, x, y);
	}
}

static void
on_stylus_motion(GtkGestureStylus *stylus, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	double x, y;

	if (get_stylus_point(stylus, &x, &y))
	{
		emit_touch(self, SIG_TOUCH_MOVE, x, y);
	}
}

static void
on_stylus_up(GtkGestureStylus *stylus, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	(void)stylus;

	self->stylus_active = FALSE;
	g_signal_emit(self, display_signals[SIG_TOUCH_RELEASE], 0);
}

static gboolean
on_key_pressed(GtkEventControllerKey *controller, guint keyval,
               guint keycode, GdkModifierType state, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	(void)controller;
	(void)keycode;

	self->key_handled = FALSE;
	g_signal_emit(self, display_signals[SIG_KEY_EVENT], 0, keyval, TRUE,
	              (guint)state);
	if (self->key_handled)
	{
		/* A bound game or turbo key owns the press; a modified key was not
		 * consumed by the bridge, so accelerators still work. */
		return TRUE;
	}
	if (keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab)
		return TRUE;
	return FALSE; /* let accelerators (F11, Ctrl+O, ...) still work */
}

static gboolean
on_key_released(GtkEventControllerKey *controller, guint keyval,
                guint keycode, GdkModifierType state, gpointer user_data)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(user_data);
	(void)controller;
	(void)keycode;

	self->key_handled = FALSE;
	g_signal_emit(self, display_signals[SIG_KEY_EVENT], 0, keyval, FALSE,
	              (guint)state);
	return self->key_handled;
}

/* ------------------------------------------------------------------ GObject */

static void
desmume_display_dispose(GObject *object)
{
	DesmumeDisplay *self = DESMUME_DISPLAY(object);

#if defined(DESMUME_GTK4_WGPU_NATIVE)
#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
	if (self->popover_map_hook != 0)
	{
		g_signal_remove_emission_hook(self->popover_map_signal, self->popover_map_hook);
		self->popover_map_hook = 0;
	}
	if (self->popover_unmap_hook != 0)
	{
		g_signal_remove_emission_hook(self->popover_unmap_signal, self->popover_unmap_hook);
		self->popover_unmap_hook = 0;
	}
#endif
	end_native_overlay(self, FALSE, FALSE);
#endif
	delete self->wgpu_display;
	self->wgpu_display = NULL;
	g_clear_object(&self->tex_top);
	g_clear_object(&self->tex_bottom);

	G_OBJECT_CLASS(desmume_display_parent_class)->dispose(object);
}

static void
desmume_display_class_init(DesmumeDisplayClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	if (timing_init())
	{
		g_printerr("[gtk4-timing] enabled (DESMUME_GTK4_TIMING=1), "
		           "reporting every %d presented frames\n", TIMING_WINDOW);
	}

	object_class->dispose = desmume_display_dispose;
	widget_class->snapshot = desmume_display_snapshot;
	widget_class->measure = desmume_display_measure;

	display_signals[SIG_TOUCH_PRESS] = g_signal_new(
		"touch-press", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_DOUBLE, G_TYPE_DOUBLE);
	display_signals[SIG_TOUCH_RELEASE] = g_signal_new(
		"touch-release", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 0);
	display_signals[SIG_TOUCH_MOVE] = g_signal_new(
		"touch-move", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_DOUBLE, G_TYPE_DOUBLE);
	display_signals[SIG_KEY_EVENT] = g_signal_new(
		"key-event", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_UINT, G_TYPE_BOOLEAN,
		G_TYPE_UINT);
}

void
desmume_display_set_key_handled(DesmumeDisplay *self, gboolean handled)
{
	g_return_if_fail(DESMUME_IS_DISPLAY(self));
	self->key_handled = handled;
}

static void
desmume_display_init(DesmumeDisplay *self)
{
#if defined(DESMUME_GTK4_WGPU_NATIVE)
	self->wgpu_display = new WGPULinuxDisplay();
#else
	self->wgpu_display = NULL;
#endif
	self->wgpu_overlay = FALSE;
	self->wgpu_overlay_x11 = FALSE;
	self->wgpu_overlay_failed = FALSE;
	self->wgpu_overlay_ready = FALSE;
	self->wgpu_wait_clock = NULL;
	self->wgpu_wait_handler = 0;
	self->wgpu_backend = 0;
	self->wgpu_native_display = NULL;
	self->wgpu_parent_surface = NULL;
	self->wgpu_parent_window = 0;
	self->wgpu_overlay_x = 0;
	self->wgpu_overlay_y = 0;
	self->layout = DESMUME_LAYOUT_VERTICAL;
	self->hybrid_scale = -1.0; /* auto, matching GTK3's draw_params */
	/* GTK3 defaults to CAIRO_FILTER_NEAREST (config default is 3 as well). */
	self->secondary_filter = CAIRO_FILTER_NEAREST;
	self->scaled_filter = scaling_filter_for_cairo(self->secondary_filter);
	self->gpu_filter_active = FALSE;

#if defined(DESMUME_GTK4_WGPU_NATIVE)
	g_signal_connect(self, "map", G_CALLBACK(on_display_map), NULL);
	g_signal_connect(self, "unmap", G_CALLBACK(on_display_unmap), NULL);
#endif
#if defined(HAVE_GTK4_X11) && defined(HAVE_XSHAPE) && defined(ENABLE_WGPU)
	self->popover_map_signal = g_signal_lookup("map", GTK_TYPE_WIDGET);
	self->popover_unmap_signal = g_signal_lookup("unmap", GTK_TYPE_WIDGET);
	if ((self->popover_map_signal != 0) && (self->popover_unmap_signal != 0))
	{
		self->popover_map_hook = g_signal_add_emission_hook(
			self->popover_map_signal, 0, popover_map_hook, self, NULL);
		self->popover_unmap_hook = g_signal_add_emission_hook(
			self->popover_unmap_signal, 0, popover_unmap_hook, self, NULL);
	}
	self->popover_hooks_ready = (self->popover_map_hook != 0) &&
	                            (self->popover_unmap_hook != 0);
	if (!self->popover_hooks_ready)
	{
		if (self->popover_map_hook != 0)
		{
			g_signal_remove_emission_hook(self->popover_map_signal,
			                              self->popover_map_hook);
			self->popover_map_hook = 0;
		}
		if (self->popover_unmap_hook != 0)
		{
			g_signal_remove_emission_hook(self->popover_unmap_signal,
			                              self->popover_unmap_hook);
			self->popover_unmap_hook = 0;
		}
		g_printerr("GTK4: could not monitor popovers; X11 WebGPU overlay disabled\n");
	}
#endif

	gtk_widget_set_focusable(GTK_WIDGET(self), TRUE);
	gtk_widget_add_css_class(GTK_WIDGET(self), "desmume-display");

	GtkGesture *click = gtk_gesture_click_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
	g_signal_connect(click, "pressed", G_CALLBACK(on_click_pressed), self);
	g_signal_connect(click, "released", G_CALLBACK(on_click_released), self);
	gtk_widget_add_controller(GTK_WIDGET(self), GTK_EVENT_CONTROLLER(click));

	GtkEventController *motion = gtk_event_controller_motion_new();
	g_signal_connect(motion, "motion", G_CALLBACK(on_motion), self);
	gtk_widget_add_controller(GTK_WIDGET(self), motion);

	GtkGesture *stylus = gtk_gesture_stylus_new();
	gtk_gesture_stylus_set_stylus_only(GTK_GESTURE_STYLUS(stylus), TRUE);
	g_signal_connect(stylus, "down", G_CALLBACK(on_stylus_down), self);
	g_signal_connect(stylus, "motion", G_CALLBACK(on_stylus_motion), self);
	g_signal_connect(stylus, "up", G_CALLBACK(on_stylus_up), self);
	gtk_widget_add_controller(GTK_WIDGET(self), GTK_EVENT_CONTROLLER(stylus));

	GtkEventController *key = gtk_event_controller_key_new();
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_key_pressed), self);
	g_signal_connect(key, "key-released", G_CALLBACK(on_key_released), self);
	gtk_widget_add_controller(GTK_WIDGET(self), key);
}
