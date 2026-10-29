/*
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _LG_SPAN_H_
#define _LG_SPAN_H_

#include "lg_context.h"

struct lg_renderbuffer *lg_create_renderbuffer( mesa_format format,
						  __DRIdrawable *driDrawPriv );
void lgInitRenderbufferFuncs( struct dd_function_table *functions );
void lgInitSpanFuncs( struct gl_context *ctx );

#endif
