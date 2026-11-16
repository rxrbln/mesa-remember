/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#include "main/glheader.h"
#include "main/colormac.h"
#include "main/context.h"
#include "main/enums.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texstore.h"
#include "main/texformat.h"
#include "util/u_memory.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "drivers/common/meta.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "mgacontext.h"
#include "mgatex.h"
#include "mgaregs.h"
#include "mgaioctl.h"
#include "mga_xmesa.h"

/**
 * Set the texture wrap modes.
 * Currently \c GL_REPEAT, \c GL_CLAMP and \c GL_CLAMP_TO_EDGE are supported.
 * 
 * \param t Texture object whose wrap modes are to be set
 * \param swrap Wrap mode for the \a s texture coordinate
 * \param twrap Wrap mode for the \a t texture coordinate
 */

static void 
mgaSetTexWrapping( mgaTextureObjectPtr t, GLenum swrap, GLenum twrap )
{
   GLboolean  is_clamp = GL_FALSE;
   GLboolean  is_clamp_to_edge = GL_FALSE;
   GLboolean  unsupported = GL_FALSE;

   t->setup.texctl &= (TMC_clampu_MASK & TMC_clampv_MASK);
   t->setup.texctl2 &= (TMC_borderen_MASK);

   switch( swrap ) {
   case GL_REPEAT:
      break;
   case GL_CLAMP:
      t->setup.texctl |= TMC_clampu_enable;
      is_clamp = GL_TRUE;
      break;
   case GL_CLAMP_TO_EDGE:
      t->setup.texctl |= TMC_clampu_enable;
      is_clamp_to_edge = GL_TRUE;
      break;
   default:
      unsupported = GL_TRUE;
      break;
   }

   switch( twrap ) {
   case GL_REPEAT:
      break;
   case GL_CLAMP:
      t->setup.texctl |= TMC_clampv_enable;
      is_clamp = GL_TRUE;
      break;
   case GL_CLAMP_TO_EDGE:
      t->setup.texctl |= TMC_clampv_enable;
      is_clamp_to_edge = GL_TRUE;
      break;
   default:
      unsupported = GL_TRUE;
      break;
   }

   if ( is_clamp ) {
      t->setup.texctl2 |= TMC_borderen_enable;
   }

   t->border_fallback = (is_clamp && is_clamp_to_edge) || unsupported;
}


/**
 * Set the texture magnification and minification modes.
 * 
 * \param t Texture whose filter modes are to be set
 * \param minf Texture minification mode
 * \param magf Texture magnification mode
 */

static void
mgaSetTexFilter( mgaTextureObjectPtr t, GLenum minf, GLenum magf )
{
   GLuint val = 0;

   switch (minf) {
   case GL_NEAREST: val = TF_minfilter_nrst; break;
   case GL_LINEAR: val = TF_minfilter_bilin; break;
   case GL_NEAREST_MIPMAP_NEAREST: val = TF_minfilter_mm1s; break;
   case GL_LINEAR_MIPMAP_NEAREST: val = TF_minfilter_mm4s; break;
   case GL_NEAREST_MIPMAP_LINEAR: val = TF_minfilter_mm2s; break;
   case GL_LINEAR_MIPMAP_LINEAR: val = TF_minfilter_mm8s; break;
   default: val = TF_minfilter_nrst; break;
   }

   switch (magf) {
   case GL_NEAREST: val |= TF_magfilter_nrst; break;
   case GL_LINEAR: val |= TF_magfilter_bilin; break;
   default: val |= TF_magfilter_nrst; break;
   }

   /* See OpenGL 1.2 specification */
   if (magf == GL_LINEAR && (minf == GL_NEAREST_MIPMAP_NEAREST ||
			     minf == GL_NEAREST_MIPMAP_LINEAR)) {
      val |= MGA_FIELD( TF_fthres, 0x20 ); /* c = 0.5 */
   } else {
      val |= MGA_FIELD( TF_fthres, 0x10 ); /* c = 0 */
   }


   /* Mask off the bits for the fields we are setting.  Remember, the MGA mask
    * defines have 0s for the bits in the named fields.  This is the opposite
    * of most of the other drivers.
    */

   t->setup.texfilter &= (TF_minfilter_MASK &
			  TF_magfilter_MASK &
			  TF_fthres_MASK);
   t->setup.texfilter |= val;
}

