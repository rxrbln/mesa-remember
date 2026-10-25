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
#include <string.h>

#include "main/mtypes.h"

#include "savagedd.h"
#include "savagecontext.h"

#include "utils.h"


/***************************************
 * Mesa's Driver Functions
 ***************************************/

const char *savageGetRendererString( const savageScreenPrivate *screen )
{
   static const char *const cardNames[] = {
       "Unknown",
       "Savage3D",
       "Savage/MX/IX",
       "Savage4",
       "ProSavage",
       "Twister",
       "ProSavageDDR",
       "SuperSavage",
   };
   static char buffer[128];
   unsigned family = screen->family;

   if (family >= ARRAY_SIZE(cardNames))
      family = 0; /* should not happen */

   driGetRendererString( buffer, cardNames[family], 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

static const GLubyte *savageDDGetString( struct gl_context *ctx, GLenum name )
{
   switch (name) {
   case GL_VENDOR:
      return (const GLubyte *)"S3 Graphics Inc.";
   case GL_RENDERER:
      return (const GLubyte *)
	 savageGetRendererString( SAVAGE_CONTEXT(ctx)->savageScreen );
   default:
      return 0;
   }
}


void savageDDInitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString = savageDDGetString;
}
