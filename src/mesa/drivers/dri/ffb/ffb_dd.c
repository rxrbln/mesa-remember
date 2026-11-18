/*
 *
 * GLX Hardware Device Driver for Sun Creator/Creator3D
 * Copyright (C) 2000, 2001 David S. Miller
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * DAVID MILLER, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 *
 *    David S. Miller <davem@redhat.com>
 */

#include <stdio.h>
#include <string.h>
#include <xf86drm.h>

#include "main/mtypes.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/texformat.h"
#include "main/glformats.h"
#include "main/readpix.h"
#include "swrast/swrast.h"
#include "util/u_endian.h"
#include "dri_imaging.h"
#include "ffb_dd.h"
#include "ffb_afb.h"
#include "ffb_span.h"
#include "ffb_context.h"
#include "ffb_clear.h"
#include "ffb_bitmap.h"
#include "ffb_state.h"
#include "ffb_tris.h"

#define FFB_DATE	"20260424"

const char *ffbGetRendererString(const ffbScreenPrivate *ffbScreen)
{
	static const char *const names[] = {
		[FFB_BOARD_FFB1] = " FFB1",
		[FFB_BOARD_FFB2] = " FFB2",
		[FFB_BOARD_FFB2PLUS] = " FFB2PLUS",
		[FFB_BOARD_AFB] = " AFB",
	};
	static char buffer[128];

	snprintf(buffer, sizeof(buffer), "Mesa DRI FFB " FFB_DATE "%s",
		 ffbScreen->board < ARRAY_SIZE(names) && names[ffbScreen->board] ?
		 names[ffbScreen->board] : "");
	return buffer;
}

/* Mesa's Driver Functions */

static const GLubyte *ffbDDGetString(struct gl_context *ctx, GLenum name)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	switch (name) {
	case GL_VENDOR:
		return (GLubyte *) "David S. Miller";

	case GL_RENDERER:
		return (GLubyte *) ffbGetRendererString(fmesa->ffbScreen);

	case GL_EXTENSIONS:
		return fmesa->imaging ? (const GLubyte *)dri_imaging_extensions(ctx) : NULL;

	default:
		return NULL;
	};
}

/* Hand the queued register writes to the kernel */
void ffbFlushCmdBuf(ffbContextPtr fmesa)
{
	ffbAfbFlushPending(fmesa);
	if (!fmesa->cmdbuf.used)
		return;

	ffb_cmdbuf_submit(&fmesa->cmdbuf, fmesa->ffbScreen->sPriv->fd,
			  fmesa->kctx);

	/* Views are bound per submission */
	fmesa->bind_dirty = GL_TRUE;
}

/*
 * Start a primitive of up to nwrites register writes.  Strips depend on
 * the vertex registers, a submission is only split between primitives.
 */
void ffbPrimBegin(ffbContextPtr fmesa, unsigned nwrites)
{
	struct ffb_cmdbuf *cb = &fmesa->cmdbuf;

	/* merged textured draws come before anything else */
	ffbAfbFlushPending(fmesa);
	ffbSyncSoftware(fmesa);
	fmesa->hw_gen++;

	if (cb->used && cb->used + 2 * nwrites > FFB_CMDBUF_FLUSH_DWORDS)
		ffbFlushCmdBuf(fmesa);

	if (fmesa->bind_dirty || fmesa->state_dirty)
		ffbSyncHardware(fmesa);
}

/* Window moves are not signalled by DRI2, pick them up per frame */
static void ffbCheckPosition(ffbContextPtr fmesa)
{
	struct ffb_renderbuffer *rb = fmesa->color_rb[0];
	struct gl_context *ctx = &fmesa->glCtx;

	if (!rb || !rb->bo || ffb_bo_query(rb->bo))
		return;

	if (rb->bo->x != fmesa->draw_x || rb->bo->y != fmesa->draw_y) {
		fmesa->draw_x = rb->bo->x;
		fmesa->draw_y = rb->bo->y;
		ffbCalcViewport(ctx);
		if (ctx->Polygon.StippleFlag)
			ffbXformAreaPattern(fmesa,
					    (const GLubyte *) ctx->PolygonStipple);
	}
}

static void ffbDDFlush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	__DRIcontext *driContext = fmesa->driContext;

	ffbSyncSoftware(fmesa);
	ffbFlushCmdBuf(fmesa);
	ffbCheckPosition(fmesa);

	/* Teardown binds the context without a drawable */
	if (fmesa->front_buffer_dirty && ctx->DrawBuffer &&
	    _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
		__DRIscreen *const screen = fmesa->ffbScreen->sPriv;

		if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
		    screen->dri2.loader->flushFrontBuffer &&
		    driContext->driDrawablePriv &&
		    driContext->driDrawablePriv->loaderPrivate) {
			fmesa->front_buffer_dirty = GL_FALSE;
			(*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
					driContext->driDrawablePriv->loaderPrivate);
		}
	}
}

static void ffbDDFinish(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct drm_ffb_wait wait;

	ffbDDFlush(ctx, 0);

	memset(&wait, 0, sizeof(wait));
	drmIoctl(fmesa->ffbScreen->sPriv->fd, DRM_IOCTL_FFB_WAIT, &wait);
}

/*
 * Textures are sampled by swrast: 4 byte RGB/RGBA texels in byte order
 * suit its fast texture path (VIS on sparc64)
 */
