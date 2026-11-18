// SPDX-License-Identifier: MIT
/*
 * DEC TGA / TGA2 classic DRI screen and driver entry points.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the trident driver)
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/formats.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/driconf.h"
#include "utils.h"
#include "GL/internal/dri_interface.h"

#include "drm-uapi/tga_drm.h"
#include "tga_context.h"

static const driOptionDescription tga_driconf[] = {
	DRI_CONF_SECTION_DEBUG
		DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
	DRI_CONF_SECTION_END
};

static char *tga_driconf_get_xml(const char *driver_name)
{
	return driGetOptionsXml(tga_driconf, ARRAY_SIZE(tga_driconf));
}

static const __DRIconfigOptionsExtension tga_config_options = {
	.base = { __DRI_CONFIG_OPTIONS, 2 },
	.xml = NULL,
	.getXml = tga_driconf_get_xml,
};

/* 24-bit colour in 32-bit pixels or 3/3/2 on 8-plane boards (the vendor's
 * R3@5 G3@2 B2@0 pixel formats), Z24 + stencil 8 in one 32-bit word */
static mesa_format tga_color_format(int cpp)
{
	return cpp == 1 ? MESA_FORMAT_B2G3R3_UNORM : MESA_FORMAT_B8G8R8X8_UNORM;
}

static const __DRIconfig **tga_fill_in_modes(int cpp)
{
	static const GLenum back_buffer_modes[] = {
		__DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
	};
	static const uint8_t depth_bits[] = { 0, 24, 24 };
	static const uint8_t stencil_bits[] = { 0, 0, 8 };
	uint8_t msaa_samples_array[1] = { 0 };
	__DRIconfig **configs;

	configs = driCreateConfigs(tga_color_format(cpp),
		depth_bits, stencil_bits, ARRAY_SIZE(depth_bits),
		back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
		msaa_samples_array, ARRAY_SIZE(msaa_samples_array),
		GL_TRUE, GL_FALSE);
	if (!configs)
		fprintf(stderr, "tga: error creating FBConfig\n");
	return (const __DRIconfig **)configs;
}

static void tga_dri2_flush(__DRIdrawable *drawable)
{
	tgaContextPtr tmesa;

	if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
		return;
	tmesa = drawable->driContextPriv->driverPrivate;
	tgaFlushCmdBuf(tmesa);
	tmesa->glCtx.Driver.Flush(&tmesa->glCtx, 0);
	if (tmesa->stats && ++tmesa->stat_frames == 50) {
		fprintf(stderr, "tga: per frame %u states %u triangles %u spans, "
			"CPU Z %llu pixels in %llu pass, %u spans all pass\n",
			(tmesa->cmdbuf.pkt_count[TGA_PKT_STATE] -
			 tmesa->stat_states) / 50,
			tmesa->stat_tris / 50, tmesa->stat_spans / 50,
			(unsigned long long)tmesa->stat_pix_in / 50,
			(unsigned long long)tmesa->stat_pix_pass / 50,
			tmesa->stat_full / 50);
		tmesa->stat_frames = tmesa->stat_tris = tmesa->stat_spans = 0;
		tmesa->stat_full = 0;
		tmesa->stat_states = tmesa->cmdbuf.pkt_count[TGA_PKT_STATE];
		tmesa->stat_pix_in = tmesa->stat_pix_pass = 0;
	}
}

static const struct __DRI2flushExtensionRec tgaFlushExtension = {
	.base = { __DRI2_FLUSH, 3 },
	.flush = tga_dri2_flush,
	.invalidate = dri2InvalidateDrawable,
};

static int tga_query_renderer_integer(__DRIscreen *psp, int param,
				      unsigned int *value)
{
	tgaScreenPtr screen = psp->driverPrivate;

	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = 0x1011;	/* DEC */
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = screen->chipset;
		return 0;
	case __DRI2_RENDERER_ACCELERATED:
		value[0] = 1;
		return 0;
	case __DRI2_RENDERER_VIDEO_MEMORY:
		value[0] = screen->vram_size >> 20;
		return 0;
	case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
		value[0] = 0;
		return 0;
	default:
		return driQueryRendererIntegerCommon(psp, param, value);
	}
}

static int tga_query_renderer_string(__DRIscreen *psp, int param,
				     const char **value)
{
	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = "René Rebe";
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = tgaGetRendererString(psp->driverPrivate);
		return 0;
	default:
		return -1;
	}
}

static const __DRI2rendererQueryExtension tgaRendererQueryExtension = {
	.base = { __DRI2_RENDERER_QUERY, 1 },
	.queryInteger = tga_query_renderer_integer,
	.queryString = tga_query_renderer_string,
};

static const __DRIextension *tgaScreenExtensions[] = {
	&dri2ConfigQueryExtension.base,
	&tgaFlushExtension.base,
	&tgaRendererQueryExtension.base,
	&dri2NoErrorExtension.base,
	NULL
};

static void tga_destroy_screen(__DRIscreen *driScreen)
{
	tgaScreenPtr screen = driScreen->driverPrivate;

	if (!screen)
		return;
	tga_bo_manager_fini(&screen->bom);
	driDestroyOptionInfo(&screen->optionCache);
	free(screen);
	driScreen->driverPrivate = NULL;
}

static int tga_getparam(int fd, uint32_t param, uint64_t *value)
{
	struct drm_tga_getparam gp;

	memset(&gp, 0, sizeof(gp));
	gp.param = param;
	if (drmIoctl(fd, DRM_IOCTL_TGA_GETPARAM, &gp))
		return -errno;
	*value = gp.value;
	return 0;
}

