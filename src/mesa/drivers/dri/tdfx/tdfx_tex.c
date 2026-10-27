/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * New fixes:
 *	Daniel Borca <dborca@users.sourceforge.net>, 19 Jul 2004
 *
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Brian Paul <brianp@valinux.com>
 *
 */


#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texformat.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "util/u_memory.h"
#include "swrast/swrast.h"

#include "tdfx_context.h"
#include "tdfx_regs.h"
#include "tdfx_tex.h"
#include "tdfx_texman.h"


static int
logbase2(int n)
{
    GLint i = 1;
    GLint log2 = 0;

    if (n < 0) {
        return -1;
    }

    while (n > i) {
        i *= 2;
        log2++;
    }
    if (i != n) {
        return -1;
    }
    else {
        return log2;
    }
}


/*
 * Compute various texture image parameters.
 * Input:  w, h - source texture width and height
 * Output:  lodlevel - log2 of the larger texture dimension
 *          aspectratio - log2 of width / height, limited to 8:1
 *          sscale - S scale factor used during triangle setup
 *          tscale - T scale factor used during triangle setup
 *          wscale - OpenGL -> hardware image width scale factor
 *          hscale - OpenGL -> hardware image height scale factor
 *
 * Sample results:
 *      w    h       lodlevel   aspectRatio
 *     128  128      7           0
 *      64   32      6           1
 *      32   64      6          -1
 */
void
tdfxTexGetInfo(const struct gl_context *ctx, int w, int h,
               int *lodlevel, int *aspectratio,
               float *sscale, float *tscale,
               int *wscale, int *hscale)
{
    int logw, logh, ar, lod, ws, hs;
    float s, t;

    assert(w >= 1);
    assert(h >= 1);

    logw = logbase2(w);
    logh = logbase2(h);
    ar = logw - logh;  /* aspect ratio = difference in log dimensions */
    s = t = 256.0;
    ws = hs = 1;

    /* Hardware only allows a maximum aspect ratio of 8x1, so handle
       |ar| > 3 by scaling the image and using an 8x1 aspect ratio */
    if (ar >= 0) {
        assert(w >= h);
        lod = logw;
        if (ar <= 3) {
            t = 256 >> ar;
        }
        else {
            /* have to stretch image height */
            t = 32.0;
            hs = 1 << (ar - 3);
            ar = 3;
        }
    }
    else {
        assert(w < h);
        lod = logh;
        if (ar >= -3) {
            s = 256 >> -ar;
        }
        else {
            /* have to stretch image width */
            s = 32.0;
            ws = 1 << (-ar - 3);
            ar = -3;
        }
    }

    if (lodlevel)
        *lodlevel = lod;
    if (aspectratio)
        *aspectratio = ar;
    if (sscale)
        *sscale = s;
    if (tscale)
        *tscale = t;
    if (wscale)
        *wscale = ws;
    if (hscale)
        *hscale = hs;
}


/*
 * Return the textureMode format for the given mesa texture format, the
 * 8 bit alpha format expands to all channels like GL intensity.
 */
int
tdfxTexHwFormat(mesa_format mesaFormat)
{
   switch (mesaFormat) {
   case MESA_FORMAT_I_UNORM8:
   case MESA_FORMAT_A_UNORM8:
      return SST_TEXFMT_ALPHA_8;
   case MESA_FORMAT_L_UNORM8:
      return SST_TEXFMT_INTENSITY_8;
   case MESA_FORMAT_LA_UNORM8:
      return SST_TEXFMT_ALPHA_INTENSITY_88;
   case MESA_FORMAT_B5G6R5_UNORM:
      return SST_TEXFMT_RGB_565;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      return SST_TEXFMT_ARGB_4444;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      return SST_TEXFMT_ARGB_1555;
   case MESA_FORMAT_B8G8R8A8_UNORM:
      return SST_TEXFMT_ARGB_8888;
   default:
      return -1;
   }
}


static GLuint
wrapBits( GLenum wrap, GLuint clamp, GLuint mirror, GLuint *lod )
{
   switch (wrap) {
   case GL_REPEAT:
      return 0;
   case GL_MIRRORED_REPEAT:
      *lod |= mirror;
      return 0;
   default:
      return clamp;
   }
}

/*
 * Filter and wrap bits of textureMode and tLOD from the sampler in effect.
 * Mipmap levels are not blended, the LOD selects the nearest one.
 */
