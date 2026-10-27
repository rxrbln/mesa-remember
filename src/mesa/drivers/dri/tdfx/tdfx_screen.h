/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *
 */

#ifndef __TDFX_SCREEN_H__
#define __TDFX_SCREEN_H__

#include <stdint.h>
#include "dri_util.h"
#include "util/xmlconfig.h"
#include "drm-uapi/tdfx_drm.h"
#include "tdfx_bo.h"
#include "util/list.h"
#include "util/simple_mtx.h"

typedef struct {
   unsigned chip;		/* TDFX_CHIP_* */
   unsigned device_id;
   unsigned num_tmus;
   unsigned num_chips;		/* only the first one is driven */
   unsigned swizzle;		/* TDFX_SWIZZLE_* of CPU video memory access */
   uint64_t vram_size;
   uint64_t vram_avail;		/* of it left beside pinned buffers */
   unsigned max_submit;		/* bytes of one command stream */
   uint32_t aux_domain;		/* GEM flags of depth and alpha buffers */
   uint32_t buf_domain;		/* GEM flags of small engine buffers */
   uint64_t tmu_size[2];	/* Voodoo2: texture memory of each TMU */
   GLboolean partial_texload;	/* DRM 2.2: TDFX_PKT_TEXLOAD from a row */

   /* Voodoo2: textures resident in each TMU, least recently used first */
   simple_mtx_t tex_lock;
   struct list_head tex_lru[2];

   __DRIscreen *driScrnPriv;
   struct tdfx_bo_manager bom;

   /* Configuration cache with default values for all contexts */
   driOptionCache optionCache;
} tdfxScreenPrivate;

int tdfxGetParam( int fd, uint32_t param, uint64_t *value );
const __DRIextension **__driDriverGetExtensions_tdfx(void);

#endif
