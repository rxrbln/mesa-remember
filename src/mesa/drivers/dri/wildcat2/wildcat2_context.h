/* SPDX-License-Identifier: MIT */
/*
 * 3Dlabs Wildcat II classic DRI driver (drm/wildcat2, GBM/KMS)
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef WILDCAT2_CONTEXT_H
#define WILDCAT2_CONTEXT_H

#include "dri_util.h"
#include "main/mtypes.h"
#include "main/renderbuffer.h"
#include "swrast/s_context.h"
#include "util/driconf.h"
#include "util/u_endian.h"

#include "wildcat2_bo.h"

/* storage of DRM XRGB8888: B, G, R, X bytes, the packed format of that order on this host */
#if UTIL_ARCH_BIG_ENDIAN
#define WC2_FORMAT_XRGB	MESA_FORMAT_X8R8G8B8_UNORM
#define WC2_FORMAT_ARGB	MESA_FORMAT_A8R8G8B8_UNORM
#else
#define WC2_FORMAT_XRGB	MESA_FORMAT_B8G8R8X8_UNORM
#define WC2_FORMAT_ARGB	MESA_FORMAT_B8G8R8A8_UNORM
#endif

struct wc2_screen {
	__DRIscreen *dri;
	int fd;
	uint64_t family, cls, memsize, units;
	bool ucode;
	driOptionCache optionCache;
};

/* __DRIimage: a buffer object with the display's layout */
struct __DRIimageRec {
	struct wc2_bo *bo;
	int width, height;
	int pitch;		/* bytes */
	int dri_format;		/* __DRI_IMAGE_FORMAT_* */
	uint32_t fourcc;
	mesa_format format;
	void *loader_private;
};

struct wc2_renderbuffer {
	struct swrast_renderbuffer base;
	__DRIimage *image;	/* window buffers from the image loader */
};

static inline struct wc2_renderbuffer *wc2_renderbuffer(struct gl_renderbuffer *rb)
{
	return (struct wc2_renderbuffer *)rb;
}

struct wc2_context {
	struct gl_context ctx;	/* first: the Mesa context */
	struct wc2_screen *screen;
	__DRIcontext *dri;
	driOptionCache optionCache;
};

static inline struct wc2_context *wc2_context(struct gl_context *ctx)
{
	return (struct wc2_context *)ctx;
}

GLboolean wc2_create_context(gl_api api, const struct gl_config *visual,
			     __DRIcontext *dri, const struct __DriverContextConfig *cfg,
			     unsigned *error, void *share);
void wc2_destroy_context(__DRIcontext *dri);
GLboolean wc2_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read);
GLboolean wc2_unbind_context(__DRIcontext *dri);
void wc2_update_buffers(struct wc2_context *wctx, __DRIdrawable *drawable);
struct wc2_renderbuffer *wc2_create_renderbuffer(mesa_format format);
uint32_t wc2_layout_pitch(uint32_t width);
const __DRIextension **__driDriverGetExtensions_wildcat2(void);

#endif
