/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef SIS315_TRIS_H
#define SIS315_TRIS_H

#include "util/u_endian.h"
#include "sis315_context.h"

void sis315InitTriFuncs(struct gl_context *ctx);
void sis315ChooseRenderState(struct gl_context *ctx);

/* Byte positions of the colour channels in a vertex colour dword */
#if UTIL_ARCH_LITTLE_ENDIAN
#define SIS315_B 0
#define SIS315_G 1
#define SIS315_R 2
#define SIS315_A 3
#else
#define SIS315_B 3
#define SIS315_G 2
#define SIS315_R 1
#define SIS315_A 0
#endif

#endif
