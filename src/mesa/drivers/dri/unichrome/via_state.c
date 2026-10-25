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

#include <stdio.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/enums.h"
#include "main/dd.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/samplerobj.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/viewport.h"

#include "via_context.h"
#include "via_state.h"
#include "via_tex.h"
#include "via_ioctl.h"
#include "via_tris.h"
#include "via_3d_reg.h"

#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "swrast_setup/swrast_setup.h"


#define PACK_COLOR_888(r, g, b) (((r) << 16) | ((g) << 8) | (b))

static GLuint ROP[16] = {
    HC_HROP_BLACK,    /* GL_CLEAR           0                      	*/
    HC_HROP_DPa,      /* GL_AND             s & d                  	*/
    HC_HROP_PDna,     /* GL_AND_REVERSE     s & ~d  			*/
    HC_HROP_P,        /* GL_COPY            s                       	*/
    HC_HROP_DPna,     /* GL_AND_INVERTED    ~s & d                      */
    HC_HROP_D,        /* GL_NOOP            d  		                */
    HC_HROP_DPx,      /* GL_XOR             s ^ d                       */
    HC_HROP_DPo,      /* GL_OR              s | d                       */
    HC_HROP_DPon,     /* GL_NOR             ~(s | d)                    */
    HC_HROP_DPxn,     /* GL_EQUIV           ~(s ^ d)                    */
    HC_HROP_Dn,       /* GL_INVERT          ~d                       	*/
    HC_HROP_PDno,     /* GL_OR_REVERSE      s | ~d                      */
    HC_HROP_Pn,       /* GL_COPY_INVERTED   ~s                       	*/
    HC_HROP_DPno,     /* GL_OR_INVERTED     ~s | d                      */
    HC_HROP_DPan,     /* GL_NAND            ~(s & d)                    */
    HC_HROP_WHITE     /* GL_SET             1                       	*/
};

/*
 * Compute the 'S5.5' lod bias factor from the floating point OpenGL bias.
 */
static GLuint viaComputeLodBias(GLfloat bias)
{
   int b = (int) (bias * 32.0);
   if (b > 511)
      b = 511;
   else if (b < -512)
      b = -512;
   return (GLuint) b;
}

/* Surface, clip and texture images of the next primitives */
static void viaEmitSurface(struct via_context *vmesa)
{
   struct gl_context *ctx = &vmesa->glCtx;
   struct via_renderbuffer *crb = vmesa->drawRb;
   struct via_renderbuffer *drb = vmesa->depthRb;
   struct drm_via_pkt_surface *surf;
   struct drm_via_pkt_clip *clip;
   struct via_bo *bos[4];
   bool tex[4];
   GLuint n = 0, unit, hwunit = 0;

   if (!crb || !crb->bo)
      return;

   bos[n] = crb->bo;
   tex[n++] = false;
   if (drb && drb->bo) {
      bos[n] = drb->bo;
      tex[n++] = false;
   }
   for (unit = 0; unit < 2; unit++) {
      struct gl_texture_object *tObj = ctx->Texture.Unit[unit]._Current;

      if (tObj && via_tex_obj(tObj)->bo) {
         bos[n] = via_tex_obj(tObj)->bo;
         tex[n++] = true;
      }
   }

   /* Room for the state and a full command run in the same submission */
   viaReserveBatch(vmesa, bos, tex, n,
                   2 + sizeof(*surf) / 4 + sizeof(*clip) / 4 +
                   2 * (1 + sizeof(struct drm_via_pkt_texture) / 4) +
                   1 + VIA_DMA_BUFSIZ / 4);

   surf = (struct drm_via_pkt_surface *)
      via_cmdbuf_packet(&vmesa->cmdbuf, VIA_PKT_SURFACE, sizeof(*surf) / 4);
   if (!surf)
      return;
   surf->color_bo = via_cmdbuf_add_bo(&vmesa->cmdbuf, crb->bo,
                                      VIA_SUBMIT_BO_WRITE, false);
   surf->color_offset = 0;
   surf->color_pitch = crb->pitch;
   surf->color_format = crb->cpp == 2 ? HC_HDBFM_RGB565 : HC_HDBFM_ARGB8888;
   surf->width = MIN2(ctx->DrawBuffer->Width, VIA_MAX_SURFACE);
   surf->height = MIN2(ctx->DrawBuffer->Height, VIA_MAX_SURFACE);
   if (drb && drb->bo) {
      surf->depth_bo = via_cmdbuf_add_bo(&vmesa->cmdbuf, drb->bo,
                                         VIA_SUBMIT_BO_READ | VIA_SUBMIT_BO_WRITE,
                                         false);
      surf->depth_offset = 0;
      surf->depth_pitch = drb->pitch;
      switch (vmesa->depthBits) {
      case 16:
         surf->depth_format = HC_HZWBFM_16;
         break;
      case 24:
         surf->depth_format = HC_HZWBFM_24;
         break;
      default:
         surf->depth_format = HC_HZWBFM_32;
         break;
      }
      surf->depth_format |= HC_HZONEasFF_MASK;
   } else {
      /* Depth accesses are disabled, they would stay in the color buffer */
      surf->depth_bo = VIA_NO_BO;
      surf->depth_format = crb->cpp == 2 ? HC_HZWBFM_16 : HC_HZWBFM_32;
   }

   clip = (struct drm_via_pkt_clip *)
      via_cmdbuf_packet(&vmesa->cmdbuf, VIA_PKT_CLIP, sizeof(*clip) / 4);
   if (!clip)
      return;
   clip->x1 = vmesa->clipRect.x1;
   clip->y1 = vmesa->clipRect.y1;
   clip->x2 = vmesa->clipRect.x2;
   clip->y2 = vmesa->clipRect.y2;

   /* The first enabled unit is hardware unit 0 */
   for (unit = 0; unit < 2; unit++)
      if (ctx->Texture.Unit[unit]._Current &&
          viaEmitTexture(vmesa, unit, hwunit))
         hwunit++;
}

