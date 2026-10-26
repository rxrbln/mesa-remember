/*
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
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file myst_dd.c
 * Renderer strings of the Mystique driver.
 */

#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"

#include "myst_context.h"
#include "myst_dd.h"

#include "utils.h"

const char *mystGetRendererString( const mystScreenPrivate *screen )
{
   static char buffer[128];
   const char *chip;

   switch (screen->chipset) {
   case MGA_CARD_TYPE_1064SG:
      chip = "Mystique";
      break;
   case MGA_CARD_TYPE_2164W:
   default:
      chip = "Millennium II";
      break;
   }

   driGetRendererString( buffer, chip, 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

static const GLubyte *mystDDGetString( struct gl_context *ctx, GLenum name )
{
   switch ( name ) {
   case GL_VENDOR:
      return (const GLubyte *) "Matrox";
   case GL_RENDERER:
      return (const GLubyte *) mystGetRendererString( MYST_CONTEXT(ctx)->mystScreen );
   default:
      return NULL;
   }
}

void mystInitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString = mystDDGetString;
}
