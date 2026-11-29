/*
	emulation.cpp - core bridge for the DeSmuME GTK4 frontend

	This file owns the globals the shared core expects from its host
	(execute/click, the sound and 3D backend lists), the minimal core
	initialisation sequence, and the one-frame pipeline that feeds
	DesmumeDisplay.  Keeping this separate from main.cpp means the GTK layer
	never has to include the emulator's C++ headers.

	The frame path converts GPU->GetDisplayInfo().masterCustomBuffer straight
	into a pooled opaque BGRA8888 buffer (the Opaque converters already set
	alpha=0xFF) and hands the GBytes to the display, which builds zero-copy
	GdkMemoryTextures from it.  No filter memcpy and no per-pixel alpha fixup:
	per-frame pixel work matches GTK3's DidFrameEnd path with fewer copies.
*/

#include "emulation.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "NDSSystem.h"
#include "GPU.h"
#include "MMU.h"
#include "registers.h"
#include "SPU.h"
#include "render3D.h"
#include "rasterize.h"
#include "WGPURender.h"
/* OGLRender.h #errors unless an OpenGL variant is selected, so only include
 * it when the build actually has one -- exactly as GTK3's main.cpp does. */
#if defined(ENABLE_OPENGL_STANDARD) || defined(ENABLE_OPENGL_ES)
#if defined(ENABLE_OPENGL_ES)
#include "OGLRender_ES3.h"
#else
#include "OGLRender_3_2.h"
#endif
#endif
#include "saves.h"
#include "cheatSystem.h"
#include "movie.h"
#include "Database.h"
#include "mc.h"
#include "emufile.h"
#include "utils/advanscene.h"
#include "utils/datetime.h"
#include "utils/xstring.h"
#include "path.h"
#include "wifi.h"
#include "slot1.h"
#include "slot2.h"
#ifdef HAVE_JIT
#include "arm_jit.h"
#endif
#include "driver.h"
#include "../shared/sndsdl.h"
#include "../shared/ctrlssdl.h"
#include "../shared/avout_x264.h"
#include "../shared/avout_flac.h"
#ifdef HAVE_FFMPEG_RECORD
#include "../shared/avout_ffmpeg.h"
#endif
#include "../shared/desmume_config.h"
#include "../../shared/ram_debug_core.h"
#include "filter/videofilter.h"
#include "utils/colorspacehandler/colorspacehandler.h"

/* P7a: WebGPU off-screen GPU filters. wgpu_present.cpp is compiled into
 * libdesmume for every POSIX build; without -Dwgpu=true its methods are stubs
 * and beginOffscreen() simply returns false, so the plain frame path remains. */
#include "../../shared/wgpu_present.h"
#include "../shared/wgpu_upscaler_linux.h"

#include <string>
#include <vector>

/* mic_sdl.cpp is linked into libdesmume, but mic.h predates the sample modes,
 * so the sample loader is not declared there.  GTK3 declares it the same way. */
BOOL Mic_ApplySettings(const char *sampleFile);

/* ------------------------------------------------ host globals used by core */

volatile bool execute = false;
BOOL click = FALSE;

/* SDL output is selected after NDS_Init(); the dummy core stays first so the
 * core's own SPU_Init(SNDCORE_DUMMY) keeps working. */
SoundInterface_struct *SNDCoreList[] =
{
	&SNDDummy,
	&SNDSDL,
	NULL
};

/* -------------------------------------------------- 3D renderer list (P7c)
 *
 * Mirrors GTK3's Build3DRendererList(): the two fixed cores first, then one
 * entry per hardware backend wgpu-native reports, then the optional OpenGL
 * cores.  A RendererID is the index into this array, exactly as on GTK3, so
 * appending backends keeps Null=0 / SoftRasterizer=1 stable and old configs
 * keep working.  The list is built lazily because the config dialog can ask
 * for it before desmume_emu_init() has run. */
#define GPU3D_MAX_COUNT 16

/* This must stay a global symbol: render3D.h declares it extern and the core
 * (GPUSubsystem::Change3DRendererByID) indexes it directly by RendererID. */
GPU3DInterface *core3DList[GPU3D_MAX_COUNT] = { NULL };

static void
build_3d_renderer_list(void)
{
	if (core3DList[0] != NULL)
	{
		return; /* idempotent */
	}

	int count = 0;
	core3DList[count++] = &gpu3DNull;
	core3DList[count++] = &gpu3DRasterize;

#if defined(ENABLE_OPENGL_ES)
	core3DList[count++] = &gpu3Dgl_ES_3_0;
#elif defined(ENABLE_OPENGL_STANDARD)
	core3DList[count++] = &gpu3Dgl;
	core3DList[count++] = &gpu3DglOld;
	core3DList[count++] = &gpu3Dgl_3_2;
#endif

#if defined(ENABLE_WGPU)
	WGPURender_InitBackendList();
	const size_t backendCount = WGPURender_GetBackendCount();

	for (size_t i = 0; (i < backendCount) && (count < GPU3D_MAX_COUNT - 2); i++)
	{
		GPU3DInterface *backend = WGPURender_GetBackendInterface(i);
		if (backend != NULL)
		{
			core3DList[count++] = backend;
		}
	}

	/* No usable adapter: still offer the generic entry so a config that
	 * already selected WebGPU keeps working and the user can try it. */
	if (backendCount == 0)
	{
		core3DList[count++] = &gpu3DWGPU;
	}
#endif
	/* Without ENABLE_WGPU, gpu3DWGPU is a stub with a NULL init callback, so
	 * GTK3 does not list it either.  Only Null/SoftRasterizer (and OpenGL, if
	 * built) are offered. */

	core3DList[count] = NULL;
}

/* ------------------------------------------------------------------- state */

static gboolean sInitialized = FALSE;
static gboolean sHasROM = FALSE;
static gboolean sRunning = FALSE;
static char *sRomName = NULL;
static gboolean sStateExists[NB_STATES] = { FALSE };

static DesmumeFrameSink sFrameSink = NULL;
static gpointer sFrameSinkData = NULL;

/* Optional display hook: how large one screen is drawn, in device pixels. */
static DesmumeScreenSizeFunc sScreenSizeFunc = NULL;
static gpointer sScreenSizeData = NULL;

/* Audio settings mirrored from the GTK config (Audio/Enabled, Volume, ...).
 * Defaults match config_opts.h; the values are applied in desmume_emu_init()
 * once the core has been initialised. */
static gboolean sAudioEnabled = TRUE;
static int sAudioVolume = 128;
static int sAudioSync = 0;
static int sAudioInterpolation = 1;

/* Emulation / graphics settings mirrored from the config dialog.  Defaults
 * match config_opts.h; desmume_emu_init() applies them after NDS_Init(). */
static gboolean sJitEnabled = FALSE;
static int sJitBlockSize = 100;

static int sRendererId = RENDERID_SOFTRASTERIZER;
static int sTextureUpscale = 1;
static gboolean sTextureDeposterize = FALSE;
static gboolean sTextureSmoothing = FALSE;
static gboolean sHighColorInterpolation = TRUE;
static int sMultisampleSize = 0;

/* Output depth of the 3D renderer (15/18/24 bits).  The GPU hands its frames
 * over in this format, so the conversion below has to know about it. */
static int sColorDepth = 18;

/* Addon and Wi-Fi selections.  Applying them needs the core (the slot change
 * raises a card-eject IRQ, the Wi-Fi handler is created by NDS_Init()), so
 * before desmume_emu_init() they are only remembered and desmume_emu_init()
 * applies them right after NDS_Init(). */
static int sSlot1Id = 0xFE;
static std::string sSlot1FatDir;
static gboolean sSlot1FatSameAsRom = FALSE;
static std::string sSlot1DebugDir;

static int sSlot2Id = 0xFE;
static int sSlot2CFlashMode = ADDON_CFLASH_MODE_RomPath;
static std::string sSlot2CFlashPath;
static std::string sSlot2GbaRom;

static gboolean sWifiEnabled = FALSE;
static gboolean sWifiCompatibility = FALSE;
static int sWifiBridge = 0;
static std::vector<std::string> sWifiDevices;

static int sMicMode = MicMode_InternalNoise;
static std::string sMicSampleFile;

/* ------------------------------------------------------- zero-copy frame pool
 * The core's custom buffer is converted straight into a pooled BGRA8888
 * buffer, which is handed to the display as a refcounted GBytes. GDK wraps
 * those bytes in GdkMemoryTexture without copying; GSK keeps its own refs
 * until rendering is done. This removes the two extra full-frame copies the
 * original path paid per frame (VideoFilter::RunFilter's memcpy and the
 * widget's wrap_frame memcpy + per-pixel alpha fixup): the Opaque converters
 * already write alpha=0xFF, so no fixup is needed. */
/* Buffers are bucketed by byte size so the plain (native-size) path and the
 * GPU-filter (upscaled-size) path never allocate on each other's behalf. */
typedef struct
{
	gatomicrefcount ref_count;
	GMutex lock;
	GHashTable *buckets; /* gsize (via GSIZE_TO_POINTER) -> GQueue of guchar* */
} FramePool;

typedef struct
{
	FramePool *pool;
	guchar *data;
	gsize size;
} BufferRef;

static FramePool *sFramePool = NULL;

static void
free_buffer_queue(gpointer data)
{
	GQueue *queue = (GQueue *)data;
	guchar *buffer;
	while ((buffer = (guchar *)g_queue_pop_head(queue)) != NULL)
	{
		g_free(buffer);
	}
	g_queue_free(queue);
}

static FramePool *
frame_pool_new(void)
{
	FramePool *pool = g_new0(FramePool, 1);
	g_atomic_ref_count_init(&pool->ref_count);
	g_mutex_init(&pool->lock);
	pool->buckets = g_hash_table_new_full(g_direct_hash, g_direct_equal,
	                                      NULL, free_buffer_queue);
	return pool;
}

static void
frame_pool_unref(FramePool *pool)
{
	if (g_atomic_ref_count_dec(&pool->ref_count))
	{
		g_hash_table_destroy(pool->buckets);
		g_mutex_clear(&pool->lock);
		g_free(pool);
	}
}

static void
release_buffer(gpointer user_data)
{
	BufferRef *ref = (BufferRef *)user_data;
	FramePool *pool = ref->pool;

	g_mutex_lock(&pool->lock);
	GQueue *queue = (GQueue *)g_hash_table_lookup(
		pool->buckets, GSIZE_TO_POINTER(ref->size));
	if (queue == NULL)
	{
		queue = g_queue_new();
		g_hash_table_insert(pool->buckets, GSIZE_TO_POINTER(ref->size), queue);
	}
	g_queue_push_head(queue, ref->data);
	g_mutex_unlock(&pool->lock);

	frame_pool_unref(pool);
	g_free(ref);
}

/* Acquire a writable frame buffer of `size` bytes. Returns a GBytes owning
 * the buffer; callers write into g_bytes_get_data() cast to non-const before
 * the GBytes is published, then transfer ownership. */
static GBytes *
frame_pool_acquire(gsize size, guchar **out_data)
{
	FramePool *pool = sFramePool;
	guchar *data = NULL;

	g_mutex_lock(&pool->lock);
	GQueue *queue = (GQueue *)g_hash_table_lookup(
		pool->buckets, GSIZE_TO_POINTER(size));
	if (queue != NULL)
	{
		data = (guchar *)g_queue_pop_head(queue);
	}
	g_mutex_unlock(&pool->lock);

	if (data == NULL)
	{
		data = (guchar *)g_malloc(size);
	}

	BufferRef *ref = g_new0(BufferRef, 1);
	ref->pool = pool;
	ref->data = data;
	ref->size = size;
	/* The frame keeps the pool alive past shutdown while GSK still holds it. */
	g_atomic_ref_count_inc(&pool->ref_count);

	*out_data = data;
	return g_bytes_new_with_free_func(data, size, release_buffer, ref);
}

/* P7a GPU filter state.  The present object renders the composited core frame
 * into an off-screen texture and reads the filtered result back into a pooled
 * frame buffer, which present_current_frame() forwards to the display. */
static WGPUPresent *sGpuFilterPresent = NULL;
static WGPUPresentShaderSource *sGpuShaderSource = NULL;
static int sGpuFilterUpscaler = 0;      /* WGPUPresentUpscaler_Off */
static float sGpuFilterScale = 1.0f;
static guint32 sGpuFilterBackend = 0;   /* WGPUInstanceBackend mask; 0 = auto */
static gboolean sGpuFilterWanted = FALSE;
static gboolean sGpuFilterReady = FALSE;
static gboolean sNativeGpuFilterPresenter = FALSE;

/* Whether WebGPU may be used to put the frame on screen at all.  This is the
 * "Screen presentation" setting: false means the user asked for the software
 * (GSK) path, so the native overlay must not start even though the build has
 * WebGPU.  Kept separate from sGpuFilterBackend because the stored mask 0
 * means "software" in the settings file but "let wgpu pick" to the API. */
static gboolean sPresentationEnabled = TRUE;

/* P7a: tear down the off-screen WebGPU filter pipeline.  Called on setting
 * changes, ROM unload and shutdown; safe to call repeatedly. */
static void
release_gpu_filter(void)
{
	delete sGpuFilterPresent;
	sGpuFilterPresent = NULL;
	/* sGpuShaderSource is a process-lifetime static from the GResource loader;
	 * never delete it here. */
	sGpuFilterReady = FALSE;
}

/* Defaults match GTK3's gtk_kb_cfg and shared/ctrlssdl.h: 0 A, 1 B,
 * 2 Select, 3 Start, 4 Right, 5 Left, 6 Up, 7 Down, 8 R, 9 L, 10 X,
 * 11 Y, 12 Debug, 13 Boost, 14 Lid.  The live tables (keyboard_cfg,
 * joypad_cfg and turbo_keys) belong to shared/ctrlssdl.cpp so the GTK3 and
 * GTK4 frontends read, write and interpret the same configuration. */
