/*
 * Copyright (C) 2009 Francisco Jerez.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE COPYRIGHT OWNER(S) AND/OR ITS SUPPLIERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include "nouveau_driver.h"
#include "nouveau_context.h"
#include "nouveau_fbo.h"
#include "nouveau_util.h"
#include "nv04_3d.xml.h"
#include "nv04_driver.h"
#include "nv03_3d.h"

static inline unsigned
get_rt_format(mesa_format format)
{
	switch (format) {
	case MESA_FORMAT_B8G8R8X8_UNORM:
		return NV04_CONTEXT_SURFACES_3D_FORMAT_COLOR_X8R8G8B8_X8R8G8B8;
	case MESA_FORMAT_B8G8R8A8_UNORM:
		return NV04_CONTEXT_SURFACES_3D_FORMAT_COLOR_A8R8G8B8;
	case MESA_FORMAT_B5G6R5_UNORM:
		return NV04_CONTEXT_SURFACES_3D_FORMAT_COLOR_R5G6B5;
	default:
		assert(0);
	}
}

/* GL_NONE leaves no colour draw buffer, but SURFACES_3D needs a valid colour
 * surface: keep one of the framebuffer's bound (writes are masked in
 * CONTROL0), or alias the depth buffer for a depth-only FBO. */
static struct nouveau_surface *
nv04_color_surface(struct gl_context *ctx, struct gl_framebuffer *fb,
		   struct gl_renderbuffer *zrb)
{
	static const gl_buffer_index idx[] = {
		BUFFER_BACK_LEFT, BUFFER_FRONT_LEFT, BUFFER_COLOR0,
	};
	struct nouveau_surface *d = &to_nv04_context(ctx)->dummy_color, *c = NULL;
	unsigned i, cpp, w, h;

	if (fb->_ColorDrawBuffers[0])
		c = &to_nouveau_renderbuffer(fb->_ColorDrawBuffers[0])->surface;
	for (i = 0; !c && i < ARRAY_SIZE(idx); i++)
		if (fb->Attachment[idx[i]].Renderbuffer)
			c = &to_nouveau_renderbuffer(
				fb->Attachment[idx[i]].Renderbuffer)->surface;
	if (c && c->bo)
		return c;

	/* depth only or colour in swrast storage (3D texture slice): the
	 * masked or unused colour writes go to a buffer of their own, never
	 * over the zeta buffer; the engines need equal bpp */
	if (zrb) {
		struct nouveau_surface *z = &to_nouveau_renderbuffer(zrb)->surface;

		cpp = z->cpp;
		w = z->width;
		h = z->height;
	} else {
		cpp = 4;
		w = fb->Width;
		h = fb->Height;
	}
	if (!w || !h)
		return NULL;
	if (!d->bo || d->cpp != cpp || d->width < w || d->height < h)
		nouveau_surface_alloc(ctx, d, TILED,
				      NOUVEAU_BO_VRAM | NOUVEAU_BO_MAP,
				      cpp == 2 ? MESA_FORMAT_B5G6R5_UNORM :
						 MESA_FORMAT_B8G8R8X8_UNORM,
				      MAX2(w, d->width), MAX2(h, d->height));
	return d->bo ? d : NULL;
}

static unsigned
nv04_rt_format(struct nouveau_surface *s)
{
	switch (s->format) {
	case MESA_FORMAT_B8G8R8X8_UNORM:
	case MESA_FORMAT_B8G8R8A8_UNORM:
	case MESA_FORMAT_B5G6R5_UNORM:
		return get_rt_format(s->format);
	case MESA_FORMAT_B5G5R5A1_UNORM:
	case MESA_FORMAT_B5G5R5X1_UNORM:
		return NV04_CONTEXT_SURFACES_3D_FORMAT_COLOR_X1R5G5B5_X1R5G5B5;
	default:
		return s->cpp == 2 ? NV04_CONTEXT_SURFACES_3D_FORMAT_COLOR_R5G6B5 :
			NV04_CONTEXT_SURFACES_3D_FORMAT_COLOR_X8R8G8B8_X8R8G8B8;
	}
}

