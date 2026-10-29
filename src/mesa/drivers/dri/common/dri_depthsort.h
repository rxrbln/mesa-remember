/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */
/**
 * \file dri_depthsort.h
 * Back to front order of depth tested primitives (§14K.5): the engine has
 * no depth buffer, the painter's order replaces it.  Mesa independent.
 */

#ifndef DRI_DEPTHSORT_H
#define DRI_DEPTHSORT_H

#include <stdbool.h>
#include <stdint.h>

struct dri_depthsort_item {
   float x[4], y[4], z[4];	/* target coordinates and window depth */
   unsigned n;			/* 1 point, 2 line, 3 or 4 convex polygon */
};

#define DRI_DEPTHSORT_GREATER	0x1	/* GREATER/GEQUAL: larger z is nearer */
#define DRI_DEPTHSORT_STRICT	0x2	/* LESS/GREATER: equal depth keeps the earlier */

/*
 * Writes the drawing order of the n items; false if it is not resolved.
 * Items with non-finite coordinates leave the submission order.
 */
bool dri_depthsort(const struct dri_depthsort_item *it, unsigned n,
                   unsigned flags, uint32_t *order);

#endif