static void
tdfxTexSetSampler(tdfxTexInfo *ti, const struct gl_sampler_object *samp)
{
    ti->mode = 0;
    ti->lod = 0;

    switch (samp->Attrib.MinFilter) {
    case GL_NEAREST:
    case GL_LINEAR:
        ti->mipmap = GL_FALSE;
        break;
    default:
        ti->mipmap = GL_TRUE;
        break;
    }
    ti->lodBlend = samp->Attrib.MinFilter == GL_NEAREST_MIPMAP_LINEAR ||
                   samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR;
    if (samp->Attrib.MinFilter == GL_LINEAR ||
        samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_NEAREST ||
        samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR)
        ti->mode |= SST_TMINFILTER;
    if (samp->Attrib.MagFilter != GL_NEAREST)
        ti->mode |= SST_TMAGFILTER;

    ti->mode |= wrapBits(samp->Attrib.WrapS, SST_TCLAMPS, SST_TMIRRORS,
                         &ti->lod);
    ti->mode |= wrapBits(samp->Attrib.WrapT, SST_TCLAMPT, SST_TMIRRORT,
                         &ti->lod);
}


/*
 * Compute the hardware description of the levels in use for a texture
 * unit.  Returns GL_FALSE if the hardware can not sample it.
 */
GLboolean
tdfxTexValidate(struct gl_context *ctx, struct gl_texture_object *tObj,
                GLuint unit)
{
    tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);
    const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, unit);
    struct gl_texture_image *baseImage;
    GLint minl, maxl, format;

    tdfxTexSetSampler(ti, samp);

    minl = maxl = tObj->Attrib.BaseLevel;
    baseImage = tObj->Image[0][minl];
    if (!baseImage || baseImage->Border > 0 ||
        logbase2(baseImage->Width) < 0 || logbase2(baseImage->Height) < 0)
       return GL_FALSE;

    format = tdfxTexHwFormat(baseImage->TexFormat);
    if (format < 0)
       return GL_FALSE;

    /* largest level, aspect ratio and texcoord scale factors */
    tdfxTexGetInfo(ctx, baseImage->Width, baseImage->Height,
                   &ti->largeLog2, &ti->aspect,
                   &ti->sScale, &ti->tScale, NULL, NULL);

    if (ti->mipmap) {
        maxl = MIN2(tObj->Attrib.MaxLevel,
                    minl + (GLint) baseImage->MaxNumLevels - 1);
        maxl = MIN2(maxl, minl + (GLint) (samp->Attrib.MaxLod + 0.5f));
        while (maxl > minl && !tObj->Image[0][maxl])
           maxl--;
        maxl = MAX2(maxl, minl);
        tdfxTexGetInfo(ctx, tObj->Image[0][maxl]->Width,
                       tObj->Image[0][maxl]->Height,
                       &ti->smallLog2, NULL, NULL, NULL, NULL, NULL);
    }
    else {
        ti->smallLog2 = ti->largeLog2;
    }

    if (ti->minLevel != minl || ti->maxLevel != maxl || ti->format != format)
       ti->dirty = GL_TRUE;
    ti->minLevel = minl;
    ti->maxLevel = maxl;
    ti->format = format;
    return GL_TRUE;
}


static mesa_format
tdfxChooseTextureFormat( struct gl_context *ctx, GLenum target,
                         GLint internalFormat, GLenum srcFormat,
                         GLenum srcType )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const GLboolean allow32bpt = TDFX_IS_NAPALM(fxMesa);

   switch (internalFormat) {
   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
      return MESA_FORMAT_A_UNORM8;
   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      return MESA_FORMAT_L_UNORM8;
   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_LUMINANCE4_ALPHA4:
   case GL_LUMINANCE6_ALPHA2:
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
      return MESA_FORMAT_LA_UNORM8;
   case GL_INTENSITY:
   case GL_INTENSITY4:
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_COMPRESSED_INTENSITY:
      return MESA_FORMAT_I_UNORM8;
   case GL_R3_G3_B2:
   case GL_RGB4:
   case GL_RGB5:
      return MESA_FORMAT_B5G6R5_UNORM;
   case GL_COMPRESSED_RGB:
   case 3:
   case GL_RGB:
     if ( srcFormat == GL_RGB && srcType == GL_UNSIGNED_SHORT_5_6_5 ) {
       return MESA_FORMAT_B5G6R5_UNORM;
     }
     FALLTHROUGH;
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return allow32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;
   case GL_RGBA2:
   case GL_RGBA4:
      return MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_COMPRESSED_RGBA:
   case 4:
   case GL_RGBA:
     if ( srcFormat == GL_BGRA ) {
       if ( srcType == GL_UNSIGNED_INT_8_8_8_8_REV && allow32bpt ) {
         return MESA_FORMAT_B8G8R8A8_UNORM;
       }
       else if ( srcType == GL_UNSIGNED_SHORT_4_4_4_4_REV ) {
         return MESA_FORMAT_B4G4R4A4_UNORM;
       }
       else if ( srcType == GL_UNSIGNED_SHORT_1_5_5_5_REV ) {
         return MESA_FORMAT_B5G5R5A1_UNORM;
       }
     }
     FALLTHROUGH;
   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return allow32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;
   default:
      /* sampled by swrast */
      return _mesa_choose_tex_format( ctx, target, internalFormat,
                                      srcFormat, srcType );
   }
}


