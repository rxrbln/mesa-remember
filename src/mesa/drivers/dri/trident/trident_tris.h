/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_TRIS_H__
#define __TRIDENT_TRIS_H__

#include "main/mtypes.h"

extern void tridentInitTriFuncs(struct gl_context *ctx);
extern void tridentRasterPrimitive(struct gl_context *ctx, GLenum rprim);
extern void tridentRenderPrimitive(struct gl_context *ctx, GLenum prim);

#endif
