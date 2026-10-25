/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include <string.h>

#include "i128_context.h"
#include "i128_ioctl.h"
#include "i128_dd.h"

#include "main/context.h"

#include "utils.h"

static const char *i128ChipName( int chipset )
{
   return chipset == 0x5348 ? "Revolution IV" : "Imagine 128";
}

const char *i128GetRendererString( const i128ScreenRec *screen )
{
   static char buffer[128];

   driGetRendererString( buffer, i128ChipName( screen->chipset ), 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

/* Return various strings for glGetString().
 */
static const GLubyte *i128DDGetString( struct gl_context *ctx, GLenum name )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   switch ( name ) {
   case GL_VENDOR:
      return (GLubyte*)"Number Nine";

   case GL_RENDERER:
      return (GLubyte *) i128GetRendererString( mmesa->i128Screen );

   default:
      return NULL;
   }
}

/* Initialize the driver's misc functions.
 */
void i128InitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString	= i128DDGetString;
}
