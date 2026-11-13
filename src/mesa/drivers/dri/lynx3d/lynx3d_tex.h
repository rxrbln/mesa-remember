/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef LYNX3D_TEX_H
#define LYNX3D_TEX_H

#include "lynx3d_context.h"

void lynx3dInitTextureFuncs(struct dd_function_table *functions);
void lynx3dUpdateTextureState(struct gl_context *ctx);
void lynx3d_grey_palette(uint32_t *pal);
bool lynx3dUploadTexImages(struct lynx3d_context *lmesa, struct lynx3d_tex_obj *t);

#endif