static struct gl_texture_object *
tdfxNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   tdfxTexInfo *ti = CALLOC_STRUCT( tdfxTexInfo_t );

   if ( ti == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &ti->base, name, target );

   ti->minLevel = ti->maxLevel = -1;
   ti->dirty = GL_TRUE;
   list_inithead( &ti->tmu_link[0] );
   list_inithead( &ti->tmu_link[1] );

   return &ti->base;
}


/*
 * Called via glDeleteTextures to delete a texture object.
 */
static void
tdfxDeleteTexture(struct gl_context * ctx, struct gl_texture_object *tObj)
{
    tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

    tdfxTMFreeTexture(fxMesa, tObj);
    fxMesa->new_state |= TDFX_NEW_TEXTURE;
    /* Free mipmap images and the texture object itself */
    _mesa_delete_texture_object(ctx, tObj);
}


/*
 * Called via glTexEnv.
 */
static void
tdfxTexEnv(struct gl_context * ctx, GLenum target, GLenum pname,
             const GLfloat * param)
{
    tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

    if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
        if (param)
            fprintf(stderr, "fxmesa: texenv(%x,%x)\n", pname,
                    (GLint) (*param));
        else
            fprintf(stderr, "fxmesa: texenv(%x)\n", pname);
    }

    fxMesa->new_state |= TDFX_NEW_TEXTURE;
}


/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
tdfxMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                     GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                     GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
      tdfxTexInfo *ti = TDFX_TEXTURE_DATA(texImage->TexObject);
      const GLuint l = texImage->Level;

      /* the Voodoo2 downloads the written rows of a level again */
      if (TDFX_IS_CVG(fxMesa) && fxMesa->fxScreen->partial_texload &&
	  !ti->dirty && slice == 0) {
	 if (!ti->subDirty) {
	    GLuint i;

	    for (i = 0; i < MAX_TEXTURE_LEVELS; i++)
	       ti->dirtyY0[i] = ti->dirtyY1[i] = 0;
	 }
	 if (ti->dirtyY0[l] >= ti->dirtyY1[l]) {
	    ti->dirtyY0[l] = y;
	    ti->dirtyY1[l] = y + h;
	 } else {
	    ti->dirtyY0[l] = MIN2(ti->dirtyY0[l], (GLint) y);
	    ti->dirtyY1[l] = MAX2(ti->dirtyY1[l], (GLint) (y + h));
	 }
	 ti->subDirty = GL_TRUE;
      } else {
	 ti->dirty = GL_TRUE;
      }
      fxMesa->new_state |= TDFX_NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}


static GLboolean
tdfxAllocTextureImageBuffer( struct gl_context *ctx,
                             struct gl_texture_image *texImage )
{
   TDFX_TEXTURE_DATA(texImage->TexObject)->dirty = GL_TRUE;
   TDFX_CONTEXT(ctx)->new_state |= TDFX_NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}


void tdfxInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= tdfxChooseTextureFormat;
   functions->NewTextureObject		= tdfxNewTextureObject;
   functions->DeleteTexture		= tdfxDeleteTexture;
   functions->TexEnv			= tdfxTexEnv;
   functions->MapTextureImage		= tdfxMapTextureImage;
   functions->AllocTextureImageBuffer	= tdfxAllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
