/*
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
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef _FFB_SPAN_H
#define _FFB_SPAN_H

#include <stdbool.h>
#include "main/mtypes.h"
#include "swrast/s_context.h"
#include "dri_util.h"
#include "ffb_bo.h"

/*
 * Window system renderbuffer backed by a view of a frame buffer plane.
 * Software rendering works on a copy fetched through the kernel, the
 * changed area is written back before the hardware renders again.
 */
struct ffb_renderbuffer {
   struct swrast_renderbuffer base;
   struct ffb_bo *bo;
   __DRIdrawable *dPriv;

   uint8_t *shadow;		/* rows top to bottom, Mesa format */
   uint8_t *orig;		/* as read, to find the changes */
   uint8_t *zlow;		/* depth: the 4 plane C Z bits below Mesa's 24 */
   unsigned shadow_w, shadow_h;
   bool shadow_dirty;
   unsigned cpp;		/* 4, 1 for the stencil (Y) of plane C */

   uint8_t *tmp;		/* partial read only mapping */

   /* Contents known from a whole buffer clear while hw_gen is clear_gen */
   bool clear_known;
   GLuint clear_gen;
   uint32_t clear_value;	/* Mesa format, plane C word for depth */
};

static inline struct ffb_renderbuffer *
ffb_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct ffb_renderbuffer *) rb;
}

struct ffb_context_t;

bool ffb_is_ffb_renderbuffer(const struct gl_renderbuffer *rb);

struct ffb_renderbuffer *ffb_create_renderbuffer(mesa_format format,
                                                 __DRIdrawable *dPriv);
void ffbFlushShadows(struct ffb_context_t *fmesa, struct gl_framebuffer *fb);
void ffb_clear_known(struct ffb_context_t *fmesa, struct gl_framebuffer *fb,
                     unsigned color_wb, unsigned depth_wb, bool stencil,
                     bool whole, uint32_t color, uint32_t depth,
                     uint8_t sval);
void ffbSyncSoftware(struct ffb_context_t *fmesa);
void ffbInitRenderbufferFuncs(struct dd_function_table *functions);
void ffbDDInitSpanFuncs(struct gl_context *ctx);

#endif /* !(_FFB_SPAN_H) */
