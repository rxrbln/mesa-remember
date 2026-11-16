/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file mga_bitmap.c
 * glBitmap as rectangles of WARP triangles.  The set bits of a row are
 * spans, a span repeated in the next row grows into the same rectangle.
 * Every vertex carries the raster position's depth, the raster color and
 * secondary color, the fog factor of the raster distance and the raster
 * texture coordinates, so depth, stencil, alpha test, fog, texturing and
 * blending stay the hardware's.  Fragment programs and the rasterization
 * fallbacks: swrast.
 */

#include <math.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/condrender.h"
#include "main/image.h"
#include "main/pbo.h"
#include "main/state.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"
#include "swrast/s_fog.h"

#include "mgacontext.h"
#include "mgaioctl.h"
#include "mgastate.h"
#include "mgatris.h"
#include "mga_xmesa.h"
#include "mga_bitmap.h"

/* Columns x0 up to x1 of set bits; an open rectangle started at row y */
struct mga_run {
   GLint x0, x1, y;
};

struct mga_bitmap {
   GLuint vsize;		/* dwords per vertex */
   GLuint v[10];		/* x y filled in per corner */
   GLfloat hx, hy, ysign;	/* hardware position of bitmap row 0 column 0 */
};

static inline GLuint
mga_bitmap_le_float( GLfloat f )
{
   fi_type u;

   u.f = f;
   return util_cpu_to_le32(u.u);
}

/* Columns x0 to x1 of bitmap rows r0 to r1 */
static void
mga_bitmap_rect( mgaContextPtr mmesa, struct mga_bitmap *b,
                 GLint x0, GLint x1, GLint r0, GLint r1 )
{
   const GLuint xl = mga_bitmap_le_float( b->hx + x0 );
   const GLuint xr = mga_bitmap_le_float( b->hx + x1 );
   const GLuint yb = mga_bitmap_le_float( b->hy + b->ysign * r0 );
   const GLuint yt = mga_bitmap_le_float( b->hy + b->ysign * r1 );
   const GLuint cx[6] = { xl, xr, xr, xl, xr, xl };
   const GLuint cy[6] = { yb, yb, yt, yb, yt, yt };
   const GLuint vsize = b->vsize;
   GLuint *vb = mgaAllocDmaLow( mmesa, 6 * 4 * vsize );
   GLuint i, j;

   /* the corners converted once, the constant words copied per vertex */
   for (i = 0; i < 6; i++, vb += vsize) {
      vb[0] = cx[i];
      vb[1] = cy[i];
      for (j = 2; j < vsize; j++)
         vb[j] = b->v[j];
   }
}

/* Spans of set bits of one row within columns c0 to c1 */
static GLuint
mga_bitmap_row( const GLubyte *src, GLuint skip, GLboolean lsb,
                GLint c0, GLint c1, struct mga_run *run )
{
#define MGA_BIT(c) (src[(skip + (c)) >> 3] & \
                    (lsb ? 1u << ((skip + (c)) & 7) : 0x80u >> ((skip + (c)) & 7)))
   GLuint n = 0;
   GLint c = c0;

   while (c < c1) {
      while (c < c1 && !MGA_BIT(c))
         c += !((skip + c) & 7) && !src[(skip + c) >> 3] ? 8 : 1;
      if (c >= c1)
         break;
      run[n].x0 = c;
      while (c < c1 && MGA_BIT(c))
         c++;
      run[n++].x1 = c;
   }
   return n;
#undef MGA_BIT
}

/* The constant vertex words: depth, rhw, colors with the fog factor and
 * the texture coordinates in hardware unit order (see mgaSetVertexFormat)
 */
static GLboolean
mga_bitmap_vertex( struct gl_context *ctx, struct mga_bitmap *b )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const GLuint units = (mmesa->vertex_format & MGA_T2) ? 2 : 1;
   const GLfloat *c = ctx->Current.RasterColor;
   const GLfloat *s = ctx->Current.RasterSecondaryColor;
   GLubyte col[4], spec[3], fog = 255;
   GLfloat sum[3];
   GLuint i;

   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE( col[i], c[i] );
   for (i = 0; i < 3; i++)
      UNCLAMPED_FLOAT_TO_UBYTE( spec[i], s[i] );

   /* specen is texture unit state: untextured, the constant sum is ours */
   if (!ctx->Texture._EnabledCoordUnits && _mesa_need_secondary_color( ctx )) {
      for (i = 0; i < 3; i++) {
         sum[i] = CLAMP( c[i], 0.0f, 1.0f ) + CLAMP( s[i], 0.0f, 1.0f );
         UNCLAMPED_FLOAT_TO_UBYTE( col[i], sum[i] );
         spec[i] = 0;
      }
   }
   if (ctx->Fog.Enabled)
      UNCLAMPED_FLOAT_TO_UBYTE( fog, _swrast_z_to_fogfactor( ctx,
                                 fabsf( ctx->Current.RasterDistance ) ) );

   b->vsize = 6 + 2 * units;
   b->v[2] = mga_bitmap_le_float( CLAMP( ctx->Current.RasterPos[2], 0.0f, 1.0f ) *
                                  ctx->DrawBuffer->_DepthMaxF /
                                  (ctx->DrawBuffer->_DepthMaxF + 1.0f) );
   b->v[3] = mga_bitmap_le_float( 1.0f );
   b->v[4] = util_cpu_to_le32( PACK_COLOR_8888( col[3], col[0], col[1], col[2] ) );
   b->v[5] = util_cpu_to_le32( PACK_COLOR_8888( fog, spec[0], spec[1], spec[2] ) );

   for (i = 0; i < units; i++) {
      const GLfloat *tc = ctx->Current.RasterTexCoords[mmesa->tmu_source[i]];

      if (tc[3] == 0.0f)
         return GL_FALSE;
      b->v[6 + 2 * i] = mga_bitmap_le_float( tc[0] / tc[3] );
      b->v[7 + 2 * i] = mga_bitmap_le_float( tc[1] / tc[3] );
   }
   return GL_TRUE;
}

