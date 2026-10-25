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
 * Output:  lodlevel - Glide lod level token for the larger texture dimension
 *          aspectratio - Glide aspect ratio token
 *          sscale - S scale factor used during triangle setup
 *          tscale - T scale factor used during triangle setup
 *          wscale - OpenGL -> Glide image width scale factor
 *          hscale - OpenGL -> Glide image height scale factor
 *
 * Sample results:
 *      w    h       lodlevel               aspectRatio
 *     128  128  GR_LOD_LOG2_128 (=7)  GR_ASPECT_LOG2_1x1 (=0)
 *      64   64  GR_LOD_LOG2_64 (=6)   GR_ASPECT_LOG2_1x1 (=0)
 *      64   32  GR_LOD_LOG2_64 (=6)   GR_ASPECT_LOG2_2x1 (=1)
 *      32   64  GR_LOD_LOG2_64 (=6)   GR_ASPECT_LOG2_1x2 (=-1)
 *      32   32  GR_LOD_LOG2_32 (=5)   GR_ASPECT_LOG2_1x1 (=0)
 */
void
tdfxTexGetInfo(const struct gl_context *ctx, int w, int h,
               GrLOD_t *lodlevel, GrAspectRatio_t *aspectratio,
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
        if (ar <= GR_ASPECT_LOG2_8x1) {
            t = 256 >> ar;
        }
        else {
            /* have to stretch image height */
            t = 32.0;
            hs = 1 << (ar - 3);
            ar = GR_ASPECT_LOG2_8x1;
        }
    }
    else {
        assert(w < h);
        lod = logh;
        if (ar >= GR_ASPECT_LOG2_1x8) {
            s = 256 >> -ar;
        }
        else {
            /* have to stretch image width */
            s = 32.0;
            ws = 1 << (-ar - 3);
            ar = GR_ASPECT_LOG2_1x8;
        }
    }

    if (lodlevel)
        *lodlevel = (GrLOD_t) lod;
    if (aspectratio)
        *aspectratio = (GrAspectRatio_t) ar;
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
 * Return the Glide format for the given mesa texture format, the 8 bit
 * alpha format expands to all channels like GL intensity.
 */
GrTextureFormat_t
tdfxGlideFormat(mesa_format mesaFormat)
{
   switch (mesaFormat) {
   case MESA_FORMAT_I_UNORM8:
      return GR_TEXFMT_ALPHA_8;
   case MESA_FORMAT_A_UNORM8:
      return GR_TEXFMT_ALPHA_8;
   case MESA_FORMAT_L_UNORM8:
      return GR_TEXFMT_INTENSITY_8;
   case MESA_FORMAT_LA_UNORM8:
      return GR_TEXFMT_ALPHA_INTENSITY_88;
   case MESA_FORMAT_B5G6R5_UNORM:
      return GR_TEXFMT_RGB_565;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      return GR_TEXFMT_ARGB_4444;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      return GR_TEXFMT_ARGB_1555;
   case MESA_FORMAT_B8G8R8A8_UNORM:
      return GR_TEXFMT_ARGB_8888;
   default:
      return -1;
   }
}


/*
 * Update the filter and wrap modes from the sampler in effect.
 */
