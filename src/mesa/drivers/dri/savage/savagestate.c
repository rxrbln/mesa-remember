/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */


#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "main/mtypes.h"
#include "main/enums.h"
#include "main/macros.h"
#include "main/dd.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/viewport.h"

#include "savagedd.h"
#include "savagecontext.h"

#include "savagestate.h"
#include "savagetex.h"
#include "savagetris.h"
#include "savageioctl.h"
#include "savage_bci.h"

#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/t_context.h"

/* Savage4, ProSavage[DDR], SuperSavage watermarks */
#define S4_ZRLO 24
#define S4_ZRHI 24
#define S4_ZWLO 0
#define S4_ZWHI 0

#define S4_DRLO 0
#define S4_DRHI 0
#define S4_DWLO 0
#define S4_DWHI 0

#define S4_TR   15

/* Savage3D/MX/IX watermarks */
#define S3D_ZRLO 8
#define S3D_ZRHI 24
#define S3D_ZWLO 0
#define S3D_ZWHI 24

#define S3D_DRLO 0
#define S3D_DRHI 0
#define S3D_DWLO 0
#define S3D_DWHI 0

#define S3D_TR   15

static void savageBlendFunc_s4(struct gl_context *);
static void savageBlendFunc_s3d(struct gl_context *);


static void savageDDAlphaFunc_s4(struct gl_context *ctx, GLenum func, GLfloat ref)
{
    savageBlendFunc_s4(ctx);
}
static void savageDDAlphaFunc_s3d(struct gl_context *ctx, GLenum func, GLfloat ref)
{
    savageBlendFunc_s3d(ctx);
}

static GLboolean savageSrcFactorOK( GLenum f )
{
    switch (f) {
    case GL_ZERO: case GL_ONE:
    case GL_DST_COLOR: case GL_ONE_MINUS_DST_COLOR:
    case GL_SRC_ALPHA: case GL_ONE_MINUS_SRC_ALPHA:
    case GL_DST_ALPHA: case GL_ONE_MINUS_DST_ALPHA:
	return GL_TRUE;
    default:
	return GL_FALSE;
    }
}

static GLboolean savageDstFactorOK( GLenum f )
{
    switch (f) {
    case GL_ZERO: case GL_ONE:
    case GL_SRC_COLOR: case GL_ONE_MINUS_SRC_COLOR:
    case GL_SRC_ALPHA: case GL_ONE_MINUS_SRC_ALPHA:
    case GL_DST_ALPHA: case GL_ONE_MINUS_DST_ALPHA:
	return GL_TRUE;
    default:
	return GL_FALSE;
    }
}

/* The blend unit adds, one factor for color and alpha, no source color
 * source factor, destination color destination factor or constant color.
 */
static void savageUpdateBlendFallback( struct gl_context *ctx )
{
    const GLenum16 srcRGB = ctx->Color.Blend[0].SrcRGB;
    const GLenum16 srcA = ctx->Color.Blend[0].SrcA;
    const GLenum16 dstRGB = ctx->Color.Blend[0].DstRGB;
    const GLenum16 dstA = ctx->Color.Blend[0].DstA;

    FALLBACK( ctx, SAVAGE_FALLBACK_BLEND_EQ,
	      ctx->Color.BlendEnabled &&
	      (ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
	       ctx->Color.Blend[0].EquationA != GL_FUNC_ADD));
    FALLBACK( ctx, SAVAGE_FALLBACK_BLEND_FUNC,
	      ctx->Color.BlendEnabled &&
	      (srcRGB != srcA || dstRGB != dstA ||
	       !savageSrcFactorOK(srcRGB) || !savageDstFactorOK(dstRGB)));
}

static void savageDDBlendEquationSeparate(struct gl_context *ctx,
					  GLenum modeRGB, GLenum modeA)
{
    /* BlendEquation sets ColorLogicOpEnabled in an unexpected 
     * manner.  
     */
    FALLBACK( ctx, SAVAGE_FALLBACK_LOGICOP,
	      (ctx->Color.ColorLogicOpEnabled && 
	       ctx->Color.LogicOp != GL_COPY));

    savageUpdateBlendFallback( ctx );
}


static void savageBlendFunc_s4(struct gl_context *ctx)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    uint32_t drawLocalCtrl = imesa->regs.s4.drawLocalCtrl.ui;
    uint32_t drawCtrl0 = imesa->regs.s4.drawCtrl0.ui;
    uint32_t drawCtrl1 = imesa->regs.s4.drawCtrl1.ui;

    savageUpdateBlendFallback(ctx);

    /* set up draw control register (including blending, alpha
     * test, and shading model)
     */

    imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_FALSE;

    /*
     * blend modes
     */
    if(ctx->Color.BlendEnabled){
        switch (ctx->Color.Blend[0].DstRGB)
        {
            case GL_ZERO:
                imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_Zero;
                break;

            case GL_ONE:
                imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_One;
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_SRC_COLOR:
                imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_SrcClr;
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_SRC_COLOR:
                imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_1SrcClr;
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_SRC_ALPHA:
                imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_SrcAlpha;
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_SRC_ALPHA:
                imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_1SrcAlpha;
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)
                {
                    imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_One;
                }
                else
                {
                    imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode= DAM_DstAlpha;
                }
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)
                {
                    imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_Zero;
                }
                else
                {
                    imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode=DAM_1DstAlpha;
                    imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites= GL_TRUE;
                }
                break;
        }

        switch (ctx->Color.Blend[0].SrcRGB)
        {
            case GL_ZERO:
                imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_Zero;
                break;

            case GL_ONE:
                imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_One;
                break;

            case GL_DST_COLOR:
                imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_DstClr;
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_DST_COLOR:
                imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_1DstClr;
                imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_SRC_ALPHA:
                imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_SrcAlpha;
                break;

            case GL_ONE_MINUS_SRC_ALPHA:
                imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_1SrcAlpha;
                break;

            case GL_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)
                {
                    imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_One;
                }
                else
                {
                    imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode= SAM_DstAlpha;
                    imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites= GL_TRUE;
                }
                break;

            case GL_ONE_MINUS_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)          
                {
                    imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_Zero;
                }
                else
                {
                    imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode=SAM_1DstAlpha;
                    imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites= GL_TRUE;
                }
                break;
        }
    }
    else
    {
        imesa->regs.s4.drawLocalCtrl.ni.dstAlphaMode = DAM_Zero;
        imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode = SAM_One;
    }

    /* alpha test*/

    if(ctx->Color.AlphaEnabled) 
    {
        ACmpFunc a;
	GLubyte alphaRef;

	CLAMPED_FLOAT_TO_UBYTE(alphaRef,ctx->Color.AlphaRef);
         
        switch(ctx->Color.AlphaFunc)  { 
	case GL_NEVER: a = CF_Never; break;
	case GL_ALWAYS: a = CF_Always; break;
	case GL_LESS: a = CF_Less; break; 
	case GL_LEQUAL: a = CF_LessEqual; break;
	case GL_EQUAL: a = CF_Equal; break;
	case GL_GREATER: a = CF_Greater; break;
	case GL_GEQUAL: a = CF_GreaterEqual; break;
	case GL_NOTEQUAL: a = CF_NotEqual; break;
	default:return;
        }   
      
	imesa->regs.s4.drawCtrl1.ni.alphaTestEn = GL_TRUE;
	imesa->regs.s4.drawCtrl1.ni.alphaTestCmpFunc = a;
	imesa->regs.s4.drawCtrl0.ni.alphaRefVal = alphaRef;
    }
    else
    {
	imesa->regs.s4.drawCtrl1.ni.alphaTestEn      = GL_FALSE;
    }

    /* Set/Reset Z-after-alpha*/

    imesa->regs.s4.drawLocalCtrl.ni.wrZafterAlphaTst =
	imesa->regs.s4.drawCtrl1.ni.alphaTestEn;
    /*imesa->regs.s4.drawLocalCtrl.ni.zUpdateEn =
        ~drawLocalCtrl.ni.wrZafterAlphaTst;*/

    if (drawLocalCtrl != imesa->regs.s4.drawLocalCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
    if (drawCtrl0 != imesa->regs.s4.drawCtrl0.ui ||
	drawCtrl1 != imesa->regs.s4.drawCtrl1.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}
static void savageBlendFunc_s3d(struct gl_context *ctx)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    uint32_t drawCtrl = imesa->regs.s3d.drawCtrl.ui;
    uint32_t zBufCtrl = imesa->regs.s3d.zBufCtrl.ui;

    savageUpdateBlendFallback(ctx);

    /* set up draw control register (including blending, alpha
     * test, dithering, and shading model)
     */

    imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = 0;

    /*
     * blend modes
     */
    if(ctx->Color.BlendEnabled){
        switch (ctx->Color.Blend[0].DstRGB)
        {
            case GL_ZERO:
                imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_Zero;
                break;

            case GL_ONE:
                imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_One;
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_SRC_COLOR:
                imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_SrcClr;
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_SRC_COLOR:
                imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_1SrcClr;
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_SRC_ALPHA:
                imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_SrcAlpha;
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_SRC_ALPHA:
                imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_1SrcAlpha;
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)
                {
                    imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_One;
                }
                else
                {
                    imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_DstAlpha;
                }
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)
                {
                    imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_Zero;
                }
                else
                {
                    imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_1DstAlpha;
                    imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                }
                break;
        }

        switch (ctx->Color.Blend[0].SrcRGB)
        {
            case GL_ZERO:
                imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_Zero;
                break;

            case GL_ONE:
                imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_One;
                break;

            case GL_DST_COLOR:
                imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_DstClr;
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_ONE_MINUS_DST_COLOR:
                imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_1DstClr;
                imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                break;

            case GL_SRC_ALPHA:
                imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_SrcAlpha;
                break;

            case GL_ONE_MINUS_SRC_ALPHA:
                imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_1SrcAlpha;
                break;

            case GL_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)
                {
                    imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_One;
                }
                else
                {
                    imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_DstAlpha;
                    imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                }
                break;

            case GL_ONE_MINUS_DST_ALPHA:
                if (imesa->glCtx.Visual.alphaBits == 0)          
                {
                    imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_Zero;
                }
                else
                {
                    imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_1DstAlpha;
                    imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;
                }
                break;
        }
    }
    else
    {
        imesa->regs.s3d.drawCtrl.ni.dstAlphaMode = DAM_Zero;
        imesa->regs.s3d.drawCtrl.ni.srcAlphaMode = SAM_One;
    }

    /* alpha test*/

    if(ctx->Color.AlphaEnabled) 
    {
        ACmpFunc a;
	GLubyte alphaRef;

	CLAMPED_FLOAT_TO_UBYTE(alphaRef,ctx->Color.AlphaRef);
         
        switch(ctx->Color.AlphaFunc)  { 
	case GL_NEVER: a = CF_Never; break;
	case GL_ALWAYS: a = CF_Always; break;
	case GL_LESS: a = CF_Less; break; 
	case GL_LEQUAL: a = CF_LessEqual; break;
	case GL_EQUAL: a = CF_Equal; break;
	case GL_GREATER: a = CF_Greater; break;
	case GL_GEQUAL: a = CF_GreaterEqual; break;
	case GL_NOTEQUAL: a = CF_NotEqual; break;
	default:return;
        }   

	imesa->regs.s3d.drawCtrl.ni.alphaTestEn = GL_TRUE;
	imesa->regs.s3d.drawCtrl.ni.alphaTestCmpFunc = a;
	imesa->regs.s3d.drawCtrl.ni.alphaRefVal = alphaRef;
    }
    else
    {
	imesa->regs.s3d.drawCtrl.ni.alphaTestEn = GL_FALSE;
    }

    /* Set/Reset Z-after-alpha*/

    imesa->regs.s3d.zBufCtrl.ni.wrZafterAlphaTst =
	imesa->regs.s3d.drawCtrl.ni.alphaTestEn;

    if (drawCtrl != imesa->regs.s3d.drawCtrl.ui ||
	zBufCtrl != imesa->regs.s3d.zBufCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}

