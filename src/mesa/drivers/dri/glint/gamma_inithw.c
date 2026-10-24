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
 *           Kevin E. Martin <martin@valinux.com>
 *
 */

#include "main/mtypes.h"
#include "util/u_math.h"

#include "gamma_context.h"

/**
 * Software state of a new context, everything is emitted with the first
 * primitive.
 */
void gammaInitHW( gammaContextPtr gmesa )
{
   gmesa->DepthSize = gmesa->glCtx.Visual.depthBits == 16 ? 16 : 24;
   gmesa->Begin = B_SubPixelCorrectEnable;
   gmesa->hw_primitive = 0;
   gmesa->dirty = GAMMA_UPLOAD_ALL;
}

static uint32_t *gamma_identity( uint32_t *p, unsigned tag, unsigned n )
{
   unsigned i;

   for (i = 0; i < n * n; i++)
      p = gamma_out( p, tag + i, fui(i % (n + 1) == 0 ? 1.0f : 0.0f) );
   return p;
}

/**
 * Constant state of the geometry pipeline after the engine reset of every
 * submission.  Transformation and lighting are done in software, the Gamma
 * divides by w and applies the viewport only, as in the DRI1 driver.
 */
GLboolean gammaEmitBaseline( gammaContextPtr gmesa )
{
   uint32_t *p;
   unsigned i;

   p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, GAMMA_BASELINE_DWORDS );
   if (!p)
      return GL_FALSE;

   OUT(p, RasterizerMode, RM_BiasCoordNearHalf);
   OUT(p, LineStippleMode, 0);
   OUT(p, RouterMode, 0);
   OUT(p, TextureAddressMode, 0);
   OUT(p, TextureFilterMode, 0);
   OUT(p, TextureColorMode, 0);
   OUT(p, StencilMode, 0);
   OUT(p, PatternRamMode, 0);
   OUT(p, ChromaTestMode, 0);
   OUT(p, FogMode, FogModeDisable);
   OUT(p, FBSoftwareWriteMask, 0xffffffff);
   OUT(p, FBBlockColor, 0);
   OUT(p, ConstantColor, 0);
   OUT(p, Rectangle2DControl, 0);
   OUT(p, EdgeFlag, EdgeFlagEnable);

   p = gamma_identity( p, GlintModelViewMatrix0Tag, 4 );
   p = gamma_identity( p, GlintModelViewProjectionMatrix0Tag, 4 );
   p = gamma_identity( p, GlintTextureMatrix0Tag, 4 );
   p = gamma_identity( p, GlintNormalMatrix0Tag, 3 );
   for (i = 0; i < 16; i++)
      p = gamma_out( p, GlintTexGen0Tag + i, 0 );

   OUTF(p, FogDensity, 0.0f);
   OUTF(p, FogEnd, 0.0f);
   OUTF(p, FogScale, 0.0f);
   OUTF(p, LineClipLengthThreshold, 0.0f);
   OUTF(p, TriangleClipAreaThreshold, 0.0f);

   OUT(p, TransformMode, (XM_UseModelViewProjMatrix | XM_TexGenModeS_None |
			  XM_TexGenModeT_None | XM_TexGenModeR_None |
			  XM_TexGenModeQ_None));
   OUT(p, NormalizeMode, NormalizeModeDisable);
   OUT(p, LightingMode, LightingModeDisable);
   OUT(p, ColorMaterialMode, ColorMaterialModeDisable);
   OUT(p, MaterialMode, MaterialModeDisable);
   OUT(p, Light0Mode, LNM_Off);
   OUT(p, Light1Mode, LNM_Off);
   OUT(p, Light2Mode, LNM_Off);
   OUT(p, Light3Mode, LNM_Off);
   OUT(p, Light4Mode, LNM_Off);
   OUT(p, Light5Mode, LNM_Off);
   OUT(p, Light6Mode, LNM_Off);
   OUT(p, Light7Mode, LNM_Off);
   OUT(p, Light8Mode, LNM_Off);
   OUT(p, Light9Mode, LNM_Off);
   OUT(p, Light10Mode, LNM_Off);
   OUT(p, Light11Mode, LNM_Off);
   OUT(p, Light12Mode, LNM_Off);
   OUT(p, Light13Mode, LNM_Off);
   OUT(p, Light14Mode, LNM_Off);
   OUT(p, Light15Mode, LNM_Off);

   OUTF(p, XBias, 0.0f);
   OUTF(p, YBias, 0.0f);
   OUTF(p, Nz, 1.0f);
   OUTF(p, Ny, 0.0f);
   OUTF(p, Nx, 0.0f);

   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
   return GL_TRUE;
}
