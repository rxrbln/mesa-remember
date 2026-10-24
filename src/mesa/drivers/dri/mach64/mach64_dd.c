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

#include "mach64_context.h"
#include "mach64_ioctl.h"
#include "mach64_dd.h"

#include "main/context.h"

#include "utils.h"

/* Chip family of the GT-Pro PCI IDs, see the kernel driver */
static const char *mach64ChipName( int chipset )
{
   switch ( chipset ) {
   case 0x4742: case 0x4744: case 0x4749: case 0x4750: case 0x4751:
      return "Mach64 [Rage Pro]";
   case 0x4c42: case 0x4c44: case 0x4c49: case 0x4c50: case 0x4c51:
      return "Mach64 [Rage LT Pro]";
   case 0x474c: case 0x474d: case 0x474e: case 0x474f: case 0x4752:
   case 0x4753:
      return "Mach64 [Rage XL]";
   case 0x4c4d: case 0x4c4e: case 0x4c52: case 0x4c53:
      return "Mach64 [Rage Mobility]";
   default:
      return "Mach64";
   }
}

const char *mach64GetRendererString( const mach64ScreenRec *screen )
{
   static char buffer[128];

   driGetRendererString( buffer, mach64ChipName( screen->chipset ), 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

/* Return various strings for glGetString().
 */
static const GLubyte *mach64DDGetString( struct gl_context *ctx, GLenum name )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   switch ( name ) {
   case GL_VENDOR:
      return (GLubyte*)"Gareth Hughes, Leif Delgass, José Fonseca";

   case GL_RENDERER:
      return (GLubyte *) mach64GetRendererString( mmesa->mach64Screen );

   default:
      return NULL;
   }
}

/* Initialize the driver's misc functions.
 */
void mach64InitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString	= mach64DDGetString;
}
