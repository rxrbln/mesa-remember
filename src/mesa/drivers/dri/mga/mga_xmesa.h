/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#ifndef _MGA_INIT_H_
#define _MGA_INIT_H_

#include "dri_util.h"
#include "drm-uapi/mga_drm.h"
#include "main/mtypes.h"
#include "mgaregs.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "mga_bo.h"

#define DRI_CONF_COLOR_REDUCTION_ROUND 0
#define DRI_CONF_COLOR_REDUCTION_DITHER 1
#define DRI_CONF_COLOR_REDUCTION(def) \
   DRI_CONF_OPT_E(color_reduction, def, 0, 1, \
                  "Initial color reduction method", \
                  DRI_CONF_ENUM(0, "Round colors") \
                  DRI_CONF_ENUM(1, "Dither colors"))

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

typedef struct mga_screen_private_s {
   /**
    * Chipset "family" of this card, one of \c MGA_CARD_TYPE_*.
    */
   int chipset;

   uint64_t vram_size;
   uint64_t vram_avail;		/**< of it left beside the scanout reservation */
   uint64_t agp_size;		/**< AGP memory usable for textures */
   unsigned int vertex_max;	/**< max bytes of one vertex packet */
   bool vertex_bo;		/**< MGA_PKT_VERTEX_BO from mapped buffers */
   unsigned vertex_bo_size;	/**< vertex buffer object size that last succeeded */
   unsigned vertex_indexed;	/**< MGA_PKT_VERTEX_INDEXED vertex stride, 0: none */
   unsigned int aperture_swap;	/**< byte swap unit of CPU VRAM accesses */
   GLboolean sgram;

   __DRIscreen *sPriv;
   struct mga_bo_manager bom;

   /** Configuration cache with default values for all contexts */
   driOptionCache optionCache;
} mgaScreenPrivate;

#include "mgacontext.h"

extern void mgaEmitHwStateLocked( mgaContextPtr mmesa );
extern void mga_update_renderbuffers( __DRIcontext *context,
                                      __DRIdrawable *drawable );
extern void mgaPrepareRender( mgaContextPtr mmesa );

const __DRIextension **__driDriverGetExtensions_mga(void);

#endif