static void mgaSetTexBorderColor(mgaTextureObjectPtr t, const GLfloat color[4])
{
   GLubyte c[4];
   CLAMPED_FLOAT_TO_UBYTE(c[0], color[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], color[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], color[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], color[3]);
   t->setup.texbordercol = PACK_COLOR_8888(c[3], c[0], c[1], c[2] );
}


/**
 * Update the wrap, filter and border color state from the sampler in
 * effect for the texture unit.
 */
void
mgaSetTexSampler( mgaTextureObjectPtr t, const struct gl_sampler_object *samp )
{
   mgaSetTexWrapping( t, samp->Attrib.WrapS, samp->Attrib.WrapT );
   mgaSetTexFilter( t, samp->Attrib.MinFilter, samp->Attrib.MagFilter );
   mgaSetTexBorderColor( t, samp->Attrib.state.border_color.f );
}


static mesa_format
mgaChooseTextureFormat( struct gl_context *ctx, GLenum target,
                        GLint internalFormat, GLenum format, GLenum type )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const GLboolean do32bpt =
       ( mmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 );
   const GLboolean force16bpt =
       ( mmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 );
   (void) format;

   switch ( internalFormat ) {
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      switch ( type ) {
      case GL_UNSIGNED_INT_10_10_10_2:
      case GL_UNSIGNED_INT_2_10_10_10_REV:
	 return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
	 return MESA_FORMAT_B4G4R4A4_UNORM;
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      default:
         return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
      }

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
      switch ( type ) {
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
	 return MESA_FORMAT_B4G4R4A4_UNORM;
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      case GL_UNSIGNED_SHORT_5_6_5:
      case GL_UNSIGNED_SHORT_5_6_5_REV:
	 return MESA_FORMAT_B5G6R5_UNORM;
      default:
         return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;
      }

   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return !force16bpt ?
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGBA4:
   case GL_RGBA2:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return !force16bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case GL_RGB5:
   case GL_RGB4:
   case GL_R3_G3_B2:
      return MESA_FORMAT_B5G6R5_UNORM;

   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
      /* The G200 has no 8 bit alpha or luminance texels: 8888 with 32 bit
       * textures, 4444 or 565 else
       */
      return MGA_IS_G400(mmesa) ? MESA_FORMAT_LA_UNORM8 :
             do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      return MGA_IS_G400(mmesa) ? MESA_FORMAT_LA_UNORM8 :
             do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_LUMINANCE4_ALPHA4:
   case GL_LUMINANCE6_ALPHA2:
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
      return MGA_IS_G400(mmesa) ? MESA_FORMAT_LA_UNORM8 :
             do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_INTENSITY:
   case GL_INTENSITY4:
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_COMPRESSED_INTENSITY:
      return MGA_IS_G400(mmesa) ? MESA_FORMAT_I_UNORM8 :
             do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_YCBCR_MESA:
      if (MGA_IS_G400(mmesa) &&
          (type == GL_UNSIGNED_SHORT_8_8_APPLE ||
           type == GL_UNSIGNED_BYTE))
         return MESA_FORMAT_YCBCR;
      else
         return MESA_FORMAT_YCBCR_REV;

   default:
      return _mesa_choose_tex_format( ctx, target, internalFormat,
                                      format, type );
   }
}


