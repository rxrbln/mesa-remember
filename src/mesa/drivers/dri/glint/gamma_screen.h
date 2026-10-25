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
 * \file gamma_screen.h
 * Screen private data of the GLINT driver.
 */

#ifndef _GAMMA_SCREEN_H_
#define _GAMMA_SCREEN_H_

#include <stdint.h>
#include "dri_util.h"
#include "util/list.h"
#include "util/simple_mtx.h"
#include "util/xmlconfig.h"
#include "gamma_bo.h"

typedef struct gamma_screen {
   __DRIscreen *driScreen;
   struct gamma_bo_manager bom;

   unsigned rasterizers;	/* GLINT MX chips behind the Gamma */
   uint64_t fb_size;		/* bytes of the FB aperture */
   uint64_t fb_avail;		/* of it left beside the scanout reservation */
   uint64_t lb_size;		/* bytes of LB per rasterizer, 0 if unknown */
   unsigned fb_stride;		/* two rasterizers: aperture bytes per row */
   unsigned fb_pitch;		/* two rasterizers: engine bytes per row */
   unsigned max_cmd;		/* data dwords of one GLINT command */
   bool agp;

   /* Textures holding an LB buffer, least recently used first */
   simple_mtx_t tex_lock;
   struct list_head tex_lru;

   driOptionCache optionCache;
} gammaScreenRec, *gammaScreenPtr;

gammaScreenPtr gammaCreateScreen(__DRIscreen *sPriv);
void gammaDestroyScreen(__DRIscreen *sPriv);
int gammaGetParam(int fd, uint32_t param, uint64_t *value);

#endif
