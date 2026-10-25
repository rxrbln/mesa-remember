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

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/stencil.h"
#include "swrast/swrast.h"

#include "tdfx_context.h"
#include "tdfx_render.h"
#include "tdfx_state.h"
#include "tdfx_texman.h"


/* ================================================================
 * Command submission
 */

void
tdfxFlushCmdBuf( tdfxContextPtr fxMesa )
{
   if (fxMesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see tdfxFinish */
   if (fxMesa->sync_bo)
      tdfx_cmdbuf_add_bo(&fxMesa->cmdbuf, fxMesa->sync_bo,
                         TDFX_SUBMIT_BO_READ);

   if (TDFX_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u relocs, %u bos\n", __func__,
              fxMesa->cmdbuf.used, fxMesa->cmdbuf.nr_relocs,
              fxMesa->cmdbuf.nr_bos);

   tdfx_cmdbuf_submit(&fxMesa->cmdbuf, fxMesa->fxScreen->driScrnPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   tdfx_hw_lost_context(fxMesa);

   if (TDFX_DEBUG & DEBUG_ALWAYS_SYNC)
      tdfx_bo_wait(fxMesa->sync_bo, 0);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
tdfxFlushFrame( tdfxContextPtr fxMesa )
{
   struct tdfx_bo **bo = &fxMesa->throttle_bo[fxMesa->frame & 1];
   struct tdfx_bo *prev = fxMesa->throttle_bo[(fxMesa->frame + 1) & 1];

   if (fxMesa->cmdbuf.used) {
      if (!*bo)
         *bo = tdfx_bo_create(&fxMesa->fxScreen->bom, 4096,
                              TDFX_GEM_DOMAIN_VRAM);
      if (*bo)
         tdfx_cmdbuf_add_bo(&fxMesa->cmdbuf, *bo, TDFX_SUBMIT_BO_READ);
      tdfxFlushCmdBuf(fxMesa);
      fxMesa->frame++;
      fxMesa->stats.swapBuffer++;
   }

   if (prev)
      tdfx_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
tdfxWaitRenderbuffer( tdfxContextPtr fxMesa, struct tdfx_renderbuffer *rb,
                      GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (tdfx_cmdbuf_references(&fxMesa->cmdbuf, rb->bo) ||
       ((rb == fxMesa->draw_rb || rb == fxMesa->depth_rb) &&
        fxMesa->cmdbuf.used))
      tdfxFlushCmdBuf(fxMesa);

   tdfx_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : TDFX_GEM_WAIT_READ);
}


/* ================================================================
 * Buffer clears
 */

static void tdfxClear( struct gl_context *ctx, GLbitfield mask )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct tdfx_renderbuffer *drb = fxMesa->depth_rb;
   GLbitfield softwareMask = mask & BUFFER_BIT_ACCUM;
   GLbitfield aux = 0;
   GLboolean aux_done = GL_FALSE;
   const GLboolean hwStencil = fxMesa->haveHwStencil;
   GLuint i;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "tdfxClear(0x%x)\n", mask);
   }

   tdfxPrepareRender( fxMesa );

   if (!_mesa_is_winsys_fbo(fb) || (fxMesa->Fallback & TDFX_FALLBACK_DISABLE)) {
      _swrast_Clear( ctx, mask );
      return;
   }

   /* Need this check to respond to glScissor and clipping updates */
   tdfxDDUpdateHwState(ctx);
   tdfxUpdateClearValues(ctx);

   /* we can't clear accum buffers */
   mask &= ~BUFFER_BIT_ACCUM;

   if (mask & BUFFER_BIT_STENCIL) {
      if (!hwStencil || (ctx->Stencil.WriteMask[0] & 0xff) != 0xff) {
         /* Napalm seems to have trouble with stencil write masks != 0xff */
         mask &= ~BUFFER_BIT_STENCIL;
         softwareMask |= BUFFER_BIT_STENCIL;
      }
   }

   if (ctx->Visual.redBits != 8) {
      /* can only do color masking if running in 24/32bpp on Napalm */
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0) !=
          GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) ||
          GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) !=
          GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2)) {
         softwareMask |= mask & (BUFFER_BIT_FRONT_LEFT | BUFFER_BIT_BACK_LEFT);
         mask &= ~(BUFFER_BIT_FRONT_LEFT | BUFFER_BIT_BACK_LEFT);
      }
   }

   /* depth writes disabled leave the depth buffer alone */
   if (!ctx->Depth.Mask)
      mask &= ~BUFFER_BIT_DEPTH;
   if (drb && drb->bo)
      aux = mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);

   /* If we want to clear stencil, it must be enabled in the hardware */
   if (hwStencil) {
      if (aux & BUFFER_BIT_STENCIL) {
         tdfx_grStencilMask(fxMesa, 0xff);
         tdfx_grStencilFunc(fxMesa, GR_CMP_ALWAYS,
                            (fxMesa->Stencil.Clear & 0xff), 0xff);
         tdfx_grStencilOp(fxMesa, GR_STENCILOP_REPLACE,
                          GR_STENCILOP_REPLACE, GR_STENCILOP_REPLACE);
         tdfx_grEnable(fxMesa, GR_STENCIL_MODE_EXT);
      } else {
         tdfx_grDisable(fxMesa, GR_STENCIL_MODE_EXT);
      }
   }

   /* color buffers, the aux buffer with the first one */
   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      struct tdfx_renderbuffer *trb;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;
      trb = tdfx_renderbuffer(rb);
      if (!trb->bo)
         continue;

      tdfx_hw_set_buffers(fxMesa, trb->bo, trb->pitch, trb->cpp,
                          drb ? drb->bo : NULL, drb ? drb->pitch : 0,
                          drb ? drb->cpp : 0);
      FX_grColorMaskv_NoLock(ctx, fxMesa->Color.ColorMask);
      tdfx_grDepthMask(fxMesa, !aux_done && (aux & BUFFER_BIT_DEPTH));
      if (aux_done)
         tdfx_grDisable(fxMesa, GR_STENCIL_MODE_EXT);
      if (tdfx_grBufferClearExt(fxMesa, fxMesa->Color.ClearColor,
                                fxMesa->Color.ClearAlpha,
                                fxMesa->Depth.Clear,
                                (FxU32) (ctx->Stencil.Clear & 0xff))) {
         mask &= ~BITFIELD_BIT(idx);
         aux_done = GL_TRUE;
         if (idx == BUFFER_FRONT_LEFT)
            fxMesa->front_buffer_dirty = GL_TRUE;
      }
   }

   /* aux buffer without a color buffer to clear */
   if (aux && !aux_done && fxMesa->draw_rb && fxMesa->draw_rb->bo) {
      struct tdfx_renderbuffer *crb = fxMesa->draw_rb;

      tdfx_hw_set_buffers(fxMesa, crb->bo, crb->pitch, crb->cpp,
                          drb->bo, drb->pitch, drb->cpp);
      FX_grColorMaskv_NoLock(ctx, false4);
      tdfx_grDepthMask(fxMesa, (aux & BUFFER_BIT_DEPTH) != 0);
      if (tdfx_grBufferClearExt(fxMesa, fxMesa->Color.ClearColor,
                                fxMesa->Color.ClearAlpha,
                                fxMesa->Depth.Clear,
                                (FxU32) (ctx->Stencil.Clear & 0xff)))
         aux_done = GL_TRUE;
   }
   if (aux_done)
      mask &= ~aux;

   /* restore the GL state before the next primitive */
   fxMesa->dirty |= TDFX_UPLOAD_RENDER_BUFFER | TDFX_UPLOAD_COLOR_MASK |
                    TDFX_UPLOAD_DEPTH_MASK | TDFX_UPLOAD_STENCIL;

   softwareMask |= mask;

   if (softwareMask)
      _swrast_Clear(ctx, softwareMask);
}