/* GL_FALSE leaves the bitmap to swrast */
static GLboolean
mga_bitmap_hw( struct gl_context *ctx, GLint px, GLint py,
               GLsizei width, GLsizei height,
               const struct gl_pixelstore_attrib *unpack,
               const GLubyte *bitmap )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   const GLboolean flip = _mesa_is_winsys_fbo( fb );
   struct mga_run *runs, *open, *cur, *tmp;
   struct mga_bitmap b;
   GLint c0, c1, r0, r1, r, ymin, ymax;
   GLuint maxruns, nopen = 0, ncur, i, j;

   mgaPrepareRender( mmesa );
   if (mmesa->NewGLState)
      mgaDDValidateState( ctx );
   if (mmesa->Fallback || !mmesa->draw_rb || !mmesa->draw_rb->bo ||
       _mesa_arb_fragment_program_enabled( ctx ) ||
       _mesa_ati_fragment_shader_enabled( ctx ))
      return GL_FALSE;

   if (!_mesa_check_conditional_render( ctx ))
      return GL_TRUE;

   memset( &b, 0, sizeof(b) );
   if (!mga_bitmap_vertex( ctx, &b ))
      return GL_FALSE;

   /* Visible columns and rows, the hardware clips exactly */
   ymin = flip ? (GLint) fb->Height - (GLint) mmesa->clip.y2 : (GLint) mmesa->clip.y1;
   ymax = flip ? (GLint) fb->Height - (GLint) mmesa->clip.y1 : (GLint) mmesa->clip.y2;
   c0 = MAX2( 0, (GLint) mmesa->clip.x1 - px );
   c1 = MIN2( width, (GLint) mmesa->clip.x2 - px );
   r0 = MAX2( 0, ymin - py );
   r1 = MIN2( height, ymax - py );
   if (c0 >= c1 || r0 >= r1)
      return GL_TRUE;

   /* Window to hardware coordinates as mgaCalcViewport */
   b.hx = px + SUBPIXEL_X;
   b.hy = (flip ? (GLfloat) fb->Height - py : (GLfloat) py) + SUBPIXEL_Y;
   b.ysign = flip ? -1.0f : 1.0f;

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

   /* Bitmap fragments are neither culled nor polygon stippled */
   mgaRasterPrimitive( ctx, GL_POINTS, MGA_WA_TRIANGLES );

   /* Spans equal to an open rectangle continue it, the others close */
   for (r = r0; r < r1; r++) {
      const GLubyte *src = (const GLubyte *)
         _mesa_image_address2d( unpack, bitmap, width, height,
                                GL_COLOR_INDEX, GL_BITMAP, r, 0 );

      ncur = mga_bitmap_row( src, unpack->SkipPixels & 7, unpack->LsbFirst,
                             c0, c1, cur );
      for (i = j = 0; i < nopen || j < ncur;) {
         if (i < nopen && j < ncur && open[i].x0 == cur[j].x0 &&
             open[i].x1 == cur[j].x1) {
            cur[j++].y = open[i++].y;
         } else if (j >= ncur || (i < nopen && open[i].x0 <= cur[j].x0)) {
            mga_bitmap_rect( mmesa, &b, open[i].x0, open[i].x1, open[i].y, r );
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
      mga_bitmap_rect( mmesa, &b, open[i].x0, open[i].x1, open[i].y, r1 );

   _mesa_unmap_pbo_source( ctx, unpack );
   free( runs );
   return GL_TRUE;
}

static void
mgaBitmap( struct gl_context *ctx, GLint px, GLint py,
           GLsizei width, GLsizei height,
           const struct gl_pixelstore_attrib *unpack, const GLubyte *bitmap )
{
   if (!(MGA_DEBUG & DEBUG_SW_BITMAP) &&
       mga_bitmap_hw( ctx, px, py, width, height, unpack, bitmap ))
      return;

   if (MGA_DEBUG & DEBUG_VERBOSE_FALLBACK)
      fprintf( stderr, "mga: glBitmap %dx%d in software, fallback 0x%x\n",
               width, height, MGA_CONTEXT(ctx)->Fallback );
   _swrast_Bitmap( ctx, px, py, width, height, unpack, bitmap );
}

void
mgaInitBitmapFuncs( struct dd_function_table *functions )
{
   functions->Bitmap = mgaBitmap;
}
