/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#ifndef __MACH64_SCREEN_H__
#define __MACH64_SCREEN_H__

#include <stdint.h>
#include "util/xmlconfig.h"
#include "mach64_bo.h"

typedef struct mach64_screen {
   int chipset;			/* PCI device ID */
   uint64_t vram_size;
   uint64_t vram_avail;		/* of it left beside the scanout reservation */
   uint64_t agp_size;		/* AGP memory usable for textures */
   unsigned int vertex_max;	/* max bytes of one vertex packet */
   unsigned int aperture_swap;	/* byte swap unit of CPU VRAM accesses */
   unsigned int tex_levels;	/* mipmap levels the kernel takes, 0 without */

   __DRIscreen *driScreen;
   struct mach64_bo_manager bom;

   driOptionCache optionCache;
} mach64ScreenRec, *mach64ScreenPtr;

const char *mach64GetRendererString( const mach64ScreenRec *screen );
void mach64_update_renderbuffers( __DRIcontext *context,
                                  __DRIdrawable *drawable );
void mach64PrepareRender( mach64ContextPtr mmesa );

const __DRIextension **__driDriverGetExtensions_mach64(void);

#endif /* __MACH64_SCREEN_H__ */
