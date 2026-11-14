/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef MYST_BITMAP_H
#define MYST_BITMAP_H

#include "main/dd.h"

/* MYST_DEBUG=swbitmap: glBitmap in swrast, for comparisons */
#define DEBUG_SW_BITMAP		0x10

void mystInitBitmapFuncs( struct dd_function_table *functions );

#endif
