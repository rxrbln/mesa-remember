/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef SIS315_PIXEL_H
#define SIS315_PIXEL_H

#include "sis315_context.h"

void sis315InitPixelFuncs(struct dd_function_table *functions);
void sis315PixelBounds(struct sis315_context *smesa, int x, int y,
                       int width, int height, bool zs);

#endif
