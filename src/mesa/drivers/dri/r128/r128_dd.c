/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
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
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Kevin E. Martin <martin@valinux.com>
 *
 */

#include <string.h>

#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_dd.h"

#include "main/context.h"

#include "utils.h"

static const char *r128ChipName( const r128ScreenRec *screen )
{
   switch ( screen->family ) {
   case R128_FAMILY_R128_PRO:
      return "Rage 128 Pro";
   case R128_FAMILY_R128_MOBILITY:
      return "Rage 128 Mobility";
   default:
      return "Rage 128";
   }
}

const char *r128GetRendererString( const r128ScreenRec *screen )
{
   static char buffer[128];

   driGetRendererString( buffer, r128ChipName( screen ),
			 screen->is_agp ? 1 : 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

/* Return various strings for glGetString().
 */
static const GLubyte *r128GetString( struct gl_context *ctx, GLenum name )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   switch ( name ) {
   case GL_VENDOR:
      return (GLubyte *)"VA Linux Systems, Inc.";

   case GL_RENDERER:
      return (GLubyte *) r128GetRendererString( rmesa->r128Screen );

   default:
      return NULL;
   }
}


/* Initialize the driver's misc functions.
 */
void r128InitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString		= r128GetString;
}