static const u32 kDefaultKeyboardCfg[NB_KEYS] =
{
	GDK_KEY_x, GDK_KEY_z, GDK_KEY_Shift_R, GDK_KEY_Return,
	GDK_KEY_Right, GDK_KEY_Left, GDK_KEY_Up, GDK_KEY_Down,
	GDK_KEY_w, GDK_KEY_q, GDK_KEY_s, GDK_KEY_a,
	GDK_KEY_p, GDK_KEY_o, GDK_KEY_BackSpace
};

static guint16 sKeys = 0;
static guint16 sTurboHeld = 0;
static gboolean sJoyCapture = FALSE;

/* Turbo keys are an extra binding per button; unlike GTK3's local helper this
 * has to live in the core bridge because the key latch is updated there. */
static u16
lookup_turbo_key(guint keyval)
{
	for (int i = 0; i < NB_KEYS; ++i)
	{
		if ((turbo_keys[i] != 0) && (turbo_keys[i] == keyval))
		{
			return (u16)KEYMASK_(i);
		}
	}
	return 0;
}

/* ------------------------------------------------------- frame pacing (P3d) */

/* GTK3 keeps these as globals in main.cpp and drives them from the config and
 * the KEY_BOOST latch.  The GTK4 front end keeps them in the core bridge so
 * the GTK layer only has to forward actions/keys. */
static gboolean sFpsLimiter = TRUE;       /* config.fpslimiter */
static gboolean sAutoFrameskip = TRUE;    /* config.autoframeskip */
static int sFrameskipMax = 0;             /* config.frameskip, 0..9 */
static gboolean sFastForward = FALSE;     /* the toggled "fast forward" action */
static gboolean sFastForwardHeld = FALSE;
static int sFrameMod3 = 0;                /* 17+17+16 ms => 60 fps over 3 frames */

/* Rolling FPS counter.  Counts every emulated core frame, including the ones
 * skipped for frameskip, matching GTK3's fps_FrameCount. */
static gint64 sFpsSecStart = 0;
static guint sFpsFrameCount = 0;
static guint sFpsValue = 0;

/* The tick source normally fires every ~16.7 ms already, so we only need the
 * monotonic clock to (a) measure a real one-second FPS window and (b) decide
 * how many skipped frames to run when a tick arrives late.  We deliberately
 * do not sleep inside the GTK callback: that would stall drawing and input. */
static gint64 sNextFrameTime = 0;

/* --------------------------------------------------------- internal cheats */

gboolean
desmume_emu_add_cheat(guint32 address, int sizeInBytes, guint32 value,
                      const char *description, char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = NULL;
	}
	if (!sHasROM || (cheats == NULL))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("Load a ROM before adding cheats.");
		}
		return FALSE;
	}
	if ((address < RAMDebugCore::kMainMemAddress) ||
	    (address >= (RAMDebugCore::kMainMemAddress + RAMDebugCore::kMainMemSize)))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup(
				"Internal cheats can only target main RAM (0x02000000 - 0x023FFFFF).");
		}
		return FALSE;
	}

	const int sizeInBytesClamped = (sizeInBytes <= 1) ? 1 : (sizeInBytes >= 4) ? 4 : 2;
	const u8 cheatSize = (u8)(sizeInBytesClamped - 1); /* CHEATS::add uses 0=1 byte */
	char *descriptionCopy = g_strdup((description != NULL) ? description : "");
	const bool added = cheats->add(cheatSize, address, value, descriptionCopy, true);
	g_free(descriptionCopy);
	if (!added)
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("The cheat could not be added.");
		}
		return FALSE;
	}

	/* Persist the list the same way the Cheat List window does on close. */
	cheats->save();
	return TRUE;
}

void
desmume_emu_set_cheats_disabled(gboolean disabled)
{
	CommonSettings.cheatsDisable = (disabled != FALSE);
}

gboolean
desmume_emu_get_cheats_disabled(void)
{
	return CommonSettings.cheatsDisable ? TRUE : FALSE;
}

/* ------------------------------------------------------- P7a GPU filter */

gboolean
desmume_emu_set_gpu_filter(int upscaler, float scale)
{
	if (!WGPUPresent::isUpscaler(upscaler))
	{
		upscaler = WGPUPresentUpscaler_Off;
	}
	if (!(scale >= 1.0f))
	{
		scale = 1.0f;
	}
	if (scale > 4.0f)
	{
		scale = 4.0f;
	}

	const gboolean was_ready = sGpuFilterReady;
	const int old_upscaler = sGpuFilterUpscaler;

	sGpuFilterWanted = (upscaler != WGPUPresentUpscaler_Off) ? TRUE : FALSE;
	sGpuFilterUpscaler = upscaler;
	sGpuFilterScale = scale;

	if (sNativeGpuFilterPresenter)
	{
		release_gpu_filter();
		return TRUE;
	}

	if (!sGpuFilterWanted)
	{
		release_gpu_filter();
		return TRUE;
	}

	/* A device/pipeline is only created once and reused; changing the filter
	 * or scale takes effect on the next presented frame. */
	if (sGpuFilterPresent == NULL)
	{
		sGpuFilterPresent = new WGPUPresent();
		if (sGpuShaderSource == NULL)
		{
			sGpuShaderSource = WGPUCreateLinuxUpscalerShaderSource();
		}
		if (sGpuShaderSource != NULL)
		{
			sGpuFilterPresent->setUpscalerShaderSource(sGpuShaderSource);
		}
		// The off-screen target is (re)allocated by presentOffscreen() to match
		// the frame size, so the begin dimensions here are just a seed.  Pin the
		// device to the backend chosen in the Screen presentation combo.
		if (!sGpuFilterPresent->beginOffscreen(256, 384, sGpuFilterBackend))
		{
			g_printerr("GTK4: WebGPU off-screen filter unavailable; "
			           "falling back to the plain frame path\n");
			release_gpu_filter();
			return FALSE;
		}
	}

	sGpuFilterPresent->setUpscaler(upscaler);
	sGpuFilterReady = TRUE;

	(void)was_ready;
	(void)old_upscaler;
	return TRUE;
}

void
desmume_emu_set_native_gpu_filter_presenter(gboolean active)
{
	active = (active != FALSE);
	if (sNativeGpuFilterPresenter == active)
	{
		return;
	}

	sNativeGpuFilterPresenter = active;
	if (active)
	{
		release_gpu_filter();
	}
	else if (sGpuFilterWanted)
	{
		desmume_emu_set_gpu_filter(sGpuFilterUpscaler, sGpuFilterScale);
	}
}

int
desmume_emu_get_gpu_filter(void)
{
	return sGpuFilterUpscaler;
}

float
desmume_emu_get_gpu_scale(void)
{
	return sGpuFilterScale;
}

gboolean
desmume_emu_gpu_filter_active(void)
{
	return ((sNativeGpuFilterPresenter && sGpuFilterWanted) ||
	        (sGpuFilterReady && sGpuFilterPresent != NULL &&
	         sGpuFilterUpscaler != WGPUPresentUpscaler_Off)) ? TRUE : FALSE;
}

gboolean
desmume_emu_self_test_gpu_filter(void)
{
	if (!desmume_emu_gpu_filter_active() || (sGpuFilterPresent == NULL))
	{
		return FALSE;
	}

	const int src_w = 256;
	const int src_h = 384;
	const int screen_h = src_h / 2;
	const int dst_w = (int)(src_w * sGpuFilterScale + 0.5f);
	const int dst_h = (int)(src_h * sGpuFilterScale + 0.5f);
	const size_t src_size = (size_t)src_w * src_h * 4;
	const size_t dst_size = (size_t)dst_w * dst_h * 4;

	uint32_t *src = (uint32_t *)g_malloc0(src_size);
	uint32_t *dst = (uint32_t *)g_malloc0(dst_size);
	if ((src == NULL) || (dst == NULL))
	{
		g_free(src);
		g_free(dst);
		return FALSE;
	}

	// A cheap gradient so the shader has non-uniform input to sample.
	for (int y = 0; y < src_h; ++y)
	{
		for (int x = 0; x < src_w; ++x)
		{
			src[(size_t)y * src_w + x] =
				(uint32_t)(0xFF000000u | ((x & 0xFF) << 16) | ((y & 0xFF) << 8));
		}
	}

	WGPUPresentRect srcRects[2];
	srcRects[0] = { 0, 0, src_w, screen_h };
	srcRects[1] = { 0, screen_h, src_w, src_h };

	WGPUPresentRect dstRects[2];
	dstRects[0] = { 0, 0, dst_w, dst_h / 2 };
	dstRects[1] = { 0, dst_h / 2, dst_w, dst_h };

	desmume_emu_profile_offscreen_readback_attempt();
	const bool ok = sGpuFilterPresent->presentOffscreen(
		src, src_w, src_h, srcRects, dstRects, NULL, 0, 0,
		dst, dst_w, dst_h, NULL);

	// Sanity: at least one pixel must be non-black after the blit.
	bool has_pixels = false;
	if (ok)
	{
		for (size_t i = 0; i < dst_w * (size_t)dst_h; ++i)
		{
			if ((dst[i] & 0x00FFFFFFu) != 0)
			{
				has_pixels = true;
				break;
			}
		}
	}

	g_free(src);
	g_free(dst);
	return (ok && has_pixels) ? TRUE : FALSE;
}

/* ---------------------------------------------------- CPU video filters
 *
 * GTK3 runs VideoFilter::RunFilter() on the stacked two-screen image and lets
 * Cairo draw straight from the destination buffer.  GSK needs a GBytes, so the
 * filtered frame is copied once into a pooled buffer here.  The unfiltered
 * path keeps its zero-copy conversion, and the filter object only exists while
 * a filter is selected, so an unused filter costs nothing (no worker threads,
 * no buffers).  Everything below runs on the GTK main thread, the same thread
 * that calls present_current_frame(). */
static VideoFilter *sCpuFilter = NULL;
static int sCpuFilterType = VideoFilterTypeID_None;
static int sCpuFilterThreads = 0;   /* configured value; 0 = automatic */
static int sCpuFilterSrcWidth = 0;
static int sCpuFilterSrcHeight = 0;

/* -------------------------------------------------------- recording (P14)
 *
 * The core hands audio to whichever BaseDriver is installed, so a driver
 * subclass does the sound half of the recording exactly the way GTK3's
 * GtkDriver does.  The video half is hooked into present_current_frame()
 * before the GPU stage, so both the filtered frame GTK3 would record and the
 * screen arrangement (layout/gap/rotation) come out identical. */
static AVOutX264 sAvoutX264;
static AVOutFlac sAvoutFlac;
#ifdef HAVE_FFMPEG_RECORD
static AVOutFFmpeg sAvoutFFmpeg;
#endif
/* Record the CPU-filtered frame instead of the raw core frame; mirrors GTK3's
 * "Include video filter" check box. */
static bool sRecordFiltered = true;
/* Scratch conversion used when an unfiltered recording runs while a CPU filter
 * is active (the filter has already consumed the plain frame). */
static std::vector<u32> sRecordRawFrame;

class RecordDriver : public BaseDriver
{
public:
	/* The core asks this before dropping a frame, so reporting the recording
	 * state keeps frameskip from punching holes in the captured video (and
	 * keeps SPU mixing the samples the recorders need). */
	bool AVI_IsRecording() override
	{
		bool recording = (sAvoutX264.isRecording() || sAvoutFlac.isRecording());
#ifdef HAVE_FFMPEG_RECORD
		recording = recording || sAvoutFFmpeg.isRecording();
#endif
		return recording;
	}

	void AVI_SoundUpdate(void *soundData, int soundLen) override
	{
		if ((soundData == NULL) || (soundLen <= 0))
		{
			return;
		}

		sAvoutFlac.updateAudio(soundData, soundLen);
#ifdef HAVE_FFMPEG_RECORD
		sAvoutFFmpeg.updateAudio(soundData, soundLen);
#endif
	}
};

static RecordDriver sRecordDriver;

static void
release_cpu_filter(void)
{
	delete sCpuFilter;
	sCpuFilter = NULL;
	sCpuFilterSrcWidth = 0;
	sCpuFilterSrcHeight = 0;
}

int
desmume_emu_cpu_filter_type_count(void)
{
	return (int)VideoFilterTypeIDCount;
}

const char *
desmume_emu_cpu_filter_name(int type)
{
	if ((type < 0) || (type >= (int)VideoFilterTypeIDCount))
	{
		return NULL;
	}

	return VideoFilter::GetTypeStringByID((VideoFilterTypeID)type);
}

int
desmume_emu_resolve_cpu_filter_threads(int configured)
{
	int threads = (configured > 0) ? configured : NDS_GetCPUCoreCount();

	if (threads < 1)
	{
		threads = 1;
	}
	else if (threads > 64)
	{
		threads = 64;
	}

	return threads;
}

gboolean
desmume_emu_set_cpu_filter(int type)
{
	if ((type < 0) || (type >= (int)VideoFilterTypeIDCount))
	{
		type = VideoFilterTypeID_None;
	}

	/* Re-selecting the current filter (the settings dialog applies everything
	 * on OK) must not throw away and rebuild its buffers. */
	if (type == sCpuFilterType)
	{
		return TRUE;
	}

	sCpuFilterType = type;

	if (type == VideoFilterTypeID_None)
	{
		/* None is a plain memcpy inside RunFilter(), so skip the object
		 * entirely: this is what makes the unfiltered path zero-copy again. */
		release_cpu_filter();
	}
	else if (sCpuFilter != NULL)
	{
		sCpuFilter->ChangeFilterByID((VideoFilterTypeID)type);
	}

	return TRUE;
}

int
desmume_emu_get_cpu_filter(void)
{
	return sCpuFilterType;
}

