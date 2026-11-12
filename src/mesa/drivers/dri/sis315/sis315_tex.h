/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef SIS315_TEX_H
#define SIS315_TEX_H

#include "sis315_context.h"

void sis315InitTextureFuncs(struct dd_function_table *functions);
void sis315UpdateTextureState(struct gl_context *ctx);
void sis315DestroyTexObj(struct sis315_context *smesa, struct sis315_tex_obj *t);
bool sis315UploadTexImages(struct sis315_context *smesa, struct sis315_tex_obj *t);

#endif
