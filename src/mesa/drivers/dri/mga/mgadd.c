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


#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"

#include "mgacontext.h"
#include "mgadd.h"
#include "mga_xmesa.h"
#include "utils.h"

/***************************************
 * Mesa's Driver Functions
 ***************************************/


const char *mgaGetRendererString( const mgaScreenPrivate *screen )
{
   static char buffer[128];

   driGetRendererString( buffer,
			 screen->chipset == MGA_CARD_TYPE_G550 ? "G550" :
			 screen->chipset == MGA_CARD_TYPE_G400 ? "G400" :
			 screen->chipset == MGA_CARD_TYPE_G200 ? "G200" : "MGA",
			 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

static const GLubyte *mgaGetString( struct gl_context *ctx, GLenum name )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );

   switch ( name ) {
   case GL_VENDOR:
      return (GLubyte *) "VA Linux Systems Inc.";

   case GL_RENDERER:
      return (GLubyte *) mgaGetRendererString( mmesa->mgaScreen );

   default:
      return NULL;
   }
}


void mgaInitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString = mgaGetString;
}