void viaEmitState(struct via_context *vmesa)
{
   struct gl_context *ctx = &vmesa->glCtx;
   GLuint unit, hwunit = 0;
   GLuint nDummyValue;
   RING_VARS;

   /* Packets follow the commands collected so far */
   viaFlushDma(vmesa);
   viaEmitSurface(vmesa);

   BEGIN_RING(8);
   OUT_RING( HC_HEADER2 );
   OUT_RING( (HC_ParaType_NotTex << 16) );
   OUT_RING( ((HC_SubA_HEnable << 24) | vmesa->regEnable) );
   OUT_RING( ((HC_SubA_HFBBMSKL << 24) | vmesa->regHFBBMSKL) );    
   OUT_RING( ((HC_SubA_HROP << 24) | vmesa->regHROP) );        
   OUT_RING( (HC_SubA_HZWTMD << 24) | vmesa->regHZWTMD );
   OUT_RING( (HC_SubA_HSTREF << 24) | vmesa->regHSTREF );
   OUT_RING( (HC_SubA_HSTMD << 24) | vmesa->regHSTMD );
   ADVANCE_RING();

   BEGIN_RING(18);
   OUT_RING( (HC_SubA_HATMD << 24) | vmesa->regHATMD );
   OUT_RING( (HC_SubA_HABLCsat << 24) | vmesa->regHABLCsat );
   OUT_RING( (HC_SubA_HABLCop  << 24) | vmesa->regHABLCop ); 
   OUT_RING( (HC_SubA_HABLAsat << 24) | vmesa->regHABLAsat );        
   OUT_RING( (HC_SubA_HABLAop  << 24) | vmesa->regHABLAop ); 
   OUT_RING( (HC_SubA_HABLRCa  << 24) | vmesa->regHABLRCa ); 
   OUT_RING( (HC_SubA_HABLRFCa << 24) | vmesa->regHABLRFCa );        
   OUT_RING( (HC_SubA_HABLRCbias << 24) | vmesa->regHABLRCbias ); 
   OUT_RING( (HC_SubA_HABLRCb  << 24) | vmesa->regHABLRCb ); 
   OUT_RING( (HC_SubA_HABLRFCb << 24) | vmesa->regHABLRFCb );        
   OUT_RING( (HC_SubA_HABLRAa  << 24) | vmesa->regHABLRAa ); 
   OUT_RING( (HC_SubA_HABLRAb  << 24) | vmesa->regHABLRAb ); 
   OUT_RING( (HC_SubA_HFogLF << 24) | vmesa->regHFogLF ); 
   OUT_RING( (HC_SubA_HFogCL << 24) | vmesa->regHFogCL ); 
   OUT_RING( (HC_SubA_HFogCH << 24) | vmesa->regHFogCH ); 
   OUT_RING( (HC_SubA_HLP << 24) | ctx->Line.StipplePattern ); 
   OUT_RING( (HC_SubA_HLPRF << 24) | ctx->Line.StippleFactor );
   OUT_RING( (HC_SubA_HPixGC << 24) | 0x0 ); 
   ADVANCE_RING();

   QWORD_PAD_RING();

   if (ctx->Texture.Unit[0]._Current && ctx->Texture.Unit[1]._Current)
      nDummyValue = (HC_SubA_HTXSMD << 24) | (1 << 3);
   else
      nDummyValue = (HC_SubA_HTXSMD << 24) | 0;

   BEGIN_RING(8);
   OUT_RING( HC_HEADER2 );
   OUT_RING( (HC_ParaType_Tex << 16) | (HC_SubType_TexGeneral << 24) );
   if (vmesa->texDirty) {
      vmesa->texDirty = GL_FALSE;
      OUT_RING( nDummyValue | HC_HTXCHCLR_MASK );
      OUT_RING( nDummyValue );
   }
   else {
      OUT_RING( nDummyValue );
      OUT_RING( nDummyValue );
   }
   OUT_RING( HC_HEADER2 );
   OUT_RING( HC_ParaType_NotTex << 16 );
   OUT_RING( (HC_SubA_HEnable << 24) | vmesa->regEnable );
   OUT_RING( (HC_SubA_HEnable << 24) | vmesa->regEnable );
   ADVANCE_RING();

   for (unit = 0; unit < 2; unit++) {
      if (!ctx->Texture.Unit[unit]._Current)
         continue;

      BEGIN_RING(16);
      OUT_RING( HC_HEADER2 );
      OUT_RING( (HC_ParaType_Tex << 16) | (hwunit << 24) );
      OUT_RING( (HC_SubA_HTXnTB << 24) | vmesa->regHTXnTB[unit] );
      OUT_RING( (HC_SubA_HTXnMPMD << 24) | vmesa->regHTXnMPMD[unit] );
      OUT_RING( (HC_SubA_HTXnTBLCsat << 24) | vmesa->regHTXnTBLCsat[unit] );
      OUT_RING( (HC_SubA_HTXnTBLCop << 24) | vmesa->regHTXnTBLCop[unit] );
      OUT_RING( (HC_SubA_HTXnTBLMPfog << 24) | vmesa->regHTXnTBLMPfog[unit] );
      OUT_RING( (HC_SubA_HTXnTBLAsat << 24) | vmesa->regHTXnTBLAsat[unit] );
      OUT_RING( (HC_SubA_HTXnTBLRCb << 24) | vmesa->regHTXnTBLRCb[unit] );
      OUT_RING( (HC_SubA_HTXnTBLRAa << 24) | vmesa->regHTXnTBLRAa[unit] );
      OUT_RING( (HC_SubA_HTXnTBLRFog << 24) | vmesa->regHTXnTBLRFog[unit] );
      OUT_RING( (HC_SubA_HTXnTBLRCa << 24) | vmesa->regHTXnTBLRCa[unit] );
      OUT_RING( (HC_SubA_HTXnTBLRCc << 24) | vmesa->regHTXnTBLRCc[unit] );
      OUT_RING( (HC_SubA_HTXnTBLRCbias << 24) | vmesa->regHTXnTBLRCbias[unit] );
      OUT_RING( (HC_SubA_HTXnTBC << 24) | vmesa->regHTXnTBC[unit] );
      OUT_RING( (HC_SubA_HTXnTRAH << 24) | vmesa->regHTXnTRAH[unit] );
      ADVANCE_RING();
      hwunit++;
   }

   vmesa->emitDirty = 0;
}


