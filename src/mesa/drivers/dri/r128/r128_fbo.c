/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file r128_fbo.c
 * Renderbuffers of framebuffer objects and rendering to textures.  Both
 * are stored bottom to top like textures, unlike the window system
 * buffers.
 */

#include "main/mtypes.h"
#include "main/fbobject.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "util/u_memory.h"

#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_span.h"
#include "r128_tex.h"

/* Formats the engine renders to, see r128UpdateDrawBuffer() */
static mesa_format
r128RenderbufferFormat( GLenum internalFormat )
{
   switch ( internalFormat ) {
   case GL_R3_G3_B2:
   case GL_RGB4:
   case GL_RGB5:
   case GL_RGB565:
      return MESA_FORMAT_B5G6R5_UNORM;
   case GL_RGB:
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
   case GL_RGBA:
   case GL_RGBA2:
   case GL_RGBA4:
   case GL_RGB5_A1:
   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return MESA_FORMAT_B8G8R8A8_UNORM;
   case GL_DEPTH_COMPONENT16:
      return MESA_FORMAT_Z_UNORM16;
   /* Stencil only exists in the 24-bit depth buffer */
   case GL_DEPTH_COMPONENT:
   case GL_DEPTH_COMPONENT24:
   case GL_DEPTH_COMPONENT32:
   case GL_STENCIL_INDEX:
   case GL_STENCIL_INDEX1_EXT:
   case GL_STENCIL_INDEX4_EXT:
   case GL_STENCIL_INDEX8_EXT:
   case GL_STENCIL_INDEX16_EXT:
   case GL_DEPTH_STENCIL_EXT:
   case GL_DEPTH24_STENCIL8_EXT:
      return MESA_FORMAT_Z24_UNORM_S8_UINT;
   default:
      return MESA_FORMAT_NONE;
   }
}

/* Linear video memory, the pitch aligned like the window depth buffer */
static GLboolean
r128AllocRenderbufferStorage( struct gl_context *ctx,
			      struct gl_renderbuffer *rb,
			      GLenum internalFormat,
			      GLuint width, GLuint height )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct r128_renderbuffer *rrb = r128_renderbuffer(rb);
   uint64_t size;

   FLUSH_BATCH( rmesa );
   /* The storage of a bound render target changes in place */
   rmesa->dirty |= R128_UPLOAD_ALL;

   rb->Format = r128RenderbufferFormat( internalFormat );
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   r128_bo_reference( &rrb->bo, NULL );
   rrb->offset = 0;
   rrb->cpp = 0;
   rrb->pitch = 0;

   /* An unsupported format leaves the framebuffer incomplete */
   if ( rb->Format == MESA_FORMAT_NONE || !width || !height )
      return GL_TRUE;

   rrb->cpp = _mesa_get_format_bytes( rb->Format );
   rrb->pitch = ALIGN( width, 32 ) * rrb->cpp;
   size = (uint64_t) rrb->pitch * height;
   rrb->bo = r128_bo_create( &rmesa->r128Screen->bom, ALIGN( size, 4096 ),
			     R128_GEM_DOMAIN_VRAM );
   return rrb->bo != NULL;
}

static struct gl_renderbuffer *
r128NewRenderbuffer( struct gl_context *ctx, GLuint name )
{
   struct r128_renderbuffer *rrb = CALLOC_STRUCT( r128_renderbuffer );
   struct gl_renderbuffer *rb;

   if ( !rrb )
      return NULL;

   rb = &rrb->base.Base;
   _mesa_init_renderbuffer( rb, name );
   rb->ClassID = R128_RB_CLASS;
   rb->Delete = r128DeleteRenderbuffer;
   rb->AllocStorage = r128AllocRenderbufferStorage;
   return rb;
}

/* Point a texture renderbuffer at the current storage of its image, the
 * levels of a texture may move between buffer objects.  Returns whether
 * the storage changed.
 */
GLboolean
r128UpdateTextureRenderbuffer( struct r128_renderbuffer *rrb )
{
   struct gl_texture_image *image = rrb->base.Base.TexImage;
   struct r128_mipmap_tree *mt;
   struct r128_bo *bo = NULL;
   GLuint offset = 0, pitch = 0;

   if ( !image )
      return GL_FALSE;

   mt = r128_tex_image( image )->mt;
   if ( mt ) {
      bo = mt->bo;
      offset = mt->offsets[image->Level];
      pitch = r128_mt_pitch( mt, image->Level );
   }
   rrb->cpp = _mesa_get_format_bytes( image->TexFormat );
   if ( rrb->bo == bo && rrb->offset == offset && rrb->pitch == pitch )
      return GL_FALSE;

   r128_bo_reference( &rrb->bo, bo );
   rrb->offset = offset;
   rrb->pitch = pitch;
   return GL_TRUE;
}

static void
r128RenderTexture( struct gl_context *ctx, struct gl_framebuffer *fb,
		   struct gl_renderbuffer_attachment *att )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct r128_renderbuffer *rrb = r128_renderbuffer(att->Renderbuffer);

   FLUSH_BATCH( rmesa );

   /* Another level of the same texture reuses the renderbuffer */
   rrb->layer = att->Zoffset;
   r128UpdateTextureRenderbuffer( rrb );
   rmesa->dirty |= R128_UPLOAD_ALL;

   if ( fb == ctx->DrawBuffer )
      rmesa->NewGLState |= _NEW_BUFFERS;
}

/* Later texturing from the image submits the rendering first, see
 * r128EmitHwState()
 */
static void
r128FinishRenderTexture( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   FLUSH_BATCH( R128_CONTEXT(ctx) );
}

void
r128InitFboFuncs( struct dd_function_table *functions )
{
   functions->NewRenderbuffer = r128NewRenderbuffer;
   functions->RenderTexture = r128RenderTexture;
   functions->FinishRenderTexture = r128FinishRenderTexture;
}