void
desmume_emu_set_cpu_filter_threads(int threads)
{
	if (threads < 0)
	{
		threads = 0;
	}
	else if (threads > 64)
	{
		threads = 64;
	}

	if (threads == sCpuFilterThreads)
	{
		return;
	}

	sCpuFilterThreads = threads;

	if (sCpuFilter != NULL)
	{
		sCpuFilter->SetThreadCount(
			(size_t)desmume_emu_resolve_cpu_filter_threads(threads));
	}
}

int
desmume_emu_get_cpu_filter_threads(void)
{
	return sCpuFilterThreads;
}

/* Create the filter for the current source size, or resize the existing one
 * when the 3D layer changed the framebuffer dimensions. */
static void
prepare_cpu_filter(size_t width, size_t height)
{
	if (sCpuFilter == NULL)
	{
		sCpuFilter = new VideoFilter(width, height, (VideoFilterTypeID)sCpuFilterType,
		                             (size_t)desmume_emu_resolve_cpu_filter_threads(sCpuFilterThreads));
	}
	else if ((sCpuFilterSrcWidth != (int)width) ||
	         (sCpuFilterSrcHeight != (int)height))
	{
		sCpuFilter->SetSourceSize(width, height);
	}

	sCpuFilterSrcWidth = (int)width;
	sCpuFilterSrcHeight = (int)height;
}

/* ------------------------------------------- Screen presentation backend */

/* The backend list is the same enumeration WGPURender already built for the
 * 3D renderer list; these wrappers keep WGPURender.h out of the GTK layer. */
int
desmume_emu_presentation_backend_count(void)
{
#if defined(ENABLE_WGPU)
	WGPURender_InitBackendList();
	return (int)WGPURender_GetBackendCount();
#else
	return 0;
#endif
}

const char *
desmume_emu_presentation_backend_label(int index)
{
#if defined(ENABLE_WGPU)
	if ((index < 0) || (index >= (int)WGPURender_GetBackendCount()))
	{
		return NULL;
	}
	const char *label = WGPURender_GetBackendLabel((size_t)index);
	return (label != NULL) ? label : "WebGPU";
#else
	(void)index;
	return NULL;
#endif
}

guint32
desmume_emu_presentation_backend_mask(int index)
{
#if defined(ENABLE_WGPU)
	if ((index < 0) || (index >= (int)WGPURender_GetBackendCount()))
	{
		return 0;
	}
	return WGPURender_GetBackendMask((size_t)index);
#else
	(void)index;
	return 0;
#endif
}

void
desmume_emu_set_presentation_backend(guint32 backend_mask)
{
	if (backend_mask == sGpuFilterBackend)
	{
		return;
	}
	sGpuFilterBackend = backend_mask;

	/* A live filter device was created on the old backend; rebuild it so the
	 * choice takes effect immediately.  release_gpu_filter() keeps the shader
	 * source (process-lifetime) and set_gpu_filter() recreates the pipeline. */
	if (sGpuFilterReady)
	{
		const int upscaler = sGpuFilterUpscaler;
		const float scale = sGpuFilterScale;
		release_gpu_filter();
		sGpuFilterWanted = FALSE;
		desmume_emu_set_gpu_filter(upscaler, scale);
	}
}

guint32
desmume_emu_get_presentation_backend(void)
{
	return sGpuFilterBackend;
}

void
desmume_emu_set_presentation_enabled(gboolean enabled)
{
	sPresentationEnabled = (enabled != FALSE);
}

gboolean
desmume_emu_presentation_enabled(void)
{
	return sPresentationEnabled;
}

/* --------------------------------------------------------- movie (P4b) */

static gboolean
copy_movie_error(const char *error, char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = (error != NULL) ? g_strdup(error) : NULL;
	}
	return error == NULL;
}

gboolean
desmume_emu_load_movie(const char *path, gboolean read_only,
                       int pause_frame, char **error_message)
{
	if (!sHasROM || (path == NULL))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("Load a ROM before playing a movie.");
		}
		return FALSE;
	}
	/* Pause emulation while the movie takes over the frame loop. */
	desmume_emu_set_running(FALSE);
	const char *error = FCEUI_LoadMovie(path, read_only != FALSE, false, pause_frame);
	return copy_movie_error(error, error_message);
}

gboolean
desmume_emu_save_movie(const char *path, const char *author,
                       DesmumeMovieStartFrom start_from, const char *sram_path,
                       int year, int month, int day,
                       int hour, int minute, int second,
                       const char *description, char **error_message)
{
	if (!sHasROM || (path == NULL))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("Load a ROM before recording a movie.");
		}
		return FALSE;
	}

	const START_FROM from = (start_from == DESMUME_MOVIE_START_SRAM)
		? START_SRAM
		: (start_from == DESMUME_MOVIE_START_SAVESTATE) ? START_SAVESTATE : START_BLANK;
	const DateTime rtc(year, month, day, hour, minute, second);
	const std::wstring wideAuthor = mbstowcs(author != NULL ? author : "");
	const std::wstring wideDescription = mbstowcs(description != NULL ? description : "");
	const char *error = FCEUI_SaveMovie(path, wideAuthor, from,
	                                    sram_path != NULL ? sram_path : "",
	                                    rtc, wideDescription);
	return copy_movie_error(error, error_message);
}

void
desmume_emu_stop_movie(void)
{
	FCEUI_StopMovie();
}

gboolean
desmume_emu_movie_active(void)
{
	return (movieMode == MOVIEMODE_PLAY || movieMode == MOVIEMODE_RECORD)
		? TRUE : FALSE;
}

char *
desmume_emu_rom_base_name(void)
{
	if (!sHasROM || (sRomName == NULL))
	{
		return g_strdup("");
	}
	char *base = g_path_get_basename(sRomName);
	char *dot = g_strrstr(base, ".");
	if (dot != NULL)
	{
		*dot = '\0';
	}
	char *result = g_strdup(base);
	g_free(base);
	return result;
}

/* --------------------------------------- ROM info / battery backup memory */

/* The rows are handed to the UI so it never has to include NDSSystem.h and
 * deal with the header layout itself. */
DesmumeRomInfoRow *
desmume_emu_rom_info(void)
{
	if (!sHasROM || (gameInfo.fROM == NULL))
	{
		return NULL;
	}

/* Nine rows plus the NULL terminator. */
	DesmumeRomInfoRow *rows = g_new0(DesmumeRomInfoRow, 10);
	int index = 0;
	char buffer[128];

	/* Row 0: internal title. */
	rows[index].label = g_strdup("Internal title:");
	rows[index].value = g_strdup(gameInfo.ROMname);
	++index;
	rows[index].label = g_strdup("Game code:");
	rows[index].value = g_strdup(gameInfo.ROMserial);
	++index;

	/* Maker code is two ASCII characters stored little endian in the header;
	 * Database::MakerNameForMakerCode wants the 16 bit form. */
	{
		const u8 *header = (const u8 *)&gameInfo.header;
		const u16 maker = (u16)(header[0x10] | ((u16)header[0x11] << 8));
		g_snprintf(buffer, sizeof(buffer), "%c%c (%s)",
		           g_ascii_isprint(header[0x10]) ? header[0x10] : '?',
		           g_ascii_isprint(header[0x11]) ? header[0x11] : '?',
		           Database::MakerNameForMakerCode(maker, true));
		rows[index].label = g_strdup("Maker:");
		rows[index].value = g_strdup(buffer);
		++index;
	}

	if (gameInfo.header.cardSize < 48)
	{
		g_snprintf(buffer, sizeof(buffer), "%llu KiB",
		           (unsigned long long)(0x80ull << gameInfo.header.cardSize));
	}
	else
	{
		g_snprintf(buffer, sizeof(buffer), "Unknown");
	}
	rows[index].label = g_strdup("Cartridge capacity:");
	rows[index].value = g_strdup(buffer);
	++index;

	g_snprintf(buffer, sizeof(buffer), "%u bytes", gameInfo.romsize);
	rows[index].label = g_strdup("Loaded ROM size:");
	rows[index].value = g_strdup(buffer);
	++index;

	g_snprintf(buffer, sizeof(buffer), "0x%08X", gameInfo.crc);
	rows[index].label = g_strdup("CRC32:");
	rows[index].value = g_strdup(buffer);
	++index;

	{
		const int saveType = CommonSettings.manualBackupType;
		rows[index].label = g_strdup("Save type:");
		rows[index].value = g_strdup(((saveType >= 0) && (saveType <= 6))
		                                 ? save_types[saveType].descr
		                                 : "Unknown");
		++index;
	}

#ifdef HAVE_JIT
	rows[index].label = g_strdup("CPU engine:");
	rows[index].value = g_strdup(CommonSettings.use_jit ? "JIT recompiler"
	                                                    : "Interpreter");
#else
	rows[index].label = g_strdup("CPU engine:");
	rows[index].value = g_strdup("Interpreter");
#endif
	++index;

	{
		const char *name = desmume_emu_renderer_name(desmume_emu_get_renderer());
		rows[index].label = g_strdup("3D engine:");
		rows[index].value = g_strdup((name != NULL) ? name : "None");
		++index;
	}

	return rows;
}

void
desmume_emu_rom_info_free(DesmumeRomInfoRow *rows)
{
	if (rows == NULL)
	{
		return;
	}
	for (DesmumeRomInfoRow *row = rows; row->label != NULL; ++row)
	{
		g_free(row->label);
		g_free(row->value);
	}
	g_free(rows);
}

gboolean
desmume_emu_import_backup(const char *path, char **error_message)
{
	if (!sHasROM || (path == NULL) || (*path == '\0'))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("Load a ROM before importing a save file.");
		}
		return FALSE;
	}
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("The selected save file does not exist.");
		}
		return FALSE;
	}

	if (!MMU_new.backupDevice.importData(path))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup(
				"The save file could not be imported. Supported formats are "
				"raw .sav, No$GBA .sav, .dsv, .duc and .dss.");
		}
		return FALSE;
	}
	return TRUE;
}

gboolean
desmume_emu_export_backup(const char *path, char **error_message)
{
	if (!sHasROM || (path == NULL) || (*path == '\0'))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("Load a ROM before exporting its save file.");
		}
		return FALSE;
	}
	/* BackupDevice::exportData() only writes raw .sav files. */
	gchar *target = g_str_has_suffix(path, ".sav") ? g_strdup(path)
	                                               : g_strconcat(path, ".sav", NULL);
	const gboolean ok = MMU_new.backupDevice.exportData(target) ? TRUE : FALSE;
	g_free(target);

	if (!ok && (error_message != NULL))
	{
		*error_message = g_strdup("The save file could not be written.");
	}
	return ok;
}

void
desmume_emu_set_save_type(int type)
{
	if ((type < 0) || (type > 6))
	{
		type = 0;
	}
	backup_setManualBackupType(type);

	/* A loaded ROM keeps the device it detected at boot; re-run the
	 * detection so the new choice is applied without reloading the ROM. */
	if (sInitialized && sHasROM)
	{
		backup_forceManualBackupType();
	}
}

int
desmume_emu_get_save_type(void)
{
	return CommonSettings.manualBackupType;
}

gboolean
desmume_emu_import_advanscene(const char *xml_path, guint *record_count,
                              char **error_message)
{
	if (record_count != NULL)
	{
		*record_count = 0;
	}
	if ((xml_path == NULL) || (*xml_path == '\0') ||
	    !g_file_test(xml_path, G_FILE_TEST_IS_REGULAR))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("The selected database file does not exist.");
		}
		return FALSE;
	}

	/* The .ddb lives next to the module path, which on POSIX is the
	 * ~/.config/desmume folder.  pathToModule is only filled in by
	 * NDS_LoadROM(), so fall back to the config folder when the import runs
	 * before the first ROM.  Build the name with g_build_filename because
	 * pathToModule carries no trailing separator. */
	std::string database;
	if (path.pathToModule[0] != '\0')
	{
		char *name = g_build_filename(path.pathToModule, "desmume.ddb", NULL);
		database = name;
		g_free(name);
	}
	else
	{
		char *dir = g_build_filename(g_get_user_config_dir(), "desmume", NULL);
		g_mkdir_with_parents(dir, 0755);
		char *name = g_build_filename(dir, "desmume.ddb", NULL);
		database = name;
		g_free(name);
		g_free(dir);
	}
	advsc.setDatabase(database.c_str());

	EMUFILE_FILE output(database.c_str(), "wb");
	const u32 count = advsc.convertDB(xml_path, output);
	/* The file is flushed and closed by the destructor at the end of this
	 * scope, before the caller reads the database back. */

	if (count == 0)
	{
		if (error_message != NULL)
		{
			*error_message = advsc.lastImportErrorMessage.empty()
				? g_strdup("No records could be read from that file.")
				: g_strdup(advsc.lastImportErrorMessage.c_str());
		}
		return FALSE;
	}

	if (record_count != NULL)
	{
		*record_count = (guint)count;
	}
	return TRUE;
}

/* ------------------------------------------------------- GPU layer toggles */

/* Mirrors GPUEngine's layer order: BG 0..3 then OBJ for each engine. */
gboolean
desmume_emu_set_layer_enabled(int layer, gboolean enabled)
{
	if (!sInitialized || (GPU == NULL) || (layer < 0) || (layer > 9))
	{
		return FALSE;
	}

	const bool on = (enabled != FALSE);
	if (layer <= 4)
	{
		GPU->GetEngineMain()->SetLayerEnableState((size_t)layer, on);
	}
	else
	{
		GPU->GetEngineSub()->SetLayerEnableState((size_t)(layer - 5), on);
	}
	return TRUE;
}

gboolean
desmume_emu_get_layer_enabled(int layer)
{
	if (!sInitialized || (GPU == NULL) || (layer < 0) || (layer > 9))
	{
		return TRUE;
	}

	return (layer <= 4)
		? (GPU->GetEngineMain()->GetLayerEnableState((size_t)layer) ? TRUE : FALSE)
		: (GPU->GetEngineSub()->GetLayerEnableState((size_t)(layer - 5)) ? TRUE : FALSE);
}

