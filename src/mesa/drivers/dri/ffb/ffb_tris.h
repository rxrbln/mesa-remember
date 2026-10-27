/*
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
 */

#ifndef _FFB_TRIS_H
#define _FFB_TRIS_H

#include "main/mtypes.h"

/* Rasterization state bits, formerly ctx->_TriangleCaps */
#define DD_FLATSHADE		(1 << 0)
#define DD_TRI_LIGHT_TWOSIDE	(1 << 1)
#define DD_TRI_UNFILLED		(1 << 2)
#define DD_TRI_SMOOTH		(1 << 3)
#define DD_TRI_STIPPLE		(1 << 4)
#define DD_TRI_OFFSET		(1 << 5)
#define DD_LINE_SMOOTH		(1 << 6)
#define DD_LINE_STIPPLE		(1 << 7)
#define DD_POINT_SMOOTH		(1 << 8)

static inline GLuint
ffb_tri_caps(const struct gl_context *ctx)
{
	return ((ctx->Light.ShadeModel == GL_FLAT) ? DD_FLATSHADE : 0) |
	       ((ctx->Light.Enabled &&
		 ctx->Light.Model.TwoSide) ? DD_TRI_LIGHT_TWOSIDE : 0) |
	       ((ctx->Polygon.FrontMode != GL_FILL ||
		 ctx->Polygon.BackMode != GL_FILL) ? DD_TRI_UNFILLED : 0) |
	       (ctx->Polygon.SmoothFlag ? DD_TRI_SMOOTH : 0) |
	       (ctx->Polygon.StippleFlag ? DD_TRI_STIPPLE : 0) |
	       ((ctx->Polygon.OffsetPoint ||
		 ctx->Polygon.OffsetLine ||
		 ctx->Polygon.OffsetFill) ? DD_TRI_OFFSET : 0) |
	       (ctx->Line.SmoothFlag ? DD_LINE_SMOOTH : 0) |
	       (ctx->Line.StippleFlag ? DD_LINE_STIPPLE : 0) |
	       (ctx->Point.SmoothFlag ? DD_POINT_SMOOTH : 0);
}

extern void ffbDDInitRenderFuncs( struct gl_context *ctx );

#define _FFB_NEW_RENDER (_NEW_LIGHT | _NEW_POLYGON | _NEW_COLOR | _NEW_POINT | _NEW_LINE)
extern void ffbChooseRenderState(struct gl_context *ctx);

#define _FFB_NEW_TRIANGLE (_NEW_LIGHT | _NEW_POLYGON | _NEW_COLOR)
extern void ffbChooseTriangleState(struct gl_context *ctx);

extern void ffbFallback( struct gl_context *ctx, GLuint bit, GLboolean mode );
#define FALLBACK( ctx, bit, mode ) ffbFallback( ctx, bit, mode )

#endif /* !(_FFB_TRIS_H) */
