/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Kevin E. Martin <martin@valinux.com>
 *
 */

#ifndef __R128_TEX_H__
#define __R128_TEX_H__

#include "r128_context.h"

/* Mip levels of one size chain in a buffer object, linear with a pitch of
 * their width and 32 byte aligned, the layout the texture unit reads.
 */
struct r128_mipmap_tree {
   int refcount;
   struct r128_bo *bo;
   mesa_format format;
   GLuint cpp;
   GLuint firstLevel, lastLevel;
   GLuint width0, height0;		/* of firstLevel */
   GLuint offsets[MAX_TEXTURE_LEVELS];	/* bytes, by GL level */
};

/* Images of hardware texture formats live in a mipmap tree, which is the
 * only copy of their texels; other images use swrast memory.
 */
struct r128_tex_image {
   struct swrast_texture_image base;
   struct r128_mipmap_tree *mt;

   /* Mapping, see r128MapTexImage() */
   GLuint map_count;
   GLbitfield map_mode;
   GLubyte *map_buffer;			/* host byte order copy */
   GLuint map_start, map_size;		/* bytes of the level it holds */

   /* Staging of a write to a busy tree, copied by the engine at unmap */
   struct r128_bo *map_bo;
   GLuint map_bo_offset, map_bo_pitch;	/* bytes */
   GLuint map_x, map_y, map_w, map_h;
};

static inline struct r128_tex_image *
r128_tex_image( struct gl_texture_image *image )
{
   return (struct r128_tex_image *) image;
}

static inline GLuint
r128_mt_width( const struct r128_mipmap_tree *mt, GLuint level )
{
   return MAX2( mt->width0 >> (level - mt->firstLevel), 1 );
}

static inline GLuint
r128_mt_height( const struct r128_mipmap_tree *mt, GLuint level )
{
   return MAX2( mt->height0 >> (level - mt->firstLevel), 1 );
}

/* Row pitch of a level in bytes */
static inline GLuint
r128_mt_pitch( const struct r128_mipmap_tree *mt, GLuint level )
{
   return r128_mt_width( mt, level ) * mt->cpp;
}

extern void r128UpdateTextureState( struct gl_context *ctx );

extern uint32_t r128TexFormat( mesa_format format );

extern void r128DestroyTexObj( r128ContextPtr rmesa, r128TexObjPtr t );

extern void r128SetTexSampler( r128TexObjPtr t,
			       const struct gl_sampler_object *samp );

extern void r128InitTextureFuncs( struct dd_function_table *functions );

extern void r128_mt_reference( struct r128_mipmap_tree **dst,
			       struct r128_mipmap_tree *src );
extern GLboolean r128TexImageHwStorage( const struct gl_texture_image *image );
extern GLboolean r128AllocTexImage( r128ContextPtr rmesa,
				    struct r128_tex_image *img );
extern void r128FreeTexImage( struct r128_tex_image *img );
extern GLboolean r128ValidateTexStorage( r128ContextPtr rmesa,
					 r128TexObjPtr t, GLint firstLevel,
					 GLint numLevels );
extern void r128MapTexImage( r128ContextPtr rmesa, struct r128_tex_image *img,
			     GLuint x, GLuint y, GLuint w, GLuint h,
			     GLbitfield mode, GLubyte **map, GLint *stride );
extern void r128UnmapTexImage( r128ContextPtr rmesa,
			       struct r128_tex_image *img );
extern void r128MapBoundTextures( struct gl_context *ctx );
extern GLboolean r128CopyTexImageBlit( r128ContextPtr rmesa,
				       struct r128_tex_image *img,
				       GLint dstx, GLint dsty,
				       struct gl_renderbuffer *rb,
				       GLint x, GLint y,
				       GLsizei width, GLsizei height );


/* ================================================================
 * Color conversion macros:
 */

#define R128PACKCOLOR332( r, g, b )					\
   (((r) & 0xe0) | (((g) & 0xe0) >> 3) | (((b) & 0xc0) >> 6))

#define R128PACKCOLOR1555( r, g, b, a )					\
   ((((r) & 0xf8) << 7) | (((g) & 0xf8) << 2) | (((b) & 0xf8) >> 3) |	\
    ((a) ? 0x8000 : 0))

#define R128PACKCOLOR565( r, g, b )					\
   ((((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | (((b) & 0xf8) >> 3))

#define R128PACKCOLOR888( r, g, b )					\
   (((r) << 16) | ((g) << 8) | (b))

#define R128PACKCOLOR8888( r, g, b, a )					\
   (((a) << 24) | ((r) << 16) | ((g) << 8) | (b))

#define R128PACKCOLOR4444( r, g, b, a )					\
   ((((a) & 0xf0) << 8) | (((r) & 0xf0) << 4) | ((g) & 0xf0) | ((b) >> 4))

/* Clear value or write mask of a render target format */
static inline uint32_t r128PackFormatColor( mesa_format format,
					    const GLubyte c[4] )
{
   switch ( format ) {
   case MESA_FORMAT_B5G6R5_UNORM:
      return R128PACKCOLOR565( c[0], c[1], c[2] );
   case MESA_FORMAT_B2G3R3_UNORM:
      return R128PACKCOLOR332( c[0], c[1], c[2] );
   default:
      return R128PACKCOLOR8888( c[0], c[1], c[2], c[3] );
   }
}

static inline uint32_t r128PackColor( GLuint cpp,
                                      GLubyte r, GLubyte g,
                                      GLubyte b, GLubyte a )
{
    switch ( cpp ) {
    case 2:
       return R128PACKCOLOR565( r, g, b );
    case 4:
       return R128PACKCOLOR8888( r, g, b, a );
    default:
       return 0;
    }
}

#endif /* __R128_TEX_H__ */