static void viaBlendEquationSeparate(struct gl_context *ctx,
				     GLenum rgbMode, 
				     GLenum aMode)
{
    if (VIA_DEBUG & DEBUG_STATE) 
       fprintf(stderr, "%s in\n", __func__);

    /* Can only do GL_ADD equation in hardware */
    FALLBACK(VIA_CONTEXT(ctx), VIA_FALLBACK_BLEND_EQ, 
	     rgbMode != GL_FUNC_ADD || aMode != GL_FUNC_ADD);

    /* BlendEquation sets ColorLogicOpEnabled in an unexpected
     * manner.
     */
    FALLBACK(VIA_CONTEXT(ctx), VIA_FALLBACK_LOGICOP,
             (ctx->Color.ColorLogicOpEnabled &&
              ctx->Color.LogicOp != GL_COPY));
}

static void viaBlendFunc(struct gl_context *ctx, GLenum sfactor, GLenum dfactor)
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);
    GLboolean fallback = GL_FALSE;
    if (VIA_DEBUG & DEBUG_STATE) 
       fprintf(stderr, "%s in\n", __func__);

    switch (ctx->Color.Blend[0].SrcRGB) {
    case GL_SRC_ALPHA_SATURATE:  
    case GL_CONSTANT_COLOR:
    case GL_ONE_MINUS_CONSTANT_COLOR:
    case GL_CONSTANT_ALPHA:
    case GL_ONE_MINUS_CONSTANT_ALPHA:
        fallback = GL_TRUE;
        break;
    default:
        break;
    }

    switch (ctx->Color.Blend[0].DstRGB) {
    case GL_CONSTANT_COLOR:
    case GL_ONE_MINUS_CONSTANT_COLOR:
    case GL_CONSTANT_ALPHA:
    case GL_ONE_MINUS_CONSTANT_ALPHA:
        fallback = GL_TRUE;
        break;
    default:
        break;
    }

    FALLBACK(vmesa, VIA_FALLBACK_BLEND_FUNC, fallback);
}

/* Shouldn't be called as the extension is disabled.
 */
static void viaBlendFuncSeparate(struct gl_context *ctx, GLenum sfactorRGB,
                                 GLenum dfactorRGB, GLenum sfactorA,
                                 GLenum dfactorA)
{
    viaBlendFunc(ctx, sfactorRGB, dfactorRGB);
}




/**
 * Convert S and T texture coordinate wrap modes to hardware bits.
 */
static uint32_t
get_wrap_mode( GLenum sWrap, GLenum tWrap )
{
    uint32_t v = 0;


    switch( sWrap ) {
    case GL_REPEAT:
	v |= HC_HTXnMPMD_Srepeat;
	break;
    case GL_CLAMP:
    case GL_CLAMP_TO_EDGE:
	v |= HC_HTXnMPMD_Sclamp;
	break;
    case GL_MIRRORED_REPEAT:
	v |= HC_HTXnMPMD_Smirror;
	break;
    }

    switch( tWrap ) {
    case GL_REPEAT:
	v |= HC_HTXnMPMD_Trepeat;
	break;
    case GL_CLAMP:
    case GL_CLAMP_TO_EDGE:
	v |= HC_HTXnMPMD_Tclamp;
	break;
    case GL_MIRRORED_REPEAT:
	v |= HC_HTXnMPMD_Tmirror;
	break;
    }
    
    return v;
}

static uint32_t
get_minmag_filter( GLenum min, GLenum mag )
{
    uint32_t v = 0;

    switch (min) {
    case GL_NEAREST:
        v = HC_HTXnFLSs_Nearest |
            HC_HTXnFLTs_Nearest;
        break;
    case GL_LINEAR:
        v = HC_HTXnFLSs_Linear |
            HC_HTXnFLTs_Linear;
        break;
    case GL_NEAREST_MIPMAP_NEAREST:
        v = HC_HTXnFLSs_Nearest |
            HC_HTXnFLTs_Nearest;
        v |= HC_HTXnFLDs_Nearest;
        break;
    case GL_LINEAR_MIPMAP_NEAREST:
        v = HC_HTXnFLSs_Linear |
            HC_HTXnFLTs_Linear;
        v |= HC_HTXnFLDs_Nearest;
        break;
    case GL_NEAREST_MIPMAP_LINEAR:
        v = HC_HTXnFLSs_Nearest |
            HC_HTXnFLTs_Nearest;
        v |= HC_HTXnFLDs_Linear;
        break;
    case GL_LINEAR_MIPMAP_LINEAR:
        v = HC_HTXnFLSs_Linear |
            HC_HTXnFLTs_Linear;
        v |= HC_HTXnFLDs_Linear;
        break;
    default:
        break;
    }

    switch (mag) {
    case GL_LINEAR:
        v |= HC_HTXnFLSe_Linear |
             HC_HTXnFLTe_Linear;
	break;
    case GL_NEAREST:
        v |= HC_HTXnFLSe_Nearest |
             HC_HTXnFLTe_Nearest;
	break;
    default:
        break;
    }

    return v;
}


/* Filter, wrap and combine state of the enabled units, the images are set
 * up by viaUpdateTextureState
 */
