// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 renderbuffers
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * DRI2 / CARD buffers: SYSTEM ones drawn by swrast in place, CARD ones (colour, depth with
 * the depth feature, raw XFER) through a SYSTEM stage; card rows run top first.
 */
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

/*
 * The depth / stencil buffer the card tests against, NULL: software. Depth and stencil in one
 * card Z surface (no separate stencil attachment), at most the card's 4 stencil bits.
 */
/* buffer map pitch units, bits 16..5; a 32 bpp image surface has format 0, kind 2 */
static unsigned visfx_bmap_pitch(uint32_t bmap)
{
	return (bmap >> 5) & 0xfff;
}

#define VISFX_BMAP_IMAGE32	0x02

static void visfx_rb_release(struct visfx_renderbuffer *vrb);

/*
 * The card addresses the Z surface with the colour target's pitch: a window Z surface follows
 * its colour buffer's (the screen's image A / B under page flips, sized for the largest mode),
 * or its writes run past it into the next objects. Both 32 bpp image and Z layouts take 16 units
 * per 256 pixels; the Z contents start over (painted at first use).
 */
static bool visfx_ds_follow_pitch(struct visfx_context *vctx, struct visfx_renderbuffer *ds,
				  struct gl_framebuffer *fb)
{
	struct visfx_renderbuffer *col = fb->_NumColorDrawBuffers ?
					 visfx_renderbuffer(fb->_ColorDrawBuffers[0]) : NULL;
	unsigned n, w;
	struct visfx_bo *bo;

	if (!visfx_rb_card(col) || (col->bo->bmap & 0x1f) != VISFX_BMAP_IMAGE32)
		return true;
	n = visfx_bmap_pitch(col->bo->bmap);
	if (visfx_bmap_pitch(ds->bo->bmap) == n)
		return true;
	w = MAX2(ds->base.Base.Width, n / 16 * 256);
	bo = visfx_bo_create_card(vctx->screen->fd, VISFX_SURF_DEPTH, w, ds->base.Base.Height, 0);
	if (!bo || visfx_bmap_pitch(bo->bmap) != n) {
		visfx_bo_reference(&bo, NULL);
		return false;
	}
	visfx_rb_release(ds);
	ds->bo = bo;
	ds->z_painted = ds->fast_cleared = false;
	ds->z_tag = 0;
	return true;
}

struct visfx_renderbuffer *visfx_fb_card_ds(struct visfx_context *vctx, struct gl_framebuffer *fb)
{
	struct visfx_renderbuffer *ds = visfx_fb_ds(fb);
	const struct gl_renderbuffer *drb, *srb;

	if (!ds || !visfx_has(vctx, VISFX_F_DEPTH) || !vctx->screen->clip_bmap || !visfx_rb_on_card(ds) ||
	    fb->Visual.stencilBits > VISFX_STENCIL_BITS)
		return NULL;
	drb = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
	srb = fb->Attachment[BUFFER_STENCIL].Renderbuffer;
	if (drb && srb && drb != srb)
		return NULL;
	/* no Z surface of the colour target's pitch: Mesa's depth path */
	return visfx_ds_follow_pitch(vctx, ds, fb) ? ds : NULL;
}

/* buffer k's page distance to the first one in the high half, (desc >> 17) differences (stereo.md) */
uint32_t visfx_buf_distance(const struct visfx_renderbuffer *vrb,
			    const struct visfx_renderbuffer *first)
{
	const int d = (int)(vrb->bo->bmap >> 17) - (int)(first->bo->bmap >> 17);

	return ((uint32_t)d & 0xffff) << 16;
}

/*
 * The colour draw buffers the card draws in one pass, 0: software. Several (both eyes, front
 * and back) through the multi buffer nibble: card surfaces of the same size and layout bits.
 */
unsigned visfx_fb_card_targets(struct visfx_context *vctx, struct gl_framebuffer *fb,
			       struct visfx_renderbuffer *t[VISFX_MAX_TARGETS])
{
	unsigned n, k;

