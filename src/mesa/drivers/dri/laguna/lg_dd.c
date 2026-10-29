/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Driver strings of the CL-GD5465 DRI2 driver, after the s3v driver by
 * Max Lingua <sunmax@libero.it>.
 */

#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"

#include "lg_context.h"
#include "lg_dd.h"
#include "utils.h"

const char *lgGetRendererString( const lgScreenPrivate *screen )
{
   static char buffer[128];
   const char *chip;

   switch (screen->chip) {
   case 0x00d6: chip = "CL-GD5465"; break;
   default: chip = "CL-GD546x"; break;
   }

   driGetRendererString( buffer, chip, 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}

static const GLubyte *lgDDGetString( struct gl_context *ctx, GLenum name )
{
   switch ( name ) {
   case GL_VENDOR:
      return (const GLubyte *) "Cirrus Logic";
   case GL_RENDERER:
      return (const GLubyte *) lgGetRendererString( LG_CONTEXT(ctx)->lgScreen );
   default:
      return NULL;
   }
}

void lgInitDriverFuncs( struct dd_function_table *functions )
{
   functions->GetString = lgDDGetString;
}