static GLboolean viaChooseTextureState(struct gl_context *ctx) 
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);
    GLboolean enabled = GL_FALSE;
    GLuint unit;

    for (unit = 0; unit < 2; unit++) {
        struct gl_texture_object *texObj = ctx->Texture.Unit[unit]._Current;
        const struct gl_sampler_object *samp;
        GLfloat bias;

        if (!texObj)
            continue;

        enabled = GL_TRUE;
        samp = _mesa_get_samplerobj(ctx, unit);

        vmesa->regHTXnTB[unit] = get_minmag_filter( samp->Attrib.MinFilter,
                                                    samp->Attrib.MagFilter );

        vmesa->regHTXnMPMD[unit] &= ~(HC_HTXnMPMD_SMASK | HC_HTXnMPMD_TMASK);
        vmesa->regHTXnMPMD[unit] |= get_wrap_mode( samp->Attrib.WrapS,
                                                   samp->Attrib.WrapT );

        bias = ctx->Texture.Unit[unit].LodBias + samp->Attrib.LodBias;
        if (bias != 0.0f) {
            GLuint b = viaComputeLodBias(bias);
            vmesa->regHTXnTB[unit] &= ~HC_HTXnFLDs_MASK;
            vmesa->regHTXnTB[unit] |= HC_HTXnFLDs_ConstLOD;
            vmesa->regHTXnCLOD[unit] = (b&0x1f) | (((~b)&0x1f)<<10); /* FIXME */
        }

        if (!viaTexCombineState( vmesa,
                                 ctx->Texture.FixedFuncUnit[unit]._CurrentCombine,
                                 unit )) {
            if (VIA_DEBUG & DEBUG_TEXTURE)
                fprintf(stderr, "viaTexCombineState failed for unit %u\n", unit);
            return GL_FALSE;
        }
    }

    if (enabled)
        vmesa->regEnable |= HC_HenTXMP_MASK | HC_HenTXCH_MASK | HC_HenTXPP_MASK;
    else
        vmesa->regEnable &= ~(HC_HenTXMP_MASK | HC_HenTXCH_MASK | 
                              HC_HenTXPP_MASK);
    
    return GL_TRUE;
}

