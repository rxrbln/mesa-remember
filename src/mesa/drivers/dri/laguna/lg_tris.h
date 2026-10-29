/*
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _LG_TRIS_H
#define _LG_TRIS_H

#include "lg_context.h"

void lgInitTriFuncs( struct gl_context *ctx );
void lgChooseRenderState( struct gl_context *ctx );
void lgRasterPrimitive( struct gl_context *ctx, GLenum prim );

#endif