static struct gl_texture_object *
mgaNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   mgaTextureObjectPtr t = CALLOC_STRUCT( mga_texture_object_s );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );

   /* Initialize non-image-dependent parts of the state:
    */
   t->setup.texctl = TMC_takey_1 | TMC_tamask_0;
   t->setup.texctl2 = TMC_ckstransdis_enable;
   t->setup.texfilter = TF_filteralpha_enable | TF_uvoffset_OGL;
   t->border_fallback = GL_FALSE;
   t->texenv_fallback = GL_FALSE;
   t->dirty = GL_TRUE;

   mgaSetTexSampler( t, &t->base.Sampler );

   return &t->base;
}


static void mgaDeleteTexture( struct gl_context *ctx,
                              struct gl_texture_object *tObj )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );

   FLUSH_BATCH( mmesa );
   mgaDestroyTexObj( mmesa, mga_tex_obj( tObj ) );

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object(ctx, tObj);
}


static void mgaTexEnv( struct gl_context *ctx, GLenum target,
			 GLenum pname, const GLfloat *param )
{
   GLuint unit = ctx->Texture.CurrentUnit;
   struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[unit];
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   switch( pname ) {
   case GL_TEXTURE_ENV_COLOR: {
      GLubyte c[4];

      UNCLAMPED_FLOAT_TO_UBYTE(c[0], texUnit->EnvColor[0]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[1], texUnit->EnvColor[1]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[2], texUnit->EnvColor[2]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[3], texUnit->EnvColor[3]);
      mmesa->envcolor[unit] = PACK_COLOR_8888( c[3], c[0], c[1], c[2] );
      break;
   }
   }
}


static struct gl_texture_image *
mgaNewTextureImage( struct gl_context *ctx )
{
   return calloc( 1, sizeof( mga_texture_image ) );
}


static void
mgaFreeTextureImageBuffer( struct gl_context *ctx,
                           struct gl_texture_image *texImage )
{
   mga_tex_image( texImage )->in_tree = GL_FALSE;
   _swrast_free_texture_image_buffer( ctx, texImage );
}


static GLuint
mga_tree_images( mgaTextureObjectPtr t )
{
   GLuint i, n = 0;

   for ( i = 0 ; i < MAX_TEXTURE_LEVELS ; i++ )
      if ( t->base.Image[0][i] && mga_tex_image( t->base.Image[0][i] )->in_tree )
         n++;
   return n;
}


/* Images are stored in the mipmap tree of the buffer object when they fit
 * it, a new tree replaces one without images.  Others keep a system copy
 * and are moved into a tree when the texture is validated.
 */
static GLboolean
mgaAllocTextureImageBuffer( struct gl_context *ctx,
                            struct gl_texture_image *texImage )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   mgaTextureObjectPtr t = mga_tex_obj( texImage->TexObject );

   /* Queued vertices still use the current buffer object */
   FLUSH_BATCH( mmesa );

   ctx->Driver.FreeTextureImageBuffer( ctx, texImage );
   t->dirty = GL_TRUE;
   mmesa->NewGLState |= _NEW_TEXTURE;

   if ( texImage->Depth == 1 && !texImage->Face &&
        mgaTreeDirectFormat( mmesa, texImage->TexFormat ) &&
        (mgaTreeFits( t, texImage ) ||
         (!mga_tree_images( t ) && mgaTreeCreate( mmesa, t, texImage ))) ) {
      if ( !_swrast_init_texture_image( texImage ) )
         return GL_FALSE;
      mga_tex_image( texImage )->in_tree = GL_TRUE;
      return GL_TRUE;
   }

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}


/* A busy buffer object is replaced instead of waited for when the only
 * image in it is completely overwritten.
 */
