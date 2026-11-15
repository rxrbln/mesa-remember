// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 renderbuffers
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * DRI2 / CARD buffers: SYSTEM ones drawn by swrast in place, CARD ones (colour, depth with
 * the depth feature) through a SYSTEM stage; card rows run top first as the 2D engine's.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/fbobject.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"

#include "visfx_context.h"

/* window buffers keep X's row order (top first), FBO buffers GL's */
bool visfx_rb_flipped(const struct visfx_renderbuffer *vrb)
{
	return vrb->winsys || visfx_rb_on_card(vrb);
}

/* the depth / stencil renderbuffer of fb */
struct visfx_renderbuffer *visfx_fb_ds(struct gl_framebuffer *fb)
{
	struct visfx_renderbuffer *vrb = fb ? visfx_renderbuffer(fb->Attachment[BUFFER_DEPTH].Renderbuffer)
					    : NULL;

	return vrb ? vrb : fb ? visfx_renderbuffer(fb->Attachment[BUFFER_STENCIL].Renderbuffer) : NULL;
}

static void visfx_rb_release(struct visfx_renderbuffer *vrb)
{
	visfx_bo_reference(&vrb->bo, NULL);
	visfx_bo_reference(&vrb->stage, NULL);
	vrb->host_valid = vrb->host_dirty = vrb->noxfer = false;
	vrb->pitch = 0;
}

static void visfx_xfer_failed(struct visfx_context *vctx, struct visfx_renderbuffer *vrb,
			      const char *dir, int err)
{
	if (!vctx->warned_xfer)
		fprintf(stderr, "visfx: %ux%u transfer %s failed (%s): host copy only\n",
			vrb->base.Base.Width, vrb->base.Base.Height, dir, strerror(-err));
	vctx->warned_xfer = true;
	vrb->noxfer = true;
	vrb->host_valid = true;
	vrb->host_dirty = false;
}

/* the DRI2 buffer buf becomes vrb's storage; false: host storage only */
bool visfx_rb_set_dri2(struct visfx_context *vctx, struct visfx_renderbuffer *vrb,
		       const __DRIbuffer *buf)
{
	struct visfx_bo *bo;

	if (vrb->bo && vrb->bo->name == buf->name) {
		if (vrb->bo->domain == VISFX_GEM_SYSTEM)
			vrb->pitch = buf->pitch;
		return true;
	}
	visfx_rb_release(vrb);
	free(vrb->base.Buffer);
	vrb->base.Buffer = NULL;
	if (!buf->name)
		return false;
	bo = visfx_bo_open_name(vctx->screen->fd, buf->name);
	if (!bo)
		return false;
	if (bo->domain == VISFX_GEM_SYSTEM) {
		vrb->pitch = buf->pitch;
	} else if (!bo->bmap) {
		fprintf(stderr, "visfx: DRI2 card buffer %u without buffer map\n", buf->name);
		visfx_bo_reference(&bo, NULL);
		return false;
	}
	vrb->bo = bo;
	return true;
}

/* host storage of a colour buffer without a usable object */
static GLubyte *visfx_rb_soft_host(struct visfx_renderbuffer *vrb)
{
	struct gl_renderbuffer *rb = &vrb->base.Base;

	if (!vrb->base.Buffer)
		vrb->base.Buffer = calloc(1, MAX2((size_t)rb->Width * rb->Height * 4, 4));
	vrb->pitch = rb->Width * 4;
	return vrb->base.Buffer;
}

static struct visfx_bo *visfx_rb_stage(struct visfx_context *vctx, struct visfx_renderbuffer *vrb)
{
	struct gl_renderbuffer *rb = &vrb->base.Base;
	const uint64_t need = (uint64_t)rb->Width * rb->Height * 4;

	if (vrb->stage && vrb->stage->size >= need && vrb->pitch == rb->Width * 4)
		return vrb->stage;
	visfx_bo_reference(&vrb->stage, NULL);
	vrb->host_valid = vrb->host_dirty = false;
	vrb->stage = visfx_bo_create_system(vctx->screen->fd, MAX2(need, 4096));
	if (vrb->stage && !visfx_bo_map(vrb->stage))
		visfx_bo_reference(&vrb->stage, NULL);
	vrb->pitch = rb->Width * 4;
	return vrb->stage;
}

