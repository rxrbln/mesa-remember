/**************************************************************************

Copyright 2003 Eric Anholt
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
ERIC ANHOLT BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *    Eric Anholt <anholt@FreeBSD.org>
 */

#ifndef __SIS_SCREEN_H
#define __SIS_SCREEN_H

#include <stdint.h>
#include "dri_util.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "sis_bo.h"

#define DRI_CONF_TEXTURE_DEPTH_FB       0
#define DRI_CONF_TEXTURE_DEPTH_32       1
#define DRI_CONF_TEXTURE_DEPTH_16       2
#define DRI_CONF_TEXTURE_DEPTH_FORCE_16 3
#define DRI_CONF_TEXTURE_DEPTH(def) \
   DRI_CONF_OPT_E(texture_depth, def, 0, 3, \
                  "Texture color depth", \
                  DRI_CONF_ENUM(0, "Prefer frame buffer color depth") \
                  DRI_CONF_ENUM(1, "Prefer 32 bits per texel") \
                  DRI_CONF_ENUM(2, "Prefer 16 bits per texel") \
                  DRI_CONF_ENUM(3, "Force 16 bits per texel"))

#define DRI_CONF_NO_RAST(def) \
   DRI_CONF_OPT_B(no_rast, def, "Disable 3D acceleration")

struct sis_context;

typedef struct {
   int chipset;			/* SIS_CHIP_* */
   uint64_t vram_size;
   uint64_t vram_avail;		/* of it left beside the display reservations */
   uint64_t agp_size;		/* AGP memory usable for textures */
   unsigned int vertex_max;	/* max vertex bytes of one vertex packet */

   __DRIscreen *driScreen;
   struct sis_bo_manager bom;

   /* Configuration cache with default values for all contexts */
   driOptionCache optionCache;
} sisScreenRec, *sisScreenPtr;

extern void sis_update_renderbuffers( __DRIcontext *context,
                                      __DRIdrawable *drawable );
extern void sisPrepareRender( struct sis_context *smesa );
extern const char *sisGetRendererString( const sisScreenRec *screen );

const __DRIextension **__driDriverGetExtensions_sis(void);

#endif
