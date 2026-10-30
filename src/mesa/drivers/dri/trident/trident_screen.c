// SPDX-License-Identifier: MIT
/*
 * Trident classic DRI screen / driver entry points.
 * Copyright 2026 René Rebe <rene@exactco.de>  (adapted from mach64 by G. Hughes)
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

#include "drm-uapi/trident_drm.h"
#include "trident_context.h"
#include "trident_ioctl.h"
#include "trident_span.h"
#include "trident_dd.h"

static const driOptionDescription trident_driconf[] = {
	DRI_CONF_SECTION_QUALITY
		DRI_CONF_OPT_B(alpha_threshold, true,
			       "Blended texels with partial alpha drawn opaque (alpha >= 0.5) or not at all, else software")
		DRI_CONF_OPT_B(vertex_alpha_untextured, true,
			       "Textures blended by vertex alpha drawn untextured, one alpha per triangle, else software")
		DRI_CONF_OPT_B(fog_fold_dark, true,
			       "Textured fog with a fog colour one step from black in one pass, without the fog colour, else two passes")
		DRI_CONF_OPT_B(fast_minify, true,
			       "Triangles minified at every vertex sampled nearest (the mip level is near 1:1), else with the minification filter")
		DRI_CONF_OPT_B(exact_color_centers, false,
			       "Colours sampled at GL pixel centres too, else at the engine's pixel corner (half a step per pixel, faster)")
	DRI_CONF_SECTION_END
	DRI_CONF_SECTION_DEBUG
		DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
	DRI_CONF_SECTION_END
};

static char *trident_driconf_get_xml(const char *driver_name)
{
	return driGetOptionsXml(trident_driconf, ARRAY_SIZE(trident_driconf));
}

static const __DRIconfigOptionsExtension trident_config_options = {
	.base = { __DRI_CONFIG_OPTIONS, 2 },
	.xml = NULL,
	.getXml = trident_driconf_get_xml,
};

/* The display's format first when the display driver tells it; windows of
 * the other depth are redirected, the X driver uploads their swaps */
static const __DRIconfig **trident_fill_in_modes(uint64_t display_cpp)
{
	static const mesa_format formats[2] = {
		MESA_FORMAT_B5G6R5_UNORM,
		MESA_FORMAT_B8G8R8A8_UNORM
	};
	static const GLenum back_buffer_modes[] = {
		__DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
	};
	/* 16 bit hardware depth, stencil in software */
	static const uint8_t depth_bits[] = { 0, 16, 16 };
	static const uint8_t stencil_bits[] = { 0, 0, 8 };
	uint8_t msaa_samples_array[1] = { 0 };
	__DRIconfig **configs = NULL;
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(formats); i++) {
		/* 565 first, 8888 first on a 32 bpp display */
		const mesa_format f = formats[display_cpp == 4 ? 1 - i : i];
		__DRIconfig **nc;

		nc = driCreateConfigs(f,
			depth_bits, stencil_bits, ARRAY_SIZE(depth_bits),
			back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
			msaa_samples_array, ARRAY_SIZE(msaa_samples_array),
			GL_TRUE, GL_FALSE);
		configs = driConcatConfigs(configs, nc);
	}
	if (!configs)
		fprintf(stderr, "trident: error creating FBConfig\n");
	return (const __DRIconfig **)configs;
}

static void trident_dri2_flush(__DRIdrawable *drawable)
{
	tridentContextPtr tmesa;

	if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
		return;
	tmesa = drawable->driContextPriv->driverPrivate;
	tridentFlushCmdBuf(tmesa);
	tmesa->glCtx.Driver.Flush(&tmesa->glCtx, 0);
}

static const struct __DRI2flushExtensionRec tridentFlushExtension = {
	.base = { __DRI2_FLUSH, 3 },
	.flush = trident_dri2_flush,
	.invalidate = dri2InvalidateDrawable,
};

static int trident_query_renderer_integer(__DRIscreen *psp, int param,
					  unsigned int *value)
{
	tridentScreenPtr screen = psp->driverPrivate;

	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = 0x1023;	/* Trident */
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

static int trident_query_renderer_string(__DRIscreen *psp, int param,
					 const char **value)
{
	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = "René Rebe";
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = tridentGetRendererString();
		return 0;
	default:
		return -1;
	}
}

static const __DRI2rendererQueryExtension tridentRendererQueryExtension = {
	.base = { __DRI2_RENDERER_QUERY, 1 },
	.queryInteger = trident_query_renderer_integer,
	.queryString = trident_query_renderer_string,
};

static const __DRIextension *tridentScreenExtensions[] = {
	&dri2ConfigQueryExtension.base,
	&tridentFlushExtension.base,
	&tridentRendererQueryExtension.base,
	&dri2NoErrorExtension.base,
	NULL
};

static void trident_destroy_screen(__DRIscreen *driScreen)
{
	tridentScreenPtr screen = driScreen->driverPrivate;

	if (!screen)
		return;
	trident_bo_manager_fini(&screen->bom);
	driDestroyOptionInfo(&screen->optionCache);
	free(screen);
	driScreen->driverPrivate = NULL;
}