static const __DRIconfig **tga_init_screen(__DRIscreen *driScreen)
{
	tgaScreenPtr screen;
	drmVersionPtr version;
	uint64_t chip = 0, rev = 0, board = 0, cpp = 0;

	version = drmGetVersion(driScreen->fd);
	if (!version || version->version_major != 1) {
		fprintf(stderr, "tga: kernel driver %d.%d is not supported\n",
			version ? version->version_major : 0,
			version ? version->version_minor : 0);
		if (version)
			drmFreeVersion(version);
		return NULL;
	}
	screen = calloc(1, sizeof(*screen));
	if (!screen) {
		drmFreeVersion(version);
		return NULL;
	}
	screen->full_spans = version->version_minor >= 1;
	drmFreeVersion(version);
	screen->driScreen = driScreen;
	driScreen->driverPrivate = screen;

	if (tga_getparam(driScreen->fd, TGA_PARAM_CHIP_ID, &chip) ||
	    tga_getparam(driScreen->fd, TGA_PARAM_REVISION, &rev) ||
	    tga_getparam(driScreen->fd, TGA_PARAM_BOARD, &board) ||
	    tga_getparam(driScreen->fd, TGA_PARAM_DISPLAY_CPP, &cpp) ||
	    tga_getparam(driScreen->fd, TGA_PARAM_VRAM_SIZE, &screen->vram_size))
		goto fail;
	screen->chipset = chip;
	screen->revision = rev;
	screen->board = board;
	if (tga_getparam(driScreen->fd, TGA_PARAM_VRAM_AVAIL,
			 &screen->vram_avail) || !screen->vram_avail)
		screen->vram_avail = screen->vram_size;

	if (cpp != 1 && cpp != 4) {
		fprintf(stderr, "tga: display of %u bytes per pixel\n", (unsigned)cpp);
		goto fail;
	}
	screen->cpp = cpp;

	if (!tga_bo_manager_init(&screen->bom, driScreen->fd))
		goto fail;

	driParseOptionInfo(&screen->optionCache, tga_driconf,
			   ARRAY_SIZE(tga_driconf));

	driScreen->extensions = tgaScreenExtensions;
	driScreen->max_gl_compat_version = 13;
	return tga_fill_in_modes(cpp);
fail:
	free(screen);
	driScreen->driverPrivate = NULL;
	return NULL;
}

static GLboolean tga_create_buffer(__DRIscreen *driScrnPriv,
				   __DRIdrawable *driDrawPriv,
				   const struct gl_config *mesaVis,
				   GLboolean isPixmap)
{
	tgaScreenPtr screen = driScrnPriv->driverPrivate;
	const mesa_format format = tga_color_format(screen->cpp);
	struct tga_framebuffer *tfb;

	if (isPixmap)
		return GL_FALSE;

	tfb = CALLOC_STRUCT(tga_framebuffer);
	if (!tfb)
		return GL_FALSE;

	_mesa_initialize_window_framebuffer(&tfb->base, mesaVis);

	tfb->color_rb[0] = tga_create_renderbuffer(format, driDrawPriv);
	_mesa_attach_and_own_rb(&tfb->base, BUFFER_FRONT_LEFT,
				&tfb->color_rb[0]->base.Base);

	if (mesaVis->doubleBufferMode) {
		tfb->color_rb[1] = tga_create_renderbuffer(format, driDrawPriv);
		_mesa_attach_and_own_rb(&tfb->base, BUFFER_BACK_LEFT,
					&tfb->color_rb[1]->base.Base);
	}

	/* Z in bits 23:0, stencil in 31:24 of one word, as the engine has it */
	if (mesaVis->depthBits == 24) {
		tfb->depth_rb = tga_create_renderbuffer(MESA_FORMAT_Z24_UNORM_S8_UINT,
							driDrawPriv);
		_mesa_attach_and_own_rb(&tfb->base, BUFFER_DEPTH,
					&tfb->depth_rb->base.Base);
		if (mesaVis->stencilBits)
			_mesa_attach_and_reference_rb(&tfb->base, BUFFER_STENCIL,
						      &tfb->depth_rb->base.Base);
	}

	_swrast_add_soft_renderbuffers(&tfb->base, GL_FALSE, GL_FALSE, GL_FALSE,
				       mesaVis->accumRedBits > 0, GL_FALSE);

	driDrawPriv->driverPrivate = tfb;
	return GL_TRUE;
}

static void tga_destroy_buffer(__DRIdrawable *driDrawPriv)
{
	_mesa_reference_framebuffer(
		(struct gl_framebuffer **)&driDrawPriv->driverPrivate, NULL);
}

static const struct __DriverAPIRec tga_driver_api = {
	.InitScreen = tga_init_screen,
	.DestroyScreen = tga_destroy_screen,
	.CreateContext = tgaCreateContext,
	.DestroyContext = tgaDestroyContext,
	.CreateBuffer = tga_create_buffer,
	.DestroyBuffer = tga_destroy_buffer,
	.MakeCurrent = tgaMakeCurrent,
	.UnbindContext = tgaUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec tga_vtable = {
	.base = { __DRI_DRIVER_VTABLE, 1 },
	.vtable = &tga_driver_api,
};

static const __DRIextension *tga_driver_extensions[] = {
	&driCoreExtension.base,
	&driDRI2Extension.base,
	&tga_config_options.base,
	&tga_vtable.base,
	NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_tga(void)
{
	globalDriverAPI = &tga_driver_api;
	return tga_driver_extensions;
}
