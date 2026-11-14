/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef PCX_SPAN_H
#define PCX_SPAN_H

#include "pcx_context.h"

struct pcx_renderbuffer *pcx_create_renderbuffer(mesa_format format,
                                                 __DRIdrawable *driDrawPriv);
void pcxInitRenderbufferFuncs(struct dd_function_table *functions);
void pcxDDInitSpanFuncs(struct gl_context *ctx);
void pcx_soft_depth_resolve(struct gl_context *ctx, struct gl_framebuffer *fb);
void pcx_dump_frame(struct pcx_context *pmesa, struct pcx_renderbuffer *prb);

#endif