/* storage rows [y0, y0 + h) of a CARD buffer into its stage (GL rows of the map) */
static void visfx_rb_fetch(struct visfx_context *vctx, struct visfx_renderbuffer *vrb, GLuint y,
			   GLuint h, bool whole)
{
	struct gl_renderbuffer *rb = &vrb->base.Base;
	GLuint cy;
	int ret;

	if (vrb->host_valid || vrb->noxfer)
		return;
	visfx_rb_make_real(vctx, vrb);
	if (whole) {
		y = 0;
		h = rb->Height;
	}
	cy = visfx_rb_flipped(vrb) ? rb->Height - (y + h) : y;
	/* the kernel drains the FIFO before a transfer: our packets go first */
	visfx_cmd_flush(vctx, 0);
	ret = visfx_xfer(vctx->screen->fd, VISFX_XFER_TO_HOST, vrb->bo, vrb->stage,
			 (uint64_t)cy * vrb->pitch, vrb->pitch, 0, cy, rb->Width, h);
	if (ret)
		visfx_xfer_failed(vctx, vrb, "from the card", ret);
	else if (whole)
		vrb->host_valid = true;
}

/*
 * Raw 32 bit words through the host data port (legoVmToFb_FullDepthBlt, the texel writer's
 * 30 word bursts): XFER keeps only 24 bits of a pixel, Z words need all 32
 */
static bool visfx_upload_words(struct visfx_context *vctx, const struct visfx_bo *bo,
			       const GLubyte *src, unsigned pitch, unsigned w, unsigned h)
{
	const unsigned row_dw = w + DIV_ROUND_UP(w, VISFX_TEX_BURST) + 2;
	const unsigned setup_dw = 8 * 2 + 3, end_dw = 2;
	unsigned rows, y0, y, x;

	if (setup_dw + end_dw + row_dw > vctx->max_dw)
		return false;
	rows = (vctx->max_dw - setup_dw - end_dw) / row_dw;
	for (y0 = 0; y0 < h; y0 += rows) {
		const unsigned n = MIN2(rows, h - y0);

		if (!visfx_cmd_space(vctx, setup_dw + end_dw + n * row_dw))
			return false;
		visfx_2d_begin(vctx);
		visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_BEGIN);
		visfx_reg(vctx, VISFX_CMD, bo->fmt << 24);
		visfx_reg(vctx, VISFX_PMASK, 0xffffffff);
		visfx_reg(vctx, VISFX_PIX_OFFSET, 0);
		visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
		visfx_out(vctx, 0);
		visfx_out(vctx, VISFX_XY(w, h));
		visfx_reg(vctx, VISFX_CLIP_REC, 0);
		visfx_reg(vctx, VISFX_ROP, 0);
		visfx_reg(vctx, VISFX_REG_9211E8, 0);
		visfx_reg(vctx, VISFX_DST_BMAP, bo->bmap);
		for (y = y0; y < y0 + n; y++) {
			const uint32_t *s = (const uint32_t *)(const void *)(src + (size_t)y * pitch);

			visfx_reg(vctx, VISFX_HOST_START, y << 16);
			for (x = 0; x < w; x++) {
				if (!(x % VISFX_TEX_BURST))
					visfx_out(vctx, VISFX_PKT(MIN2(VISFX_TEX_BURST, w - x),
								  VISFX_HOST_DATA));
				visfx_out(vctx, s[x]);
			}
		}
		visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_END);
	}
	return true;
}

/* CPU writes of a CARD buffer to the card before the card or X uses it */
void visfx_rb_push(struct visfx_context *vctx, struct visfx_renderbuffer *vrb)
{
	struct gl_renderbuffer *rb;
	int ret;

	if (!visfx_rb_on_card(vrb) || !vrb->host_dirty || !vrb->stage || vrb->noxfer)
		return;
	rb = &vrb->base.Base;
	if (vrb->ds) {
		/* inferred: the Z surface takes host data words as a 32 bpp destination */
		if (!visfx_upload_words(vctx, vrb->bo, vrb->stage->map, vrb->pitch, rb->Width,
					rb->Height))
			visfx_xfer_failed(vctx, vrb, "to the card", -EINVAL);
		vrb->host_dirty = false;
		return;
	}
	visfx_cmd_flush(vctx, 0);
	ret = visfx_xfer(vctx->screen->fd, VISFX_XFER_TO_CARD, vrb->bo, vrb->stage, 0, vrb->pitch,
			 0, 0, rb->Width, rb->Height);
	if (ret)
		visfx_xfer_failed(vctx, vrb, "to the card", ret);
	vrb->host_dirty = false;
}

/* a mapped SYSTEM object of at least size bytes in vctx->scratch */
bool visfx_scratch(struct visfx_context *vctx, uint64_t size)
{
	if (vctx->scratch && vctx->scratch->size >= size)
		return true;
	visfx_bo_reference(&vctx->scratch, NULL);
	vctx->scratch = visfx_bo_create_system(vctx->screen->fd, MAX2(size, 64 * 1024));
	if (vctx->scratch && !visfx_bo_map(vctx->scratch))
		visfx_bo_reference(&vctx->scratch, NULL);
	return vctx->scratch != NULL;
}