	if (!fb || !fb->_NumColorDrawBuffers || fb->_NumColorDrawBuffers > VISFX_MAX_TARGETS ||
	    (fb->_NumColorDrawBuffers > 1 && !visfx_has(vctx, VISFX_F_MULTIBUF)))
		return 0;
	n = fb->_NumColorDrawBuffers;
	for (k = 0; k < n; k++) {
		t[k] = visfx_renderbuffer(fb->_ColorDrawBuffers[k]);
		if (!visfx_rb_card(t[k]))
			return 0;
		if (k && (t[k]->base.Base.Width != t[0]->base.Base.Width ||
			  t[k]->base.Base.Height != t[0]->base.Base.Height ||
			  t[k]->bo->fmt != t[0]->bo->fmt ||
			  (t[k]->bo->bmap & 0x1ffff) != (t[0]->bo->bmap & 0x1ffff)))
			return 0;
	}
	return n;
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
	/* no shareable object (a host pixmap of the X server): host storage, invisible to X */
	if (!buf->name) {
		if (!vctx->warned_noname)
			fprintf(stderr, "visfx: DRI2 buffer without a GEM name (host pixmap): "
					"rendering not shared with X\n");
		vctx->warned_noname = true;
		return true;
	}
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
/*
 * host Z words: depth << 8 | 4 stencil bits; on the card bit 7 is the clip plane gate (1) and
 * bits 6..4 the fast clear tag: words of an older tag read as the current clear word
 */
static void visfx_ds_gate(struct visfx_renderbuffer *vrb, GLuint y, GLuint h, bool set)
{
	const GLuint w = vrb->base.Base.Width;
	const uint32_t tag = VISFX_Z_TAG(vrb->z_tag), cw = vrb->z_cw & ~0xffu;
	GLuint i, j;

	for (j = y; j < y + h; j++) {
		uint32_t *p = (uint32_t *)((uint8_t *)vrb->stage->map + (uint64_t)j * vrb->pitch);

		for (i = 0; i < w; i++)
			if (set)
				p[i] = (p[i] & ~0xf0u) | VISFX_Z_GATE | tag;
			else
				p[i] = (p[i] & VISFX_Z_TAG_MASK) == tag ? p[i] & ~0xf0u : cw | (p[i] & 0x0fu);
	}
}

static void visfx_rb_fetch(struct visfx_context *vctx, struct visfx_renderbuffer *vrb, GLuint y,
			   GLuint h, bool whole)
{
	struct gl_renderbuffer *rb = &vrb->base.Base;
	GLuint cy;
	int ret;

	if (vrb->host_valid || vrb->noxfer)
		return;
	if (vrb->ds)
		visfx_rb_z_paint(vctx, vrb);
	visfx_rb_make_real(vctx, vrb);
	if (whole) {
		y = 0;
		h = rb->Height;
	}
	cy = visfx_rb_flipped(vrb) ? rb->Height - (y + h) : y;
	/* the kernel drains the FIFO before a transfer: our packets go first */
	visfx_cmd_flush(vctx, 0);
	/* Z words unmasked: raw transfers */
	ret = visfx_xfer(vctx->screen->fd, VISFX_XFER_TO_HOST | (vrb->ds ? VISFX_XFER_RAW : 0),
			 vrb->bo, vrb->stage,
			 (uint64_t)cy * vrb->pitch, vrb->pitch, 0, cy, rb->Width, h);
	if (ret)
		visfx_xfer_failed(vctx, vrb, "from the card", ret);
	else {
		if (vrb->ds)
			visfx_ds_gate(vrb, cy, h, false);
		if (whole)
			vrb->host_valid = true;
	}
}

/* CPU writes of a CARD buffer to the card before the card or X uses it */
void visfx_rb_push(struct visfx_context *vctx, struct visfx_renderbuffer *vrb)
{
	struct gl_renderbuffer *rb;
	int ret;

	if (!visfx_rb_on_card(vrb) || !vrb->host_dirty || !vrb->stage || vrb->noxfer)
		return;
	rb = &vrb->base.Base;
	/* painted before the host words land: a later first draw would paint over them */
	if (vrb->ds)
		visfx_rb_z_paint(vctx, vrb);
	visfx_cmd_flush(vctx, 0);
	if (vrb->ds)
		visfx_ds_gate(vrb, 0, rb->Height, true);
	ret = visfx_xfer(vctx->screen->fd, VISFX_XFER_TO_CARD | (vrb->ds ? VISFX_XFER_RAW : 0),
			 vrb->bo, vrb->stage, 0, vrb->pitch,
			 0, 0, rb->Width, rb->Height);
	if (vrb->ds)
		visfx_ds_gate(vrb, 0, rb->Height, false);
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
	/* CPU writes outside swrast (glAccum GL_RETURN) reach the real front at the next flush */
	if ((vrb->map_mode & GL_MAP_WRITE_BIT) && vrb->winsys && ctx->DrawBuffer &&
	    (ctx->DrawBuffer->Attachment[BUFFER_FRONT_LEFT].Renderbuffer == rb ||
	     ctx->DrawBuffer->Attachment[BUFFER_FRONT_RIGHT].Renderbuffer == rb))
		visfx_context(ctx)->front_dirty = true;
	vrb->map_mode = 0;
}

void visfx_span_render_start(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	unsigned i;

	visfx_prepare_render(vctx);
	for (i = 0; fb && _mesa_is_winsys_fbo(fb) && i < fb->_NumColorDrawBuffers; i++)
		if (visfx_is_front(fb->_ColorDrawBufferIndexes[i]))
			vctx->front_dirty = true;
	visfx_tex_sync_sw(ctx);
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

/* the drawable's DRI2 buffers first: a front just selected by glDrawBuffer has none yet */
static void visfx_blit_framebuffer(struct gl_context *ctx, struct gl_framebuffer *read_fb,
				   struct gl_framebuffer *draw_fb, GLint sx0, GLint sy0, GLint sx1,
				   GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1,
				   GLbitfield mask, GLenum filter)
{
	visfx_prepare_render(visfx_context(ctx));
	_swrast_BlitFramebuffer(ctx, read_fb, draw_fb, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask,
				filter);
}

void visfx_init_buffer_funcs(struct dd_function_table *functions)
{
	functions->BlitFramebuffer = visfx_blit_framebuffer;
	functions->NewRenderbuffer = visfx_new_renderbuffer;
	functions->MapRenderbuffer = visfx_map_renderbuffer;
	functions->UnmapRenderbuffer = visfx_unmap_renderbuffer;
}