static void viaChooseColorState(struct gl_context *ctx) 
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);
    GLenum s = ctx->Color.Blend[0].SrcRGB;
    GLenum d = ctx->Color.Blend[0].DstRGB;

    /* The HW's blending equation is:
     * (Ca * FCa + Cbias + Cb * FCb) << Cshift
     */

    if (ctx->Color.BlendEnabled) {
        vmesa->regEnable |= HC_HenABL_MASK;
        /* Ca  -- always from source color.
         */
        vmesa->regHABLCsat = HC_HABLCsat_MASK | HC_HABLCa_OPC | HC_HABLCa_Csrc;
        /* Aa  -- always from source alpha.
         */
        vmesa->regHABLAsat = HC_HABLAsat_MASK | HC_HABLAa_OPA | HC_HABLAa_Asrc;
        /* FCa -- depend on following condition.
         * FAa -- depend on following condition.
         */
        switch (s) {
        case GL_ZERO:
            /* (0, 0, 0, 0)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_OPC | HC_HABLFCa_HABLRCa;
            vmesa->regHABLAsat |= HC_HABLFAa_OPA | HC_HABLFAa_HABLFRA;
            vmesa->regHABLRFCa = 0x0;
            vmesa->regHABLRAa = 0x0;
            break;
        case GL_ONE:
            /* (1, 1, 1, 1)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_InvOPC | HC_HABLFCa_HABLRCa;
            vmesa->regHABLAsat |= HC_HABLFAa_InvOPA | HC_HABLFAa_HABLFRA;
            vmesa->regHABLRFCa = 0x0;
            vmesa->regHABLRAa = 0x0;
            break;
        case GL_SRC_COLOR:
            /* (Rs, Gs, Bs, As)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_OPC | HC_HABLFCa_Csrc;
            vmesa->regHABLAsat |= HC_HABLFAa_OPA | HC_HABLFAa_Asrc;
            break;
        case GL_ONE_MINUS_SRC_COLOR:
            /* (1, 1, 1, 1) - (Rs, Gs, Bs, As)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_InvOPC | HC_HABLFCa_Csrc;
            vmesa->regHABLAsat |= HC_HABLFAa_InvOPA | HC_HABLFAa_Asrc;
            break;
        case GL_DST_COLOR:
            /* (Rd, Gd, Bd, Ad)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_OPC | HC_HABLFCa_Cdst;
            vmesa->regHABLAsat |= HC_HABLFAa_OPA | HC_HABLFAa_Adst;
            break;
        case GL_ONE_MINUS_DST_COLOR:
            /* (1, 1, 1, 1) - (Rd, Gd, Bd, Ad)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_InvOPC | HC_HABLFCa_Cdst;
            vmesa->regHABLAsat |= HC_HABLFAa_InvOPA | HC_HABLFAa_Adst;
            break;
        case GL_SRC_ALPHA:
            /* (As, As, As, As)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_OPC | HC_HABLFCa_Asrc;
            vmesa->regHABLAsat |= HC_HABLFAa_OPA | HC_HABLFAa_Asrc;
            break;
        case GL_ONE_MINUS_SRC_ALPHA:
            /* (1, 1, 1, 1) - (As, As, As, As)
             */
            vmesa->regHABLCsat |= HC_HABLFCa_InvOPC | HC_HABLFCa_Asrc;
            vmesa->regHABLAsat |= HC_HABLFAa_InvOPA | HC_HABLFAa_Asrc;
            break;
        case GL_DST_ALPHA:
            {
                if (vmesa->drawRb && vmesa->drawRb->cpp == 2) {
                    /* (1, 1, 1, 1)
                     */
                    vmesa->regHABLCsat |= (HC_HABLFCa_InvOPC | 
					   HC_HABLFCa_HABLRCa);
                    vmesa->regHABLAsat |= (HC_HABLFAa_InvOPA | 
					   HC_HABLFAa_HABLFRA);
                    vmesa->regHABLRFCa = 0x0;
                    vmesa->regHABLRAa = 0x0;
                }
                else {
                    /* (Ad, Ad, Ad, Ad)
                     */
                    vmesa->regHABLCsat |= HC_HABLFCa_OPC | HC_HABLFCa_Adst;
                    vmesa->regHABLAsat |= HC_HABLFAa_OPA | HC_HABLFAa_Adst;
                }
            }
            break;
        case GL_ONE_MINUS_DST_ALPHA:
            {
                if (vmesa->drawRb && vmesa->drawRb->cpp == 2) {
                    /* (1, 1, 1, 1) - (1, 1, 1, 1) = (0, 0, 0, 0)
                     */
                    vmesa->regHABLCsat |= HC_HABLFCa_OPC | HC_HABLFCa_HABLRCa;
                    vmesa->regHABLAsat |= HC_HABLFAa_OPA | HC_HABLFAa_HABLFRA;
                    vmesa->regHABLRFCa = 0x0;
                    vmesa->regHABLRAa = 0x0;
                }
                else {
                    /* (1, 1, 1, 1) - (Ad, Ad, Ad, Ad)
                     */
                    vmesa->regHABLCsat |= HC_HABLFCa_InvOPC | HC_HABLFCa_Adst;
                    vmesa->regHABLAsat |= HC_HABLFAa_InvOPA | HC_HABLFAa_Adst;
                }
            }
            break;
        case GL_SRC_ALPHA_SATURATE:
            {
                if (vmesa->drawRb && vmesa->drawRb->cpp == 2) {
                    /* (f, f, f, 1), f = min(As, 1 - Ad) = min(As, 1 - 1) = 0
                     * So (f, f, f, 1) = (0, 0, 0, 1)
                     */
                    vmesa->regHABLCsat |= HC_HABLFCa_OPC | HC_HABLFCa_HABLRCa;
                    vmesa->regHABLAsat |= (HC_HABLFAa_InvOPA | 
					   HC_HABLFAa_HABLFRA);
                    vmesa->regHABLRFCa = 0x0;
                    vmesa->regHABLRAa = 0x0;
                }
                else {
                    /* (f, f, f, 1), f = min(As, 1 - Ad)
                     */
                    vmesa->regHABLCsat |= (HC_HABLFCa_OPC | 
					   HC_HABLFCa_mimAsrcInvAdst);
                    vmesa->regHABLAsat |= (HC_HABLFAa_InvOPA | 
					   HC_HABLFAa_HABLFRA);
                    vmesa->regHABLRFCa = 0x0;
                    vmesa->regHABLRAa = 0x0;
                }
            }
            break;
        }

        /* Op is add.
         */

        /* bias is 0.
         */
        vmesa->regHABLCsat |= HC_HABLCbias_HABLRCbias;
        vmesa->regHABLAsat |= HC_HABLAbias_HABLRAbias;

        /* Cb  -- always from destination color.
         */
        vmesa->regHABLCop = HC_HABLCb_OPC | HC_HABLCb_Cdst;
        /* Ab  -- always from destination alpha.
         */
        vmesa->regHABLAop = HC_HABLAb_OPA | HC_HABLAb_Adst;
        /* FCb -- depend on following condition.
         */
        switch (d) {
        case GL_ZERO:
            /* (0, 0, 0, 0)
             */
            vmesa->regHABLCop |= HC_HABLFCb_OPC | HC_HABLFCb_HABLRCb;
            vmesa->regHABLAop |= HC_HABLFAb_OPA | HC_HABLFAb_HABLFRA;
            vmesa->regHABLRFCb = 0x0;
            vmesa->regHABLRAb = 0x0;
            break;
        case GL_ONE:
            /* (1, 1, 1, 1)
             */
            vmesa->regHABLCop |= HC_HABLFCb_InvOPC | HC_HABLFCb_HABLRCb;
            vmesa->regHABLAop |= HC_HABLFAb_InvOPA | HC_HABLFAb_HABLFRA;
            vmesa->regHABLRFCb = 0x0;
            vmesa->regHABLRAb = 0x0;
            break;
        case GL_SRC_COLOR:
            /* (Rs, Gs, Bs, As)
             */
            vmesa->regHABLCop |= HC_HABLFCb_OPC | HC_HABLFCb_Csrc;
            vmesa->regHABLAop |= HC_HABLFAb_OPA | HC_HABLFAb_Asrc;
            break;
        case GL_ONE_MINUS_SRC_COLOR:
            /* (1, 1, 1, 1) - (Rs, Gs, Bs, As)
             */
            vmesa->regHABLCop |= HC_HABLFCb_InvOPC | HC_HABLFCb_Csrc;
            vmesa->regHABLAop |= HC_HABLFAb_InvOPA | HC_HABLFAb_Asrc;
            break;
        case GL_DST_COLOR:
            /* (Rd, Gd, Bd, Ad)
             */
            vmesa->regHABLCop |= HC_HABLFCb_OPC | HC_HABLFCb_Cdst;
            vmesa->regHABLAop |= HC_HABLFAb_OPA | HC_HABLFAb_Adst;
            break;
        case GL_ONE_MINUS_DST_COLOR:
            /* (1, 1, 1, 1) - (Rd, Gd, Bd, Ad)
             */
            vmesa->regHABLCop |= HC_HABLFCb_InvOPC | HC_HABLFCb_Cdst;
            vmesa->regHABLAop |= HC_HABLFAb_InvOPA | HC_HABLFAb_Adst;
            break;
        case GL_SRC_ALPHA:
            /* (As, As, As, As)
             */
            vmesa->regHABLCop |= HC_HABLFCb_OPC | HC_HABLFCb_Asrc;
            vmesa->regHABLAop |= HC_HABLFAb_OPA | HC_HABLFAb_Asrc;
            break;
        case GL_ONE_MINUS_SRC_ALPHA:
            /* (1, 1, 1, 1) - (As, As, As, As)
             */
            vmesa->regHABLCop |= HC_HABLFCb_InvOPC | HC_HABLFCb_Asrc;
            vmesa->regHABLAop |= HC_HABLFAb_InvOPA | HC_HABLFAb_Asrc;
            break;
        case GL_DST_ALPHA:
            {
                if (vmesa->drawRb && vmesa->drawRb->cpp == 2) {
                    /* (1, 1, 1, 1)
                     */
                    vmesa->regHABLCop |= HC_HABLFCb_InvOPC | HC_HABLFCb_HABLRCb;
                    vmesa->regHABLAop |= HC_HABLFAb_InvOPA | HC_HABLFAb_HABLFRA;
                    vmesa->regHABLRFCb = 0x0;
                    vmesa->regHABLRAb = 0x0;
                }
                else {
                    /* (Ad, Ad, Ad, Ad)
                     */
                    vmesa->regHABLCop |= HC_HABLFCb_OPC | HC_HABLFCb_Adst;
                    vmesa->regHABLAop |= HC_HABLFAb_OPA | HC_HABLFAb_Adst;
                }
            }
            break;
        case GL_ONE_MINUS_DST_ALPHA:
            {
                if (vmesa->drawRb && vmesa->drawRb->cpp == 2) {
                    /* (1, 1, 1, 1) - (1, 1, 1, 1) = (0, 0, 0, 0)
                     */
                    vmesa->regHABLCop |= HC_HABLFCb_OPC | HC_HABLFCb_HABLRCb;
                    vmesa->regHABLAop |= HC_HABLFAb_OPA | HC_HABLFAb_HABLFRA;
                    vmesa->regHABLRFCb = 0x0;
                    vmesa->regHABLRAb = 0x0;
                }
                else {
                    /* (1, 1, 1, 1) - (Ad, Ad, Ad, Ad)
                     */
                    vmesa->regHABLCop |= HC_HABLFCb_InvOPC | HC_HABLFCb_Adst;
                    vmesa->regHABLAop |= HC_HABLFAb_InvOPA | HC_HABLFAb_Adst;
                }
            }
            break;
        default:
            vmesa->regHABLCop |= HC_HABLFCb_OPC | HC_HABLFCb_HABLRCb;
            vmesa->regHABLAop |= HC_HABLFAb_OPA | HC_HABLFAb_HABLFRA;
            vmesa->regHABLRFCb = 0x0;
            vmesa->regHABLRAb = 0x0;
            break;
        }

        if (vmesa->drawRb && vmesa->drawRb->cpp == 2)
            vmesa->regEnable &= ~HC_HenDT_MASK;

    }
    else {
        vmesa->regEnable &= (~HC_HenABL_MASK);
    }

    if (ctx->Color.AlphaEnabled) {
        vmesa->regEnable |= HC_HenAT_MASK;
        vmesa->regHATMD = FLOAT_TO_UBYTE(ctx->Color.AlphaRef) |
            ((ctx->Color.AlphaFunc - GL_NEVER) << 8);
    }
    else {
        vmesa->regEnable &= (~HC_HenAT_MASK);
    }

    if (ctx->Color.DitherFlag && vmesa->drawRb && vmesa->drawRb->cpp == 2) {
        if (ctx->Color.BlendEnabled) {
            vmesa->regEnable &= ~HC_HenDT_MASK;
        }
        else {
            vmesa->regEnable |= HC_HenDT_MASK;
        }
    }


    vmesa->regEnable &= ~HC_HenDT_MASK;

    if (ctx->Color.ColorLogicOpEnabled) 
        vmesa->regHROP = ROP[ctx->Color.LogicOp & 0xF];
    else
        vmesa->regHROP = HC_HROP_P;

    vmesa->regHFBBMSKL = PACK_COLOR_888(GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0) * 0xff,
                                        GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) * 0xff,
                                        GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2) * 0xff);
    vmesa->regHROP |= GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) * 0xff;

    if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3))
        vmesa->regEnable |= HC_HenAW_MASK;
    else
        vmesa->regEnable &= ~HC_HenAW_MASK;
}