static void savageDDBlendFuncSeparate_s4( struct gl_context *ctx, GLenum sfactorRGB, 
					  GLenum dfactorRGB, GLenum sfactorA,
					  GLenum dfactorA )
{
    savageBlendFunc_s4( ctx );
}
static void savageDDBlendFuncSeparate_s3d( struct gl_context *ctx, GLenum sfactorRGB, 
					   GLenum dfactorRGB, GLenum sfactorA,
					   GLenum dfactorA )
{
    savageBlendFunc_s3d( ctx );
}



static void savageDDDepthFunc_s4(struct gl_context *ctx, GLenum func)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    ZCmpFunc zmode;
    uint32_t drawLocalCtrl = imesa->regs.s4.drawLocalCtrl.ui;
    uint32_t zBufCtrl = imesa->regs.s4.zBufCtrl.ui;
    uint32_t zWatermarks = imesa->regs.s4.zWatermarks.ui; /* FIXME: in DRM */

    /* set up z-buffer control register (global)
     * set up z-buffer offset register (global)
     * set up z read/write watermarks register (global)
     */

    switch(func)  { /* reversed (see savageCalcViewport) */
    case GL_NEVER: zmode = CF_Never; break;
    case GL_ALWAYS: zmode = CF_Always; break;
    case GL_LESS: zmode = CF_Greater; break; 
    case GL_LEQUAL: zmode = CF_GreaterEqual; break;
    case GL_EQUAL: zmode = CF_Equal; break;
    case GL_GREATER: zmode = CF_Less; break;
    case GL_GEQUAL: zmode = CF_LessEqual; break;
    case GL_NOTEQUAL: zmode = CF_NotEqual; break;
    default:return;
    } 
    if (ctx->Depth.Test && imesa->depth_rb)
    {

	imesa->regs.s4.zBufCtrl.ni.zCmpFunc = zmode;
	imesa->regs.s4.drawLocalCtrl.ni.zUpdateEn = ctx->Depth.Mask;
	imesa->regs.s4.drawLocalCtrl.ni.flushPdZbufWrites = GL_TRUE;
	imesa->regs.s4.zBufCtrl.ni.zBufEn = GL_TRUE;
    }
    else if (_mesa_stencil_is_enabled(&imesa->glCtx) && imesa->hw_stencil &&
	     imesa->depth_rb)
    {
        /* Need to keep Z on for Stencil. */
	imesa->regs.s4.zBufCtrl.ni.zCmpFunc = CF_Always;
	imesa->regs.s4.zBufCtrl.ni.zBufEn   = GL_TRUE;
	imesa->regs.s4.drawLocalCtrl.ni.zUpdateEn = GL_FALSE;
	imesa->regs.s4.drawLocalCtrl.ni.flushPdZbufWrites = GL_FALSE;
    }
    else
    {

        if (imesa->regs.s4.drawLocalCtrl.ni.drawUpdateEn == GL_FALSE)
        {
            imesa->regs.s4.zBufCtrl.ni.zCmpFunc = CF_Always;
            imesa->regs.s4.zBufCtrl.ni.zBufEn   = GL_TRUE;
        }
        else

            /* DRAWUPDATE_REQUIRES_Z_ENABLED*/
        {
	    imesa->regs.s4.zBufCtrl.ni.zBufEn         = GL_FALSE;
        }
	imesa->regs.s4.drawLocalCtrl.ni.zUpdateEn = GL_FALSE;
	imesa->regs.s4.drawLocalCtrl.ni.flushPdZbufWrites = GL_FALSE;
    }

    if (drawLocalCtrl != imesa->regs.s4.drawLocalCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
    if (zBufCtrl != imesa->regs.s4.zBufCtrl.ui ||
	zWatermarks != imesa->regs.s4.zWatermarks.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}
static void savageDDDepthFunc_s3d(struct gl_context *ctx, GLenum func)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    ZCmpFunc zmode;
    uint32_t drawCtrl = imesa->regs.s3d.drawCtrl.ui;
    uint32_t zBufCtrl = imesa->regs.s3d.zBufCtrl.ui;
    uint32_t zWatermarks = imesa->regs.s3d.zWatermarks.ui; /* FIXME: in DRM */

    /* set up z-buffer control register (global)
     * set up z-buffer offset register (global)
     * set up z read/write watermarks register (global)
     */
    switch(func)  { /* reversed (see savageCalcViewport) */
    case GL_NEVER: zmode = CF_Never; break;
    case GL_ALWAYS: zmode = CF_Always; break;
    case GL_LESS: zmode = CF_Greater; break; 
    case GL_LEQUAL: zmode = CF_GreaterEqual; break;
    case GL_EQUAL: zmode = CF_Equal; break;
    case GL_GREATER: zmode = CF_Less; break;
    case GL_GEQUAL: zmode = CF_LessEqual; break;
    case GL_NOTEQUAL: zmode = CF_NotEqual; break;
    default:return;
    } 
    if (ctx->Depth.Test && imesa->depth_rb)
    {
	imesa->regs.s3d.zBufCtrl.ni.zBufEn = GL_TRUE;
	imesa->regs.s3d.zBufCtrl.ni.zCmpFunc = zmode;
	imesa->regs.s3d.zBufCtrl.ni.zUpdateEn = ctx->Depth.Mask;
	
	imesa->regs.s3d.drawCtrl.ni.flushPdZbufWrites = GL_TRUE;
    }
    else
    {
	if (imesa->regs.s3d.zBufCtrl.ni.drawUpdateEn == GL_FALSE) {
	    imesa->regs.s3d.zBufCtrl.ni.zCmpFunc = CF_Always;
            imesa->regs.s3d.zBufCtrl.ni.zBufEn = GL_TRUE;
	}
        else

            /* DRAWUPDATE_REQUIRES_Z_ENABLED*/
        {
	    imesa->regs.s3d.zBufCtrl.ni.zBufEn = GL_FALSE;
        }
	imesa->regs.s3d.zBufCtrl.ni.zUpdateEn = GL_FALSE;
	imesa->regs.s3d.drawCtrl.ni.flushPdZbufWrites = GL_FALSE;
    }
  
    if (drawCtrl != imesa->regs.s3d.drawCtrl.ui ||
	zBufCtrl != imesa->regs.s3d.zBufCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
    if (zWatermarks != imesa->regs.s3d.zWatermarks.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}

static void savageDDDepthMask_s4(struct gl_context *ctx, GLboolean flag)
{
    savageDDDepthFunc_s4(ctx,ctx->Depth.Func);
}
static void savageDDDepthMask_s3d(struct gl_context *ctx, GLboolean flag)
{
    savageDDDepthFunc_s3d(ctx,ctx->Depth.Func);
}




/* =============================================================
 * Hardware clipping
 */


/* Dithering only matters for 16 bit render targets, at 32 bits per pixel
 * it would lower the color precision.
 */
static void savageUpdateDither( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    const GLboolean dither = ctx->Color.DitherFlag &&
	imesa->draw_rb && imesa->draw_rb->cpp == 2 &&
	driQueryOptioni(&imesa->optionCache, "color_reduction") ==
	DRI_CONF_COLOR_REDUCTION_DITHER;

    if (imesa->isS3D)
	imesa->regs.s3d.drawCtrl.ni.ditherEn = dither;
    else
	imesa->regs.s4.drawCtrl1.ni.ditherEn = dither;
    imesa->dirty |= SAVAGE_UPLOAD_STATE;
}


/* Clip rectangle in top-down buffer coordinates: the drawable intersected
 * with the scissor rectangle.
 */
void savageUpdateClipping( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    const struct gl_framebuffer *fb = ctx->DrawBuffer;
    int x1 = fb->_Xmin;
    int x2 = fb->_Xmax;
    int y1 = fb->_Ymin;
    int y2 = fb->_Ymax;

    if (_mesa_is_winsys_fbo(fb)) {
	y1 = fb->Height - fb->_Ymax;
	y2 = fb->Height - fb->_Ymin;
    }

    imesa->clip.x1 = MAX2(x1, 0);
    imesa->clip.y1 = MAX2(y1, 0);
    imesa->clip.x2 = MAX2(x2, 0);
    imesa->clip.y2 = MAX2(y2, 0);

    imesa->dirty |= SAVAGE_UPLOAD_CLIP;
}


static void savageDDScissor( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

    /* Emit buffered commands with old scissor state. */
    FLUSH_BATCH(imesa);
    _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
    savageUpdateClipping(ctx);
}


/* Check a renderbuffer against the 3D engine limits of the kernel */
static GLboolean savageTargetOK( const struct savage_renderbuffer *rb,
				 GLuint max_tiles )
{
    const struct gl_renderbuffer *glrb = &rb->base.Base;

    return rb->bo && rb->tiled && (rb->cpp == 2 || rb->cpp == 4) &&
	rb->pitch && rb->pitch % SAVAGE_TILE_PITCH == 0 &&
	rb->pitch / SAVAGE_TILE_PITCH <= max_tiles &&
	glrb->Width && glrb->Height &&
	glrb->Width <= SAVAGE_MAX_TARGET && glrb->Height <= SAVAGE_MAX_TARGET &&
	glrb->Width * rb->cpp <= rb->pitch &&
	rb->offset % SAVAGE_TILE_SIZE == 0 &&
	rb->offset + (uint64_t) rb->pitch * ALIGN(glrb->Height, SAVAGE_TILE_ROWS) <=
	rb->bo->size;
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void savageUpdateDrawBuffer( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    struct gl_framebuffer *fb = ctx->DrawBuffer;
    struct savage_renderbuffer *rb = NULL, *drb = NULL;
    GLboolean fallback = GL_FALSE;

    FLUSH_BATCH(imesa);

    if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
	/* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
	fallback = GL_TRUE;
    } else {
	switch (fb->_ColorDrawBufferIndexes[0]) {
	case BUFFER_FRONT_LEFT:
	case BUFFER_BACK_LEFT:
	    rb = savage_renderbuffer(fb->_ColorDrawBuffers[0]);
	    break;
	default:
	    fallback = GL_TRUE;
	    break;
	}
    }

    if (rb && fb->Visual.depthBits) {
	drb = ((struct savage_framebuffer *) fb)->depth_rb;
	if (!drb || !savageTargetOK(drb, SAVAGE_MAX_DEPTH_TILES) ||
	    drb->base.Base.Width != rb->base.Base.Width ||
	    drb->base.Base.Height != rb->base.Base.Height)
	    fallback = GL_TRUE;
    }

    /* Without depth buffer depth reads stay inside the color buffer */
    if (rb && !savageTargetOK(rb, drb ? SAVAGE_MAX_COLOR_TILES :
			      SAVAGE_MAX_DEPTH_TILES))
	fallback = GL_TRUE;

    if (fallback) {
	rb = NULL;
	drb = NULL;
    }

    if (rb != imesa->draw_rb || drb != imesa->depth_rb)
	imesa->dirty |= SAVAGE_UPLOAD_TARGET | SAVAGE_UPLOAD_CLIP;

    imesa->draw_rb = rb;
    imesa->depth_rb = drb;

    /* Depth and stencil tests depend on the depth buffer */
    if (imesa->isS3D)
	savageDDDepthFunc_s3d(ctx, ctx->Depth.Func);
    else
	savageDDDepthFunc_s4(ctx, ctx->Depth.Func);

    savageUpdateDither(ctx);
    savageUpdateClipping(ctx);
    savageCalcViewport(ctx);

    FALLBACK(ctx, SAVAGE_FALLBACK_DRAW_BUFFER, fallback);
}

/* Window front buffers are only requested from the loader while used */
static void savageDDDrawBuffer( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    __DRIcontext *driContext = imesa->driContext;

    if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
	driContext->driDrawablePriv)
	savage_update_renderbuffers(driContext, driContext->driDrawablePriv);

    savageUpdateDrawBuffer(ctx);
}

static void savageDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    __DRIcontext *driContext = imesa->driContext;

    if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
	driContext->driReadablePriv)
	savage_update_renderbuffers(driContext, driContext->driReadablePriv);
}

