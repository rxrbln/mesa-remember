/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_STATE_H__
#define __TRIDENT_STATE_H__

#include "trident_context.h"

extern void tridentDDInitState(tridentContextPtr tmesa);
extern void tridentDDInitStateFuncs(struct gl_context *ctx);
extern void tridentDDUpdateHWState(struct gl_context *ctx);
extern void tridentCalcViewport(struct gl_context *ctx);
extern void tridentUpdateDrawBuffer(struct gl_context *ctx);
extern void tridentEmitRenderTarget(tridentContextPtr tmesa);

#endif