static void
mga_tree_prepare_access( mgaContextPtr mmesa, mgaTextureObjectPtr t,
                         struct gl_texture_image *texImage, GLbitfield mode,
                         GLuint x, GLuint y, GLuint w, GLuint h )
{
   FLUSH_BATCH( mmesa );
   if ( mga_cmdbuf_references( &mmesa->cmdbuf, t->bo ) )
      mgaFlushCmdBuf( mmesa );

   if ( !(mode & GL_MAP_WRITE_BIT) ) {
      mga_bo_wait( t->bo, MGA_GEM_WAIT_READ );
      return;
   }

   if ( !mga_bo_busy( t->bo ) )
      return;

   if ( x == 0 && y == 0 && w == texImage->Width && h == texImage->Height &&
        mga_tree_images( t ) == 1 ) {
      struct mga_bo *bo = mga_bo_create( &mmesa->mgaScreen->bom,
                                         t->bo->size, MGA_GEM_DOMAIN_VRAM );

      if ( bo ) {
         mga_bo_reference( &t->bo, NULL );
         t->bo = bo;
         return;
      }
   }
   mga_bo_wait( t->bo, 0 );
}


/* A write to part of an image the engine still reads goes to a staging
 * buffer of its own, blitted into the tree at unmap in command order and
 * freed by the kernel once the blit ran: no wait
 */
static GLboolean
mga_stage_map( mgaContextPtr mmesa, mgaTextureObjectPtr t,
               struct gl_texture_image *texImage, GLbitfield mode,
               GLuint x, GLuint y, GLuint w, GLuint h,
               GLubyte **map, GLint *stride )
{
   mga_texture_image *mi = mga_tex_image( texImage );
   const GLuint cpp = _mesa_get_format_bytes( texImage->TexFormat );
   const GLuint pitch = _mesa_format_row_stride( texImage->TexFormat,
                                                 texImage->Width ) / cpp;
   const GLuint spitch = ALIGN( w, 8 );

   if ( !(mode & GL_MAP_INVALIDATE_RANGE_BIT) || (mode & GL_MAP_READ_BIT) ||
        (cpp != 1 && cpp != 2 && cpp != 4) || pitch % 32 || pitch >= 4096 ||
        spitch >= 4096 || !w || !h ||
        (x == 0 && y == 0 && w == texImage->Width && h == texImage->Height &&
         mga_tree_images( t ) == 1) )
      return GL_FALSE;
   if ( !mga_cmdbuf_references( &mmesa->cmdbuf, t->bo ) && !mga_bo_busy( t->bo ) )
      return GL_FALSE;
   mi->stage_bo = mga_bo_create( &mmesa->mgaScreen->bom,
                                 ALIGN( spitch * cpp * h, 4096 ),
                                 MGA_GEM_DOMAIN_VRAM );
   if ( mi->stage_bo && !mga_bo_map( mi->stage_bo ) )
      mga_bo_reference( &mi->stage_bo, NULL );
   if ( !mi->stage_bo )
      return GL_FALSE;

   mi->stage_pitch = spitch;
   mi->stage_x = x;
   mi->stage_y = y;
   mi->stage_w = w;
   mi->stage_h = h;
   *map = mi->stage_bo->map;
   *stride = spitch * cpp;
   return GL_TRUE;
}

static void
mgaUnmapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                      GLuint slice )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   mgaTextureObjectPtr t = mga_tex_obj( texImage->TexObject );
   mga_texture_image *mi = mga_tex_image( texImage );
   const GLuint cpp = _mesa_get_format_bytes( texImage->TexFormat );
   const GLint stride = _mesa_format_row_stride( texImage->TexFormat,
                                                 texImage->Width );
   const GLubyte *src;
   GLubyte *dst;
   GLuint i;

   if ( !mi->stage_bo )
      return;

   if ( !mgaBlitBo( mmesa, cpp, mi->stage_bo, 0, mi->stage_pitch, 0, 0, t->bo,
                    t->tree_offsets[texImage->Level], stride / cpp,
                    mi->stage_x, mi->stage_y, mi->stage_w, mi->stage_h ) ) {
      /* refused: copy by the CPU behind the engine */
      mgaFlushCmdBuf( mmesa );
      mga_bo_wait( t->bo, 0 );
      dst = (GLubyte *)mga_bo_map( t->bo );
      src = mi->stage_bo->map;
      if ( dst ) {
         dst += t->tree_offsets[texImage->Level] + mi->stage_y * stride +
                mi->stage_x * cpp;
         for ( i = 0 ; i < mi->stage_h ; i++ )
            memcpy( dst + i * stride, src + i * mi->stage_pitch * cpp,
                    mi->stage_w * cpp );
      }
   }
   mga_bo_reference( &mi->stage_bo, NULL );
}