static void viaChooseFogState(struct gl_context *ctx) 
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);

    if (ctx->Fog.Enabled) {
        GLubyte r, g, b, a;

        vmesa->regEnable |= HC_HenFOG_MASK;

        /* Use fog equation 0 (OpenGL's default) & local fog.
         */
        vmesa->regHFogLF = 0x0;

        r = (GLubyte)(ctx->Fog.Color[0] * 255.0F);
        g = (GLubyte)(ctx->Fog.Color[1] * 255.0F);
        b = (GLubyte)(ctx->Fog.Color[2] * 255.0F);
        a = (GLubyte)(ctx->Fog.Color[3] * 255.0F);
        vmesa->regHFogCL = (r << 16) | (g << 8) | b;
        vmesa->regHFogCH = a;
    }
    else {
        vmesa->regEnable &= ~HC_HenFOG_MASK;
    }
}

static void viaChooseDepthState(struct gl_context *ctx) 
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);
    if (ctx->Depth.Test) {
        vmesa->regEnable |= HC_HenZT_MASK;
        if (ctx->Depth.Mask)
            vmesa->regEnable |= HC_HenZW_MASK;
        else
            vmesa->regEnable &= (~HC_HenZW_MASK);
	vmesa->regHZWTMD = (ctx->Depth.Func - GL_NEVER) << 16;
	
    }
    else {
        vmesa->regEnable &= ~HC_HenZT_MASK;
        
        /*=* [DBG] racer : can't display cars in car selection menu *=*/
	/*if (ctx->Depth.Mask)
            vmesa->regEnable |= HC_HenZW_MASK;
        else
            vmesa->regEnable &= (~HC_HenZW_MASK);*/
	vmesa->regEnable &= (~HC_HenZW_MASK);
    }
}

static void viaChooseLineState(struct gl_context *ctx) 
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);

    if (ctx->Line.StippleFlag) {
        vmesa->regEnable |= HC_HenLP_MASK;
        vmesa->regHLP = ctx->Line.StipplePattern;
        vmesa->regHLPRF = ctx->Line.StippleFactor;
    }
    else {
        vmesa->regEnable &= ~HC_HenLP_MASK;
    }
}

static void viaChoosePolygonState(struct gl_context *ctx) 
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);

#if 0
    /* Polygon stipple is broken - see via_state.c
     */
    if (ctx->Polygon.StippleFlag) {
        vmesa->regEnable |= HC_HenSP_MASK;
    }
    else {
        vmesa->regEnable &= ~HC_HenSP_MASK;
    }
#else
    FALLBACK(vmesa, VIA_FALLBACK_POLY_STIPPLE, 
	     ctx->Polygon.StippleFlag);
#endif

    if (ctx->Polygon.CullFlag) {
        vmesa->regEnable |= HC_HenFBCull_MASK;
    }
    else {
        vmesa->regEnable &= ~HC_HenFBCull_MASK;
    }
}

