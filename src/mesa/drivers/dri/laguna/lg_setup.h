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
 * \file lg_setup.h
 * CL-GD5465 primitive setup: the packet words the Cirrus D3D HAL computes
 * on the CPU, free of Mesa types so it can be checked against the traced
 * vendor code (tools/laguna/setup-cmp.py).
 */

#ifndef LG_SETUP_H
#define LG_SETUP_H

#include <stdint.h>

/* Hardware screen coordinates: y down, pixel centers on integers */
struct lg_vtx {
   float x, y, z, rhw;
   uint8_t r, g, b, a;		/* diffuse */
   uint8_t sr, sg, sb, sa;	/* specular, sa = fog factor */
   float u, v;			/* normalized texture coordinates */
};

/* LAGUNA_PRIM_* bits of the header plus the setup modes */
struct lg_setup {
   uint32_t flags;		/* header flags, see laguna_drm.h */
   float tex_w, tex_h;		/* texels covered by u, v = 1 */
};

/* Words of the largest triangle: header and 11 + 6 + 3 + 12 + 3 + 10 */
#define LG_TRI_MAX_DWORDS	46
/* Line: header and 8 + 3 + 2 + 6 + 3 + 10, point: header and 5 + 1 + 2 + 3 + 10 */
#define LG_LINE_MAX_DWORDS	33
#define LG_POINT_MAX_DWORDS	22

/**
 * Setup words of one triangle including the header, 0 when it covers no
 * scan line.
 */
unsigned lg_setup_triangle(const struct lg_setup *s, const struct lg_vtx *va,
                           const struct lg_vtx *vb, const struct lg_vtx *vc,
                           uint32_t *out);

/**
 * Setup words of one line from va to vb including the header, 0 for a zero
 * length; flat shading takes the colours of vb.
 */
unsigned lg_setup_line(const struct lg_setup *s, const struct lg_vtx *va,
                       const struct lg_vtx *vb, uint32_t *out);

/** Setup words of a one pixel point including the header */
unsigned lg_setup_point(const struct lg_setup *s, const struct lg_vtx *v,
                        uint32_t *out);

/**
 * The kernel's bounds checks of primitive packets (laguna_submit.c
 * lg_check_tri, lg_check_line, lg_check_point): rows below height, pixels
 * 0..maxx.
 */
int lg_setup_check(const uint32_t *pkt, unsigned height, int maxx);
int lg_setup_check_line(const uint32_t *pkt, unsigned height, int maxx);
int lg_setup_check_point(const uint32_t *pkt, unsigned height, int maxx);

#endif