static int trident_getparam(int fd, uint32_t param, uint64_t *value)
{
	struct drm_trident_getparam gp;

	memset(&gp, 0, sizeof(gp));
	gp.param = param;
	if (drmIoctl(fd, DRM_IOCTL_TRIDENT_GETPARAM, &gp))
		return -errno;
	*value = gp.value;
	return 0;
}

static const __DRIconfig **trident_init_screen(__DRIscreen *driScreen)
{
	tridentScreenPtr screen;
	drmVersionPtr version;
	uint64_t value = 0;

	version = drmGetVersion(driScreen->fd);
	if (!version || version->version_major != 1) {
		fprintf(stderr, "trident: kernel driver %d.%d is not supported\n",
			version ? version->version_major : 0,
			version ? version->version_minor : 0);
		if (version)
			drmFreeVersion(version);
		return NULL;
	}
	drmFreeVersion(version);

	screen = calloc(1, sizeof(*screen));
	if (!screen)
		return NULL;
	screen->driScreen = driScreen;
	driScreen->driverPrivate = screen;

	if (trident_getparam(driScreen->fd, TRIDENT_PARAM_CHIP_ID, &value) ||
	    trident_getparam(driScreen->fd, TRIDENT_PARAM_VRAM_SIZE,
			     &screen->vram_size))
		goto fail;
	screen->chipset = value;
	if (trident_getparam(driScreen->fd, TRIDENT_PARAM_VRAM_AVAIL,
			     &screen->vram_avail) || !screen->vram_avail)
		screen->vram_avail = screen->vram_size;

	if (!trident_bo_manager_init(&screen->bom, driScreen->fd))
		goto fail;

	driParseOptionInfo(&screen->optionCache, trident_driconf,
			   ARRAY_SIZE(trident_driconf));

	driScreen->extensions = tridentScreenExtensions;
	driScreen->max_gl_compat_version = 13;
	if (trident_getparam(driScreen->fd, TRIDENT_PARAM_DISPLAY_CPP, &value))
		value = 0;
	return trident_fill_in_modes(value);
fail:
	free(screen);
	driScreen->driverPrivate = NULL;
	return NULL;
}

static GLboolean trident_create_buffer(__DRIscreen *driScrnPriv,
				       __DRIdrawable *driDrawPriv,
				       const struct gl_config *mesaVis,
				       GLboolean isPixmap)
{
	struct trident_framebuffer *tfb;
	mesa_format rgbFormat;

	if (isPixmap)
		return GL_FALSE;

	tfb = CALLOC_STRUCT(trident_framebuffer);
	if (!tfb)
		return GL_FALSE;

	_mesa_initialize_window_framebuffer(&tfb->base, mesaVis);
	rgbFormat = (mesaVis->redBits == 5) ? MESA_FORMAT_B5G6R5_UNORM
					    : MESA_FORMAT_B8G8R8A8_UNORM;

	tfb->color_rb[0] = trident_create_renderbuffer(rgbFormat, driDrawPriv);
	_mesa_attach_and_own_rb(&tfb->base, BUFFER_FRONT_LEFT,
				&tfb->color_rb[0]->base.Base);

	if (mesaVis->doubleBufferMode) {
		tfb->color_rb[1] = trident_create_renderbuffer(rgbFormat,
							       driDrawPriv);
		_mesa_attach_and_own_rb(&tfb->base, BUFFER_BACK_LEFT,
					&tfb->color_rb[1]->base.Base);
	}

	if (mesaVis->depthBits == 16) {
		tfb->depth_rb = trident_create_renderbuffer(MESA_FORMAT_Z_UNORM16,
							    driDrawPriv);
		_mesa_attach_and_own_rb(&tfb->base, BUFFER_DEPTH,
					&tfb->depth_rb->base.Base);
	}

	_swrast_add_soft_renderbuffers(&tfb->base, GL_FALSE, GL_FALSE,
				       mesaVis->stencilBits > 0,
				       mesaVis->accumRedBits > 0, GL_FALSE);

	driDrawPriv->driverPrivate = tfb;
	return GL_TRUE;
}

static void trident_destroy_buffer(__DRIdrawable *driDrawPriv)
{
	_mesa_reference_framebuffer(
		(struct gl_framebuffer **)&driDrawPriv->driverPrivate, NULL);
}

static const struct __DriverAPIRec trident_driver_api = {
	.InitScreen = trident_init_screen,
	.DestroyScreen = trident_destroy_screen,
	.CreateContext = tridentCreateContext,
	.DestroyContext = tridentDestroyContext,
	.CreateBuffer = trident_create_buffer,
	.DestroyBuffer = trident_destroy_buffer,
	.MakeCurrent = tridentMakeCurrent,
	.UnbindContext = tridentUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec trident_vtable = {
	.base = { __DRI_DRIVER_VTABLE, 1 },
	.vtable = &trident_driver_api,
};

static const __DRIextension *trident_driver_extensions[] = {
	&driCoreExtension.base,
	&driDRI2Extension.base,
	&trident_config_options.base,
	&trident_vtable.base,
	NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_trident(void)
{
	globalDriverAPI = &trident_driver_api;
	return trident_driver_extensions;
}