static void viaChooseStencilState(struct gl_context *ctx) 
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);
    
    if (_mesa_stencil_is_enabled(ctx)) {
        GLuint temp;

        vmesa->regEnable |= HC_HenST_MASK;
        temp = (ctx->Stencil.Ref[0] & 0xFF) << HC_HSTREF_SHIFT;
        temp |= 0xFF << HC_HSTOPMSK_SHIFT;
        temp |= (ctx->Stencil.ValueMask[0] & 0xFF);
        vmesa->regHSTREF = temp;

        temp = (ctx->Stencil.Function[0] - GL_NEVER) << 16;

        switch (ctx->Stencil.FailFunc[0]) {
        case GL_KEEP:
            temp |= HC_HSTOPSF_KEEP;
            break;
        case GL_ZERO:
            temp |= HC_HSTOPSF_ZERO;
            break;
        case GL_REPLACE:
            temp |= HC_HSTOPSF_REPLACE;
            break;
        case GL_INVERT:
            temp |= HC_HSTOPSF_INVERT;
            break;
        case GL_INCR:
            temp |= HC_HSTOPSF_INCRSAT;
            break;
        case GL_DECR:
            temp |= HC_HSTOPSF_DECRSAT;
            break;
        case GL_INCR_WRAP:
            temp |= HC_HSTOPSF_INCR;
            break;
        case GL_DECR_WRAP:
            temp |= HC_HSTOPSF_DECR;
            break;
        }

        switch (ctx->Stencil.ZFailFunc[0]) {
        case GL_KEEP:
            temp |= HC_HSTOPSPZF_KEEP;
            break;
        case GL_ZERO:
            temp |= HC_HSTOPSPZF_ZERO;
            break;
        case GL_REPLACE:
            temp |= HC_HSTOPSPZF_REPLACE;
            break;
        case GL_INVERT:
            temp |= HC_HSTOPSPZF_INVERT;
            break;
        case GL_INCR:
            temp |= HC_HSTOPSPZF_INCRSAT;
            break;
        case GL_DECR:
            temp |= HC_HSTOPSPZF_DECRSAT;
            break;
        case GL_INCR_WRAP:
            temp |= HC_HSTOPSPZF_INCR;
            break;
        case GL_DECR_WRAP:
            temp |= HC_HSTOPSPZF_DECR;
            break;
        }

        switch (ctx->Stencil.ZPassFunc[0]) {
        case GL_KEEP:
            temp |= HC_HSTOPSPZP_KEEP;
            break;
        case GL_ZERO:
            temp |= HC_HSTOPSPZP_ZERO;
            break;
        case GL_REPLACE:
            temp |= HC_HSTOPSPZP_REPLACE;
            break;
        case GL_INVERT:
            temp |= HC_HSTOPSPZP_INVERT;
            break;
        case GL_INCR:
            temp |= HC_HSTOPSPZP_INCRSAT;
            break;
        case GL_DECR:
            temp |= HC_HSTOPSPZP_DECRSAT;
            break;
        case GL_INCR_WRAP:
            temp |= HC_HSTOPSPZP_INCR;
            break;
        case GL_DECR_WRAP:
            temp |= HC_HSTOPSPZP_DECR;
            break;
        }
        vmesa->regHSTMD = temp;
    }
    else {
        vmesa->regEnable &= ~HC_HenST_MASK;
    }
}



static void viaChooseTriangle(struct gl_context *ctx) 
{       
    struct via_context *vmesa = VIA_CONTEXT(ctx);

    if (ctx->Polygon.CullFlag == GL_TRUE) {
        switch (ctx->Polygon.CullFaceMode) {
        case GL_FRONT:
            if (ctx->Polygon.FrontFace == GL_CCW)
                vmesa->regCmdB |= HC_HBFace_MASK;
            else
                vmesa->regCmdB &= ~HC_HBFace_MASK;
            break;
        case GL_BACK:
            if (ctx->Polygon.FrontFace == GL_CW)
                vmesa->regCmdB |= HC_HBFace_MASK;
            else
                vmesa->regCmdB &= ~HC_HBFace_MASK;
            break;
        case GL_FRONT_AND_BACK:
            FALLBACK(vmesa, VIA_FALLBACK_POLY_STIPPLE, GL_TRUE);
            return;
        }
    }
}



/* =============================================================
 * Render target, clip rectangle and viewport
 */

/* Clip rectangle in buffer coordinates: the drawable intersected with
 * the scissor rectangle, limited to the engine clip range.
 */
static void viaUpdateClipping(struct gl_context *ctx)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = fb->_Ymin;
   int y2 = fb->_Ymax;

   if (_mesa_is_winsys_fbo(fb)) {
      y1 = fb->Height - fb->_Ymax;
      y2 = fb->Height - fb->_Ymin;
   }

   vmesa->clipRect.x1 = CLAMP(x1, 0, VIA_MAX_CLIP);
   vmesa->clipRect.y1 = CLAMP(y1, 0, VIA_MAX_CLIP);
   vmesa->clipRect.x2 = CLAMP(x2, 0, VIA_MAX_CLIP);
   vmesa->clipRect.y2 = CLAMP(y2, 0, VIA_MAX_CLIP);

   /* Nothing is drawn, swrast skips it without touching the buffers */
   FALLBACK(vmesa, VIA_FALLBACK_SCISSOR,
            vmesa->clipRect.x1 >= vmesa->clipRect.x2 ||
            vmesa->clipRect.y1 >= vmesa->clipRect.y2);

   vmesa->emitDirty |= VIA_EMIT_SURFACE;
}

static void viaScissor(struct gl_context *ctx)
{
   VIA_FLUSH_DMA(VIA_CONTEXT(ctx));
   _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
   viaUpdateClipping(ctx);
}

void viaCalcViewport(struct gl_context *ctx)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }

   translate[0] += SUBPIXEL_X;
   translate[1] += SUBPIXEL_Y;

   /* The engine takes depth in [0, 1] */
   _math_matrix_viewport(&vmesa->ViewportMatrix, scale, translate, 1.0);
}

static void viaViewport(struct gl_context *ctx)
{
    viaCalcViewport(ctx);
}

static void viaDepthRange(struct gl_context *ctx)
{
    viaCalcViewport(ctx);
}

