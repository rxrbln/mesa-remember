/*
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _LG_VB_H_
#define _LG_VB_H_

#include "lg_context.h"

GLboolean lgSetVertexFormat( struct gl_context *ctx );
void lgInitVB( struct gl_context *ctx );
void lgFreeVB( struct gl_context *ctx );

#endif