/* the card drew into vrb: the stage is stale */
void visfx_rb_card_drawn(struct visfx_renderbuffer *vrb)
{
	if (!vrb->noxfer)
		vrb->host_valid = false;
}

void visfx_sync_framebuffer(struct visfx_context *vctx, struct gl_framebuffer *fb)
{
	unsigned i;

	if (!fb)
		return;
	for (i = 0; i < BUFFER_COUNT; i++) {
		struct visfx_renderbuffer *vrb = visfx_renderbuffer(fb->Attachment[i].Renderbuffer);

		/* X and other clients see real pixels */
		visfx_rb_make_real(vctx, vrb);
		visfx_rb_push(vctx, vrb);
	}
}

static void visfx_map_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb, GLuint x,
				   GLuint y, GLuint w, GLuint h, GLbitfield mode, GLubyte **out_map,
				   GLint *out_stride, bool flip_y)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct visfx_renderbuffer *vrb = visfx_renderbuffer(rb);
	GLubyte *base = NULL;

	/* host-only depth / stencil and FBO buffers in swrast storage */
	if (!vrb || (!vrb->winsys && !visfx_rb_on_card(vrb))) {
		_swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode, out_map, out_stride, flip_y);
		return;
	}
	if (vrb->bo && vrb->bo->domain == VISFX_GEM_SYSTEM) {
		base = visfx_bo_map(vrb->bo);
		/* unusable until the next DRI2 buffer: host storage meanwhile */
		if (!base || vrb->pitch < rb->Width * 4 ||
		    (uint64_t)vrb->pitch * rb->Height > vrb->bo->size) {
			fprintf(stderr, "visfx: DRI2 buffer of %llu bytes, pitch %u not usable for %ux%u\n",
				(unsigned long long)vrb->bo->size, vrb->pitch, rb->Width, rb->Height);
			visfx_bo_reference(&vrb->bo, NULL);
			base = NULL;
		}
	} else if (visfx_rb_on_card(vrb) && visfx_rb_stage(vctx, vrb)) {
		visfx_rb_fetch(vctx, vrb, y, h, mode != GL_MAP_READ_BIT);
		base = vrb->stage->map;
	}
	if (!base)
		base = visfx_rb_soft_host(vrb);
	if (!base) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}
	if (visfx_rb_flipped(vrb)) {
		*out_map = base + (GLint)(rb->Height - 1 - y) * vrb->pitch + x * 4;
		*out_stride = -(GLint)vrb->pitch;
	} else {
		*out_map = base + (GLint)y * vrb->pitch + x * 4;
		*out_stride = vrb->pitch;
	}
	vrb->map_mode = mode;
}

static void visfx_unmap_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct visfx_renderbuffer *vrb = visfx_renderbuffer(rb);

	if (!vrb || (!vrb->winsys && !visfx_rb_on_card(vrb))) {
		_swrast_unmap_soft_renderbuffer(ctx, rb);
		return;
	}
	if ((vrb->map_mode & GL_MAP_WRITE_BIT) && visfx_rb_on_card(vrb) && vrb->stage && !vrb->noxfer)
		vrb->host_dirty = true;
	vrb->map_mode = 0;
}

void visfx_span_render_start(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;

	visfx_prepare_render(vctx);
	if (fb && _mesa_is_winsys_fbo(fb) && _mesa_is_front_buffer_drawing(fb))
		vctx->front_dirty = true;
	_swrast_span_render_start(ctx);
}

void visfx_span_render_finish(struct gl_context *ctx)
{
	_swrast_span_render_finish(ctx);
}

static void visfx_delete_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct visfx_renderbuffer *vrb = (struct visfx_renderbuffer *)rb;

	visfx_rb_release(vrb);
	free(vrb->base.Buffer);
	vrb->base.Buffer = NULL;
	_mesa_delete_renderbuffer(ctx, rb);
}

/* window colour buffers: the storage is the DRI2 buffer, only the size follows */
static GLboolean visfx_winsys_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
				      GLenum internalFormat, GLuint width, GLuint height)
{
	struct visfx_renderbuffer *vrb = (struct visfx_renderbuffer *)rb;

	(void)ctx;
	(void)internalFormat;
	if (rb->Width != width || rb->Height != height) {
		vrb->host_valid = vrb->host_dirty = false;
		free(vrb->base.Buffer);
		vrb->base.Buffer = NULL;
	}
	rb->Width = width;
	rb->Height = height;
	return GL_TRUE;
}

/* colour formats a CARD image surface holds: 32 bpp 0x00RRGGBB, no alpha planes */
static bool visfx_card_color_format(GLenum internalFormat)
{
	switch (internalFormat) {
	case GL_RGB:
	case GL_R3_G3_B2:
	case GL_RGB4:
	case GL_RGB5:
	case GL_RGB8:
		return true;
	default:
		return false;
	}
}

