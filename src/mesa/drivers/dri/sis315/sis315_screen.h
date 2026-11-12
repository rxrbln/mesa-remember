/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef SIS315_SCREEN_H
#define SIS315_SCREEN_H

#include <stdint.h>
#include "dri_util.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "sis315_bo.h"
#include "sis315_hw.h"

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

/* DXT block row layout of the DDraw HAL (STATIC), not tested on the board */
#define DRI_CONF_SIS315_DXT(def) \
   DRI_CONF_OPT_B(sis315_dxt, def, "S3TC textures in hardware (untested)")

/* 3D-NOTES "Coarse Z", ICD mode 1; Z24S8 fills: stencil << 24 | E7 M17 */
#define DRI_CONF_SIS315_COARSEZ(def) \
   DRI_CONF_OPT_B(sis315_coarsez, def, "Coarse Z (hierarchical Z) on the 315 class: no gain measured, Quake 3 slower")
#define DRI_CONF_SIS315_ZFILL(def) \
   DRI_CONF_OPT_B(sis315_zfill, def, "Z24S8 clears by 2D fills while the stencil is uniform (untested)")

/* 3D-NOTES "Vertex buffer and indexed buffer mode" */
#define DRI_CONF_SIS315_VBUF(def) \
   DRI_CONF_OPT_I(sis315_vbuf, def, 0, 2, \
                  "Indexed draws from a video memory vertex buffer: 0 off, 1 on, 2 also the vertex cache bit (untested)")

#define DRI_CONF_SIS315_STRIPS(def) \
   DRI_CONF_OPT_I(sis315_strips, def, 0, 2, \
                  "Native strips / fans: 0 lists only, 1 on, 2 also flat shaded ones with the last vertex assumed (untested)")

/* TILING-NOTES: D3D HAL Morton textures (8a84 bit 21), Z swizzle 8x4 blocks */
#define DRI_CONF_SIS315_TEXSWIZZLE(def) \
   DRI_CONF_OPT_I(sis315_texswizzle, def, 0, 2, \
                  "Morton texture layout on the 315 class: 0 linear, 1 with two stages as the D3D HAL, 2 every power of two texture (untested)")
#define DRI_CONF_SIS315_ZSWIZZLE(def) \
   DRI_CONF_OPT_I(sis315_zswizzle, def, 0, 2, \
                  "Board probe only, CPU depth access sees the raw layout: 1 Z swizzle, 2 also ZSwizzleMode")

/* 3D-NOTES "Stipples and smooth points": the ICD's mask textures, 330 0x8b38 */
#define DRI_CONF_SIS315_STIPPLE(def) \
   DRI_CONF_OPT_I(sis315_stipple, def, 0, 2, \
                  "Polygon / line stipple: 0 swrast, 1 hardware, 2 hardware, swrast for textured primitives with differing w")
#define DRI_CONF_SIS315_LINE_PATTERN(def) \
   DRI_CONF_OPT_I(sis315_line_pattern, def, 0, 2, \
                  "Thin stippled lines by the 0x8b38 line pattern: 0 never, 1 330 class like the ICD, 2 also the 315 class (D3D HAL only, untested)")
#define DRI_CONF_SIS315_POINT_SMOOTH(def) \
   DRI_CONF_OPT_B(sis315_point_smooth, def, \
                  "Smooth points larger than 1 through the ICD's alpha disc texture")

struct sis315_context;

struct sis315_screen {
   __DRIscreen *driScreen;
   struct sis315_bo_manager bom;
   const struct sis315_chip *chip;
   uint32_t pci_id;
   uint32_t host_id;
   bool tested;
   uint64_t vram_size;
   uint64_t vram_avail;
   uint32_t max_submit;		/* bytes */
   bool coarse_z;		/* chip and kernel */
   bool vbuf;			/* kernel accepts the indexed buffer mode */

   driOptionCache optionCache;
};

void sis315_update_renderbuffers(__DRIcontext *context,
                                 __DRIdrawable *drawable);
void sis315PrepareRender(struct sis315_context *smesa);
const char *sis315GetRendererString(const struct sis315_screen *screen);

const __DRIextension **__driDriverGetExtensions_sis315(void);

#endif
