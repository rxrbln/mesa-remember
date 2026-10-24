/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"

#include "s3v_context.h"
#include "s3v_dd.h"
#include "utils.h"

const char *s3vGetRendererString( const s3vScreenPrivate *screen )
{
   static char buffer[128];
   const char *chip;

   switch (screen->chip) {
   case 0x5631: chip = "ViRGE"; break;
   case 0x883d: chip = "ViRGE/VX"; break;
   case 0x8a01: chip = "ViRGE/DX/GX"; break;
   case 0x8a10: chip = "ViRGE/GX2"; break;
   case 0x8c01: case 0x8c02: case 0x8c03: chip = "ViRGE/MX"; break;
   case 0x8904: chip = "Trio3D"; break;
   case 0x8a13: chip = "Trio3D/2X"; break;
   default: chip = "ViRGE"; break;
   }

   driGetRendererString( buffer, chip, 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

static const GLubyte *s3vDDGetString( struct gl_context *ctx, GLenum name )
{
   switch ( name ) {
   case GL_VENDOR:
      return (const GLubyte *) "Max Lingua (ladybug)";
   case GL_RENDERER:
      return (const GLubyte *) s3vGetRendererString( S3V_CONTEXT(ctx)->s3vScreen );
   default:
      return NULL;
   }
}

void s3vInitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString = s3vDDGetString;
}
