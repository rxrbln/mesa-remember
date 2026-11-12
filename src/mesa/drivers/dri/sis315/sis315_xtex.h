/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_xtex.h
 * Polygon / line stipple and smooth points in hardware through the vendor
 * ICD's extra textures (sis315_xtexhw.h), the 330 class line pattern.
 */

#ifndef SIS315_XTEX_H
#define SIS315_XTEX_H

#include "sis315_context.h"

bool sis315XtexInit(struct sis315_context *smesa);
void sis315XtexDestroy(struct sis315_context *smesa);
/* After sis315UpdateHWState (hw_state: the frame enables were rebuilt) */
void sis315XtexValidate(struct gl_context *ctx, GLuint new_state, bool hw_state);
/* Point smooth needs the per primitive functions */
bool sis315XtexPointSmooth(struct gl_context *ctx);
/* Sets draw_tri / draw_line / draw_point when a hardware path is in use */
bool sis315XtexChooseRender(struct sis315_context *smesa, sis315_tri_func sw_tri,
                            sis315_line_func sw_line);
/* Extra coordinate sets in the vertex of the current state, 0 or 1 */
unsigned sis315XtexSets(const struct sis315_context *smesa);
struct sis315_bo *sis315XtexBo(const struct sis315_context *smesa);
/* Stage block of the extra texture, 0x8b38 (SIS315_UPLOAD_TEX) */
bool sis315XtexEmit(struct sis315_context *smesa);
void sis315XtexResetLineStipple(struct gl_context *ctx);
/* No extra texture in the frame state (glBitmap's own stage 0 quad) */
void sis315XtexNone(struct sis315_context *smesa);

#endif