static void
mgaMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                    GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                    GLbitfield mode, GLubyte **map, GLint *stride )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   mgaTextureObjectPtr t = mga_tex_obj( texImage->TexObject );
   GLubyte *base;

   /* A system copy is uploaded before the texture is used next */
   if ( !mga_tex_image( texImage )->in_tree ) {
      if ( mode & GL_MAP_WRITE_BIT ) {
         t->dirty = GL_TRUE;
         mmesa->NewGLState |= _NEW_TEXTURE;
      }
      _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map,
                            stride );
      return;
   }

   if ( mga_stage_map( mmesa, t, texImage, mode, x, y, w, h, map, stride ) )
      return;

   mga_tree_prepare_access( mmesa, t, texImage, mode, x, y, w, h );
   base = mga_bo_map( t->bo );
   if ( !base ) {
      *map = NULL;
      *stride = 0;
      return;
   }

   *stride = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
   *map = base + t->tree_offsets[texImage->Level] + y * *stride +
          x * _mesa_get_format_bytes( texImage->TexFormat );
}


/* Window system buffer to a tree image by the blitter, a row at a time:
 * window buffers are stored top to bottom, textures bottom to top
 */
static void
mgaCopyTexSubImage( struct gl_context *ctx, GLuint dims,
                    struct gl_texture_image *texImage,
                    GLint xoffset, GLint yoffset, GLint slice,
                    struct gl_renderbuffer *rb, GLint x, GLint y,
                    GLsizei width, GLsizei height )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   mgaTextureObjectPtr t = mga_tex_obj( texImage->TexObject );
   const GLuint cpp = _mesa_get_format_bytes( texImage->TexFormat );
   struct mga_renderbuffer *src;
   GLuint pitch;
   GLint i = 0;

   if ( dims != 2 || slice || !mga_tex_image( texImage )->in_tree ||
        !t->bo || !_mesa_is_winsys_fbo( ctx->ReadBuffer ) ||
        rb->Format != texImage->TexFormat || ctx->_ImageTransferState )
      goto fallback;

   mgaPrepareRender( mmesa );
   src = mga_renderbuffer( rb );
   pitch = _mesa_format_row_stride( texImage->TexFormat,
                                    texImage->Width ) / cpp;
   if ( !src->bo || src->cpp != cpp )
      goto fallback;

   for ( ; i < height ; i++ ) {
      if ( !mgaBlitBo( mmesa, cpp, src->bo, 0, src->pitch / cpp,
                       x, rb->Height - 1 - (y + i),
                       t->bo, t->tree_offsets[texImage->Level], pitch,
                       xoffset, yoffset + i, width, 1 ) )
         goto fallback;
   }
   return;

fallback:
   _mesa_meta_CopyTexSubImage( ctx, dims, texImage, xoffset, yoffset + i,
                               slice, rb, x, y + i, width, height - i );
}


void
mgaInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= mgaChooseTextureFormat;
   functions->NewTextureObject		= mgaNewTextureObject;
   functions->DeleteTexture		= mgaDeleteTexture;
   functions->TexEnv			= mgaTexEnv;
   functions->NewTextureImage		= mgaNewTextureImage;
   functions->FreeTextureImageBuffer	= mgaFreeTextureImageBuffer;
   functions->MapTextureImage		= mgaMapTextureImage;
   functions->UnmapTextureImage		= mgaUnmapTextureImage;
   functions->AllocTextureImageBuffer	= mgaAllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
   functions->CopyTexSubImage		= mgaCopyTexSubImage;
}
