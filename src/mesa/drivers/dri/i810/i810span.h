/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _I810_SPAN_H
#define _I810_SPAN_H

#include "i810context.h"

extern void i810InitSpanFuncs( struct gl_context *ctx );
extern void i810InitRenderbufferFuncs( struct dd_function_table *functions );
extern struct i810_renderbuffer *
i810_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv );

#endif