/* FBO buffers and window depth/stencil: CARD surface first, swrast storage else */
static GLboolean visfx_rb_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
				  GLenum internalFormat, GLuint width, GLuint height)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct visfx_renderbuffer *vrb = (struct visfx_renderbuffer *)rb;
	const bool hw = width && height &&
			(visfx_has(vctx, VISFX_F_CLEAR) || visfx_has_draw(vctx));
	const GLenum base = _mesa_base_fbo_format(ctx, internalFormat);

	visfx_rb_release(vrb);
	free(vrb->base.Buffer);
	vrb->base.Buffer = NULL;
	vrb->ds = base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL || base == GL_STENCIL_INDEX;

	if (hw && !vrb->ds && visfx_card_color_format(internalFormat)) {
		vrb->bo = visfx_bo_create_card(vctx->screen->fd, VISFX_SURF_IMAGE, width, height, 0);
		if (vrb->bo) {
			rb->Format = VISFX_FORMAT_XRGB;
			rb->InternalFormat = internalFormat;
			rb->_BaseFormat = GL_RGB;
			rb->Width = width;
			rb->Height = height;
			return GL_TRUE;
		}
		if (vctx->debug)
			fprintf(stderr, "visfx: no %ux%u CARD image surface, swrast storage\n",
				width, height);
	}
	/* Z words depth << 8 | stencil as Mesa's S8_UINT_Z24 / X8_UINT_Z24 (inferred layout) */
	if (width && height && visfx_has(vctx, VISFX_F_DEPTH) &&
	    (base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL)) {
		vrb->bo = visfx_bo_create_card(vctx->screen->fd, VISFX_SURF_DEPTH, width, height, 0);
		if (vrb->bo) {
			rb->Format = base == GL_DEPTH_STENCIL ? MESA_FORMAT_S8_UINT_Z24_UNORM
							      : MESA_FORMAT_X8_UINT_Z24_UNORM;
			rb->InternalFormat = internalFormat;
			rb->_BaseFormat = base;
			rb->Width = width;
			rb->Height = height;
			return GL_TRUE;
		}
		if (vctx->debug)
			fprintf(stderr, "visfx: no %ux%u CARD depth surface\n", width, height);
	}
	return vctx->soft_storage(ctx, rb, internalFormat, width, height);
}

static struct visfx_renderbuffer *visfx_alloc_rb(GLuint name)
{
	struct visfx_renderbuffer *vrb = calloc(1, sizeof(*vrb));

	if (!vrb)
		return NULL;
	_mesa_init_renderbuffer(&vrb->base.Base, name);
	vrb->base.Base.ClassID = VISFX_RB_CLASS;
	vrb->base.Base.Delete = visfx_delete_renderbuffer;
	vrb->base.Base.AllocStorage = visfx_rb_storage;
	return vrb;
}

struct visfx_renderbuffer *visfx_create_winsys_renderbuffer(mesa_format format)
{
	struct visfx_renderbuffer *vrb = visfx_alloc_rb(0);
	struct gl_renderbuffer *rb;

	if (!vrb)
		return NULL;
	rb = &vrb->base.Base;
	vrb->winsys = true;
	rb->Format = format;
	rb->_BaseFormat = _mesa_get_format_base_format(format);
	rb->InternalFormat = rb->_BaseFormat;
	rb->AllocStorage = visfx_winsys_storage;
	return vrb;
}

struct visfx_renderbuffer *visfx_create_ds_renderbuffer(GLenum internal_format)
{
	struct visfx_renderbuffer *vrb = visfx_alloc_rb(0);
	struct gl_renderbuffer *rb;

	if (!vrb)
		return NULL;
	rb = &vrb->base.Base;
	vrb->ds = true;
	rb->InternalFormat = internal_format;
	rb->_BaseFormat = internal_format == GL_DEPTH24_STENCIL8_EXT ? GL_DEPTH_STENCIL
								     : GL_DEPTH_COMPONENT;
	rb->Format = internal_format == GL_DEPTH24_STENCIL8_EXT ? MESA_FORMAT_S8_UINT_Z24_UNORM
								: MESA_FORMAT_Z24_UNORM_X8_UINT;
	return vrb;
}

struct gl_renderbuffer *visfx_new_renderbuffer(struct gl_context *ctx, GLuint name)
{
	struct visfx_renderbuffer *vrb = visfx_alloc_rb(name);

	(void)ctx;
	return vrb ? &vrb->base.Base : NULL;
}

void visfx_init_buffer_funcs(struct dd_function_table *functions)
{
	functions->NewRenderbuffer = visfx_new_renderbuffer;
	functions->MapRenderbuffer = visfx_map_renderbuffer;
	functions->UnmapRenderbuffer = visfx_unmap_renderbuffer;
}
