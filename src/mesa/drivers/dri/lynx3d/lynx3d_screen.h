/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef LYNX3D_SCREEN_H
#define LYNX3D_SCREEN_H

#include <stdint.h>
#include "dri_util.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "lynx3d_bo.h"
#include "lynx3d_reg.h"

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

/* Caps3D bits 22 / 18 (vendor default off, DXT1 and CI8 verified by the owner), 0720 only */
#define DRI_CONF_LYNX3D_DXT(def) \
   DRI_CONF_OPT_B(lynx3d_dxt, def, "S3TC textures in hardware (Lynx3DM / 3DM+)")
#define DRI_CONF_LYNX3D_CI8(def) \
   DRI_CONF_OPT_B(lynx3d_ci8, def, "Luminance textures as CI8 with a grey palette (Lynx3DM / 3DM+)")

/* D3D-NOTES "Z clear": NT driver zero cycle clear (CMD2 bit 29, 0720) and 2D fill */
#define DRI_CONF_LYNX3D_ZCLEAR(def) \
   DRI_CONF_OPT_I(lynx3d_zclear, def, 0, 2, \
                  "Depth clears: 0 chip default (0720 zero cycle clear and 2D fill), 1 2D fill only, 2 zero cycle clear only (0720)")

/* The vendor registry value: replaces the kernel's quirk word, -1 keeps it */
#define DRI_CONF_LYNX3D_CAPS3D(def) \
   DRI_CONF_OPT_I(lynx3d_caps3d, def, -1, 0x7fffffff, \
                  "Caps3D quirk word override (D3D-NOTES Default Caps3D), -1 the kernel's")

/* Hardware features, the board probe of each in DRIVER-NOTES "Mesa driver" */
#define DRI_CONF_LYNX3D_HWLINES(def) \
   DRI_CONF_OPT_B(lynx3d_hwlines, def, "One pixel lines by the line draw commands")
#define DRI_CONF_LYNX3D_HWPOINTS(def) \
   DRI_CONF_OPT_B(lynx3d_hwpoints, def, "One pixel points by the point draw command")
#define DRI_CONF_LYNX3D_LOD_BIAS(def) \
   DRI_CONF_OPT_B(lynx3d_lod_bias, def, "Texture LOD bias in CMD2 (Lynx3DM / 3DM+, encoding inferred)")
#define DRI_CONF_LYNX3D_TABLE_FOG(def) \
   DRI_CONF_OPT_B(lynx3d_table_fog, def, "Fog by the Z indexed global fog table (vertex fog without)")
#define DRI_CONF_LYNX3D_AA(def) \
   DRI_CONF_OPT_B(lynx3d_aa, def, "Smooth lines and polygons by the antialiased draw commands (untested)")
#define DRI_CONF_LYNX3D_HWCLIP(def) \
   DRI_CONF_OPT_B(lynx3d_hwclip, def, "Scissor by the 3D clip registers DPRAC / DPRB0 (untested)")
#define DRI_CONF_LYNX3D_TEX2(def) \
   DRI_CONF_OPT_B(lynx3d_tex2, def, "Second texture unit where the kernel accepts it (untested)")
#define DRI_CONF_LYNX3D_FB8888(def) \
   DRI_CONF_OPT_B(lynx3d_fb8888, def, "32 bpp render targets with Z16 (untested, the vendor renders 16 bpp only)")

#define DRI_CONF_LYNX3D_UPLOAD(def) \
   DRI_CONF_OPT_I(lynx3d_upload, def, 0, 2, \
                  "Texture uploads by UPLOAD packets from staging bos: 0 off (CPU writes VRAM), 1 on, 2 with the kernel's upload DMA")

#define DRI_CONF_LYNX3D_STRIPS(def) \
   DRI_CONF_OPT_B(lynx3d_strips, def, "Strips and fans by one vertex per triangle (vertex set rotation)")

struct lynx3d_context;

/* Chip and revision decisions (lynx3d_screen.c lynx3d_init_quirks) */
struct lynx3d_quirks {
   uint32_t caps3d;		/* LYNX3D_CAPS3D_* in effect */
   bool cmd2;			/* CMD2, DPRC8, DPR9C: alpha test, LOD clamp, combiner (0720) */
   bool ci8, dxt;		/* palettised and DXT textures */
   bool retile;			/* tiled textures (Caps3D bit 9 clear) */
   bool texture, z, blend;	/* units the quirk word leaves on */
   bool bilinear, mipmap;
   bool half_tex;		/* driver mip chain, halved non mipmapped textures > 8 */
   bool box_chain;		/* box filtered levels below the last supplied one */
   bool zero_cycle_zclear;	/* Z clear by CMD2 bit 29 (0720) */
   bool zclear_fill;		/* ... followed by the 2D fill (NT driver) */
   bool zclear_keep_ze;		/* ... without clearing CMD0 (rev >= 0xb0, Caps3D bit 24) */
   unsigned z_max_width;		/* drawables from this width on without Z (0820: 800) */
   bool force_zupdate;		/* CMD0 bit 27 always (rev 0xb0) */
   bool psr;			/* CMD2 bit 8, CMD1 bit 30 with nearest filtering (rev >= 0xb1) */
   /* Hardware features beyond the vendor HAL's use (driconf) */
   bool hw_lines, hw_points;	/* draw commands 1 / 2 / 3 */
   bool lod_bias;		/* CMD2 [8:5] (0720, not with psr's bit 8) */
   bool table_fog;		/* CMD1 [16:15] = 11, DPR300 table */
   bool aa;			/* draw commands 4 / 5 / 6 */
   bool hwclip;			/* scissor in DPRAC / DPRB0 */
   bool tex2;			/* second texture, LYNX3D_PARAM_TEX2 */
   bool fb8888;			/* 32 bpp targets */
   bool upload_dma;		/* textures by UPLOAD packets from staging bos */
};

struct lynx3d_screen {
   __DRIscreen *driScreen;
   struct lynx3d_bo_manager bom;
   const struct lynx3d_chip *chip;
   struct lynx3d_quirks q;
   uint32_t pci_id, pci_rev;
   bool tested;
   bool tex2;			/* kernel accepts the second texture */
   bool dma;			/* submissions run by bus master DMA */
   int upload;			/* LYNX3D_PARAM_UPLOAD_DMA, -1 without UPLOAD packets */
   bool flip;
   uint64_t vram_size;
   uint64_t vram_avail;
   uint32_t max_submit;		/* bytes */

   driOptionCache optionCache;
};

void lynx3d_update_renderbuffers(__DRIcontext *context,
                                 __DRIdrawable *drawable);
void lynx3dPrepareRender(struct lynx3d_context *lmesa);
const char *lynx3dGetRendererString(const struct lynx3d_screen *screen);

const __DRIextension **__driDriverGetExtensions_lynx3d(void);

#endif
