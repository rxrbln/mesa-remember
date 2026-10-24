/*
 * Copyright 2001 by Alan Hourihane.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Alan Hourihane not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Alan Hourihane makes no representations
 * about the suitability of this software for any purpose.  It is provided
 * "as is" without express or implied warranty.
 *
 * ALAN HOURIHANE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL ALAN HOURIHANE BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 *
 * Authors:  Alan Hourihane, <alanh@tungstengraphics.com>
 *           Keith Whitwell, <keith@tungstengraphics.com>
 *
 * 3DLabs Gamma driver.
 */

#ifndef _GAMMA_TRIS_H
#define _GAMMA_TRIS_H

#include "main/mtypes.h"
#include "gamma_context.h"

void gammaDDInitTriFuncs( struct gl_context *ctx );
void gammaChooseRenderState( struct gl_context *ctx );
void gammaFallback( gammaContextPtr gmesa, GLuint bit, GLboolean mode );
#define FALLBACK( gmesa, bit, mode ) gammaFallback( gmesa, bit, mode )

GLboolean gammaStartPrimitive( gammaContextPtr gmesa, GLuint prim,
			       unsigned ndw );
void gammaEndPrimitive( gammaContextPtr gmesa );

#define FLUSH_BATCH( gmesa ) gammaEndPrimitive( gmesa )

extern const GLuint gamma_hw_prim[GL_POLYGON + 1];

/* Dwords of one vertex, see gamma_emit_vertex() */
#define GAMMA_VERTEX_DWORDS( gmesa ) (2 * (5 + (gmesa)->vertex_tex))

static inline GLuint *
gamma_vertex( const gammaContextPtr gmesa, GLuint e )
{
   return (GLuint *) (gmesa->verts + e * gmesa->vertex_size * 4);
}

/* The vertex position is written last, it triggers the vertex */
static inline uint32_t *
gamma_emit_vertex( const gammaContextPtr gmesa, uint32_t *p,
		   const GLuint *v, GLuint color )
{
   OUT(p, PackedColor4, color);
   if (gmesa->vertex_tex == 2) {
      OUT(p, Tt2, v[5]);
      OUT(p, Ts2, v[6]);
   } else if (gmesa->vertex_tex == 4) {
      OUT(p, Tq4, v[8]);
      OUT(p, Tr4, v[7]);
      OUT(p, Tt4, v[5]);
      OUT(p, Ts4, v[6]);
   }
   OUT(p, Vw, v[3]);
   OUT(p, Vz, v[2]);
   OUT(p, Vy, v[1]);
   OUT(p, Vx4, v[0]);
   return p;
}

#endif /* _GAMMA_TRIS_H */