void
nv04_emit_framebuffer(struct gl_context *ctx, int emit)
{
	struct nouveau_pushbuf *push = context_push(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct nouveau_surface *s;
	uint32_t rt_format = NV04_CONTEXT_SURFACES_3D_FORMAT_TYPE_PITCH;
	uint32_t rt_pitch = 0, zeta_pitch = 0;
	unsigned bo_flags = NOUVEAU_BO_VRAM | NOUVEAU_BO_RDWR;
	struct gl_renderbuffer *zrb;

	if (fb->_Status != GL_FRAMEBUFFER_COMPLETE_EXT)
		return;
	/* libdrm keeps only the kick suffix past push->end */
	if (!PUSH_SPACE(push, 10))
		return;

	PUSH_RESET(push, BUFCTX_FB);

	/* NV03: colour and zeta surfaces are PGRAPH slots 2 and 3 */
	if (context_chipset(ctx) < 0x04) {
		if (fb->_ColorDrawBuffers[0]) {
			s = &to_nouveau_renderbuffer(
				fb->_ColorDrawBuffers[0])->surface;

			BEGIN_NV04(push, NV03_SF3D(PITCH), 2);
			PUSH_DATA (push, s->pitch);
			PUSH_MTHDl(push, NV03_SF3D(OFFSET), BUFCTX_FB,
					 s->bo, 0, bo_flags);
		}
		if (fb->Attachment[BUFFER_DEPTH].Renderbuffer) {
			s = &to_nouveau_renderbuffer(
				fb->Attachment[BUFFER_DEPTH].Renderbuffer)->surface;

			BEGIN_NV04(push, NV03_SZETA(PITCH), 2);
			PUSH_DATA (push, s->pitch);
			PUSH_MTHDl(push, NV03_SZETA(OFFSET), BUFCTX_FB,
					 s->bo, 0, bo_flags);
		}

		context_dirty(ctx, SCISSOR);
		context_dirty(ctx, CONTROL);
		return;
	}

	zrb = fb->Attachment[BUFFER_DEPTH].Renderbuffer ?
	      fb->Attachment[BUFFER_DEPTH].Renderbuffer :
	      fb->Attachment[BUFFER_STENCIL].Renderbuffer;

	/* Render target */
	s = nv04_color_surface(ctx, fb, zrb);
	if (s) {
		rt_format |= nv04_rt_format(s);
		zeta_pitch = rt_pitch = s->pitch;

		BEGIN_NV04(push, NV04_SF3D(OFFSET_COLOR), 1);
		PUSH_MTHDl(push, NV04_SF3D(OFFSET_COLOR), BUFCTX_FB,
				 s->bo, 0, bo_flags);
	}

	/* depth/stencil; a stencil-only buffer is S8Z24 storage as well */
	if (zrb) {
		s = &to_nouveau_renderbuffer(zrb)->surface;

		zeta_pitch = s->pitch;

		BEGIN_NV04(push, NV04_SF3D(OFFSET_ZETA), 1);
		PUSH_MTHDl(push, NV04_SF3D(OFFSET_ZETA), BUFCTX_FB,
				 s->bo, 0, bo_flags);
	}

	BEGIN_NV04(push, NV04_SF3D(FORMAT), 1);
	PUSH_DATA (push, rt_format);
	BEGIN_NV04(push, NV04_SF3D(PITCH), 1);
	PUSH_DATA (push, zeta_pitch << 16 | rt_pitch);

	/* Recompute the scissor state. */
	context_dirty(ctx, SCISSOR);
	context_dirty(ctx, CONTROL);
}

void
nv04_emit_scissor(struct gl_context *ctx, int emit)
{
	struct nouveau_pushbuf *push = context_push(ctx);
	int x, y, w, h;

	get_scissors(ctx->DrawBuffer, &x, &y, &w, &h);
	if (!PUSH_SPACE(push, 3))
		return;

	/* NV03: the clip object clips everything drawn (x low, y high) */
	if (context_chipset(ctx) < 0x04) {
		BEGIN_NV04(push, NV03_CLIP(POINT), 2);
		PUSH_DATA (push, y << 16 | x);
		PUSH_DATA (push, h << 16 | w);
		return;
	}

	if (!PUSH_SPACE(push, 3 + 7))
		return;
	BEGIN_NV04(push, NV04_SF3D(CLIP_HORIZONTAL), 2);
	PUSH_DATA (push, w << 16 | x);
	PUSH_DATA (push, h << 16 | y);

	/* the surface clip leaves the minimum at 0: set the whole rectangle
	 * through the clip object on the SIFM subchannel, then restore SIFM */
	BEGIN_NV04(push, NV01_SUBC(SIFM, OBJECT), 1);
	PUSH_DATA (push, to_nv04_context(ctx)->clip->handle);
	BEGIN_NV04(push, NV03_CLIP(POINT), 2);
	PUSH_DATA (push, y << 16 | x);
	PUSH_DATA (push, h << 16 | w);
	BEGIN_NV04(push, NV01_SUBC(SIFM, OBJECT), 1);
	PUSH_DATA (push, to_nouveau_context(ctx)->hw.sifm->handle);
}
