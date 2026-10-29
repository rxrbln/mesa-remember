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

#ifndef __NV04_CONTEXT_H__
#define __NV04_CONTEXT_H__

#include "nouveau_context.h"
#include "nv_object.xml.h"

struct nv04_context {
	struct nouveau_context base;
	struct nouveau_object *eng3d;
	struct nouveau_object *zeta;	/* NV03 zeta surface */
	struct nouveau_object *clip;	/* NV03 clip (scissor) */
	uint32_t nv03_ctl, nv03_pass2;	/* NV03 control, blend pass 2 */
	int nv03_slot[16];		/* NV03 vertex slot -> TNL vertex */
	unsigned nv03_next;
	int nv03_env;			/* NV03 texture env colour mode */
	float nv03_texbias;		/* NV03 bilinear texel origin */
	float nv03_screen_k;		/* NV03 screen-aligned sample shift */
	bool nv03_repeat;		/* NV03 GL_REPEAT coordinate shift */
	struct nouveau_surface dummy_texture;
	struct nouveau_surface dummy_color;	/* depth-only render target */
	float viewport[16];
	unsigned stipple;		/* line stipple counter */
	int vslot[16];			/* vertex slot -> TNL vertex, or -1 */
	unsigned vslot_next;
	bool swrast;			/* primitives go to swrast_setup */
	void (*swsetup_start)(struct gl_context *ctx);

	uint32_t colorkey;
	struct nouveau_surface *texture[2];
	uint32_t format[2];
	uint32_t filter[2];
	uint32_t alpha[2];
	uint32_t color[2];
	uint32_t factor;
	uint32_t blend;
	uint32_t ctrl[3];
	uint32_t fog;
};
#define to_nv04_context(ctx) ((struct nv04_context *)(ctx))

#define nv04_mtex_engine(obj) ((obj)->oclass == NV04_MULTITEX_TRIANGLE_CLASS)

struct nouveau_object *
nv04_context_engine(struct gl_context *ctx);

extern const struct nouveau_driver nv04_driver;

#endif
