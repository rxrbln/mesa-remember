/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef LYNX3D_SPAN_H
#define LYNX3D_SPAN_H

#include "lynx3d_context.h"

void lynx3dDDInitSpanFuncs(struct gl_context *ctx);
void lynx3dInitRenderbufferFuncs(struct dd_function_table *functions);
struct lynx3d_renderbuffer *
lynx3d_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv);

#endif
