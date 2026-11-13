/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef LYNX3D_STATE_H
#define LYNX3D_STATE_H

#include "lynx3d_context.h"

void lynx3dDDInitState(struct lynx3d_context *lmesa);
void lynx3dDDInitStateFuncs(struct gl_context *ctx);
void lynx3dUpdateDrawBuffer(struct gl_context *ctx);
void lynx3dValidateState(struct gl_context *ctx);
bool lynx3dEmitState(struct lynx3d_context *lmesa);
void lynx3dFallback(struct gl_context *ctx, GLuint bit, GLboolean mode);

#define FALLBACK(lmesa, bit, mode) lynx3dFallback(&(lmesa)->glCtx, bit, mode)

#endif
