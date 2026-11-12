/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef SIS315_SPAN_H
#define SIS315_SPAN_H

#include "sis315_context.h"

void sis315DDInitSpanFuncs(struct gl_context *ctx);
void sis315InitRenderbufferFuncs(struct dd_function_table *functions);
struct sis315_renderbuffer *
sis315_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv);

/* Pixels (GL coordinates) and depth / stencil use of the next swrast call */
void sis315SpanAddBounds(struct sis315_context *smesa, int x, int y, int w,
                         int h, bool zs);
void sis315SpanClearBounds(struct sis315_context *smesa);

#endif