static void tdfxFinish( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (fxMesa->sync_bo)
      tdfx_bo_wait(fxMesa->sync_bo, 0);
}

static void tdfxFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   __DRIcontext *driContext = fxMesa->driContext;

   tdfxFlushCmdBuf( fxMesa );

   /* Teardown binds the context without a drawable */
   if (fxMesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = fxMesa->fxScreen->driScrnPriv;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         fxMesa->front_buffer_dirty = GL_FALSE;
         (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
                       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}


/* ================================================================
 * Glide state emission
 */

static void uploadTextureEnv( tdfxContextPtr fxMesa )
{
   if (TDFX_IS_NAPALM(fxMesa)) {
      int unit;
      for (unit = 0; unit < fxMesa->fxScreen->num_tmus; unit++) {
         tdfx_grTexColorCombineExt(fxMesa, TDFX_TMU0 + unit,
                                     fxMesa->TexCombineExt[unit].Color.SourceA,
                                     fxMesa->TexCombineExt[unit].Color.ModeA,
                                     fxMesa->TexCombineExt[unit].Color.SourceB,
                                     fxMesa->TexCombineExt[unit].Color.ModeB,
                                     fxMesa->TexCombineExt[unit].Color.SourceC,
                                     fxMesa->TexCombineExt[unit].Color.InvertC,
                                     fxMesa->TexCombineExt[unit].Color.SourceD,
                                     fxMesa->TexCombineExt[unit].Color.InvertD,
                                     fxMesa->TexCombineExt[unit].Color.Shift,
                                     fxMesa->TexCombineExt[unit].Color.Invert);
         tdfx_grTexAlphaCombineExt(fxMesa, TDFX_TMU0 + unit,
                                     fxMesa->TexCombineExt[unit].Alpha.SourceA,
                                     fxMesa->TexCombineExt[unit].Alpha.ModeA,
                                     fxMesa->TexCombineExt[unit].Alpha.SourceB,
                                     fxMesa->TexCombineExt[unit].Alpha.ModeB,
                                     fxMesa->TexCombineExt[unit].Alpha.SourceC,
                                     fxMesa->TexCombineExt[unit].Alpha.InvertC,
                                     fxMesa->TexCombineExt[unit].Alpha.SourceD,
                                     fxMesa->TexCombineExt[unit].Alpha.InvertD,
                                     fxMesa->TexCombineExt[unit].Alpha.Shift,
                                     fxMesa->TexCombineExt[unit].Alpha.Invert);
         tdfx_grConstantColorValueExt(fxMesa, TDFX_TMU0 + unit,
                                        fxMesa->TexCombineExt[unit].EnvColor);
      }
   }
   else {
      /* Voodoo3 */
      int unit;
      for (unit = 0; unit < fxMesa->fxScreen->num_tmus; unit++) {
         struct tdfx_texcombine *comb = &fxMesa->TexCombine[unit];
         tdfx_grTexCombine(fxMesa, TDFX_TMU0 + unit,
                                    comb->FunctionRGB,
                                    comb->FactorRGB,
                                    comb->FunctionAlpha,
                                    comb->FactorAlpha,
                                    comb->InvertRGB,
                                    comb->InvertAlpha);
      }
   }
}


static void uploadTextureParams( tdfxContextPtr fxMesa )
{
   int unit;
   for (unit = 0; unit < fxMesa->fxScreen->num_tmus; unit++) {
      const struct tdfx_texparams *p = &fxMesa->TexParams[unit];

      tdfx_grTexClampMode(fxMesa, GR_TMU0 + unit, p->sClamp, p->tClamp);
      tdfx_grTexFilterMode(fxMesa, GR_TMU0 + unit, p->minFilt, p->magFilt);
      tdfx_grTexMipMapMode(fxMesa, GR_TMU0 + unit, p->mmMode, p->LODblend);
      tdfx_grTexLodBiasValue(fxMesa, GR_TMU0 + unit,
                             CLAMP(p->LodBias, -8, 7.75));
   }
}


static void uploadTextureSource( tdfxContextPtr fxMesa )
{
   int unit;
   for (unit = 0; unit < fxMesa->fxScreen->num_tmus; unit++) {
      const struct tdfx_texsource *src = &fxMesa->TexSource[unit];

      if (src->Info && src->bo) {
         tdfx_grTexSource(fxMesa, GR_TMU0 + unit, src->bo, src->Base,
                          src->EvenOdd, src->Info);
      }
   }
}


static void uploadTextureImages( tdfxContextPtr fxMesa )
{
   struct gl_context *ctx = &fxMesa->glCtx;
   int unit;
   for (unit = 0; unit < fxMesa->fxScreen->num_tmus; unit++) {
      if (ctx->Texture.Unit[unit]._Current &&
          (ctx->Texture._EnabledCoordUnits & (1 << unit))) {
         struct gl_texture_object *tObj = ctx->Texture.Unit[unit]._Current;
         tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);

         if (ti->dirty && tdfxTMUploadTexture(fxMesa, tObj) == 0)
            fxMesa->dirty |= TDFX_UPLOAD_TEXTURE_SOURCE;
      }
   }
}


