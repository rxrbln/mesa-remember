/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef MYST_FOG_H
#define MYST_FOG_H

#include "swrast/swrast.h"
#include "tnl/t_pipeline.h"
#include "myst_context.h"

/* Fog colors darker than this many LSB per channel of the drawable */
#define MYST_FOG_SCALE_LSB	2.0f

#define DRI_CONF_FOG_VERTEX_SCALE(def) \
   DRI_CONF_OPT_B(fog_vertex_scale, def, \
                  "Fog of textured primitives as vertex color factor, fog colors up to 2 LSB dropped (approximate, fast)")

extern const struct tnl_pipeline_stage *myst_pipeline[];

GLboolean mystUpdateFog( struct gl_context *ctx );
void mystFogClearCoord( const struct gl_context *ctx, SWvertex *v, int n );

#endif