/* ------------------------------------------------------------- key / touch */

static void
apply_keys(void)
{
	/* The shared helper applies the antipodal restriction and the turbo
	 * pattern, and commits the pad exactly the way GTK3 does. */
	update_keypad(sKeys);
}

/* ---------------------------------------------------------------- audio */

static void
apply_audio_sync(void)
{
	switch (sAudioSync)
	{
	case 1: /* SPUMODE_SYNCN */
	case 2: /* SPUMODE_SYNCZ */
		SPU_SetSynchMode(1, sAudioSync - 1);
		break;
#ifdef HAVE_LIBSOUNDTOUCH
	case 3: /* SPUMODE_SYNCP */
		SPU_SetSynchMode(1, 2);
		break;
#endif
	default:
		SPU_SetSynchMode(0, 0);
		break;
	}
}

/* Push the current settings into a live core.  Safe to call repeatedly: the
 * enable path tears down and recreates the SDL core, so it doubles as the
 * "audio settings changed" refresh. */
static void
apply_audio_settings(void)
{
	CommonSettings.spuInterpolationMode =
		(SPUInterpolationMode)sAudioInterpolation;

	if (!sAudioEnabled)
	{
		return;
	}

	if (SPU_ChangeSoundCore(SNDCORE_SDL, 735 * 4) != 0)
	{
		g_printerr("GTK4: SDL audio output unavailable; sound disabled\n");
		return;
	}

	SPU_SetVolume(sAudioVolume);
	apply_audio_sync();
}

void
desmume_emu_set_audio_config(gboolean enabled, int volume,
                             int sync_mode, int interpolation)
{
#ifndef HAVE_LIBSOUNDTOUCH
	if (sync_mode == 3)
	{
		sync_mode = 0;
	}
#endif

	sAudioEnabled = enabled;
	sAudioVolume = volume;
	sAudioSync = sync_mode;
	sAudioInterpolation = interpolation;

	if (!sInitialized)
	{
		return;
	}

	if (sAudioEnabled)
	{
		apply_audio_settings();
	}
	else
	{
		CommonSettings.spuInterpolationMode =
			(SPUInterpolationMode)sAudioInterpolation;
		SPU_ChangeSoundCore(0, 0);
	}
}

void
desmume_emu_set_audio_enabled(gboolean enabled)
{
	sAudioEnabled = enabled;

	if (!sInitialized)
	{
		return;
	}

	if (enabled)
	{
		apply_audio_settings();
	}
	else
	{
		SPU_ChangeSoundCore(0, 0);
	}
}

void
desmume_emu_set_audio_volume(int volume)
{
	sAudioVolume = volume;
	if (sInitialized && sAudioEnabled)
	{
		SPU_SetVolume(sAudioVolume);
	}
}

void
desmume_emu_set_audio_sync(int sync_mode)
{
#ifndef HAVE_LIBSOUNDTOUCH
	if (sync_mode == 3)
	{
		sync_mode = 0;
	}
#endif

	sAudioSync = sync_mode;
	if (sInitialized && sAudioEnabled)
	{
		apply_audio_sync();
	}
}

void
desmume_emu_set_audio_interpolation(int interpolation)
{
	sAudioInterpolation = interpolation;
	if (sInitialized)
	{
		CommonSettings.spuInterpolationMode =
			(SPUInterpolationMode)sAudioInterpolation;
	}
}

/* ---------------------------------------------- emulation / graphics config */

static int
renderer_count(void)
{
	build_3d_renderer_list();
	int count = 0;
	while ((count < (int)G_N_ELEMENTS(core3DList)) && (core3DList[count] != NULL))
	{
		++count;
	}
	return count;
}

static gboolean
renderer_id_is_valid(int id)
{
	return (id >= 0) && (id < renderer_count()) && (core3DList[id] != NULL);
}

static void
apply_graphics_settings(void)
{
	CommonSettings.GFX3D_Renderer_TextureScalingFactor = sTextureUpscale;
	CommonSettings.GFX3D_Renderer_TextureDeposterize =
		(sTextureDeposterize != FALSE);
	CommonSettings.GFX3D_Renderer_TextureSmoothing =
		(sTextureSmoothing != FALSE);
	CommonSettings.GFX3D_HighResolutionInterpolateColor =
		(sHighColorInterpolation != FALSE);
	CommonSettings.GFX3D_Renderer_MultisampleSize = sMultisampleSize;
}

/* Switch the live core to sRendererId.  A renderer can fail to start (for
 * example when a driver disappears); fall back to the software rasteriser so
 * the screens do not go blank. */
static gboolean
apply_renderer(void)
{
	if (!sInitialized || (cur3DCore == sRendererId))
	{
		return TRUE;
	}

	if (GPU->Change3DRendererByID(sRendererId))
	{
		return TRUE;
	}

	if (sRendererId != RENDERID_SOFTRASTERIZER)
	{
		sRendererId = RENDERID_SOFTRASTERIZER;
		if (GPU->Change3DRendererByID(sRendererId))
		{
			g_printerr("GTK4: 3D renderer unavailable; using SoftRasterizer\n");
			return FALSE;
		}
	}

	g_printerr("GTK4: could not select a 3D renderer; 3D will be blank\n");
	GPU->Change3DRendererByID(RENDERID_NULL);
	sRendererId = RENDERID_NULL;
	return FALSE;
}

void
desmume_emu_set_jit_config(gboolean enabled, int block_size)
{
	if (block_size < 1)
	{
		block_size = 1;
	}
	if (block_size > 100)
	{
		block_size = 100;
	}

	sJitEnabled = (enabled != FALSE);
	sJitBlockSize = block_size;

#ifdef HAVE_JIT
	CommonSettings.jit_max_block_size = (u32)sJitBlockSize;
	CommonSettings.use_jit = (sJitEnabled != FALSE);

	if (sInitialized)
	{
		arm_jit_sync();
		arm_jit_reset(sJitEnabled != FALSE);
	}
#endif
}

int
desmume_emu_renderer_count(void)
{
	return renderer_count();
}

const char *
desmume_emu_renderer_name(int index)
{
	if ((index < 0) || (index >= renderer_count()))
	{
		return NULL;
	}
	return core3DList[index]->name;
}

int
desmume_emu_renderer_id(int index)
{
	return ((index >= 0) && (index < renderer_count())) ? index : -1;
}

int
desmume_emu_get_renderer(void)
{
	return sInitialized ? cur3DCore : sRendererId;
}

void
desmume_emu_set_graphics_config(int renderer, int texture_upscale,
                                gboolean deposterize, gboolean smoothing,
                                gboolean high_color_interpolation,
                                int multisample_size)
{
	if (!renderer_id_is_valid(renderer))
	{
		renderer = RENDERID_SOFTRASTERIZER;
	}
	if ((texture_upscale != 2) && (texture_upscale != 4))
	{
		texture_upscale = 1;
	}
	switch (multisample_size)
	{
	case 2:
	case 4:
	case 8:
	case 16:
	case 32:
		break;
	default:
		multisample_size = 0;
		break;
	}

	sRendererId = renderer;
	sTextureUpscale = texture_upscale;
	sTextureDeposterize = (deposterize != FALSE);
	sTextureSmoothing = (smoothing != FALSE);
	sHighColorInterpolation = (high_color_interpolation != FALSE);
	sMultisampleSize = multisample_size;

	apply_graphics_settings();
	apply_renderer();
}

/* ------------------------------------ Emulation / BIOS / firmware options */

/* The GPU hands frames over in the depth the user picked; both the present
 * path and the screenshot writer have to convert from it. */
static NDSColorFormat
color_format_for_depth(int depth)
{
	switch (depth)
	{
	case 15:
		return NDSColorFormat_BGR555_Rev;
	case 24:
		return NDSColorFormat_BGR888_Rev;
	default:
		return NDSColorFormat_BGR666_Rev;
	}
}

void
desmume_emu_set_cpu_options(gboolean advanced_timing, gboolean game_hacks,
                            gboolean debug_console, gboolean ensata)
{
	CommonSettings.advanced_timing = (advanced_timing != FALSE);
	CommonSettings.gamehacks.en = (game_hacks != FALSE);
	CommonSettings.DebugConsole = (debug_console != FALSE);
	CommonSettings.EnsataEmulation = (ensata != FALSE);
}

void
desmume_emu_set_bios_config(gboolean use_external,
                            const char *arm9_path, const char *arm7_path,
                            gboolean swi_from_bios, gboolean patch_swi3)
{
	CommonSettings.UseExtBIOS = (use_external != FALSE);
	g_snprintf(CommonSettings.ARM9BIOS, MAX_PATH, "%s",
	           (arm9_path != NULL) ? arm9_path : "");
	g_snprintf(CommonSettings.ARM7BIOS, MAX_PATH, "%s",
	           (arm7_path != NULL) ? arm7_path : "");
	CommonSettings.SWIFromBIOS = (swi_from_bios != FALSE);
	CommonSettings.PatchSWI3 = (patch_swi3 != FALSE);
}

void
desmume_emu_set_firmware_image_config(gboolean use_external,
                                      const char *path,
                                      gboolean boot_from_firmware,
                                      gboolean use_external_settings)
{
	CommonSettings.UseExtFirmware = (use_external != FALSE);
	g_snprintf(CommonSettings.ExtFirmwarePath, MAX_PATH, "%s",
	           (path != NULL) ? path : "");
	CommonSettings.BootFromFirmware = (boot_from_firmware != FALSE);
	CommonSettings.UseExtFirmwareSettings = (use_external_settings != FALSE);
}

/* The firmware stores text as UTF-16 code units.  GLib's gunichar2 is exactly
 * that width, so convert with GLib instead of wchar_t (32-bit here, which
 * would pair adjacent units into bogus code points). */
static void
set_firmware_text(const char *utf8, u16 *text, u8 *text_length, size_t max_units)
{
	glong unit_count = 0;
	gunichar2 *units = g_utf8_to_utf16((utf8 != NULL) ? utf8 : "", -1,
	                                   NULL, &unit_count, NULL);
	size_t length = ((units != NULL) && (unit_count > 0)) ? (size_t)unit_count : 0;

	if (length > max_units)
	{
		length = max_units;
		/* Never keep half of a surrogate pair. */
		if ((units[length - 1] >= 0xD800) && (units[length - 1] <= 0xDBFF))
		{
			--length;
		}
	}

	for (size_t i = 0; i < length; ++i)
	{
		text[i] = units[i];
	}
	text[length] = 0;
	*text_length = (u8)length;

	g_free(units);
}

void
desmume_emu_set_firmware_user_config(const char *nickname,
                                     const char *message,
                                     int favorite_color,
                                     int birth_month, int birth_day,
                                     int language, const char *mac_address)
{
	FirmwareConfig &fw = CommonSettings.fwConfig;

	set_firmware_text(nickname, fw.nickname, &fw.nicknameLength,
	                  MAX_FW_NICKNAME_LENGTH);
	set_firmware_text(message, fw.message, &fw.messageLength,
	                  MAX_FW_MESSAGE_LENGTH);

	fw.favoriteColor = (u8)CLAMP(favorite_color, 0, 15);
	fw.birthdayMonth = (u8)CLAMP(birth_month, 1, 12);
	fw.birthdayDay = (u8)CLAMP(birth_day, 1, 31);
	fw.language = (u8)CLAMP(language, 0, 5);

	/* Accept "00:09:BF:12:34:56" as well as 12 bare hex digits. */
	std::string digits;
	for (const char *p = mac_address; (p != NULL) && (*p != '\0') &&
	                                 (digits.size() < 12); ++p)
	{
		if (g_ascii_isxdigit(*p))
		{
			digits += *p;
		}
	}
	NDS_SetFirmwareMACAddressFromStr(fw, digits.c_str());
}

void
desmume_emu_set_gfx3d_config(gboolean edge_mark, gboolean fog,
                             gboolean texture, gboolean line_hack,
                             gboolean txt_hack, gboolean shadow_polygon,
                             gboolean zero_alpha_blending,
                             gboolean nds_depth_calculation,
                             gboolean depth_lequal_facing,
                             int color_depth)
{
	/* The OpenGL renderers bake these into their shaders, so a change means
	 * the current core has to be rebuilt (the software and WebGPU cores read
	 * them every frame and need nothing). */
	const gboolean accuracy_changed =
		(CommonSettings.OpenGL_Emulation_ShadowPolygon != (shadow_polygon != FALSE)) ||
		(CommonSettings.OpenGL_Emulation_SpecialZeroAlphaBlending != (zero_alpha_blending != FALSE)) ||
		(CommonSettings.OpenGL_Emulation_NDSDepthCalculation != (nds_depth_calculation != FALSE)) ||
		(CommonSettings.OpenGL_Emulation_DepthLEqualPolygonFacing != (depth_lequal_facing != FALSE));

	CommonSettings.GFX3D_EdgeMark = (edge_mark != FALSE);
	CommonSettings.GFX3D_Fog = (fog != FALSE);
	CommonSettings.GFX3D_Texture = (texture != FALSE);
	CommonSettings.GFX3D_LineHack = (line_hack != FALSE);
	CommonSettings.GFX3D_TXTHack = (txt_hack != FALSE);
	CommonSettings.OpenGL_Emulation_ShadowPolygon = (shadow_polygon != FALSE);
	CommonSettings.OpenGL_Emulation_SpecialZeroAlphaBlending = (zero_alpha_blending != FALSE);
	CommonSettings.OpenGL_Emulation_NDSDepthCalculation = (nds_depth_calculation != FALSE);
	CommonSettings.OpenGL_Emulation_DepthLEqualPolygonFacing = (depth_lequal_facing != FALSE);

	switch (color_depth)
	{
	case 15:
	case 18:
	case 24:
		sColorDepth = color_depth;
		break;
	default:
		sColorDepth = 18;
		break;
	}

	if (!sInitialized)
	{
		return;
	}

	GPU->SetColorFormat(color_format_for_depth(sColorDepth));

	if (accuracy_changed && (cur3DCore >= 0))
	{
		GPU->Change3DRendererByID(cur3DCore);
	}
}