/* =============================================================
 * Viewport transformation
 */

void savageCalcViewport( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    float scale[3], translate[3];
    float depth = 1.0f;

    _mesa_get_viewport_xform(ctx, 0, scale, translate);

    if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
	scale[1] = -scale[1];
	translate[1] = ctx->DrawBuffer->Height - translate[1];
    }
    translate[0] += SUBPIXEL_X;
    translate[1] += SUBPIXEL_Y;

    /* Depth range is reversed (far: 0, near: 1) so that float depth
     * compensates for loss of accuracy of far coordinates. */
    scale[2] = -scale[2];
    translate[2] = 1.0f - translate[2];

    /* The Savage 16-bit floating point depth format can't encode
     * numbers < 2^-16. Make sure all depth values stay greater
     * than that. */
    if (imesa->float_depth && imesa->depth_rb && imesa->depth_rb->cpp == 2) {
	scale[2] *= 65535.0f / 65536.0f;
	translate[2] *= 65535.0f / 65536.0f;
    } else if (!imesa->float_depth && ctx->DrawBuffer->_DepthMaxF > 0.0f) {
	/* The engine stores z * 2^n: scale to z * (2^n - 1) like clears and
	 * readbacks, so equal depths compare equal and 1.0 does not overflow
	 */
	depth = ctx->DrawBuffer->_DepthMaxF /
	    (ctx->DrawBuffer->_DepthMaxF + 1.0f);
    }

    _math_matrix_viewport(&imesa->ViewportMatrix, scale, translate, depth);
}