static mesa_format
ffbChooseTextureFormat(struct gl_context *ctx, GLenum target,
		       GLint internalFormat, GLenum format, GLenum type)
{
	switch (internalFormat) {
	case 3:
	case GL_RGB:
	case GL_RGB4:
	case GL_RGB5:
	case GL_RGB8:
	case GL_R3_G3_B2:
#if UTIL_ARCH_LITTLE_ENDIAN
		return MESA_FORMAT_R8G8B8X8_UNORM;
#else
		return MESA_FORMAT_X8B8G8R8_UNORM;
#endif
	case 4:
	case GL_RGBA:
	case GL_RGBA2:
	case GL_RGBA4:
	case GL_RGB5_A1:
	case GL_RGBA8:
		return MESA_FORMAT_RGBA_UNORM8;
	/* 8 bit texels for the Elite3D L8/A8/LA88 tiles */
	case 1:
	case GL_LUMINANCE:
	case GL_LUMINANCE4:
	case GL_LUMINANCE8:
		return MESA_FORMAT_L_UNORM8;
	case GL_ALPHA:
	case GL_ALPHA4:
	case GL_ALPHA8:
		return MESA_FORMAT_A_UNORM8;
	case GL_INTENSITY:
	case GL_INTENSITY4:
	case GL_INTENSITY8:
		return MESA_FORMAT_I_UNORM8;
	case 2:
	case GL_LUMINANCE_ALPHA:
	case GL_LUMINANCE4_ALPHA4:
	case GL_LUMINANCE8_ALPHA8:
		return MESA_FORMAT_LA_UNORM8;
	default:
		return _mesa_choose_tex_format(ctx, target, internalFormat,
					       format, type);
	}
}

/*
 * Occlusion queries by the pick hit detection of the Elite3D, which has no
 * sample counter: GL_SAMPLES_PASSED reports 1 for a hit, plus the exact
 * count of software rendered spans.
 */
static GLboolean ffbPick(ffbContextPtr fmesa, uint32_t op)
{
	struct drm_ffb_pick req;

	memset(&req, 0, sizeof(req));
	req.ctx_id = fmesa->kctx;
	req.op = op;
	if (drmIoctl(fmesa->ffbScreen->sPriv->fd, DRM_IOCTL_FFB_PICK, &req))
		return GL_FALSE;
	return req.result != 0;
}

static void ffbBeginQuery(struct gl_context *ctx, struct gl_query_object *q)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	ffbSyncSoftware(fmesa);
	ffbFlushCmdBuf(fmesa);
	ffbPick(fmesa, FFB_PICK_BEGIN);
}

static void ffbEndQuery(struct gl_context *ctx, struct gl_query_object *q)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	/* software rendered spans count in q->Result */
	ffbSyncSoftware(fmesa);
	ffbFlushCmdBuf(fmesa);
	if (ffbPick(fmesa, FFB_PICK_END) && !q->Result)
		q->Result = 1;
	if (q->Target != GL_SAMPLES_PASSED)
		q->Result = q->Result != 0;
	q->Ready = GL_TRUE;
}

/*
 * Imaging subset (SGI_color_table, EXT_convolution, EXT_histogram,
 * SGI_color_matrix) on the host: the Elite3D has no imaging stage, Sun's
 * oglSUNWafb applies the pixel transfer in the GL core (oglApplyPixelTransfer)
 * and draws the result; the float microcode has no pixel opcode
 */
static bool ffb_imaging(struct gl_context *ctx, GLenum format)
{
	return FFB_CONTEXT(ctx)->imaging && _mesa_is_color_format(format) &&
	       format != GL_COLOR_INDEX && dri_imaging_active(ctx);
}

static void ffbDDDrawPixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			    GLenum format, GLenum type, const struct gl_pixelstore_attrib *unpack,
			    const GLvoid *pixels)
{
	if (ffb_imaging(ctx, format))
		dri_imaging_draw_pixels(ctx, x, y, w, h, format, type, unpack, pixels);
	else
		_swrast_DrawPixels(ctx, x, y, w, h, format, type, unpack, pixels);
}

static void ffbDDCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy, GLsizei w,
			    GLsizei h, GLint dstx, GLint dsty, GLenum type)
{
	if (type == GL_COLOR && ffb_imaging(ctx, GL_RGBA))
		dri_imaging_copy_pixels(ctx, srcx, srcy, w, h, dstx, dsty);
	else
		_swrast_CopyPixels(ctx, srcx, srcy, w, h, dstx, dsty, type);
}

static void ffbDDReadPixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			    GLenum format, GLenum type, const struct gl_pixelstore_attrib *pack,
			    GLvoid *pixels)
{
	if (ffb_imaging(ctx, format))
		dri_imaging_read_pixels(ctx, x, y, w, h, format, type, pack, pixels);
	else
		_mesa_readpixels(ctx, x, y, w, h, format, type, pack, pixels);
}

void ffbDDInitDriverFuncs(struct dd_function_table *functions)
{
	functions->BeginQuery = ffbBeginQuery;
	functions->EndQuery = ffbEndQuery;
	functions->ChooseTextureFormat = ffbChooseTextureFormat;
	functions->GetString	= ffbDDGetString;
	functions->Clear	= ffbDDClear;
	functions->Flush	= ffbDDFlush;
	functions->Finish	= ffbDDFinish;
	functions->Bitmap	= ffbDDBitmap;
	functions->DrawPixels	= ffbDDDrawPixels;
	functions->CopyPixels	= ffbDDCopyPixels;
	functions->ReadPixels	= ffbDDReadPixels;
	ffbAfbInitTextureFuncs(functions);
}