/* ------------------------------------------------------ Slot 1 / Slot 2 */

int
desmume_emu_slot1_count(void)
{
	slot1_Init();
	return NDS_SLOT1_COUNT;
}

const char *
desmume_emu_slot1_name(int index)
{
	if ((index < 0) || (index >= desmume_emu_slot1_count()))
	{
		return NULL;
	}
	return slot1_List[index]->info()->name();
}

const char *
desmume_emu_slot1_description(int index)
{
	if ((index < 0) || (index >= desmume_emu_slot1_count()))
	{
		return NULL;
	}
	return slot1_List[index]->info()->descr();
}

int
desmume_emu_slot1_id(int index)
{
	if ((index < 0) || (index >= desmume_emu_slot1_count()))
	{
		return -1;
	}
	return (int)slot1_List[index]->info()->id();
}

gboolean
desmume_emu_slot1_has_fat(int index)
{
	return (index == NDS_SLOT1_R4) ? TRUE : FALSE;
}

gboolean
desmume_emu_slot1_has_debug(int index)
{
	return (index == NDS_SLOT1_RETAIL_DEBUG) ? TRUE : FALSE;
}

char *
desmume_emu_slot1_default_debug_path(void)
{
	const std::string dir = path.getpath(path.SLOT1D);

	/* Before the first ROM load the path model has no module directory yet
	 * and getpath() reports the relative "./"; that is not a useful default. */
	if (dir.empty() || (dir == "./") || (dir == "."))
	{
		return g_strdup("");
	}
	return g_strdup(dir.c_str());
}

/* Apply the remembered Slot 1 choice.  Called from desmume_emu_init() and by
 * the setter once the core exists. */
static void
apply_slot1_config(void)
{
	slot1_Init();

	NDS_SLOT1_TYPE type = NDS_SLOT1_RETAIL_AUTO;
	if (!slot1_getTypeByID((u8)sSlot1Id, type))
	{
		type = NDS_SLOT1_RETAIL_AUTO;
	}

	slot1_SetFatDir(sSlot1FatDir, (sSlot1FatSameAsRom != FALSE));
	if (!sSlot1DebugDir.empty())
	{
		path.setpath(path.SLOT1D, sSlot1DebugDir);
	}

	/* slot1_Change() reports "nothing to do" when the device is already
	 * selected; a reset still reconnects it so a new FAT folder or debug
	 * filesystem is picked up. */
	if (!slot1_Change(type))
	{
		slot1_Reset();
	}
}

gboolean
desmume_emu_set_slot1_config(int id, const char *fat_dir,
                             gboolean fat_same_as_rom, const char *debug_dir)
{
	const std::string fat = (fat_dir != NULL) ? fat_dir : "";
	const std::string debug = (debug_dir != NULL) ? debug_dir : "";
	const gboolean same = (fat_same_as_rom != FALSE);

	/* Reconnecting the device raises a card-eject IRQ, so a dialog that only
	 * changed the volume must not touch it. */
	const gboolean unchanged = (sSlot1Id == id) && (sSlot1FatDir == fat) &&
		(sSlot1FatSameAsRom == same) && (sSlot1DebugDir == debug);

	sSlot1Id = id;
	sSlot1FatDir = fat;
	sSlot1FatSameAsRom = same;
	sSlot1DebugDir = debug;

	if (!sInitialized || unchanged)
	{
		return TRUE;
	}

	apply_slot1_config();
	return slot1_device != NULL;
}

int
desmume_emu_slot2_count(void)
{
	slot2_Init();
	return NDS_SLOT2_COUNT;
}

const char *
desmume_emu_slot2_name(int index)
{
	if ((index < 0) || (index >= desmume_emu_slot2_count()))
	{
		return NULL;
	}
	return slot2_List[index]->info()->name();
}

const char *
desmume_emu_slot2_description(int index)
{
	if ((index < 0) || (index >= desmume_emu_slot2_count()))
	{
		return NULL;
	}
	return slot2_List[index]->info()->descr();
}

int
desmume_emu_slot2_id(int index)
{
	if ((index < 0) || (index >= desmume_emu_slot2_count()))
	{
		return -1;
	}
	return (int)slot2_List[index]->info()->id();
}

gboolean
desmume_emu_slot2_has_cflash(int index)
{
	return (index == NDS_SLOT2_CFLASH) ? TRUE : FALSE;
}

gboolean
desmume_emu_slot2_has_gba_rom(int index)
{
	return (index == NDS_SLOT2_GBACART) ? TRUE : FALSE;
}

/* A GBA cartridge keeps its save next to the ROM, with the same base name. */
static void
set_gba_rom_path(const std::string &rom_path)
{
	GBACartridge_RomPath = rom_path;

	if (rom_path.empty())
	{
		GBACartridge_SRAMPath.clear();
		return;
	}

	const size_t extension = rom_path.find_last_of('.');
	const size_t separator = rom_path.find_last_of("/\\");
	GBACartridge_SRAMPath = ((extension == std::string::npos) ||
	                         ((separator != std::string::npos) && (extension < separator)))
		? rom_path + ".sav"
		: rom_path.substr(0, extension) + ".sav";
}

static void
apply_slot2_config(void)
{
	slot2_Init();

	NDS_SLOT2_TYPE type = NDS_SLOT2_AUTO;
	if (!slot2_getTypeByID((u8)sSlot2Id, type))
	{
		type = NDS_SLOT2_AUTO;
	}

	CFlash_Mode = (ADDON_CFLASH_MODE)sSlot2CFlashMode;
	CFlash_Path = sSlot2CFlashPath;
	set_gba_rom_path(sSlot2GbaRom);

	if (!slot2_Change(type))
	{
		slot2_Reset();
	}
}

gboolean
desmume_emu_set_slot2_config(int id, int cflash_mode,
                             const char *cflash_path, const char *gba_rom_path)
{
	const std::string cflash = (cflash_path != NULL) ? cflash_path : "";
	const std::string rom = (gba_rom_path != NULL) ? gba_rom_path : "";
	const int mode = CLAMP(cflash_mode, (int)ADDON_CFLASH_MODE_Path,
	                       (int)ADDON_CFLASH_MODE_RomPath);

	/* Same reasoning as Slot 1: only reconnect when something changed. */
	const gboolean unchanged = (sSlot2Id == id) &&
		(sSlot2CFlashMode == mode) && (sSlot2CFlashPath == cflash) &&
		(sSlot2GbaRom == rom);

	sSlot2Id = id;
	sSlot2CFlashMode = mode;
	sSlot2CFlashPath = cflash;
	sSlot2GbaRom = rom;

	if (!sInitialized || unchanged)
	{
		return TRUE;
	}

	apply_slot2_config();
	return slot2_device != NULL;
}

/* --------------------------------------------------- Wi-Fi / microphone */

int
desmume_emu_wifi_bridge_count(char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = NULL;
	}

	sWifiDevices.clear();

#ifdef EXPERIMENTAL_WIFI_COMM
	if (wifiHandler == NULL)
	{
		/* NDS_Init() creates the handler; until then the list cannot be
		 * queried.  The selection is still stored and applied on init. */
		if (error_message != NULL)
		{
			*error_message = g_strdup(
				"The bridge device list is available once a ROM has started.");
		}
		return 0;
	}

	if (!wifiHandler->IsPCapSupported())
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("Could not load libpcap.");
		}
		return 0;
	}

	const int count = wifiHandler->GetBridgeDeviceList(&sWifiDevices);
	if (count < 0)
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("Searching for a bridge device failed.");
		}
		return 0;
	}

	if (count == 0)
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("No bridge devices were found.");
		}
		return 0;
	}

	return count;
#else
	if (error_message != NULL)
	{
		*error_message = g_strdup(
			"This build has no Wi-Fi emulation (configured with -Dwifi=false).");
	}
	return 0;
#endif
}

const char *
desmume_emu_wifi_bridge_name(int index)
{
	if ((index < 0) || (index >= (int)sWifiDevices.size()))
	{
		return NULL;
	}
	return sWifiDevices[(size_t)index].c_str();
}

static void
apply_wifi_config(void)
{
	if (wifiHandler == NULL)
	{
		return;
	}

	CommonSettings.WifiBridgeDeviceID = sWifiBridge;
	wifiHandler->SetBridgeDeviceIndex(sWifiBridge);

#ifdef EXPERIMENTAL_WIFI_COMM
	wifiHandler->SetEmulationLevel(sWifiEnabled
		? (sWifiCompatibility ? WifiEmulationLevel_Compatibility
		                      : WifiEmulationLevel_Normal)
		: WifiEmulationLevel_Off);
#else
	wifiHandler->SetEmulationLevel(WifiEmulationLevel_Off);
#endif
}

void
desmume_emu_set_wifi_config(gboolean enabled, gboolean compatibility_mode,
                            int bridge_index)
{
	const gboolean on = (enabled != FALSE);
	const gboolean compat = (compatibility_mode != FALSE);
	const int bridge = (bridge_index > 0) ? bridge_index : 0;

	/* SetEmulationLevel() resets the Wi-Fi state machine, so skip it when the
	 * dialog left the Wi-Fi page alone. */
	const gboolean unchanged = (sWifiEnabled == on) &&
		(sWifiCompatibility == compat) && (sWifiBridge == bridge);

	sWifiEnabled = on;
	sWifiCompatibility = compat;
	sWifiBridge = bridge;

	if (sInitialized && !unchanged)
	{
		apply_wifi_config();
	}
}

gboolean
desmume_emu_set_mic_config(int mode, const char *sample_file)
{
	const int new_mode = CLAMP(mode, (int)MicMode_InternalNoise, (int)MicMode_Physical);
	const std::string new_file = (sample_file != NULL) ? sample_file : "";

	/* Mic_ApplySettings() closes and reopens the capture device, so leave a
	 * running source alone when nothing changed (the config dialog applies
	 * every page on OK, not just the one that was edited). */
	const gboolean unchanged = (sMicMode == new_mode) && (sMicSampleFile == new_file);

	sMicMode = new_mode;
	sMicSampleFile = new_file;
	CommonSettings.micMode = (MicMode)sMicMode;

	/* NDS_Init() -> Mic_Init() opens the configured source, so before the
	 * core exists there is nothing more to do. */
	if (!sInitialized || unchanged)
	{
		return TRUE;
	}

	if (!Mic_ApplySettings(sMicSampleFile.c_str()))
	{
		g_printerr("GTK4: could not apply the configured microphone source\n");
		return FALSE;
	}
	return TRUE;
}

void
desmume_emu_load_input_config(GKeyFile *keyfile)
{
	load_default_config(kDefaultKeyboardCfg);

	if (keyfile == NULL)
	{
		return;
	}

	desmume_config_read_keys(keyfile, "KEYS");
	desmume_config_read_joykeys(keyfile);
	/* Also migrates the pre-TURBOKEYS 0/1 flags, like GTK3. */
	desmume_config_read_turbokeys(keyfile);
}

void
desmume_emu_save_input_config(GKeyFile *keyfile)
{
	if (keyfile == NULL)
	{
		return;
	}

	for (int i = 0; i < NB_KEYS; ++i)
	{
		g_key_file_set_integer(keyfile, "KEYS", key_names[i],
		                       (gint)keyboard_cfg[i]);
		g_key_file_set_integer(keyfile, "JOYKEYS", key_names[i],
		                       (gint)joypad_cfg[i]);
		g_key_file_set_integer(keyfile, "TURBOKEYS", key_names[i],
		                       (gint)turbo_keys[i]);
	}
}

void
desmume_emu_set_joy_capture(gboolean active)
{
	sJoyCapture = active;
	if (active)
	{
		/* The capture dialog owns the pad while it is open. */
		sTurboHeld = 0;
		ctrls_set_turbo_held(0);
	}
}

gboolean
desmume_emu_set_key(guint keyval, gboolean pressed, GdkModifierType state)
{
	/* Game and turbo buttons are bare keys.  A modified key (Ctrl+X) belongs
	 * to an accelerator, matching GTK3's Key_Press(). */
	if (pressed && ((state & gtk_accelerator_get_default_mod_mask()) != 0))
	{
		return FALSE;
	}

	const u16 key = (u16)lookup_key(keyval);
	const u16 turbo = lookup_turbo_key(keyval);
	if ((key == 0) && (turbo == 0))
	{
		return FALSE;
	}

	if (pressed)
	{
		sKeys |= key;
		if (turbo != 0)
		{
			sTurboHeld |= turbo;
			ctrls_set_turbo_held(sTurboHeld);
		}
	}
	else
	{
		sKeys &= (guint16)~key;
		if (turbo != 0)
		{
			sTurboHeld &= (guint16)~turbo;
			ctrls_set_turbo_held(sTurboHeld);
		}
	}
	return TRUE;
}

void
desmume_emu_touch(double x, double y)
{
	if (x < 0.0) x = 0.0;
	if (x > 255.0) x = 255.0;
	if (y < 0.0) y = 0.0;
	if (y > 191.0) y = 191.0;

	NDS_setTouchPos((u16)x, (u16)y);
}

void
desmume_emu_release_touch(void)
{
	NDS_releaseTouch();
}

/* --------------------------------------------------------------- lifecycle */

