/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_TEX_H__
#define __TRIDENT_TEX_H__

#include "main/mtypes.h"

extern void tridentInitTextureFuncs(struct dd_function_table *functions);
extern GLboolean trident_update_texture(struct gl_context *ctx, GLuint unit);

#endif
