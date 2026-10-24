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
 *
 */

#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"

#include "gamma_context.h"
#include "utils.h"

const char *gammaGetRendererString( const gammaScreenRec *screen )
{
   static char buffer[128];

   driGetRendererString( buffer, screen->rasterizers == 2 ? "GLINT Gamma 2xMX"
							  : "GLINT Gamma MX", 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

static const GLubyte *gammaGetString( struct gl_context *ctx, GLenum name )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   switch (name) {
   case GL_VENDOR:
      return (GLubyte *) "VA Linux Systems, Inc.";
   case GL_RENDERER:
      return (GLubyte *) gammaGetRendererString( gmesa->gammaScreen );
   default:
      return NULL;
   }
}

void gammaInitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString = gammaGetString;
}
