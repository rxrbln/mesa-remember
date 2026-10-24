/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _S3V_VB_H_
#define _S3V_VB_H_

#include "s3v_context.h"

GLboolean s3vSetVertexFormat( struct gl_context *ctx );
void s3vInitVB( struct gl_context *ctx );
void s3vFreeVB( struct gl_context *ctx );

#endif