/*
 * The clip window is the scissor box intersected with the draw buffer,
 * in the top to bottom coordinates of the buffer.
 */
void tdfxUploadClipping( tdfxContextPtr fxMesa )
{
   tdfx_grClipWindow(fxMesa, fxMesa->Scissor.minX, fxMesa->Scissor.minY,
                     fxMesa->Scissor.maxX, fxMesa->Scissor.maxY);
}


static void uploadRenderBuffer( tdfxContextPtr fxMesa )
{
   struct tdfx_renderbuffer *crb = fxMesa->draw_rb;
   struct tdfx_renderbuffer *drb = fxMesa->depth_rb;

   tdfx_hw_set_buffers(fxMesa, crb ? crb->bo : NULL, crb ? crb->pitch : 0,
                       crb ? crb->cpp : 2, drb ? drb->bo : NULL,
                       drb ? drb->pitch : 0, drb ? drb->cpp : 0);
}


void tdfxEmitHwStateLocked( tdfxContextPtr fxMesa )
{
   if ( !fxMesa->dirty )
      return;

   /* textures may be replaced by the upload, do it first */
   if ( fxMesa->dirty & TDFX_UPLOAD_TEXTURE_IMAGES ) {
      uploadTextureImages(fxMesa);
      fxMesa->dirty &= ~TDFX_UPLOAD_TEXTURE_IMAGES;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_COLOR_COMBINE ) {
      if (TDFX_IS_NAPALM(fxMesa)) {
         tdfx_grColorCombineExt(fxMesa, fxMesa->ColorCombineExt.SourceA,
                                fxMesa->ColorCombineExt.ModeA,
                                fxMesa->ColorCombineExt.SourceB,
                                fxMesa->ColorCombineExt.ModeB,
                                fxMesa->ColorCombineExt.SourceC,
                                fxMesa->ColorCombineExt.InvertC,
                                fxMesa->ColorCombineExt.SourceD,
                                fxMesa->ColorCombineExt.InvertD,
                                fxMesa->ColorCombineExt.Shift,
                                fxMesa->ColorCombineExt.Invert);
      }
      else {
         /* Voodoo 3 */
         tdfx_grColorCombine(fxMesa, fxMesa->ColorCombine.Function,
                             fxMesa->ColorCombine.Factor,
                             fxMesa->ColorCombine.Local,
                             fxMesa->ColorCombine.Other,
                             fxMesa->ColorCombine.Invert );
      }
      fxMesa->dirty &= ~TDFX_UPLOAD_COLOR_COMBINE;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_ALPHA_COMBINE ) {
      if (TDFX_IS_NAPALM(fxMesa)) {
         tdfx_grAlphaCombineExt(fxMesa, fxMesa->AlphaCombineExt.SourceA,
                                fxMesa->AlphaCombineExt.ModeA,
                                fxMesa->AlphaCombineExt.SourceB,
                                fxMesa->AlphaCombineExt.ModeB,
                                fxMesa->AlphaCombineExt.SourceC,
                                fxMesa->AlphaCombineExt.InvertC,
                                fxMesa->AlphaCombineExt.SourceD,
                                fxMesa->AlphaCombineExt.InvertD,
                                fxMesa->AlphaCombineExt.Shift,
                                fxMesa->AlphaCombineExt.Invert);
      }
      else {
         /* Voodoo 3 */
         tdfx_grAlphaCombine(fxMesa, fxMesa->AlphaCombine.Function,
                             fxMesa->AlphaCombine.Factor,
                             fxMesa->AlphaCombine.Local,
                             fxMesa->AlphaCombine.Other,
                             fxMesa->AlphaCombine.Invert );
      }
      fxMesa->dirty &= ~TDFX_UPLOAD_ALPHA_COMBINE;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_RENDER_BUFFER ) {
      uploadRenderBuffer( fxMesa );
      fxMesa->dirty &= ~TDFX_UPLOAD_RENDER_BUFFER;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_STIPPLE) {
      tdfx_grStipplePattern( fxMesa, fxMesa->Stipple.Pattern );
      tdfx_grStippleMode( fxMesa, fxMesa->Stipple.Mode );
      fxMesa->dirty &= ~TDFX_UPLOAD_STIPPLE;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_ALPHA_TEST ) {
      tdfx_grAlphaTestFunction( fxMesa, fxMesa->Color.AlphaFunc );
      fxMesa->dirty &= ~TDFX_UPLOAD_ALPHA_TEST;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_ALPHA_REF ) {
      tdfx_grAlphaTestReferenceValue( fxMesa, fxMesa->Color.AlphaRef );
      fxMesa->dirty &= ~TDFX_UPLOAD_ALPHA_REF;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_BLEND_FUNC ) {
      if (TDFX_IS_NAPALM(fxMesa)) {
         tdfx_grAlphaBlendFunctionExt( fxMesa, fxMesa->Color.BlendSrcRGB,
                                       fxMesa->Color.BlendDstRGB,
                                       fxMesa->Color.BlendEqRGB,
                                       fxMesa->Color.BlendSrcA,
                                       fxMesa->Color.BlendDstA,
                                       fxMesa->Color.BlendEqA );
      }
      else {
         tdfx_grAlphaBlendFunction( fxMesa, fxMesa->Color.BlendSrcRGB,
                                    fxMesa->Color.BlendDstRGB,
                                    fxMesa->Color.BlendSrcA,
                                    fxMesa->Color.BlendDstA );
      }
      fxMesa->dirty &= ~TDFX_UPLOAD_BLEND_FUNC;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_DEPTH_MODE ) {
      tdfx_grDepthBufferMode( fxMesa, fxMesa->Depth.Mode );
      fxMesa->dirty &= ~TDFX_UPLOAD_DEPTH_MODE;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_DEPTH_BIAS ) {
      tdfx_grDepthBiasLevel( fxMesa, fxMesa->Depth.Bias );
      fxMesa->dirty &= ~TDFX_UPLOAD_DEPTH_BIAS;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_DEPTH_FUNC ) {
      tdfx_grDepthBufferFunction( fxMesa, fxMesa->Depth.Func );
      fxMesa->dirty &= ~TDFX_UPLOAD_DEPTH_FUNC;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_DEPTH_MASK ) {
      tdfx_grDepthMask( fxMesa, fxMesa->Depth.Mask );
      fxMesa->dirty &= ~TDFX_UPLOAD_DEPTH_MASK;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_DITHER) {
      tdfx_grDitherMode( fxMesa, fxMesa->Color.Dither );
      fxMesa->dirty &= ~TDFX_UPLOAD_DITHER;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_FOG_MODE ) {
      tdfx_grFogMode( fxMesa, fxMesa->Fog.Mode );
      fxMesa->dirty &= ~TDFX_UPLOAD_FOG_MODE;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_FOG_COLOR ) {
      tdfx_grFogColorValue( fxMesa, fxMesa->Fog.Color );
      fxMesa->dirty &= ~TDFX_UPLOAD_FOG_COLOR;
   }
   if ( fxMesa->dirty & TDFX_UPLOAD_FOG_TABLE ) {
      tdfx_grFogTable( fxMesa, fxMesa->Fog.Table );
      fxMesa->dirty &= ~TDFX_UPLOAD_FOG_TABLE;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_CULL ) {
      tdfx_grCullMode( fxMesa, fxMesa->CullMode );
      fxMesa->dirty &= ~TDFX_UPLOAD_CULL;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_CLIP ) {
      tdfxUploadClipping( fxMesa );
      fxMesa->dirty &= ~TDFX_UPLOAD_CLIP;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_COLOR_MASK ) {
      FX_grColorMaskv_NoLock( &fxMesa->glCtx, fxMesa->Color.ColorMask );
      fxMesa->dirty &= ~TDFX_UPLOAD_COLOR_MASK;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_CONSTANT_COLOR ) {
      tdfx_grConstantColorValue( fxMesa, fxMesa->Color.MonoColor );
      fxMesa->dirty &= ~TDFX_UPLOAD_CONSTANT_COLOR;
   }

   /* antialiased lines (GR_AA_ORDERED) are not provided */
   fxMesa->dirty &= ~TDFX_UPLOAD_LINE;

   if ( fxMesa->dirty & TDFX_UPLOAD_STENCIL ) {
      if (_mesa_stencil_is_enabled(&fxMesa->glCtx)) {
         tdfx_grEnable(fxMesa, GR_STENCIL_MODE_EXT);
         tdfx_grStencilOp(fxMesa, fxMesa->Stencil.FailFunc,
                          fxMesa->Stencil.ZFailFunc,
                          fxMesa->Stencil.ZPassFunc);
         tdfx_grStencilFunc(fxMesa, fxMesa->Stencil.Function,
                            fxMesa->Stencil.RefValue,
                            fxMesa->Stencil.ValueMask);
         tdfx_grStencilMask(fxMesa, fxMesa->Stencil.WriteMask);
      }
      else {
         tdfx_grDisable(fxMesa, GR_STENCIL_MODE_EXT);
      }
      fxMesa->dirty &= ~TDFX_UPLOAD_STENCIL;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_VERTEX_LAYOUT ) {
      tdfx_grGlideSetVertexLayout( fxMesa, &fxMesa->layout[fxMesa->vertexFormat] );
      /* [dborca] enable fogcoord */
      tdfx_grVertexLayout(fxMesa, GR_PARAM_FOG_EXT, TDFX_FOG_OFFSET,
	 fxMesa->Fog.Mode == GR_FOG_WITH_TABLE_ON_FOGCOORD_EXT);
      fxMesa->dirty &= ~TDFX_UPLOAD_VERTEX_LAYOUT;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_TEXTURE_ENV ) {
      uploadTextureEnv(fxMesa);
      fxMesa->dirty &= ~TDFX_UPLOAD_TEXTURE_ENV;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_TEXTURE_PARAMS ) {
      uploadTextureParams(fxMesa);
      fxMesa->dirty &= ~TDFX_UPLOAD_TEXTURE_PARAMS;
   }

   if ( fxMesa->dirty & TDFX_UPLOAD_TEXTURE_SOURCE ) {
      uploadTextureSource(fxMesa);
      fxMesa->dirty &= ~TDFX_UPLOAD_TEXTURE_SOURCE;
   }

   fxMesa->dirty = 0;
}



void tdfxInitRenderFuncs( struct dd_function_table *functions )
{
   functions->Clear	= tdfxClear;
   functions->Finish	= tdfxFinish;
   functions->Flush	= tdfxFlush;
}
