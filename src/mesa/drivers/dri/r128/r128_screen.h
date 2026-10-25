/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Kevin E. Martin <martin@valinux.com>
 *
 */

#ifndef __R128_SCREEN_H__
#define __R128_SCREEN_H__

#include <stdint.h>
#include "util/xmlconfig.h"
#include "r128_bo.h"

typedef struct r128_screen {
   int chipset;			/* PCI device ID */
   int family;			/* R128_FAMILY_* */
   uint64_t vram_size;
   uint64_t vram_avail;		/* of it left beside the scanout reservation */
   uint64_t gart_size;		/* bus master memory usable for textures */
   unsigned int vertex_max;	/* max vertex data bytes of one vertex packet */
   unsigned int aperture_swap;	/* byte swap unit of CPU VRAM accesses */
   int is_agp;
   int fog_table;		/* kernel loads table fog */
   int indexed;			/* vertex buffer and index packets */
   uint64_t vertex_bo;		/* GART bytes for vertex buffer objects */
   int depth_tile;		/* kernel tiles R128_GEM_TILED depth buffers */

   __DRIscreen *driScreen;
   struct r128_bo_manager bom;

   driOptionCache optionCache;
} r128ScreenRec, *r128ScreenPtr;

const char *r128GetRendererString( const r128ScreenRec *screen );
void r128_update_renderbuffers( __DRIcontext *context,
                                __DRIdrawable *drawable );
void r128PrepareRender( r128ContextPtr rmesa );

const __DRIextension **__driDriverGetExtensions_r128(void);

#endif /* __R128_SCREEN_H__ */