static void savageViewport( struct gl_context *ctx )
{
    savageCalcViewport( ctx );
}

static void savageDepthRange( struct gl_context *ctx )
{
    savageCalcViewport( ctx );
}


/* =============================================================
 * Miscellaneous
 */

/* Fallback to swrast for select and feedback.
 */
static void savageRenderMode( struct gl_context *ctx, GLenum mode )
{
   FALLBACK( ctx, SAVAGE_FALLBACK_RENDERMODE, (mode != GL_RENDER) );
}


#if HW_CULL

/* =============================================================
 * Culling - the savage isn't quite as clean here as the rest of
 *           its interfaces, but it's not bad.
 */
static void savageDDCullFaceFrontFace(struct gl_context *ctx, GLenum unused)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    GLuint cullMode=imesa->LcsCullMode;        
    switch (ctx->Polygon.CullFaceMode)
    {
        case GL_FRONT:
            switch (ctx->Polygon.FrontFace)
            {
                case GL_CW:
                    cullMode = BCM_CW;
                    break;
                case GL_CCW:
                    cullMode = BCM_CCW;
                    break;
            }
            break;

        case GL_BACK:
            switch (ctx->Polygon.FrontFace)
            {
                case GL_CW:
                    cullMode = BCM_CCW;
                    break;
                case GL_CCW:
                    cullMode = BCM_CW;
                    break;
            }
            break;
    }
    imesa->LcsCullMode = cullMode;    
    imesa->new_state |= SAVAGE_NEW_CULL;

    /* Culling all polygons still draws points and lines */
    FALLBACK (ctx, SAVAGE_FALLBACK_CULL,
	      ctx->Polygon.CullFlag &&
	      ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK);
}
#endif /* end #if HW_CULL */

static void savageUpdateCull( struct gl_context *ctx )
{
#if HW_CULL
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    GLuint cullMode;
    if (ctx->Polygon.CullFlag &&
	imesa->raster_primitive >= GL_TRIANGLES &&
	ctx->Polygon.CullFaceMode != GL_FRONT_AND_BACK)
	cullMode = imesa->LcsCullMode;
    else
	cullMode = BCM_None;
    if (!imesa->isS3D) {
	if (imesa->regs.s4.drawCtrl1.ni.cullMode != cullMode) {
	    imesa->regs.s4.drawCtrl1.ni.cullMode = cullMode;
	    imesa->dirty |= SAVAGE_UPLOAD_STATE;
	}
    } else {
	if (imesa->regs.s3d.drawCtrl.ni.cullMode != cullMode) {
	    imesa->regs.s3d.drawCtrl.ni.cullMode = cullMode;
	    imesa->dirty |= SAVAGE_UPLOAD_STATE;
	}
    }
#endif /* end  #if HW_CULL */
}



/* =============================================================
 * Color masks
 */

/* Savage4 can disable draw updates when all channels are
 * masked. Savage3D has a bit called drawUpdateEn, but it doesn't seem
 * to have any effect. If only some channels are masked we need a
 * software fallback on all chips.
 */
static void savageDDColorMask_s4(struct gl_context *ctx, 
				 GLboolean r, GLboolean g, 
				 GLboolean b, GLboolean a )
{
    savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
    GLboolean passAny, passAll;

    if (ctx->Visual.alphaBits) {
	passAny = b || g || r || a;
	passAll = r && g && b && a;
    } else {
	passAny = b || g || r;
	passAll = r && g && b;
    }

    if (passAny) {
	if (!imesa->regs.s4.drawLocalCtrl.ni.drawUpdateEn) {
	    imesa->regs.s4.drawLocalCtrl.ni.drawUpdateEn = GL_TRUE;
	    imesa->dirty |= SAVAGE_UPLOAD_STATE;
	}
	FALLBACK (ctx, SAVAGE_FALLBACK_COLORMASK, !passAll);
    } else if (imesa->regs.s4.drawLocalCtrl.ni.drawUpdateEn) {
	imesa->regs.s4.drawLocalCtrl.ni.drawUpdateEn = GL_FALSE;
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
    }
}
static void savageDDColorMask_s3d(struct gl_context *ctx, 
				  GLboolean r, GLboolean g, 
				  GLboolean b, GLboolean a )
{
    if (ctx->Visual.alphaBits)
	FALLBACK (ctx, SAVAGE_FALLBACK_COLORMASK, !(r && g && b && a));
    else
	FALLBACK (ctx, SAVAGE_FALLBACK_COLORMASK, !(r && g && b));
}

