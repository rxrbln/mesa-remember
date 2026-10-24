/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _S3V_TRIS_H
#define _S3V_TRIS_H

#include "s3v_context.h"

void s3vInitTriFuncs( struct gl_context *ctx );
void s3vChooseRenderState( struct gl_context *ctx );
void s3vRasterPrimitive( struct gl_context *ctx, GLenum prim );

#endif