static void
tdfxTexSetSampler(tdfxContextPtr fxMesa, tdfxTexInfo *ti,
                  const struct gl_sampler_object *samp)
{
    /* Voodoo3/Banshee mipmap blending produces incorrectly filtered
     * colors for the smallest levels, Napalm uses the plain filters.
     */
    const GLboolean blend = !TDFX_IS_NAPALM(fxMesa);

    switch (samp->Attrib.MinFilter) {
    case GL_NEAREST:
        ti->mmMode = GR_MIPMAP_DISABLE;
        ti->minFilt = GR_TEXTUREFILTER_POINT_SAMPLED;
        ti->LODblend = FXFALSE;
        break;
    case GL_LINEAR:
        ti->mmMode = GR_MIPMAP_DISABLE;
        ti->minFilt = GR_TEXTUREFILTER_BILINEAR;
        ti->LODblend = FXFALSE;
        break;
    case GL_NEAREST_MIPMAP_LINEAR:
        if (blend) {
            if (fxMesa->haveTwoTMUs) {
                ti->mmMode = GR_MIPMAP_NEAREST;
                ti->LODblend = FXTRUE;
            }
            else {
                ti->mmMode = GR_MIPMAP_NEAREST_DITHER;
                ti->LODblend = FXFALSE;
            }
            ti->minFilt = GR_TEXTUREFILTER_POINT_SAMPLED;
            break;
        }
        FALLTHROUGH;
    case GL_NEAREST_MIPMAP_NEAREST:
        ti->mmMode = GR_MIPMAP_NEAREST;
        ti->minFilt = GR_TEXTUREFILTER_POINT_SAMPLED;
        ti->LODblend = FXFALSE;
        break;
    case GL_LINEAR_MIPMAP_LINEAR:
        if (blend) {
            if (fxMesa->haveTwoTMUs) {
                ti->mmMode = GR_MIPMAP_NEAREST;
                ti->LODblend = FXTRUE;
            }
            else {
                ti->mmMode = GR_MIPMAP_NEAREST_DITHER;
                ti->LODblend = FXFALSE;
            }
            ti->minFilt = GR_TEXTUREFILTER_BILINEAR;
            break;
        }
        FALLTHROUGH;
    case GL_LINEAR_MIPMAP_NEAREST:
        ti->mmMode = GR_MIPMAP_NEAREST;
        ti->minFilt = GR_TEXTUREFILTER_BILINEAR;
        ti->LODblend = FXFALSE;
        break;
    default:
        break;
    }

    ti->magFilt = samp->Attrib.MagFilter == GL_NEAREST ?
                  GR_TEXTUREFILTER_POINT_SAMPLED : GR_TEXTUREFILTER_BILINEAR;

    switch (samp->Attrib.WrapS) {
    case GL_REPEAT:
        ti->sClamp = GR_TEXTURECLAMP_WRAP;
        break;
    case GL_MIRRORED_REPEAT:
        ti->sClamp = GR_TEXTURECLAMP_MIRROR_EXT;
        break;
    default:
        ti->sClamp = GR_TEXTURECLAMP_CLAMP;
        break;
    }
    switch (samp->Attrib.WrapT) {
    case GL_REPEAT:
        ti->tClamp = GR_TEXTURECLAMP_WRAP;
        break;
    case GL_MIRRORED_REPEAT:
        ti->tClamp = GR_TEXTURECLAMP_MIRROR_EXT;
        break;
    default:
        ti->tClamp = GR_TEXTURECLAMP_CLAMP;
        break;
    }
}


/*
 * Compute the Glide texture description of the levels in use for a
 * texture unit.  Returns GL_FALSE if the hardware can not sample it.
 */
GLboolean
tdfxTexValidate(struct gl_context *ctx, struct gl_texture_object *tObj,
                GLuint unit)
{
    tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
    tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);
    const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, unit);
    struct gl_texture_image *baseImage;
    GrTextureFormat_t format;
    GLint minl, maxl;

    tdfxTexSetSampler(fxMesa, ti, samp);

    minl = maxl = tObj->Attrib.BaseLevel;
    baseImage = tObj->Image[0][minl];
    if (!baseImage || baseImage->Border > 0 ||
        logbase2(baseImage->Width) < 0 || logbase2(baseImage->Height) < 0)
       return GL_FALSE;

    format = tdfxGlideFormat(baseImage->TexFormat);
    if ((int) format < 0)
       return GL_FALSE;

    /* compute largeLodLog2, aspect ratio and texcoord scale factors */
    tdfxTexGetInfo(ctx, baseImage->Width, baseImage->Height,
                   &ti->info.largeLodLog2, &ti->info.aspectRatioLog2,
                   &ti->sScale, &ti->tScale, NULL, NULL);

    if (ti->mmMode != GR_MIPMAP_DISABLE) {
        /* mipmapping: need to compute smallLodLog2 */
        maxl = MIN2(tObj->Attrib.MaxLevel,
                    minl + (GLint) baseImage->MaxNumLevels - 1);
        maxl = MIN2(maxl, minl + (GLint) (samp->Attrib.MaxLod + 0.5f));
        while (maxl > minl && !tObj->Image[0][maxl])
           maxl--;
        maxl = MAX2(maxl, minl);
        tdfxTexGetInfo(ctx, tObj->Image[0][maxl]->Width,
                       tObj->Image[0][maxl]->Height,
                       &ti->info.smallLodLog2, NULL,
                       NULL, NULL, NULL, NULL);
    }
    else {
        /* not mipmapping: smallLodLog2 = largeLodLog2 */
        ti->info.smallLodLog2 = ti->info.largeLodLog2;
    }

    if (ti->minLevel != minl || ti->maxLevel != maxl ||
        ti->info.format != format)
       ti->dirty = GL_TRUE;
    ti->minLevel = minl;
    ti->maxLevel = maxl;
    ti->info.format = format;
    ti->info.data = NULL;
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

   ti->minFilt = GR_TEXTUREFILTER_POINT_SAMPLED;
   ti->magFilt = GR_TEXTUREFILTER_BILINEAR;
   ti->sClamp = GR_TEXTURECLAMP_WRAP;
   ti->tClamp = GR_TEXTURECLAMP_WRAP;
   ti->mmMode = GR_MIPMAP_NEAREST;
   ti->LODblend = FXFALSE;
   ti->minLevel = ti->maxLevel = -1;
   ti->dirty = GL_TRUE;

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
      TDFX_TEXTURE_DATA(texImage->TexObject)->dirty = GL_TRUE;
      TDFX_CONTEXT(ctx)->new_state |= TDFX_NEW_TEXTURE;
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
