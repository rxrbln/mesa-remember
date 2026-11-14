/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef PCX_TEX_H
#define PCX_TEX_H

#include "pcx_texfmt.h"

struct dd_function_table;
struct gl_context;
struct pcx_context;

void pcxInitTextureFuncs(struct dd_function_table *functions);

/*
 * Texture state of unit 0 into pmesa->st: false when texturing is off or
 * the texture can not be placed in local memory (drawn untextured)
 */
bool pcxUpdateTextureState(struct gl_context *ctx, enum pcx_texmod mod,
                           uint8_t ref, bool opaque);
/* Variants not referenced by the open scene, least recently used first */
bool pcxEvictTextures(struct pcx_context *pmesa, uint64_t bytes);
void pcxFreeTextures(struct pcx_context *pmesa);

struct pcx_screen;
/* Unreference the renamed local bos kept for reuse */
void pcxTexFreeListDrain(struct pcx_screen *screen);

#endif