static void savageUpdateSpecular_s4(struct gl_context *ctx) {
    savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
    uint32_t drawLocalCtrl = imesa->regs.s4.drawLocalCtrl.ui;

    if (_mesa_need_secondary_color(ctx)) {
	imesa->regs.s4.drawLocalCtrl.ni.specShadeEn = GL_TRUE;
    } else {
	imesa->regs.s4.drawLocalCtrl.ni.specShadeEn = GL_FALSE;
    }

    if (drawLocalCtrl != imesa->regs.s4.drawLocalCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}

static void savageUpdateSpecular_s3d(struct gl_context *ctx) {
    savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
    uint32_t drawCtrl = imesa->regs.s3d.drawCtrl.ui;

    if (_mesa_need_secondary_color(ctx)) {
	imesa->regs.s3d.drawCtrl.ni.specShadeEn = GL_TRUE;
    } else {
	imesa->regs.s3d.drawCtrl.ni.specShadeEn = GL_FALSE;
    }

    if (drawCtrl != imesa->regs.s3d.drawCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}

static void savageDDLightModelfv_s4(struct gl_context *ctx, GLenum pname, 
				    const GLfloat *param)
{
    savageUpdateSpecular_s4 (ctx);
}
static void savageDDLightModelfv_s3d(struct gl_context *ctx, GLenum pname, 
				     const GLfloat *param)
{
    savageUpdateSpecular_s3d (ctx);
}

static void savageDDShadeModel_s4(struct gl_context *ctx, GLuint mod)
{
    savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
    uint32_t drawLocalCtrl = imesa->regs.s4.drawLocalCtrl.ui;

    if (mod == GL_SMOOTH)  
    {    
	imesa->regs.s4.drawLocalCtrl.ni.flatShadeEn = GL_FALSE;
    }
    else
    {
	imesa->regs.s4.drawLocalCtrl.ni.flatShadeEn = GL_TRUE;
    }

    if (drawLocalCtrl != imesa->regs.s4.drawLocalCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}
static void savageDDShadeModel_s3d(struct gl_context *ctx, GLuint mod)
{
    savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
    uint32_t drawCtrl = imesa->regs.s3d.drawCtrl.ui;

    if (mod == GL_SMOOTH)  
    {    
	imesa->regs.s3d.drawCtrl.ni.flatShadeEn = GL_FALSE;
    }
    else
    {
	imesa->regs.s3d.drawCtrl.ni.flatShadeEn = GL_TRUE;
    }

    if (drawCtrl != imesa->regs.s3d.drawCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}


/* =============================================================
 * Fog
 * The fogCtrl register has the same position and the same layout
 * on savage3d and savage4. No need for two separate functions.
 */

/* GL fog factor at eye distance w */
static GLfloat savageFogFactor( const struct gl_context *ctx, GLfloat w )
{
    const GLfloat d = ctx->Fog.Density;
    GLfloat f;

    switch (ctx->Fog.Mode) {
    case GL_LINEAR:
	f = ctx->Fog.End == ctx->Fog.Start ? 1.0f :
	    (ctx->Fog.End - w) / (ctx->Fog.End - ctx->Fog.Start);
	break;
    case GL_EXP:
	f = expf(-d * w);
	break;
    default:
	f = expf(-(d * w) * (d * w));
	break;
    }
    return CLAMP(f, 0.0f, 1.0f);
}

/*
 * Savage4 table fog: 32 factors indexed by 2^(5+e) / w of the pixel and
 * interpolated between neighbors, w the eye distance for a perspective
 * projection; total and end shift both e (measured, tools/savage-gl-probe.c
 * fogtable, other shift pairs saturate).  Indices beyond 31 clamp: e is the
 * largest scale keeping that range where the factor is still 1.
 */
static GLboolean savageFogTable( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    const GLfloat *p = ctx->ProjectionMatrixStack.Top->m;
    const GLfloat d = ctx->Fog.Density;
    GLfloat wok, scale;
    int e, i;

    if (imesa->isS3D ||
	ctx->Fog.FogCoordinateSource != GL_FRAGMENT_DEPTH_EXT ||
	p[3] != 0.0f || p[7] != 0.0f || p[11] != -1.0f || p[15] != 0.0f)
	return GL_FALSE;

    switch (ctx->Fog.Mode) {
    case GL_LINEAR:
	wok = ctx->Fog.Start;
	break;
    case GL_EXP:
	wok = d > 0.0f ? logf(255.0f / 254.0f) / d : FLT_MAX;
	break;
    default:
	wok = d > 0.0f ? sqrtf(logf(255.0f / 254.0f)) / d : FLT_MAX;
	break;
    }
    for (e = 3; e > 0 && (GLfloat) (32 << e) / 31.0f > wok; e--)
	;
    scale = 32 << e;

    for (i = 0; i < 8; i++) {
	uint32_t v = 0;
	int j;

	for (j = 0; j < 4; j++) {
	    const int k = 4 * i + j;
	    const GLfloat f = savageFogFactor(ctx, k ? scale / k : FLT_MAX);

	    v |= (uint32_t) (f * 255.0f + 0.5f) << (8 * j);
	}
	imesa->regs.ui[SAVAGE_FOGTABLE_S4 - SAVAGE_FIRST_REG + i] = v;
    }
    imesa->regs.s4.fogCtrl.ni.expShift = e;
    imesa->regs.s4.fogCtrl.ni.fogEndShift = e;
    return GL_TRUE;
}

static void savageDDFogfv(struct gl_context *ctx, GLenum pname, const GLfloat *param)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    GLuint  fogClr;
    uint32_t fogCtrl = imesa->regs.s4.fogCtrl.ui;
    uint32_t fogTable[8];

    memcpy(fogTable, &imesa->regs.ui[SAVAGE_FOGTABLE_S4 - SAVAGE_FIRST_REG],
	   sizeof(fogTable));

    /*if ((ctx->Fog.Enabled) &&(pname == GL_FOG_COLOR))*/
    if (ctx->Fog.Enabled)
    {
        fogClr = (((GLubyte)(ctx->Fog.Color[0]*255.0F) << 16) |
                  ((GLubyte)(ctx->Fog.Color[1]*255.0F) << 8) |
                  ((GLubyte)(ctx->Fog.Color[2]*255.0F) << 0));
	imesa->regs.s4.fogCtrl.ni.fogEn  = GL_TRUE;
	imesa->fog_table = savageFogTable(ctx);
	if (!imesa->fog_table) {
	    imesa->regs.s4.fogCtrl.ni.expShift = 0;
	    imesa->regs.s4.fogCtrl.ni.fogEndShift = 0;
	}
	imesa->regs.s4.fogCtrl.ni.fogMode = !imesa->fog_table;
	imesa->regs.s4.fogCtrl.ni.fogClr = fogClr;
    }
    else
    {
	imesa->fog_table = GL_FALSE;
	imesa->regs.s4.fogCtrl.ni.fogEn     = 0;
	imesa->regs.s4.fogCtrl.ni.fogMode   = 0;
    }

    if (fogCtrl != imesa->regs.s4.fogCtrl.ui ||
	memcmp(fogTable, &imesa->regs.ui[SAVAGE_FOGTABLE_S4 - SAVAGE_FIRST_REG],
	       sizeof(fogTable)))
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}


static void
savageDDStencilFuncSeparate(struct gl_context *ctx, GLenum face, GLenum func,
                            GLint ref, GLuint mask)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    unsigned a=0;
    const uint32_t zBufCtrl = imesa->regs.s4.zBufCtrl.ui;
    const uint32_t stencilCtrl = imesa->regs.s4.stencilCtrl.ui;

    imesa->regs.s4.zBufCtrl.ni.stencilRefVal = ctx->Stencil.Ref[0] & 0xff;
    imesa->regs.s4.stencilCtrl.ni.readMask  = ctx->Stencil.ValueMask[0] & 0xff;

    switch (ctx->Stencil.Function[0])
    {
    case GL_NEVER: a = CF_Never; break;
    case GL_ALWAYS: a = CF_Always; break;
    case GL_LESS: a = CF_Less; break; 
    case GL_LEQUAL: a = CF_LessEqual; break;
    case GL_EQUAL: a = CF_Equal; break;
    case GL_GREATER: a = CF_Greater; break;
    case GL_GEQUAL: a = CF_GreaterEqual; break;
    case GL_NOTEQUAL: a = CF_NotEqual; break;
    default:
        break;
    }

    imesa->regs.s4.stencilCtrl.ni.cmpFunc = a;

    if (zBufCtrl != imesa->regs.s4.zBufCtrl.ui ||
	stencilCtrl != imesa->regs.s4.stencilCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}

static void
savageDDStencilMaskSeparate(struct gl_context *ctx, GLenum face, GLuint mask)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

    if (imesa->regs.s4.stencilCtrl.ni.writeMask != (ctx->Stencil.WriteMask[0] & 0xff)) {
	imesa->regs.s4.stencilCtrl.ni.writeMask = (ctx->Stencil.WriteMask[0] & 0xff);
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
    }
}

static unsigned get_stencil_op_value( GLenum op )
{
    switch (op)
    {
    case GL_KEEP:      return STENCIL_Keep;
    case GL_ZERO:      return STENCIL_Zero;
    case GL_REPLACE:   return STENCIL_Equal;
    case GL_INCR:      return STENCIL_IncClamp;
    case GL_DECR:      return STENCIL_DecClamp;
    case GL_INVERT:    return STENCIL_Invert;
    case GL_INCR_WRAP: return STENCIL_Inc;
    case GL_DECR_WRAP: return STENCIL_Dec;
    }

    /* Should *never* get here. */
    return STENCIL_Keep;
}

static void
savageDDStencilOpSeparate(struct gl_context *ctx, GLenum face, GLenum fail,
                          GLenum zfail, GLenum zpass)
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    const uint32_t stencilCtrl = imesa->regs.s4.stencilCtrl.ui;

    imesa->regs.s4.stencilCtrl.ni.failOp = get_stencil_op_value( ctx->Stencil.FailFunc[0] );
    imesa->regs.s4.stencilCtrl.ni.passZfailOp = get_stencil_op_value( ctx->Stencil.ZFailFunc[0] );
    imesa->regs.s4.stencilCtrl.ni.passZpassOp = get_stencil_op_value( ctx->Stencil.ZPassFunc[0] );

    if (stencilCtrl != imesa->regs.s4.stencilCtrl.ui)
	imesa->dirty |= SAVAGE_UPLOAD_STATE;
}


/* =============================================================
 */

static void savageDDEnable_s4(struct gl_context *ctx, GLenum cap, GLboolean state)
{
   
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    switch(cap) {
        case GL_ALPHA_TEST:
            /* we should consider the disable case*/
            savageBlendFunc_s4(ctx);
            break;
        case GL_BLEND:
            /*add the savageBlendFunc 2001/11/25
             * if call no such function, then glDisable(GL_BLEND) will do noting,
             *our chip has no disable bit
             */ 
            savageBlendFunc_s4(ctx);
            FALLTHROUGH;
        case GL_COLOR_LOGIC_OP:
            /* Fall through: 
	     * For some reason enable(GL_BLEND) affects ColorLogicOpEnabled.
             */
	    FALLBACK (ctx, SAVAGE_FALLBACK_LOGICOP,
		      (ctx->Color.ColorLogicOpEnabled &&
		       ctx->Color.LogicOp != GL_COPY));
            break;
        case GL_DEPTH_TEST:
            savageDDDepthFunc_s4(ctx,ctx->Depth.Func);
            break;
        case GL_SCISSOR_TEST:
	    savageDDScissor(ctx);
            break;
        case GL_STENCIL_TEST:
	    if (!imesa->hw_stencil)
		FALLBACK (ctx, SAVAGE_FALLBACK_STENCIL, state);
	    else {
		imesa->regs.s4.stencilCtrl.ni.stencilEn = state;
		if (_mesa_stencil_is_enabled(ctx) &&
		    imesa->regs.s4.zBufCtrl.ni.zBufEn != GL_TRUE)
		{
		    /* Stencil buffer requires Z enabled. */
		    imesa->regs.s4.zBufCtrl.ni.zCmpFunc       = CF_Always;
		    imesa->regs.s4.zBufCtrl.ni.zBufEn         = GL_TRUE;
		    imesa->regs.s4.drawLocalCtrl.ni.zUpdateEn = GL_FALSE;
		}
		imesa->dirty |= SAVAGE_UPLOAD_STATE;
	    }
            break;
        case GL_FOG:
            savageDDFogfv(ctx,0,0);	
            break;
        case GL_CULL_FACE:
#if HW_CULL
            if (state)
            {
                savageDDCullFaceFrontFace(ctx,0);
            }
            else
            {
		imesa->LcsCullMode = BCM_None;
		imesa->new_state |= SAVAGE_NEW_CULL;
		FALLBACK (ctx, SAVAGE_FALLBACK_CULL, GL_FALSE);
            }
#endif
            break;
        case GL_DITHER:
            savageUpdateDither(ctx);
            break;
 
        case GL_LIGHTING:
	    savageUpdateSpecular_s4 (ctx);
            break;
        case GL_TEXTURE_1D:      
        case GL_TEXTURE_3D:      
            imesa->new_state |= SAVAGE_NEW_TEXTURE;
            break;
        case GL_TEXTURE_2D:      
            imesa->new_state |= SAVAGE_NEW_TEXTURE;
            break;
        default:
            ; 
    }    
}
static void savageDDEnable_s3d(struct gl_context *ctx, GLenum cap, GLboolean state)
{
   
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    switch(cap) {
        case GL_ALPHA_TEST:
            /* we should consider the disable case*/
            savageBlendFunc_s3d(ctx);
            break;
        case GL_BLEND:
            /*add the savageBlendFunc 2001/11/25
             * if call no such function, then glDisable(GL_BLEND) will do noting,
             *our chip has no disable bit
             */ 
            savageBlendFunc_s3d(ctx);
            FALLTHROUGH;
        case GL_COLOR_LOGIC_OP:
            /* Fall through: 
	     * For some reason enable(GL_BLEND) affects ColorLogicOpEnabled.
             */
	    FALLBACK (ctx, SAVAGE_FALLBACK_LOGICOP,
		      (ctx->Color.ColorLogicOpEnabled &&
		       ctx->Color.LogicOp != GL_COPY));
            break;
        case GL_DEPTH_TEST:
            savageDDDepthFunc_s3d(ctx,ctx->Depth.Func);
            break;
        case GL_SCISSOR_TEST:
	    savageDDScissor(ctx);
            break;
        case GL_STENCIL_TEST:
	    FALLBACK (ctx, SAVAGE_FALLBACK_STENCIL, state);
	    break;
        case GL_FOG:
            savageDDFogfv(ctx,0,0);	
            break;
        case GL_CULL_FACE:
#if HW_CULL
            if (state)
            {
                savageDDCullFaceFrontFace(ctx,0);
            }
            else
            {
                imesa->LcsCullMode = BCM_None;
		imesa->new_state |= SAVAGE_NEW_CULL;
		FALLBACK (ctx, SAVAGE_FALLBACK_CULL, GL_FALSE);
            }
#endif
            break;
        case GL_DITHER:
            savageUpdateDither(ctx);
            break;
 
        case GL_LIGHTING:
	    savageUpdateSpecular_s3d (ctx);
            break;
        case GL_TEXTURE_1D:      
        case GL_TEXTURE_3D:      
            imesa->new_state |= SAVAGE_NEW_TEXTURE;
            break;
        case GL_TEXTURE_2D:      
            imesa->new_state |= SAVAGE_NEW_TEXTURE;
            break;
        default:
            ; 
    }    
}

void savageDDUpdateHwState( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

    if (imesa->new_state) {
	FLUSH_BATCH(imesa);
	if (imesa->new_state & SAVAGE_NEW_TEXTURE) {
	    savageUpdateTextureState( ctx );
	}
	if ((imesa->new_state & SAVAGE_NEW_CULL)) {
	    savageUpdateCull(ctx);
	}
	imesa->new_state = 0;
    }
}


/* Append a STATE packet with the shadow values of registers first..last */
static GLboolean savageEmitContiguousRegs (savageContextPtr imesa,
					   GLuint first, GLuint last) {
    GLuint i;
    GLuint n = last-first+1;
    uint32_t *pkt = savage_cmdbuf_packet(&imesa->cmdbuf, SAVAGE_PKT_STATE,
					 1 + n);
    if (!pkt)
	return GL_FALSE;
    pkt[0] = first;
    memcpy(pkt+1, &imesa->regs.ui[first-SAVAGE_FIRST_REG], n*4);
    for (i = first - SAVAGE_FIRST_REG; i <= last - SAVAGE_FIRST_REG; ++i)
	imesa->oldRegs.ui[i] = imesa->regs.ui[i];
    if (SAVAGE_DEBUG & DEBUG_STATE)
	fprintf (stderr, "Emitting regs 0x%02x-0x%02x\n", first, last);
    return GL_TRUE;
}
static GLboolean savageEmitChangedRegs (savageContextPtr imesa,
					GLuint first, GLuint last) {
    GLuint i, firstChanged;
    firstChanged = SAVAGE_NR_REGS;
    for (i = first - SAVAGE_FIRST_REG; i <= last - SAVAGE_FIRST_REG; ++i) {
	if (imesa->oldRegs.ui[i] != imesa->regs.ui[i]) {
	    if (firstChanged == SAVAGE_NR_REGS)
		firstChanged = i;
	} else {
	    if (firstChanged != SAVAGE_NR_REGS) {
		if (!savageEmitContiguousRegs (imesa,
					       firstChanged+SAVAGE_FIRST_REG,
					       i-1+SAVAGE_FIRST_REG))
		    return GL_FALSE;
		firstChanged = SAVAGE_NR_REGS;
	    }
	}
    }
    if (firstChanged != SAVAGE_NR_REGS)
	return savageEmitContiguousRegs (imesa, firstChanged+SAVAGE_FIRST_REG,
					 last);
    return GL_TRUE;
}
static GLboolean savageEmitChangedRegChunk (savageContextPtr imesa,
					    GLuint first, GLuint last) {
    GLuint i;
    for (i = first - SAVAGE_FIRST_REG; i <= last - SAVAGE_FIRST_REG; ++i) {
	if (imesa->oldRegs.ui[i] != imesa->regs.ui[i])
	    return savageEmitContiguousRegs (imesa, first, last);
    }
    return GL_TRUE;
}
static GLboolean savageUpdateRegister_s4(savageContextPtr imesa)
{
    /* The watermarks are global, once a pending write flush was used they
     * keep the values it needs instead of toggling with the blend state */
    if (imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites)
	imesa->destWriteLow = 0;
    imesa->regs.s4.destTexWatermarks.ni.destWriteLow = imesa->destWriteLow;
    if (!imesa->destWriteLow)
	imesa->regs.s4.destTexWatermarks.ni.destFlush = 1;
    if (imesa->regs.s4.drawLocalCtrl.ni.flushPdZbufWrites)
	imesa->zWriteLow = 0;
    imesa->regs.s4.zWatermarks.ni.wLow = imesa->zWriteLow;

    if (imesa->dirty & SAVAGE_UPLOAD_REGS)
	return savageEmitContiguousRegs (imesa, 0x1e, 0x39);
    return savageEmitChangedRegs (imesa, 0x1e, 0x39);
}
static GLboolean savageUpdateRegister_s3d(savageContextPtr imesa)
{
    /* The watermarks are global, once a pending write flush was used they
     * keep the values it needs instead of toggling with the blend state */
    if (imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites)
	imesa->destWriteLow = 0;
    imesa->regs.s3d.destTexWatermarks.ni.destWriteLow = imesa->destWriteLow;
    if (!imesa->destWriteLow)
	imesa->regs.s3d.destTexWatermarks.ni.destFlush = 1;
    if (imesa->regs.s3d.drawCtrl.ni.flushPdZbufWrites)
	imesa->zWriteLow = 0;
    imesa->regs.s3d.zWatermarks.ni.wLow = imesa->zWriteLow;

    if (imesa->dirty & SAVAGE_UPLOAD_REGS)
	return savageEmitContiguousRegs (imesa, 0x18, 0x1c) &&
	    savageEmitContiguousRegs (imesa, 0x20, 0x38);

    /* the savage3d uses two contiguous ranges of BCI registers:
     * 0x18-0x1c and 0x20-0x38. Some texture registers need to be
     * emitted in one chunk or we get some funky rendering errors. */
    return savageEmitChangedRegs (imesa, 0x18, 0x19) &&
	savageEmitChangedRegChunk (imesa, 0x1a, 0x1c) &&
	savageEmitChangedRegs (imesa, 0x20, 0x38);
}


/* Emit the registers into the batch: all of them at the start of a batch,
 * the changed ones afterwards.  The kernel owns the address and scissor
 * fields, their shadow values are ignored.
 */
GLboolean savageEmitChangedState( savageContextPtr imesa )
{
    GLboolean ret;

    if (SAVAGE_DEBUG & DEBUG_VERBOSE_API)
	fprintf(stderr, "%s: dirty 0x%x\n", __func__, imesa->dirty);

    if (imesa->isS3D)
	ret = savageUpdateRegister_s3d(imesa);
    else
	ret = savageUpdateRegister_s4(imesa);

    imesa->dirty &= ~(SAVAGE_UPLOAD_REGS | SAVAGE_UPLOAD_STATE);
    return ret;
}


static void savageDDInitState_s4( savageContextPtr imesa )
{
    imesa->regs.s4.zBufCtrl.ni.zCmpFunc = CF_Less;
    imesa->regs.s4.zBufCtrl.ni.wToZEn               = GL_TRUE;
    if (imesa->float_depth) {
	imesa->regs.s4.zBufCtrl.ni.zExpOffset =
	    imesa->glCtx.Visual.depthBits == 16 ? 16 : 32;
	imesa->regs.s4.zBufCtrl.ni.floatZEn = GL_TRUE;
    } else {
	imesa->regs.s4.zBufCtrl.ni.zExpOffset = 0;
	imesa->regs.s4.zBufCtrl.ni.floatZEn = GL_FALSE;
    }
    imesa->regs.s4.texBlendCtrl[0].ui            = TBC_NoTexMap;
    imesa->regs.s4.texBlendCtrl[1].ui            = TBC_NoTexMap1;
    imesa->regs.s4.drawCtrl0.ui         = 0;

    /* Set DestTexWatermarks_31,30 to 01 always.
     *Has no effect if dest. flush is disabled.
     */
    imesa->regs.s4.zWatermarks.ni.rLow  = S4_ZRLO;
    imesa->regs.s4.zWatermarks.ni.rHigh = S4_ZRHI;
    imesa->regs.s4.zWatermarks.ni.wLow  = S4_ZWLO;
    imesa->regs.s4.zWatermarks.ni.wHigh = S4_ZWHI;
    imesa->regs.s4.destTexWatermarks.ni.destReadLow   = S4_DRLO;
    imesa->regs.s4.destTexWatermarks.ni.destReadHigh  = S4_DRHI;
    imesa->regs.s4.destTexWatermarks.ni.destWriteLow  = S4_DWLO;
    imesa->regs.s4.destTexWatermarks.ni.destWriteHigh = S4_DWHI;
    imesa->regs.s4.destTexWatermarks.ni.texRead       = S4_TR;
    imesa->regs.s4.destTexWatermarks.ni.destFlush     = 1;
    imesa->regs.s4.drawCtrl0.ni.dPerfAccelEn = GL_TRUE;

    /* clrCmpAlphaBlendCtrl is needed to get alphatest and
     * alpha blending working properly
     */

    imesa->regs.s4.texCtrl[0].ni.dBias                 = 0x08;
    imesa->regs.s4.texCtrl[1].ni.dBias                 = 0x08;
    imesa->regs.s4.texCtrl[0].ni.texXprEn              = GL_TRUE;
    imesa->regs.s4.texCtrl[1].ni.texXprEn              = GL_TRUE;
    imesa->regs.s4.texCtrl[0].ni.dMax                  = 0x0f;
    imesa->regs.s4.texCtrl[1].ni.dMax                  = 0x0f;
    imesa->regs.s4.drawLocalCtrl.ni.drawUpdateEn     = GL_TRUE;
    imesa->regs.s4.drawLocalCtrl.ni.srcAlphaMode    = SAM_One;
    imesa->regs.s4.drawLocalCtrl.ni.wrZafterAlphaTst = GL_FALSE;
    imesa->regs.s4.drawLocalCtrl.ni.flushPdZbufWrites= GL_TRUE;
    imesa->regs.s4.drawLocalCtrl.ni.flushPdDestWrites= GL_TRUE;

    imesa->regs.s4.drawLocalCtrl.ni.zUpdateEn= GL_TRUE;
    imesa->regs.s4.drawCtrl1.ni.ditherEn = (
	driQueryOptioni(&imesa->optionCache, "color_reduction") ==
	DRI_CONF_COLOR_REDUCTION_DITHER) ? GL_TRUE : GL_FALSE;
    imesa->regs.s4.drawCtrl1.ni.cullMode             = BCM_None;

    imesa->regs.s4.zBufCtrl.ni.stencilRefVal      = 0x00;

    imesa->regs.s4.stencilCtrl.ni.stencilEn       = GL_FALSE;
    imesa->regs.s4.stencilCtrl.ni.cmpFunc         = CF_Always;
    imesa->regs.s4.stencilCtrl.ni.failOp          = STENCIL_Keep;
    imesa->regs.s4.stencilCtrl.ni.passZfailOp     = STENCIL_Keep;
    imesa->regs.s4.stencilCtrl.ni.passZpassOp     = STENCIL_Keep;
    imesa->regs.s4.stencilCtrl.ni.writeMask       = 0xff;
    imesa->regs.s4.stencilCtrl.ni.readMask        = 0xff;

    imesa->LcsCullMode=BCM_None;
    imesa->regs.s4.texDescr.ni.palSize               = TPS_256;
}
static void savageDDInitState_s3d( savageContextPtr imesa )
{
    imesa->regs.s3d.zBufCtrl.ni.zCmpFunc  = CF_Less;

    /* Set DestTexWatermarks_31,30 to 01 always.
     *Has no effect if dest. flush is disabled.
     */
    imesa->regs.s3d.zWatermarks.ni.rLow  = S3D_ZRLO;
    imesa->regs.s3d.zWatermarks.ni.rHigh = S3D_ZRHI;
    imesa->regs.s3d.zWatermarks.ni.wLow  = S3D_ZWLO;
    imesa->regs.s3d.zWatermarks.ni.wHigh = S3D_ZWHI;
    imesa->regs.s3d.destTexWatermarks.ni.destReadLow   = S3D_DRLO;
    imesa->regs.s3d.destTexWatermarks.ni.destReadHigh  = S3D_DRHI;
    imesa->regs.s3d.destTexWatermarks.ni.destWriteLow  = S3D_DWLO;
    imesa->regs.s3d.destTexWatermarks.ni.destWriteHigh = S3D_DWHI;
    imesa->regs.s3d.destTexWatermarks.ni.texRead       = S3D_TR;
    imesa->regs.s3d.destTexWatermarks.ni.destFlush     = 1;

    imesa->regs.s3d.texCtrl.ni.dBias          = 0x08;
    imesa->regs.s3d.texCtrl.ni.texXprEn       = GL_TRUE;
    /* texXprEn is needed to get alphatest and alpha blending working
     * properly. However, this makes texels with color texXprClr
     * completely transparent in some texture environment modes. I
     * couldn't find a way to disable this. So choose an arbitrary and
     * improbable color. (0 is a bad choice, makes all black texels
     * transparent.) */
    imesa->regs.s3d.texXprClr.ui              = 0x26ae26ae;

    imesa->regs.s3d.zBufCtrl.ni.drawUpdateEn     = GL_TRUE;
    imesa->regs.s3d.zBufCtrl.ni.wrZafterAlphaTst = GL_FALSE;
    imesa->regs.s3d.zBufCtrl.ni.zUpdateEn        = GL_TRUE;

    imesa->regs.s3d.drawCtrl.ni.srcAlphaMode      = SAM_One;
    imesa->regs.s3d.drawCtrl.ni.flushPdZbufWrites = GL_TRUE;
    imesa->regs.s3d.drawCtrl.ni.flushPdDestWrites = GL_TRUE;

    imesa->regs.s3d.drawCtrl.ni.ditherEn =  (
	driQueryOptioni(&imesa->optionCache, "color_reduction") ==
	DRI_CONF_COLOR_REDUCTION_DITHER) ? GL_TRUE : GL_FALSE;
    imesa->regs.s3d.drawCtrl.ni.cullMode          = BCM_None;

    imesa->LcsCullMode = BCM_None;
    imesa->regs.s3d.texDescr.ni.palSize          = TPS_256;
}
void savageDDInitState( savageContextPtr imesa ) {
    memset (imesa->regs.ui, 0, SAVAGE_NR_REGS*sizeof(uint32_t));
    if (imesa->isS3D)
	savageDDInitState_s3d (imesa);
    else
	savageDDInitState_s4 (imesa);

    /* zbufoffset and destctrl have the same position and layout on
     * savage4 and savage3d. The kernel fills in the offsets and pitches
     * from the TARGET packet, the shadow keeps the formats. */
    imesa->regs.s4.destCtrl.ui = 1<<7;
    imesa->regs.s4.destCtrl.ni.dstPixFmt =
	imesa->glCtx.Visual.rgbBits > 16 ? 1 : 0;
    imesa->regs.s4.zBufOffset.ni.zDepthSelect =
	imesa->glCtx.Visual.depthBits == 24 ? 1 : 0;

    /* Z and destination/texture watermarks (BCI 37h, 38h) for measurements,
     * same position and layout on both families */
    {
	const char *wm = getenv("SAVAGE_WATERMARKS");
	unsigned long z, dest;
	char *end;

	if (wm) {
	    z = strtoul(wm, &end, 0);
	    if (*end == ',' && (dest = strtoul(end + 1, &end, 0), !*end)) {
		imesa->regs.s4.zWatermarks.ui = z;
		imesa->regs.s4.destTexWatermarks.ui = dest;
	    } else
		fprintf(stderr, "savage: SAVAGE_WATERMARKS needs "
			"<z watermarks>,<dest/tex watermarks>\n");
	}
	imesa->zWriteLow = imesa->regs.s4.zWatermarks.ni.wLow;
	imesa->destWriteLow = imesa->regs.s4.destTexWatermarks.ni.destWriteLow;
    }

    /* Destination write flushes only where blending reads the target */
    if (imesa->isS3D)
	savageBlendFunc_s3d(&imesa->glCtx);
    else
	savageBlendFunc_s4(&imesa->glCtx);

    memcpy (imesa->oldRegs.ui, imesa->regs.ui, SAVAGE_NR_REGS*sizeof(uint32_t));
    imesa->dirty |= SAVAGE_UPLOAD_ALL;
}


/* Bring the driver state up to date before rendering */
void savageValidateState( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    const GLuint new_state = imesa->NewGLState;

    if (!new_state)
	return;

    FLUSH_BATCH(imesa);

    if (new_state & _NEW_BUFFERS)
	savageUpdateDrawBuffer(ctx);

    if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
	savageUpdateClipping(ctx);
	savageCalcViewport(ctx);
    }

    if (new_state & (_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE |
		     _NEW_FF_FRAG_PROGRAM))
	imesa->new_state |= SAVAGE_NEW_TEXTURE;

    /* the table fog decision depends on the projection */
    if (new_state & (_NEW_FOG | _NEW_PROJECTION))
	savageDDFogfv(ctx, 0, NULL);

    if (new_state & (_NEW_LIGHT_STATE | _NEW_FOG | _NEW_PROGRAM)) {
	if (imesa->isS3D)
	    savageUpdateSpecular_s3d(ctx);
	else
	    savageUpdateSpecular_s4(ctx);
    }

    if (new_state & _NEW_POLYGON)
	imesa->new_state |= SAVAGE_NEW_CULL;

    imesa->NewGLState = 0;
}


