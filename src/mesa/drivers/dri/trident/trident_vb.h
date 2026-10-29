/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_VB_H__
#define __TRIDENT_VB_H__

#include "main/mtypes.h"
#include "trident_context.h"

extern GLboolean tridentSetVertexFormat(struct gl_context *ctx);
extern void tridentChooseVertexState(struct gl_context *ctx);
extern void tridentInitVB(struct gl_context *ctx);
extern void tridentFreeVB(struct gl_context *ctx);

#endif
