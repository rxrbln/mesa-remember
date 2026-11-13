/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef PCX_STATE_H
#define PCX_STATE_H

#include "pcx_context.h"

void pcxDDInitState(struct pcx_context *pmesa);
void pcxDDInitStateFuncs(struct gl_context *ctx);
void pcxUpdateDrawBuffer(struct gl_context *ctx);
void pcxValidateState(struct gl_context *ctx);

#endif