static void savageDDInvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   SAVAGE_CONTEXT(ctx)->NewGLState |= new_state;
   SAVAGE_CONTEXT(ctx)->NewRenderState |= new_state;
}


static void savageDDLogicOpcode( struct gl_context *ctx,
				 enum gl_logicop_mode opcode )
{
    FALLBACK (ctx, SAVAGE_FALLBACK_LOGICOP,
	      (ctx->Color.ColorLogicOpEnabled && opcode != COLOR_LOGICOP_COPY));
}


void savageDDInitStateFuncs(struct gl_context *ctx)
{
    ctx->Driver.UpdateState = savageDDInvalidateState;
    ctx->Driver.BlendEquationSeparate = savageDDBlendEquationSeparate;
    ctx->Driver.Fogfv = savageDDFogfv;
    ctx->Driver.Scissor = savageDDScissor;
#if HW_CULL
    ctx->Driver.CullFace = savageDDCullFaceFrontFace;
    ctx->Driver.FrontFace = savageDDCullFaceFrontFace;
#else
    ctx->Driver.CullFace = 0;
    ctx->Driver.FrontFace = 0;
#endif /* end #if HW_CULL */
    ctx->Driver.DrawBuffer = savageDDDrawBuffer;
    ctx->Driver.ReadBuffer = savageDDReadBuffer;
    ctx->Driver.LogicOpcode = savageDDLogicOpcode;

    ctx->Driver.DepthRange = savageDepthRange;
    ctx->Driver.Viewport = savageViewport;
    ctx->Driver.RenderMode = savageRenderMode;

    if (!SAVAGE_CONTEXT( ctx )->isS3D) {
	ctx->Driver.Enable = savageDDEnable_s4;
	ctx->Driver.AlphaFunc = savageDDAlphaFunc_s4;
	ctx->Driver.DepthFunc = savageDDDepthFunc_s4;
	ctx->Driver.DepthMask = savageDDDepthMask_s4;
	ctx->Driver.BlendFuncSeparate = savageDDBlendFuncSeparate_s4;
	ctx->Driver.ColorMask = savageDDColorMask_s4;
	ctx->Driver.ShadeModel = savageDDShadeModel_s4;
	ctx->Driver.LightModelfv = savageDDLightModelfv_s4;
	ctx->Driver.StencilFuncSeparate = savageDDStencilFuncSeparate;
	ctx->Driver.StencilMaskSeparate = savageDDStencilMaskSeparate;
	ctx->Driver.StencilOpSeparate = savageDDStencilOpSeparate;
    } else {
	ctx->Driver.Enable = savageDDEnable_s3d;
	ctx->Driver.AlphaFunc = savageDDAlphaFunc_s3d;
	ctx->Driver.DepthFunc = savageDDDepthFunc_s3d;
	ctx->Driver.DepthMask = savageDDDepthMask_s3d;
	ctx->Driver.BlendFuncSeparate = savageDDBlendFuncSeparate_s3d;
	ctx->Driver.ColorMask = savageDDColorMask_s3d;
	ctx->Driver.ShadeModel = savageDDShadeModel_s3d;
	ctx->Driver.LightModelfv = savageDDLightModelfv_s3d;
	ctx->Driver.StencilFuncSeparate = NULL;
	ctx->Driver.StencilMaskSeparate = NULL;
	ctx->Driver.StencilOpSeparate = NULL;
    }
}