/* Render target of the hardware path, window system buffers only */
void viaUpdateDrawBuffer(struct gl_context *ctx)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct via_renderbuffer *crb = NULL;
   GLboolean fallback = GL_TRUE;

   VIA_FLUSH_DMA(vmesa);

   if (fb && _mesa_is_winsys_fbo(fb) && fb->_NumColorDrawBuffers == 1 &&
       fb->_ColorDrawBuffers[0] &&
       (fb->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT ||
        fb->_ColorDrawBufferIndexes[0] == BUFFER_BACK_LEFT)) {
      crb = via_renderbuffer(fb->_ColorDrawBuffers[0]);
      fallback = !crb->bo || fb->Width > VIA_MAX_SURFACE ||
                 fb->Height > VIA_MAX_SURFACE;
   }

   vmesa->drawRb = crb;
   vmesa->depthRb = NULL;
   if (fb && _mesa_is_winsys_fbo(fb) && fb->Attachment[BUFFER_DEPTH].Renderbuffer)
      vmesa->depthRb =
         via_renderbuffer(fb->Attachment[BUFFER_DEPTH].Renderbuffer);

   FALLBACK(vmesa, VIA_FALLBACK_DRAW_BUFFER, fallback);

   if (fb) {
      _mesa_update_draw_buffer_bounds(ctx, fb);
      viaUpdateClipping(ctx);
      viaCalcViewport(ctx);
   }
   vmesa->emitDirty |= VIA_EMIT_SURFACE | VIA_EMIT_STATE;
   vmesa->newState |= _NEW_COLOR;
}

/* Window front buffers are only requested from the loader while used */
static void viaDrawBuffer(struct gl_context *ctx)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   __DRIcontext *driContext = vmesa->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      via_update_renderbuffers(driContext, driContext->driDrawablePriv);

   viaUpdateDrawBuffer(ctx);
}

static void viaReadBuffer(struct gl_context *ctx, GLenum mode)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   __DRIcontext *driContext = vmesa->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      via_update_renderbuffers(driContext, driContext->driReadablePriv);
}


/* Fallback to swrast for select and feedback.
 */
static void viaRenderMode(struct gl_context *ctx, GLenum mode)
{
    FALLBACK(VIA_CONTEXT(ctx), VIA_FALLBACK_RENDERMODE, (mode != GL_RENDER));
}


void viaInitState(struct gl_context *ctx)
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);

    vmesa->regCmdB = HC_ACMD_HCmdB;
    vmesa->regEnable = HC_HenCW_MASK;

    /* Mesa should do this for us:
     */
    viaBlendEquationSeparate( ctx,
			      ctx->Color.Blend[0].EquationRGB,
			      ctx->Color.Blend[0].EquationA);

    viaBlendFuncSeparate( ctx,
			  ctx->Color.Blend[0].SrcRGB,
			  ctx->Color.Blend[0].DstRGB,
			  ctx->Color.Blend[0].SrcA,
			  ctx->Color.Blend[0].DstA);

    vmesa->newState = ~0;
}

void viaValidateState( struct gl_context *ctx )
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);

    if (vmesa->newState & _NEW_BUFFERS)
        viaUpdateDrawBuffer(ctx);

    if (vmesa->newState & (_NEW_SCISSOR | _NEW_VIEWPORT)) {
        viaUpdateClipping(ctx);
        viaCalcViewport(ctx);
    }

    if (vmesa->newState & _NEW_TEXTURE) {
       GLboolean ok = (viaChooseTextureState(ctx) &&
		       viaUpdateTextureState(ctx));

       FALLBACK(vmesa, VIA_FALLBACK_TEXTURE, !ok);
       vmesa->emitDirty |= VIA_EMIT_SURFACE;
    }

    if (vmesa->newState & (_NEW_COLOR | _NEW_BUFFERS))
        viaChooseColorState(ctx);

    if (vmesa->newState & _NEW_DEPTH)
        viaChooseDepthState(ctx);

    if (vmesa->newState & _NEW_FOG)
        viaChooseFogState(ctx);

    if (vmesa->newState & _NEW_LINE)
        viaChooseLineState(ctx);

    if (vmesa->newState & (_NEW_POLYGON | _NEW_POLYGONSTIPPLE)) {
        FALLBACK(vmesa, VIA_FALLBACK_POLY_STIPPLE, GL_FALSE);
        viaChoosePolygonState(ctx);
	viaChooseTriangle(ctx);
    }

    if ((vmesa->newState & _NEW_STENCIL) && vmesa->have_hw_stencil)
        viaChooseStencilState(ctx);
    
    if (_mesa_need_secondary_color(ctx))
        vmesa->regEnable |= HC_HenCS_MASK;
    else
        vmesa->regEnable &= ~HC_HenCS_MASK;

    if (ctx->Point.SmoothFlag ||
	ctx->Line.SmoothFlag ||
	ctx->Polygon.SmoothFlag)
        vmesa->regEnable |= HC_HenAA_MASK;
    else 
        vmesa->regEnable &= ~HC_HenAA_MASK;

    vmesa->emitDirty |= VIA_EMIT_STATE;
    vmesa->newState = 0;
}

static void viaInvalidateState(struct gl_context *ctx)
{
    struct via_context *vmesa = VIA_CONTEXT(ctx);
    GLuint new_state = ctx->NewState;

    VIA_FINISH_PRIM( vmesa );
    vmesa->newState |= new_state;

    if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
       _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

    _swrast_InvalidateState(ctx, new_state);
    _swsetup_InvalidateState(ctx, new_state);
    _tnl_InvalidateState(ctx, new_state);
}

void viaInitStateFuncs(struct gl_context *ctx)
{
    /* Callbacks for internal Mesa events.
     */
    ctx->Driver.UpdateState = viaInvalidateState;

    /* API callbacks
     */
    ctx->Driver.BlendEquationSeparate = viaBlendEquationSeparate;
    ctx->Driver.BlendFuncSeparate = viaBlendFuncSeparate;
    ctx->Driver.DrawBuffer = viaDrawBuffer;
    ctx->Driver.ReadBuffer = viaReadBuffer;
    ctx->Driver.RenderMode = viaRenderMode;
    ctx->Driver.Scissor = viaScissor;
    ctx->Driver.DepthRange = viaDepthRange;
    ctx->Driver.Viewport = viaViewport;
}