gboolean
desmume_emu_init(void)
{
	if (sInitialized)
	{
		return TRUE;
	}

	execute = false;

	/* Make sure the dynamic 3D renderer list exists before any renderer id is
	 * resolved.  The config dialog may already have queried it, but this is
	 * idempotent and also covers a headless start with no UI. */
	build_3d_renderer_list();

	/* The core writes each emulated audio block through the BaseDriver hook;
	 * this subclass forwards it to the recorders (GTK3's GtkDriver does the
	 * same).  Until now the default stub driver was installed, which drops the
	 * samples, so this has to happen before NDS_Init() starts producing them. */
	driver = &sRecordDriver;

	/* NDS_Init() -> MMU_Init() -> Mic_Init() opens an SDL audio stream.  SDL
	 * installs SIGINT/SIGTERM handlers by default and turns them into an
	 * SDL_QUIT event; this frontend has no SDL event loop, so Ctrl+C would be
	 * swallowed and the process would stay alive.  Ask SDL to leave POSIX
	 * signals alone before any SDL subsystem is touched.  Overwrite=TRUE so a
	 * stale environment value cannot reintroduce the hang. */
	g_setenv("SDL_NO_SIGNAL_HANDLERS", "1", TRUE);

	/* Sample-mode microphones load a WAV file, which Mic_Init() does not do;
	 * the other modes are opened by Mic_Init() itself. */
	if (sMicMode == MicMode_Sample)
	{
		Mic_ApplySettings(sMicSampleFile.c_str());
	}

	if (NDS_Init() != 0)
	{
		g_printerr("GTK4: NDS_Init() failed\n");
		return FALSE;
	}

	/* NDS_Init() selects the dummy SPU core; switch to the configured SDL
	 * output now that the core exists.  Keep running silently if the device
	 * cannot be opened, so a headless machine can still emulate. */
	apply_audio_settings();

	/* Addon and Wi-Fi selections need the core objects NDS_Init() created. */
	apply_slot1_config();
	apply_slot2_config();
	apply_wifi_config();

	/* The GPU's output depth is part of the graphics tab; apply it before the
	 * renderer starts so the first frame already has the right format. */
	GPU->SetColorFormat(color_format_for_depth(sColorDepth));

#ifdef HAVE_JIT
	CommonSettings.jit_max_block_size = (u32)sJitBlockSize;
	CommonSettings.use_jit = (sJitEnabled != FALSE);
	arm_jit_sync();
	arm_jit_reset(sJitEnabled != FALSE);
#endif

	apply_graphics_settings();

	/* The null renderer would leave 3D screens black.  The rasteriser is
	 * always compiled into libdesmume on POSIX builds and is the fallback
	 * when the configured renderer cannot start. */
	if (!GPU->Change3DRendererByID(sRendererId))
	{
		sRendererId = RENDERID_SOFTRASTERIZER;
		if (!GPU->Change3DRendererByID(sRendererId))
		{
			g_printerr("GTK4: software 3D renderer unavailable; 3D will be blank\n");
			GPU->Change3DRendererByID(RENDERID_NULL);
			sRendererId = RENDERID_NULL;
		}
	}

	if (sFramePool == NULL)
	{
		sFramePool = frame_pool_new();
	}

	sInitialized = TRUE;
	return TRUE;
}

void
desmume_emu_shutdown(void)
{
	execute = false;
	sRunning = FALSE;

	/* Finalize any open recording before the GPU and the sound core go away;
	 * otherwise the encoder threads would be reading freed buffers. */
	desmume_emu_record_stop(NULL);

	release_gpu_filter();
	release_cpu_filter();

	if (sHasROM)
	{
		NDS_FreeROM();
		sHasROM = FALSE;
	}

	g_free(sRomName);
	sRomName = NULL;

	if (sInitialized)
	{
		NDS_DeInit();
		sInitialized = FALSE;
	}

	/* Drop the bridge's pool reference. Any GBytes still held by GSK keep the
	 * pool alive until their release callbacks run. */
	if (sFramePool != NULL)
	{
		frame_pool_unref(sFramePool);
		sFramePool = NULL;
	}
}

gboolean
desmume_emu_load_rom(const char *path, char **error_message)
{
	if ((path == NULL) || (*path == '\0'))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("No ROM path was provided.");
		}
		return FALSE;
	}

	if (!desmume_emu_init())
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("The emulator core could not be initialised.");
		}
		return FALSE;
	}

	if (sHasROM)
	{
		desmume_emu_unload_rom();
	}

	clear_savestates();

	const int result = NDS_LoadROM(path);
	if (result < 0)
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup_printf("Could not load '%s' (core error %d).",
			                                 path, result);
		}
		return FALSE;
	}

	g_free(sRomName);
	sRomName = g_path_get_basename(path);

	/* Restart frame pacing/FPS accounting for the new ROM. */
	sFpsSecStart = 0;
	sFpsFrameCount = 0;
	sFpsValue = 0;
	sNextFrameTime = 0;
	sFrameMod3 = 0;

	sHasROM = TRUE;
	sRunning = TRUE;
	execute = true;
	desmume_emu_scan_states();
	return TRUE;
}

void
desmume_emu_unload_rom(void)
{
	if (!sHasROM)
	{
		return;
	}

	execute = false;
	sRunning = FALSE;
	NDS_FreeROM();
	sHasROM = FALSE;

	for (int slot = 0; slot < NB_STATES; ++slot)
	{
		sStateExists[slot] = FALSE;
	}

	g_free(sRomName);
	sRomName = NULL;
}

gboolean
desmume_emu_has_rom(void)
{
	return sHasROM;
}

const char *
desmume_emu_rom_name(void)
{
	return (sRomName != NULL) ? sRomName : "";
}

void
desmume_emu_set_running(gboolean running)
{
	sRunning = running && sHasROM;
	execute = (sRunning ? true : false);
}

gboolean
desmume_emu_get_running(void)
{
	return sRunning;
}

void
desmume_emu_reset(void)
{
	if (!sHasROM)
	{
		return;
	}
	NDS_Reset();
}

static void
refresh_state_exists(void)
{
	for (int slot = 0; slot < NB_STATES; ++slot)
	{
		sStateExists[slot] = (savestates[slot].exists != FALSE);
	}
}

void
desmume_emu_scan_states(void)
{
	if (!sHasROM)
	{
		return;
	}
	scan_savestates();
	refresh_state_exists();
}

gboolean
desmume_emu_state_exists(int slot)
{
	if ((slot < 0) || (slot >= NB_STATES))
	{
		return FALSE;
	}
	return sStateExists[slot];
}

gboolean
desmume_emu_save_state(int slot)
{
	if (!sHasROM || (slot < 0) || (slot >= NB_STATES))
	{
		return FALSE;
	}
	savestate_slot(slot);
	refresh_state_exists();
	return TRUE;
}

gboolean
desmume_emu_load_state(int slot)
{
	if (!sHasROM || (slot < 0) || (slot >= NB_STATES))
	{
		return FALSE;
	}
	loadstate_slot(slot);
	return TRUE;
}

gboolean
desmume_emu_screenshot(const char *path, char **error_message)
{
	if (!sHasROM || (path == NULL) || (*path == '\0'))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("No ROM is loaded.");
		}
		return FALSE;
	}

	const NDSDisplayInfo &info = GPU->GetDisplayInfo();
	if ((info.masterCustomBuffer == NULL) || (info.customWidth == 0) ||
	    (info.customHeight == 0))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("No frame is available yet.");
		}
		return FALSE;
	}

	const gsize width = (gsize)info.customWidth;
	const gsize height = (gsize)info.customHeight * 2;
	const gsize pixel_count = width * height;
	const gsize stride = width * 4;

	guchar *bgra = (guchar *)g_malloc(stride * height);
	if (info.colorFormat == NDSColorFormat_BGR555_Rev)
	{
		ColorspaceConvertBuffer555xTo8888Opaque<true, false, BESwapNone>(
			(const u16 *)info.masterCustomBuffer, (u32 *)bgra, pixel_count);
	}
	else if (info.colorFormat == NDSColorFormat_BGR666_Rev)
	{
		ColorspaceConvertBuffer6665To8888<true, false>(
			(const u32 *)info.masterCustomBuffer, (u32 *)bgra, pixel_count);
	}
	else
	{
		ColorspaceConvertBuffer888xTo8888Opaque<true, false>(
			(const u32 *)info.masterCustomBuffer, (u32 *)bgra, pixel_count);
	}

	GBytes *bytes = g_bytes_new_take(bgra, stride * height);
	GdkTexture *texture = gdk_memory_texture_new((int)width, (int)height,
	                                             GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
	                                             bytes, stride);
	g_bytes_unref(bytes);

	/* PNG goes through the texture directly; anything else (Path Settings
	 * offers every writable GdkPixbuf format) is downloaded and handed to
	 * the matching GdkPixbuf writer.  Frames are opaque, so the premultiplied
	 * download is also a valid straight-alpha image. */
	const char *extension = strrchr(path, '.');
	gboolean ok;
	if ((extension == NULL) || (g_ascii_strcasecmp(extension, ".png") == 0))
	{
		ok = gdk_texture_save_to_png(texture, path);
	}
	else
	{
		const gchar *type = extension + 1;
		if (g_ascii_strcasecmp(type, "jpg") == 0)
		{
			type = "jpeg";
		}

		guchar *rgba = (guchar *)g_malloc(stride * height);
		gdk_texture_download(texture, rgba, stride);

		GdkPixbuf *pixbuf = gdk_pixbuf_new_from_data(rgba, GDK_COLORSPACE_RGB,
		                                             TRUE, 8,
		                                             (int)width, (int)height,
		                                             (int)stride, NULL, NULL);
		GError *save_error = NULL;
		ok = (pixbuf != NULL) &&
		     gdk_pixbuf_save(pixbuf, path, type, &save_error, NULL);

		if (!ok && (save_error != NULL))
		{
			g_printerr("GTK4: screenshot failed: %s\n", save_error->message);
			g_clear_error(&save_error);
		}
		if (pixbuf != NULL)
		{
			g_object_unref(pixbuf);
		}
		g_free(rgba);
	}
	g_object_unref(texture);

	if (!ok && (error_message != NULL))
	{
		*error_message = g_strdup_printf("Could not write '%s'.", path);
	}
	return ok;
}

void
desmume_emu_set_frame_sink(DesmumeFrameSink sink, gpointer user_data)
{
	sFrameSink = sink;
	sFrameSinkData = user_data;
}

void
desmume_emu_set_screen_size_func(DesmumeScreenSizeFunc fn, gpointer user_data)
{
	sScreenSizeFunc = fn;
	sScreenSizeData = user_data;
}

/* ------------------------------------------------------------------- frame */

/* One core frame.  NDS_SkipNextFrame() is set before input/exec, matching
 * GTK3's EmuLoop: skipped frames still advance the core but ask the GPU not
 * to produce a display buffer for them. */
static void
run_core_frame(gboolean skip)
{
	if (skip)
	{
		NDS_SkipNextFrame();
	}

	/* Merge gamepad input into the same latch the keyboard writes to, exactly
	 * like GTK3's EmuSingleFrame().  get_joy_key() polls SDL itself while the
	 * joystick page is capturing a binding, so skip the normal poll then. */
	if (!sJoyCapture)
	{
		process_joystick_events(&sKeys);
	}

	if (touchpad.down)
	{
		NDS_setTouchPos(touchpad.x * 256, touchpad.y * 192);
		touchpad.down = 2;
	}
	if (touchpad.click)
	{
		NDS_releaseTouch();
		touchpad.click = 0;
	}

	apply_keys();
	NDS_beginProcessingInput();
	NDS_endProcessingInput();

	NDS_exec<false>();
	SPU_Emulate_user();
}

/* Colour-convert the core's composite buffer into `dst` as BGRA8888 with an
 * opaque alpha, `pixel_count` pixels wide (both screens stacked). */
static void
convert_frame_to_bgra(const NDSDisplayInfo &info, u32 *dst, size_t pixel_count)
{
	if (info.colorFormat == NDSColorFormat_BGR555_Rev)
	{
		ColorspaceConvertBuffer555xTo8888Opaque<true, false, BESwapNone>(
			(const u16 *)info.masterCustomBuffer, dst, pixel_count);
	}
	else if (info.colorFormat == NDSColorFormat_BGR666_Rev)
	{
		/* 18-bit output: 6 bits per channel plus a 5-bit alpha.  The frame is
		 * opaque, so the non-Opaque converter still leaves alpha at 255. */
		ColorspaceConvertBuffer6665To8888<true, false>(
			(const u32 *)info.masterCustomBuffer, dst, pixel_count);
	}
	else
	{
		ColorspaceConvertBuffer888xTo8888Opaque<true, false>(
			(const u32 *)info.masterCustomBuffer, dst, pixel_count);
	}
}

/* Run the selected CPU video filter over the current core frame and return its
 * result as a pooled BGRA8888 frame.  The filter owns both of its buffers, so
 * the conversion goes into its source buffer and the destination is copied
 * into the pool: one full-frame copy, which is the price of handing GSK a
 * GBytes (GTK3 draws straight from the destination buffer instead).  Returns
 * NULL when no frame could be produced, leaving the caller on the plain path. */
static GBytes *
run_cpu_filter(const NDSDisplayInfo &info, size_t width, size_t height,
               guchar **out_data, int *out_width, int *out_height)
{
	prepare_cpu_filter(width, height);

	convert_frame_to_bgra(info, sCpuFilter->GetSrcBufferPtr(), width * height);

	const uint32_t *filtered = sCpuFilter->RunFilter();
	const size_t dst_width = sCpuFilter->GetDstWidth();
	const size_t dst_height = sCpuFilter->GetDstHeight();

	if ((filtered == NULL) || (dst_width == 0) || (dst_height == 0))
	{
		return NULL;
	}

	const gsize dst_bytes = (gsize)dst_width * (gsize)dst_height * 4;
	GBytes *frame = frame_pool_acquire(dst_bytes, out_data);
	if (frame == NULL)
	{
		return NULL;
	}

	memcpy(*out_data, filtered, dst_bytes);
	*out_width = (int)dst_width;
	*out_height = (int)dst_height;

	return frame;
}

/* ------------------------------------------------------------------ record */

/* Size of the stacked source frame the recorder captures: the CPU filter
 * output when asked for and available, otherwise the core frame (256x384, or
 * the custom size the GPU produced).  Same rule as GTK3's RecordAV_SourceSize. */
