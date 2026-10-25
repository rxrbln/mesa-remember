/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *    Sung-Ching Lin <sclin@sis.com.tw>
 *    Eric Anholt <anholt@FreeBSD.org>
 *
 */

#include <stdio.h>
#include <string.h>

#include "sis_context.h"
#include "sis_dd.h"

#include "utils.h"

const char *
sisGetRendererString( const sisScreenRec *screen )
{
   static char buffer[128];

   driGetRendererString( buffer,
			 screen->chipset == SIS_CHIP_300 ? "SiS 300" :
			 screen->chipset == SIS_CHIP_540 ? "SiS 540" :
			 screen->chipset == SIS_CHIP_6326 ? "SiS 6326" :
			 "SiS 630", 0 );
   strcat( buffer, screen->agp_size ? " AGP DRI2" : " DRI2" );
   return buffer;
}

/* Return various strings for glGetString().
 */
static const GLubyte *
sisGetString( struct gl_context *ctx, GLenum name )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   switch ( name )
   {
   case GL_VENDOR:
      return (GLubyte *)"Eric Anholt";

   case GL_RENDERER:
      return (GLubyte *)sisGetRendererString( smesa->sisScreen );

   default:
      return NULL;
   }
}

/* Initialize the driver's misc functions.
 */
void
sisInitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString     = sisGetString;
}
