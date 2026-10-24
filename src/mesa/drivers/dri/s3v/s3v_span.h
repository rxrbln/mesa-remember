/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _S3V_SPAN_H_
#define _S3V_SPAN_H_

#include "s3v_context.h"

struct s3v_renderbuffer *s3v_create_renderbuffer( mesa_format format,
						  __DRIdrawable *driDrawPriv );
void s3vInitRenderbufferFuncs( struct dd_function_table *functions );
void s3vInitSpanFuncs( struct gl_context *ctx );

#endif
