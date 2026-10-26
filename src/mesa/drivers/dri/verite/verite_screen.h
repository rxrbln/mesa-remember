/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#ifndef __VERITE_SCREEN_H__
#define __VERITE_SCREEN_H__

#include <stdint.h>
#include "util/xmlconfig.h"
#include "verite_bo.h"
#include "verite_swap.h"

typedef struct verite_screen {
   int chipset;			/* PCI device ID */
   int revision;
   uint64_t vram_size;
   uint64_t vram_avail;		/* of it left beside pinned buffers */
   unsigned int max_submit;	/* bytes of one command stream */
   unsigned int aperture_swap;	/* MemEndian mode of CPU VRAM accesses */

   /* Native host arrays of 1, 2 and 4 byte elements to the CPU view of
    * video memory (upload) and back (download), see verite_swap.h
    */
   struct verite_perm perm_upload[3];
   struct verite_perm perm_download[3];

   __DRIscreen *driScreen;
   struct verite_bo_manager bom;

   driOptionCache optionCache;
} veriteScreenRec, *veriteScreenPtr;

const char *veriteGetRendererString( const veriteScreenRec *screen );
void verite_update_renderbuffers( __DRIcontext *context,
                                  __DRIdrawable *drawable );
void veritePrepareRender( veriteContextPtr vmesa );

static inline const struct verite_perm *
verite_perm_up( const veriteScreenRec *screen, unsigned cpp )
{
   return &screen->perm_upload[cpp == 4 ? 2 : cpp - 1];
}

static inline const struct verite_perm *
verite_perm_down( const veriteScreenRec *screen, unsigned cpp )
{
   return &screen->perm_download[cpp == 4 ? 2 : cpp - 1];
}

const __DRIextension **__driDriverGetExtensions_verite(void);

#endif /* __VERITE_SCREEN_H__ */