static void
record_source_size(bool filtered, int *width, int *height)
{
	if (filtered && (sCpuFilter != NULL))
	{
		const int dst_width = (int)sCpuFilter->GetDstWidth();
		const int dst_height = (int)sCpuFilter->GetDstHeight();
		if ((dst_width > 0) && (dst_height > 0))
		{
			*width = dst_width;
			*height = dst_height;
			return;
		}
	}

	int source_width = 0;
	int source_height = 0;
	if (GPU != NULL)
	{
		const NDSDisplayInfo &info = GPU->GetDisplayInfo();
		source_width = (int)info.customWidth;
		source_height = (int)(info.customHeight * 2);
	}

	if (source_width <= 0)
	{
		source_width = 256;
	}
	if (source_height <= 0)
	{
		source_height = 384;
	}

	*width = source_width;
	*height = source_height;
}

gboolean
desmume_emu_record_ffmpeg_available(void)
{
#ifdef HAVE_FFMPEG_RECORD
	return TRUE;
#else
	return FALSE;
#endif
}

void
desmume_emu_record_encoders_free(DesmumeRecordEncoder *encoders)
{
	if (encoders == NULL)
	{
		return;
	}

	for (DesmumeRecordEncoder *entry = encoders; entry->name != NULL; ++entry)
	{
		g_free(entry->name);
		g_free(entry->label);
	}
	g_free(encoders);
}

#ifdef HAVE_FFMPEG_RECORD
static DesmumeRecordEncoder *
build_encoder_array(const std::vector<FFmpegEncoderInfo> &encoders, int *count)
{
	if (count != NULL)
	{
		*count = (int)encoders.size();
	}

	DesmumeRecordEncoder *list = g_new0(DesmumeRecordEncoder, encoders.size() + 1);
	for (size_t i = 0; i < encoders.size(); ++i)
	{
		list[i].name = g_strdup(encoders[i].name.c_str());
		list[i].label = g_strdup(FFmpegRecorder::encoderLabel(encoders[i]).c_str());
		list[i].hardware = encoders[i].hardware ? TRUE : FALSE;
	}

	return list;
}
#endif

DesmumeRecordEncoder *
desmume_emu_record_encoders(const char *container, gboolean audio, int *count)
{
	if (count != NULL)
	{
		*count = 0;
	}

#ifdef HAVE_FFMPEG_RECORD
	const std::string name = ((container != NULL) && (*container != '\0'))
		? container : std::string("matroska");

	return audio ? build_encoder_array(FFmpegRecorder::audioEncoders(name), count)
	             : build_encoder_array(FFmpegRecorder::videoEncoders(name), count);
#else
	(void)container;
	(void)audio;
	return NULL;
#endif
}

void
desmume_emu_record_output_size(const DesmumeRecordSettings *settings,
                               int *width, int *height)
{
	int out_width = 256;
	int out_height = 384;

	if (settings != NULL)
	{
		int source_width = 0;
		int source_height = 0;
		record_source_size(settings->filtered != FALSE,
		                   &source_width, &source_height);

#ifdef HAVE_FFMPEG_RECORD
		FFmpegRecorder::composedSize(source_width, source_height,
		                             settings->layout,
		                             settings->swap_screens != FALSE,
		                             settings->screen_gap,
		                             settings->rotation,
		                             &out_width, &out_height);
#else
		out_width = source_width;
		out_height = source_height;
#endif
	}

	if (width != NULL)
	{
		*width = out_width;
	}
	if (height != NULL)
	{
		*height = out_height;
	}
}

gboolean
desmume_emu_record_start_ffmpeg(const char *path,
                                const DesmumeRecordSettings *settings,
                                char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = NULL;
	}

#ifdef HAVE_FFMPEG_RECORD
	if ((path == NULL) || (*path == '\0') || (settings == NULL))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("No output file was selected.");
		}
		return FALSE;
	}

	if (desmume_emu_record_active())
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("A recording is already in progress.");
		}
		return FALSE;
	}

	FFmpegRecordConfig config;
	config.videoEncoder = (settings->video_encoder != NULL)
		? settings->video_encoder : "";
	config.audioEncoder = (settings->audio_encoder != NULL)
		? settings->audio_encoder : "";
	config.container = ((settings->container != NULL) && (*settings->container != '\0'))
		? settings->container : "matroska";
	config.videoBitrateKbps = settings->video_bitrate_kbps;
	config.audioBitrateKbps = settings->audio_bitrate_kbps;
	config.layout = settings->layout;
	config.swapScreens = (settings->swap_screens != FALSE);
	config.screenGap = settings->screen_gap;
	config.rotation = settings->rotation;

	int source_width = 0;
	int source_height = 0;
	record_source_size(settings->filtered != FALSE, &source_width, &source_height);

	FFmpegRecorder::composedSize(source_width, source_height,
	                             config.layout, config.swapScreens,
	                             config.screenGap, config.rotation,
	                             &config.width, &config.height);

	if (!sAvoutFFmpeg.begin(path, config))
	{
		if (error_message != NULL)
		{
			const std::string error = sAvoutFFmpeg.lastError();
			*error_message = g_strdup(error.empty() ? "Unknown error." : error.c_str());
		}
		sAvoutFFmpeg.clearFailure();
		return FALSE;
	}

	sRecordFiltered = (settings->filtered != FALSE);
	sRecordRawFrame.clear();
	return TRUE;
#else
	(void)path;
	(void)settings;

	if (error_message != NULL)
	{
		*error_message = g_strdup(
			"This build was configured without FFmpeg recording support.");
	}
	return FALSE;
#endif
}

gboolean
desmume_emu_record_start_x264(const char *path, char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = NULL;
	}

	if ((path == NULL) || (*path == '\0'))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("No output file was selected.");
		}
		return FALSE;
	}

	if (desmume_emu_record_active())
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("A recording is already in progress.");
		}
		return FALSE;
	}

	if (!sAvoutX264.begin(path))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup_printf("Unable to record video to '%s'.", path);
		}
		return FALSE;
	}

	return TRUE;
}

gboolean
desmume_emu_record_start_flac(const char *path, char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = NULL;
	}

	if ((path == NULL) || (*path == '\0'))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("No output file was selected.");
		}
		return FALSE;
	}

	if (desmume_emu_record_active())
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup("A recording is already in progress.");
		}
		return FALSE;
	}

	if (!sAvoutFlac.begin(path))
	{
		if (error_message != NULL)
		{
			*error_message = g_strdup_printf("Unable to record audio to '%s'.", path);
		}
		return FALSE;
	}

	return TRUE;
}

void
desmume_emu_record_stop(char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = NULL;
	}

	sAvoutX264.end();
	sAvoutFlac.end();
	sRecordRawFrame.clear();

#ifdef HAVE_FFMPEG_RECORD
	sAvoutFFmpeg.end();

	/* A failure that only shows up while the trailer is written (a codec the
	 * muxer accepted at header time but cannot finalize) is visible here for
	 * the first time; report it instead of dropping it. */
	if (sAvoutFFmpeg.hasFailed())
	{
		if (error_message != NULL)
		{
			const std::string error = sAvoutFFmpeg.lastError();
			*error_message = g_strdup(error.empty() ? "Unknown error." : error.c_str());
		}
		sAvoutFFmpeg.clearFailure();
	}
#endif

	sRecordFiltered = true;
}

gboolean
desmume_emu_record_active(void)
{
#ifdef HAVE_FFMPEG_RECORD
	if (sAvoutFFmpeg.isRecording())
	{
		return TRUE;
	}
#endif
	return (sAvoutX264.isRecording() || sAvoutFlac.isRecording()) ? TRUE : FALSE;
}

gboolean
desmume_emu_record_take_failure(char **error_message)
{
	if (error_message != NULL)
	{
		*error_message = NULL;
	}

#ifdef HAVE_FFMPEG_RECORD
	if (!sAvoutFFmpeg.hasFailed())
	{
		return FALSE;
	}

	const std::string error = sAvoutFFmpeg.lastError();
	sAvoutFFmpeg.end();
	sAvoutFFmpeg.clearFailure();
	sRecordFiltered = true;
	sRecordRawFrame.clear();

	if (error_message != NULL)
	{
		*error_message = g_strdup(error.empty() ? "Unknown error." : error.c_str());
	}
	return TRUE;
#else
	return FALSE;
#endif
}

/* Feed the pre-GPU frame to the active recorder.  `stage_data` is the
 * BGRA8888 frame the GPU stage is about to consume, i.e. the CPU filter output
 * when a filter is selected.  The x264 pipe always records the core's native
 * 15-bit buffer, exactly like GTK3. */
static void
record_capture_frame(const NDSDisplayInfo &info, const guchar *stage_data,
                     int stage_width, int stage_height)
{
	const gboolean want_x264 = sAvoutX264.isRecording();
#ifdef HAVE_FFMPEG_RECORD
	const gboolean want_ffmpeg = sAvoutFFmpeg.isRecording() && sAvoutFFmpeg.hasVideo();
#else
	const gboolean want_ffmpeg = FALSE;
#endif

	if (!want_x264 && !want_ffmpeg)
	{
		return;
	}

	if (want_x264 && (info.masterNativeBuffer16 != NULL))
	{
		sAvoutX264.updateVideo(info.masterNativeBuffer16);
	}

#ifdef HAVE_FFMPEG_RECORD
	if (want_ffmpeg)
	{
		const guchar *data = stage_data;
		int width = stage_width;
		int height = stage_height;

		if (!sRecordFiltered && (sCpuFilterType != VideoFilterTypeID_None))
		{
			/* The filter has already replaced the plain frame in its own
			 * buffer, so convert the core frame again for this recording. */
			const size_t pixel_count = (size_t)info.customWidth *
			                           (size_t)info.customHeight * 2;
			sRecordRawFrame.resize(pixel_count);
			convert_frame_to_bgra(info, sRecordRawFrame.data(), pixel_count);
			data = (const guchar *)sRecordRawFrame.data();
			width = (int)info.customWidth;
			height = (int)info.customHeight * 2;
		}

		if (data != NULL)
		{
			sAvoutFFmpeg.updateVideo(data, width, height,
			                         FFmpegCaptureFormat_BGRA8888);
		}
	}
#endif
}

/* Ceiling for the filtered frame.  Its pixels travel back to the CPU every
 * tick, so a 4K full-screen window would move ~66 MB per frame while the
 * extra detail is invisible on top of a 256x192 source; the size is scaled
 * down proportionally (keeping the aspect) when it would go over. */
#define GPU_FILTER_MAX_FRAME_PIXELS (3840.0 * 2160.0)

/* `height` is one screen: the frame holds two of them. */
static void
clamp_gpu_target_size(int *width, int *height)
{
	if ((*width < 1) || (*height < 1))
	{
		*width = 1;
		*height = 1;
		return;
	}

	const double pixels = (double)*width * (double)(*height * 2);

	if (pixels <= GPU_FILTER_MAX_FRAME_PIXELS)
	{
		return;
	}

	const double factor = sqrt(GPU_FILTER_MAX_FRAME_PIXELS / pixels);

	*width = (int)((double)*width * factor + 0.5);
	*height = (int)((double)*height * factor + 0.5);

	if (*width < 1) { *width = 1; }
	if (*height < 1) { *height = 1; }
}

/* Timing companion for DESMUME_GTK4_TIMING (which covers the widget side).
 * DESMUME_GTK4_PROFILE=1 times the stages that run per presented frame:
 *   convert - colour conversion of the core frame into the pooled buffer
 *   gpu     - WebGPU filter/presenter work, including native surface presentation
 *   present - native WGPU upload, filter chain, render and surface present
 * Prints mean/p50/p95/max every PROFILE_WINDOW frames to stderr.  Off by
 * default: no clock reads and no samples on the hot path. */
#define PROFILE_WINDOW 120

typedef struct
{
	gint64 samples[PROFILE_WINDOW];
	guint count;
	gint64 total;
} ProfileSeries;

static struct
{
	gint initialized;
	gboolean enabled;
	ProfileSeries convert;
	ProfileSeries gpu;
	ProfileSeries present;
	guint nativePresentFrames;
	guint offscreenReadbackAttempts;
	guint frames;
} sProfile;

gboolean
desmume_emu_profile_enabled(void)
{
	if (!sProfile.initialized)
	{
		sProfile.initialized = 1;

		const char *env = g_getenv("DESMUME_GTK4_PROFILE");
		sProfile.enabled = (env != NULL) &&
		                   ((g_strcmp0(env, "1") == 0) ||
		                    (g_ascii_strcasecmp(env, "true") == 0));

		if (sProfile.enabled)
		{
			g_printerr("[gtk4-profile] enabled, reporting every %d frames\n",
			           PROFILE_WINDOW);
		}
	}

	return sProfile.enabled;
}

static void
profile_add(ProfileSeries *series, gint64 usec)
{
	if (series->count < PROFILE_WINDOW)
	{
		series->samples[series->count++] = usec;
		series->total += usec;
	}
}

static gint
profile_compare(gconstpointer a, gconstpointer b)
{
	const gint64 va = *(const gint64 *)a;
	const gint64 vb = *(const gint64 *)b;
	return (va < vb) ? -1 : (va > vb) ? 1 : 0;
}

static void
profile_report(const ProfileSeries *series, const char *name)
{
	if (series->count == 0)
	{
		return;
	}

	gint64 sorted[PROFILE_WINDOW];
	memcpy(sorted, series->samples, series->count * (gsize)sizeof(gint64));
	qsort(sorted, series->count, sizeof(gint64), profile_compare);

	const gdouble mean = (gdouble)series->total / (gdouble)series->count;
	const gint64 p50 = sorted[series->count / 2];
	const gint64 p95 = sorted[(series->count * 95) / 100];
	const gint64 max = sorted[series->count - 1];

	g_printerr("[gtk4-profile] %-7s n=%3u mean=%6.0fus p50=%6" G_GINT64_FORMAT
	           "us p95=%6" G_GINT64_FORMAT "us max=%6" G_GINT64_FORMAT "us\n",
	           name, series->count, mean, p50, p95, max);
}

