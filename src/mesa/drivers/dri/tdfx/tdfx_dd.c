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

/**
 * \file tdfx_dd.c
 * Device driver interface functions for 3Dfx based cards.
 * 
 * \author Gareth Hughes <gareth@valinux.com> (Original rewrite 29 Sep - 1 Oct 2000)
 * \author Brian Paul <brianp@valinux.com>
 */

#include "tdfx_context.h"
#include <string.h>

#include "tdfx_context.h"
#include "tdfx_dd.h"

#include "utils.h"
#include "main/context.h"


/* These are used in calls to FX_grColorMaskv() */
const GLboolean false4[4] = { GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE };
const GLboolean true4[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };


const char *
tdfxGetHardwareString( const tdfxScreenPrivate *fxScreen )
{
   switch (fxScreen->chip) {
   case TDFX_CHIP_BANSHEE:
      return "Banshee";
   case TDFX_CHIP_VOODOO3:
      return "Voodoo3";
   case TDFX_CHIP_VSA100:
      return fxScreen->num_chips > 1 ? "Voodoo5" : "Voodoo4";
   default:
      return "unknown";
   }
}


/* KW: Put the word Mesa in the render string because quakeworld
 * checks for this rather than doing a glGet(GL_MAX_TEXTURE_SIZE).
 * Why?
 */
static const GLubyte *tdfxDDGetString( struct gl_context *ctx, GLenum name )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   switch (name) {
   case GL_RENDERER:
      /* The renderer string must be per-context state to handle
       * multihead correctly.
       */
      (void) driGetRendererString(fxMesa->rendererString,
                                  tdfxGetHardwareString(fxMesa->fxScreen), 0);
      return (const GLubyte *) fxMesa->rendererString;
   case GL_VENDOR:
      return (const GLubyte *)"VA Linux Systems, Inc.";
   default:
      return NULL;
   }
}


void tdfxDDInitDriverFuncs( const struct gl_config *visual,
                            struct dd_function_table *functions )
{
   if ( MESA_VERBOSE & VERBOSE_DRIVER ) {
      fprintf( stderr, "tdfx: %s()\n", __func__ );
   }

   (void) visual;
   functions->GetString         = tdfxDDGetString;
}


/*
 * These are here for lack of a better place.
 */

void
FX_grColorMaskv_NoLock(struct gl_context *ctx, const GLboolean rgba[4])
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   if (ctx->Visual.redBits == 8) {
      /* 32bpp mode */
      tdfx_grColorMaskExt(fxMesa, rgba[RCOMP], rgba[GCOMP],
                          rgba[BCOMP], rgba[ACOMP]);
   }
   else {
      /* 16 bpp mode */
      /* we never have an alpha buffer */
      tdfx_grColorMask(fxMesa, rgba[RCOMP] || rgba[GCOMP] || rgba[BCOMP],
                       GL_FALSE);
   }
}

void
FX_grColorMaskv(struct gl_context *ctx, const GLboolean rgba[4])
{
   FX_grColorMaskv_NoLock(ctx, rgba);
}
