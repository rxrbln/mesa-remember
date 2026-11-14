/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file myst_bitmap.c
 * glBitmap as rectangles of the drawing engine.  The set bits of a row are
 * spans, a span repeated in the next row grows into the same rectangle,
 * drawn as RECT (TRAP with arzero / sgnzero, 2164W 4.5.5.2 / 4.5.5.4) with
 * FXBNDRY and YDSTLEN.  The fragments get the raster color after color sum
 * and fog and the raster position's depth, constant per bitmap; depth test,
 * plane mask, logic ops and the alpha modes of myst_alpha_check are the
 * engine's.  Texturing, fragment programs and the other fallbacks: swrast.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/condrender.h"
#include "main/image.h"
#include "main/pbo.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "swrast/s_fog.h"

#include "myst_context.h"
#include "myst_bitmap.h"
#include "myst_ioctl.h"
#include "myst_state.h"
#include "myst_tris.h"

/* DWGCTL, depth and the three colors with their slopes */
#define MYST_BITMAP_SETUP_REGS	13

/* Columns x0 up to x1 of set bits; an open rectangle started at row y */
struct myst_run {
   GLint x0, x1, y;
};

struct myst_bitmap {
   GLuint dwgctl;
   GLboolean gouraud;		/* DR colors, else the logic op's FCOL */
   GLboolean zbuf;
   GLboolean setup;		/* written in the pending packet */
   GLuint fcol, z, color[3];
   GLint px;			/* buffer x of column 0 */
   GLint ybase;			/* buffer y below GL row 0 */
};

static void
myst_bitmap_setup( mystContextPtr mmesa, struct myst_bitmap *b )
{
   static const GLuint reg[3] = { MYST_DR4, MYST_DR8, MYST_DR12 };
   int c;

   mystReserveRegs( mmesa, MYST_BITMAP_SETUP_REGS + 2 );
   if (mmesa->cur_dwgctl != b->dwgctl) {
      mystReg( mmesa, MYST_DWGCTL, b->dwgctl );
      mmesa->cur_dwgctl = b->dwgctl;
   }
   b->setup = GL_TRUE;
   if (!b->gouraud) {
      mystReg( mmesa, MYST_FCOL, b->fcol );
      return;
   }
   if (b->zbuf) {
      mystReg( mmesa, MYST_DR0, b->z );
      mystSlope( mmesa, 0, MYST_DR2, 0 );
      mystSlope( mmesa, 1, MYST_DR3, 0 );
   }
   for (c = 0; c < 3; c++) {
      mystReg( mmesa, reg[c], b->color[c] );
      mystSlope( mmesa, 2 + 2 * c, reg[c] + 8, 0 );
      mystSlope( mmesa, 3 + 2 * c, reg[c] + 12, 0 );
   }
}

/* Columns x0 to x1 of GL rows r0 to r1, the state again after a flush */
static inline void
myst_bitmap_rect( mystContextPtr mmesa, struct myst_bitmap *b,
		  GLint x0, GLint x1, GLint r0, GLint r1 )
{
   mystReserveRegs( mmesa, 2 );
   if (!b->setup || mmesa->cur_dwgctl != b->dwgctl)
      myst_bitmap_setup( mmesa, b );
   mystReg( mmesa, MYST_FXBNDRY,
	    ((GLuint) (b->px + x1) << 16) | (GLuint) (b->px + x0) );
   mystReg( mmesa, MYST_YDSTLEN + MYST_EXEC,
	    ((GLuint) (b->ybase - r1) << 16) | (GLuint) (r1 - r0) );
}

/* Spans of set bits of one row within columns c0 to c1 */
static GLuint
myst_bitmap_row( const GLubyte *src, GLuint skip, GLboolean lsb,
		 GLint c0, GLint c1, struct myst_run *run )
{
#define MYST_BIT(c) (src[(skip + (c)) >> 3] & \
		     (lsb ? 1u << ((skip + (c)) & 7) : 0x80u >> ((skip + (c)) & 7)))
   GLuint n = 0;
   GLint c = c0;

   while (c < c1) {
      while (c < c1 && !MYST_BIT(c))
	 c += !((skip + c) & 7) && !src[(skip + c) >> 3] ? 8 : 1;
      if (c >= c1)
	 break;
      run[n].x0 = c;
      while (c < c1 && MYST_BIT(c))
	 c++;
      run[n++].x1 = c;
   }
   return n;
#undef MYST_BIT
}

/* Raster color after color sum and fog (GL 1.4 3.9, 3.10) */
static void
myst_bitmap_color( struct gl_context *ctx, GLubyte c[4] )
{
   GLfloat col[4];
   int k;

   COPY_4V( col, ctx->Current.RasterColor );
   if (_mesa_need_secondary_color( ctx ))
      for (k = 0; k < 3; k++)
	 col[k] += ctx->Current.RasterSecondaryColor[k];
   for (k = 0; k < 4; k++)
      col[k] = CLAMP( col[k], 0.0f, 1.0f );
   if (ctx->Fog.Enabled) {
      const GLfloat f = _swrast_z_to_fogfactor( ctx,
				fabsf( ctx->Current.RasterDistance ) );

      for (k = 0; k < 3; k++)
	 col[k] = f * col[k] + (1.0f - f) * ctx->Fog.Color[k];
   }
   for (k = 0; k < 4; k++)
      UNCLAMPED_FLOAT_TO_UBYTE( c[k], col[k] );
}