static void
profile_flush(void)
{
	if (++sProfile.frames < PROFILE_WINDOW)
	{
		return;
	}

	sProfile.frames = 0;
	g_printerr("[gtk4-profile] ---- %d frames ----\n", PROFILE_WINDOW);
	profile_report(&sProfile.convert, "convert");
	profile_report(&sProfile.gpu, "gpu");
	profile_report(&sProfile.present, "present");
	g_printerr("[gtk4-profile] routes native-present=%u offscreen-readback-attempts=%u\n",
	           sProfile.nativePresentFrames, sProfile.offscreenReadbackAttempts);

	sProfile.convert.count = 0;
	sProfile.convert.total = 0;
	sProfile.gpu.count = 0;
	sProfile.gpu.total = 0;
	sProfile.present.count = 0;
	sProfile.present.total = 0;
	sProfile.nativePresentFrames = 0;
	sProfile.offscreenReadbackAttempts = 0;
}

void
desmume_emu_profile_native_present(gint64 elapsed_usec)
{
	if (!desmume_emu_profile_enabled())
	{
		return;
	}

	profile_add(&sProfile.present, elapsed_usec);
	sProfile.nativePresentFrames++;
}

void
desmume_emu_profile_offscreen_readback_attempt(void)
{
	if (desmume_emu_profile_enabled())
	{
		sProfile.offscreenReadbackAttempts++;
	}
}

/* Convert the GPU's composite frame to BGRA8888 and hand it to the display.
 *
 * Performance note: without a CPU filter this writes the color conversion
 * straight into a pooled opaque BGRA8888 buffer and transfers that GBytes to
 * the sink, so no intermediate copies happen at all (ColorspaceConvertBuffer
 * *Opaque already writes alpha=0xFF, which is what GDK wants for a
 * premultiplied B8G8R8A8 image).  With a CPU video filter selected the frame
 * goes through filter/ first; see run_cpu_filter(). */
static void
present_current_frame(void)
{
	if (sFrameSink == NULL || sFramePool == NULL)
	{
		return;
	}

	const NDSDisplayInfo &info = GPU->GetDisplayInfo();
	if ((info.masterCustomBuffer == NULL) || (info.customWidth == 0) ||
	    (info.customHeight == 0))
	{
		return;
	}

	const size_t src_width = info.customWidth;
	const size_t src_height = info.customHeight * 2;

	const gboolean profiling = desmume_emu_profile_enabled();
	const gint64 frame_start = profiling ? g_get_monotonic_time() : 0;
	gint64 convert_done = 0;

	int out_width = (int)src_width;
	int out_height = (int)src_height;
	guchar *src_data = NULL;
	GBytes *frame = NULL;

	/* CPU video filter (GTK3's View > Video filter).  Its output replaces the
	 * plain frame, and becomes the input of the GPU stage below -- the same
	 * order GTK3 uses, where the WebGPU presenter reads VideoFilter's
	 * destination buffer.  A filter that cannot produce a frame falls back to
	 * the plain path for this tick. */
	if (sCpuFilterType != VideoFilterTypeID_None)
	{
		frame = run_cpu_filter(info, src_width, src_height, &src_data,
		                       &out_width, &out_height);
	}

	if (frame == NULL)
	{
		/* The Opaque converters fill alpha with 0xFF, so no alpha pass is
		 * needed. */
		const gsize src_bytes = src_width * src_height * 4;
		frame = frame_pool_acquire(src_bytes, &src_data);
		if (frame == NULL)
		{
			return;
		}

		convert_frame_to_bgra(info, (u32 *)src_data, src_width * src_height);
		out_width = (int)src_width;
		out_height = (int)src_height;
	}

	if (profiling)
	{
		convert_done = g_get_monotonic_time();
	}

	/* Recording sees the same frame the GPU stage is about to consume, which is
	 * the CPU filter output when a filter is active (GTK3's filtered mode). */
	record_capture_frame(info, src_data, out_width, out_height);

	const gint64 gpu_start = profiling ? g_get_monotonic_time() : 0;
	const gboolean profile_gpu_stage =
		(sNativeGpuFilterPresenter ||
		 (sGpuFilterReady && (sGpuFilterPresent != NULL))) ? TRUE : FALSE;

	/* P7a: run the selected GPU upscaler through the WebGPU off-screen path.
	 * The result is read back into a second pooled buffer and forwarded to the
	 * same sink, so the GSK texture path (and all layout/rotation logic) is
	 * unchanged. Any failure falls back to the unfiltered frame for this tick
	 * rather than showing a stale or black screen. */
	if (sGpuFilterReady && !sNativeGpuFilterPresenter &&
	    (sGpuFilterPresent != NULL))
	{
		const int screen_h = out_height / 2;

		/* Aim the chain at the size the screens are actually drawn at, which
		 * is what GTK3's presenter gets as its destination rectangles.  At
		 * 1x the chain would see 256x192 in and out: xBRZ blends a single
		 * neighbour instead of resolving corners, and Bicubic/Lanczos are
		 * the identity, so the filter looked far weaker than in GTK3.  The
		 * configured GPU scale factor stays a floor, so asking for extra
		 * supersampling still works. */
		int target_w = 0;
		int target_h = 0;
		const gboolean have_display_size =
			(sScreenSizeFunc != NULL) &&
			sScreenSizeFunc(&target_w, &target_h, sScreenSizeData) &&
			(target_w > 0) && (target_h > 0);

		const int floor_w = (int)((float)out_width * sGpuFilterScale + 0.5f);
		const int floor_h = (int)((float)screen_h * sGpuFilterScale + 0.5f);

		if (!have_display_size || (target_w < floor_w))
		{
			target_w = floor_w;
		}
		if (!have_display_size || (target_h < floor_h))
		{
			target_h = floor_h;
		}

		clamp_gpu_target_size(&target_w, &target_h);

		const int dst_w = target_w;
		const int dst_h = target_h * 2;
		const int dst_screen_h = target_h;

		if ((screen_h > 0) && (dst_w > 0) && (dst_screen_h > 0))
		{
			const gsize needed = (gsize)dst_w * (gsize)dst_h * 4;
			guchar *gpu_data = NULL;
			GBytes *gpu_frame = frame_pool_acquire(needed, &gpu_data);

			if (gpu_frame != NULL)
			{
				WGPUPresentRect srcRects[2];
				srcRects[0].left = 0; srcRects[0].top = 0;
				srcRects[0].right = out_width; srcRects[0].bottom = screen_h;
				srcRects[1].left = 0; srcRects[1].top = screen_h;
				srcRects[1].right = out_width; srcRects[1].bottom = out_height;

				WGPUPresentRect dstRects[2];
				dstRects[0].left = 0; dstRects[0].top = 0;
				dstRects[0].right = dst_w; dstRects[0].bottom = dst_screen_h;
				dstRects[1].left = 0; dstRects[1].top = dst_screen_h;
				dstRects[1].right = dst_w; dstRects[1].bottom = dst_h;

				desmume_emu_profile_offscreen_readback_attempt();
				const bool ok = sGpuFilterPresent->presentOffscreen(
					(const uint32_t *)src_data, out_width, out_height,
					srcRects, dstRects, NULL, 0, 0,
					(uint32_t *)gpu_data, dst_w, dst_h, NULL);

				if (ok)
				{
					g_bytes_unref(frame);
					frame = gpu_frame;
					out_width = dst_w;
					out_height = dst_h;
				}
				else
				{
					g_bytes_unref(gpu_frame);
					/* Fall through with the unfiltered frame. */
				}
			}
		}
	}

	/* Ownership of `frame` transfers to the sink. */
	sFrameSink(frame, out_width, out_height, sFrameSinkData);

	if (profiling)
	{
		profile_add(&sProfile.convert, convert_done - frame_start);

		if (profile_gpu_stage)
		{
			profile_add(&sProfile.gpu, g_get_monotonic_time() - gpu_start);
		}

		profile_flush();
	}
}

/* Number of emulated frames run per tick when the frame-rate limiter is off
 * or the boost/fast-forward key is held.  The GTK tick source fires at 60 Hz,
 * so four frames per tick gives roughly 4x speed; each tick presents the last
 * frame only, so the display rate stays manageable. */
#define DESMUME_FAST_FWD_FRAMES 4

void
desmume_emu_step(void)
{
	if (!sHasROM || !sRunning)
	{
		return;
	}

	const gint64 now = g_get_monotonic_time();
	const gboolean boost = sFastForward || sFastForwardHeld || (((sKeys >> 13) & 1) != 0);
	const gboolean throttle = sFpsLimiter && !boost;
	guint emulated = 0;

	if (!throttle)
	{
		/* No pacing: GTK3 runs the idle loop flat out here.  Our tick source
		 * is fixed at 60 Hz, so run several core frames per tick instead and
		 * present only the last one. */
		for (int i = 0; i < DESMUME_FAST_FWD_FRAMES; ++i)
		{
			run_core_frame(FALSE);
			++emulated;
		}
		present_current_frame();

		/* Resync so re-enabling the limiter does not try to catch up. */
		sNextFrameTime = 0;
		sFrameMod3 = 0;
	}
	else
	{
		if (sNextFrameTime == 0)
		{
			sNextFrameTime = now;
			sFrameMod3 = 0;
		}

		/* Fixed frameskip runs a set number of unrendered frames up front. */
		if (!sAutoFrameskip)
		{
			for (int i = 0; i < sFrameskipMax; ++i)
			{
				run_core_frame(TRUE);
				++emulated;
			}
		}

		/* The presented frame, then advance the 16/16/17 ms clock. */
		run_core_frame(FALSE);
		++emulated;
		present_current_frame();

		sFrameMod3 = (sFrameMod3 + 1) % 3;
		sNextFrameTime += (sFrameMod3 == 0) ? 16000 : 17000;

		/* Auto frameskip: catch up on ticks that arrived late.  Cap at the
		 * configured maximum; if that is still not enough, reset the clock
		 * rather than accumulating an ever-growing debt (GTK3 does the same). */
		if (sAutoFrameskip)
		{
			gint64 this_tick = g_get_monotonic_time();
			int skipped = 0;
			while (this_tick > sNextFrameTime && skipped < sFrameskipMax)
			{
				run_core_frame(TRUE);
				++emulated;
				++skipped;
				this_tick = g_get_monotonic_time();
				sFrameMod3 = (sFrameMod3 + 1) % 3;
				sNextFrameTime += (sFrameMod3 == 0) ? 16000 : 17000;
			}
			if (this_tick > sNextFrameTime)
			{
				sNextFrameTime = this_tick;
				sFrameMod3 = 0;
			}
		}
	}

	/* Rolling one-second FPS window, counting skipped frames like GTK3. */
	sFpsFrameCount += emulated;
	if (sFpsSecStart == 0)
	{
		sFpsSecStart = now;
		sFpsFrameCount = 0;
	}
	else if ((now - sFpsSecStart) >= 1000000)
	{
		sFpsValue = sFpsFrameCount;
		sFpsFrameCount = 0;
		sFpsSecStart = now;
	}
}

gboolean
desmume_emu_step_frame_advance(void)
{
	if (!sHasROM)
	{
		return FALSE;
	}

	/* A single frame must run even while paused: temporarily allow execution,
	 * then restore the caller's running state. */
	const gboolean was_running = sRunning;
	sRunning = TRUE;
	execute = true;

	run_core_frame(FALSE);
	present_current_frame();

	sRunning = was_running;
	execute = (sRunning ? true : false);

	/* Resync timing so resuming normal playback does not skip a burst. */
	sNextFrameTime = 0;
	sFrameMod3 = 0;
	return TRUE;
}

/* --------------------------------------------------------- P3d speed state */

void desmume_emu_set_fps_limiter(gboolean enabled) { sFpsLimiter = enabled; }
gboolean desmume_emu_get_fps_limiter(void) { return sFpsLimiter; }
void desmume_emu_set_auto_frameskip(gboolean enabled) { sAutoFrameskip = enabled; }
gboolean desmume_emu_get_auto_frameskip(void) { return sAutoFrameskip; }

void
desmume_emu_set_frameskip(int value)
{
	if (value < 0) value = 0;
	if (value > 9) value = 9;
	sFrameskipMax = value;
}

int desmume_emu_get_frameskip(void) { return sFrameskipMax; }

void
desmume_emu_set_fast_forward(gboolean enabled)
{
	sFastForward = enabled;
}

gboolean desmume_emu_get_fast_forward(void) { return sFastForward; }

void desmume_emu_set_fast_forward_held(gboolean held) { sFastForwardHeld = held; }

guint desmume_emu_get_fps(void) { return sFpsValue; }

/* ------------------------------------------------------------- IO registers */

guint32
desmume_emu_read_ioreg(int cpu, DesmumeIOReg reg)
{
	if (!sHasROM || (cpu < 0) || (cpu > 1))
	{
		return 0;
	}

	switch (reg)
	{
	case DESMUME_IOREG_IME:
		return MMU.reg_IME[cpu];
	case DESMUME_IOREG_IE:
		return MMU.reg_IE[cpu];
	case DESMUME_IOREG_IF:
		return (cpu == 0) ? MMU.gen_IF<0>() : MMU.gen_IF<1>();
	case DESMUME_IOREG_IPCFIFOCNT:
		return ((u16 *)(MMU.MMU_MEM[cpu][0x40]))[0x184 >> 1];
	case DESMUME_IOREG_POWCNT:
		return ((u16 *)(MMU.MMU_MEM[cpu][0x40]))[0x304 >> 1];
	case DESMUME_IOREG_SPICNT:
		return ((u16 *)(MMU.MMU_MEM[cpu][0x40]))[0x1C0 >> 1];
	default:
		return 0;
	}
}
