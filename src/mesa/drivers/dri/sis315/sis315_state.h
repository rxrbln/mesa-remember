/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef SIS315_STATE_H
#define SIS315_STATE_H

#include "sis315_context.h"

void sis315DDInitState(struct sis315_context *smesa);
void sis315DDInitStateFuncs(struct gl_context *ctx);
void sis315UpdateDrawBuffer(struct gl_context *ctx);
void sis315ValidateState(struct gl_context *ctx);
bool sis315SetupTargets(struct sis315_context *smesa, struct sis315_frame *f);
bool sis315EmitState(struct sis315_context *smesa, unsigned ndw);
void sis315Fallback(struct gl_context *ctx, GLuint bit, GLboolean mode);

#define FALLBACK(smesa, bit, mode) sis315Fallback(&(smesa)->glCtx, bit, mode)

#endif
