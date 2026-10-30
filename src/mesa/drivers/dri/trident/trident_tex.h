/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_TEX_H__
#define __TRIDENT_TEX_H__

#include "main/mtypes.h"

/* larger textures address wrong on the 9750, the vendor caps them at 256 */
#define TRIDENT_MAX_TEX_LOG2	8

extern void tridentInitTextureFuncs(struct dd_function_table *functions);
extern GLuint tridentUpdateTextureState(struct gl_context *ctx);
extern GLboolean tridentUploadCurrentTexture(struct gl_context *ctx);

#endif
