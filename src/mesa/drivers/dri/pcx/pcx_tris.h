/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef PCX_TRIS_H
#define PCX_TRIS_H

#include "main/mtypes.h"

void pcxInitTriFuncs(struct gl_context *ctx);
void pcxChooseRenderState(struct gl_context *ctx);
void pcxFallback(struct gl_context *ctx, GLuint bit, GLboolean mode);

struct dd_function_table;
struct pcx_context;
void pcxInitBitmapFuncs(struct dd_function_table *functions);
void pcxBitmapCacheFini(struct pcx_context *pmesa);
void pcx_scene_depth_start(struct pcx_context *pmesa);

#define FALLBACK(pmesa, bit, mode) pcxFallback(&(pmesa)->glCtx, bit, mode)

#endif