/* GL_FALSE leaves the bitmap to swrast */
static GLboolean
myst_bitmap_hw( struct gl_context *ctx, GLint px, GLint py,
		GLsizei width, GLsizei height,
		const struct gl_pixelstore_attrib *unpack,
		const GLubyte *bitmap )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct myst_renderbuffer *rb;
   struct myst_run *runs, *open, *cur, *tmp;
   struct myst_bitmap b;
   GLint w, h, c0, c1, r0, r1, r;
   GLuint maxruns, nopen = 0, ncur, i, j;
   GLubyte c[4];

   mystValidateState( ctx );
   rb = mmesa->draw_rb;
   if ((mmesa->Fallback & ~MYST_FALLBACK_FOG) || !rb || !rb->bo ||
       ctx->Texture._EnabledCoordUnits ||
       _mesa_arb_fragment_program_enabled( ctx ) ||
       _mesa_ati_fragment_shader_enabled( ctx ))
      return GL_FALSE;

   if (!_mesa_check_conditional_render( ctx ) || mmesa->draw_nothing)
      return GL_TRUE;

   myst_bitmap_color( ctx, c );
   switch (mystAlphaCheckColor( mmesa, c )) {
   case MYST_SKIP:
      return GL_TRUE;
   case MYST_SOFTWARE:
      return GL_FALSE;
   default:
      break;
   }

   /* Visible columns and rows of the clip rectangle (buffer y down) */
   w = rb->base.Base.Width;
   h = rb->base.Base.Height;
   c0 = MAX2( 0, (GLint) MIN2( mmesa->clip.x1, (GLuint) w ) - px );
   c1 = MIN2( width, (GLint) MIN2( mmesa->clip.x2, (GLuint) w ) - px );
   r0 = MAX2( 0, h - (GLint) MIN2( mmesa->clip.y2, (GLuint) h ) - py );
   r1 = MIN2( height, h - (GLint) MIN2( mmesa->clip.y1, (GLuint) h ) - py );
   if (c0 >= c1 || r0 >= r1)
      return GL_TRUE;

   memset( &b, 0, sizeof(b) );
   b.px = px;
   b.ybase = h - py;
   if (mmesa->logic_dwgctl) {
      b.dwgctl = mmesa->logic_dwgctl | MYST_ARZERO | MYST_SGNZERO;
      b.fcol = mystPackColor( rb->cpp, c[0], c[1], c[2], c[3] );
      if (rb->cpp == 2)
	 b.fcol = (b.fcol & 0xffff) | (b.fcol << 16);
   } else {
      b.dwgctl = mmesa->dwgctl | mmesa->trans | MYST_ARZERO | MYST_SGNZERO;
      b.gouraud = GL_TRUE;
      b.zbuf = (mmesa->dwgctl & 0x770) != (MYST_ATYPE_I | MYST_ZMODE_NOZCMP);
      b.z = (GLuint) lrint( CLAMP( ctx->Current.RasterPos[2], 0.0f, 1.0f ) *
			    (65535.0 * 32768.0) );
      for (i = 0; i < 3; i++)
	 b.color[i] = (GLuint) c[i] << 15;
   }

   maxruns = (c1 - c0 + 1) / 2;
   runs = malloc( 2 * maxruns * sizeof(*runs) );
   if (!runs)
      return GL_FALSE;
   open = runs;
   cur = runs + maxruns;

   bitmap = _mesa_map_pbo_source( ctx, unpack, bitmap );
   if (!bitmap) {
      free( runs );
      return GL_TRUE;
   }

   /* Spans equal to an open rectangle continue it, the others close */
   for (r = r0; r < r1; r++) {
      const GLubyte *src = (const GLubyte *)
	 _mesa_image_address2d( unpack, bitmap, width, height,
				GL_COLOR_INDEX, GL_BITMAP, r, 0 );

      ncur = myst_bitmap_row( src, unpack->SkipPixels & 7, unpack->LsbFirst,
			      c0, c1, cur );
      for (i = j = 0; i < nopen || j < ncur;) {
	 if (i < nopen && j < ncur && open[i].x0 == cur[j].x0 &&
	     open[i].x1 == cur[j].x1) {
	    cur[j++].y = open[i++].y;
	 } else if (j >= ncur || (i < nopen && open[i].x0 <= cur[j].x0)) {
	    myst_bitmap_rect( mmesa, &b, open[i].x0, open[i].x1, open[i].y, r );
	    i++;
	 } else {
	    cur[j++].y = r;
	 }
      }
      tmp = open;
      open = cur;
      cur = tmp;
      nopen = ncur;
   }
   for (i = 0; i < nopen; i++)
      myst_bitmap_rect( mmesa, &b, open[i].x0, open[i].x1, open[i].y, r1 );

   _mesa_unmap_pbo_source( ctx, unpack );
   free( runs );
   return GL_TRUE;
}

static void
mystBitmap( struct gl_context *ctx, GLint px, GLint py,
	    GLsizei width, GLsizei height,
	    const struct gl_pixelstore_attrib *unpack, const GLubyte *bitmap )
{
   if (!(MYST_DEBUG & DEBUG_SW_BITMAP) &&
       myst_bitmap_hw( ctx, px, py, width, height, unpack, bitmap ))
      return;

   if (MYST_DEBUG & DEBUG_VERBOSE_FALLBACK)
      fprintf( stderr, "mystique: glBitmap %dx%d in software, fallback 0x%x\n",
	       width, height, MYST_CONTEXT(ctx)->Fallback );
   _swrast_Bitmap( ctx, px, py, width, height, unpack, bitmap );
}

void
mystInitBitmapFuncs( struct dd_function_table *functions )
{
   functions->Bitmap = mystBitmap;
}
