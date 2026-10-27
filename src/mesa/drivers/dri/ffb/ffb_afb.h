/*
 * Elite3D geometry engine
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef _FFB_AFB_H
#define _FFB_AFB_H

#include "main/mtypes.h"
#include "tnl/t_pipeline.h"

#define AFB_DIRTY_FIXED		0x01
#define AFB_DIRTY_XFORM		0x02
#define AFB_DIRTY_PROJECTION	0x04
#define AFB_DIRTY_VIEWPORT	0x08
#define AFB_DIRTY_LIGHT		0x10
#define AFB_DIRTY_POLYGON	0x20
#define AFB_DIRTY_POINT		0x40
#define AFB_DIRTY_CLIP		0x80
#define AFB_DIRTY_ALL		0xff

extern const struct tnl_pipeline_stage _ffb_afb_tcl_stage;

void ffbAfbInit(struct gl_context *ctx);
void ffbAfbUpdateState(struct gl_context *ctx, GLbitfield newstate);
GLboolean ffbAfbTextureOk(struct gl_context *ctx);
GLboolean ffbAfbTextureVBOk(struct gl_context *ctx);
void ffbAfbInitTextureFuncs(struct dd_function_table *functions);
struct afb_tile_caches;
void ffbAfbFreeTileCaches(struct afb_tile_caches *m);
struct ffb_context_t;
void ffbAfbFlushPending(struct ffb_context_t *fmesa);
void ffbAfbFini(struct ffb_context_t *fmesa);

#endif
