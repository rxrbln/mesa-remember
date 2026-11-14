/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef PCX_SCREEN_H
#define PCX_SCREEN_H

#include <stdint.h>
#include "dri_util.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "util/list.h"
#include "util/simple_mtx.h"
#include "pcx_bo.h"
#include "pcx_scene.h"

#define DRI_CONF_NO_RAST(def) \
   DRI_CONF_OPT_B(no_rast, def, "Disable 3D acceleration")

/* Approximations of what the PCX lacks; DRIVER-NOTES "Mesa driver" */
#define DRI_CONF_PCX_SMOOTH(def) \
   DRI_CONF_OPT_I(pcx_smooth, def, 0, 2, \
                  "Gouraud colours: 0 shared hue + intensity (vendor), 1 flat average, 2 split triangles of differing hues")
#define DRI_CONF_PCX_FOG(def) \
   DRI_CONF_OPT_I(pcx_fog, def, 0, 2, \
                  "Fog: 0 per pixel table fog fitted to the GL fog mode, 1 per vertex fog by an extra pass, 2 off")
#define DRI_CONF_PCX_FOG_TABLE(def) \
   DRI_CONF_OPT_B(pcx_fog_table, def, "Per pixel fog by an uploaded fog table where the depth range allows, else the vendor table")
#define DRI_CONF_PCX_WBUFFER(def) \
   DRI_CONF_OPT_B(pcx_wbuffer, def, "Depth from 1/w (W buffer, SGL) instead of window Z (D3D HAL, glDepthRange)")
#define DRI_CONF_PCX_TRANS_SORT(def) \
   DRI_CONF_OPT_I(pcx_trans_sort, def, 0, 2, \
                  "Translucency order: 0 GL order, back to front without depth writes, 1 always back to front (vendor), 2 never sort")
#define DRI_CONF_PCX_ALPHA_TEST(def) \
   DRI_CONF_OPT_I(pcx_alpha_test, def, 0, 1, \
                  "Alpha test: 0 one opaque translucent pass (vendor), 1 ordered translucent passes")
#define DRI_CONF_PCX_CLAMP(def) \
   DRI_CONF_OPT_I(pcx_clamp, def, 0, 1, \
                  "GL_CLAMP / CLAMP_TO_EDGE: 0 border padding where the map can grow, else UV shrink, 1 UV shrink only")
#define DRI_CONF_PCX_BLEND_APPROX(def) \
   DRI_CONF_OPT_B(pcx_blend_approx, def, "Additive and premultiplied blends approximated through the source over blend (PCX2_002); false: exact by swrast")
#define DRI_CONF_PCX_MODULATE_SWRAST(def) \
   DRI_CONF_OPT_B(pcx_modulate_swrast, def, "Multiplying lightmap blends by swrast (exact colour) instead of the luminance approximation")
#define DRI_CONF_PCX_SHADOW_VOLUMES(def) \
   DRI_CONF_OPT_B(pcx_shadow_volumes, def, "Stencil shadow / light volume passes as ISP shadow and light volumes (convex closed volumes; else stencil by swrast)")
#define DRI_CONF_PCX_POLYGONS(def) \
   DRI_CONF_OPT_B(pcx_polygons, def, "Planar quads and polygons as one object (PackISPPolygon)")
#define DRI_CONF_PCX_HL_PASS(def) \
   DRI_CONF_OPT_B(pcx_highlight_pass, def, "Specular highlights of smooth textured surfaces by an extra pass")
#define DRI_CONF_PCX_FILTER(def) \
   DRI_CONF_OPT_I(pcx_filter, def, 0, 2, \
                  "PCX2_002 global texture filter: 0 the first textured draw of a render decides, 1 bilinear, 2 point")
#define DRI_CONF_PCX_OVERFLOW(def) \
   DRI_CONF_OPT_I(pcx_overflow, def, 0, 1, \
                  "Full parameter memory: 0 the frame renders by tile bands (depth kept), 1 drop (vendor)")
#define DRI_CONF_PCX_DITHER(def) \
   DRI_CONF_OPT_B(pcx_dither, def, \
                  "PACKMODE dither of 16 bit targets with GL_DITHER (off: it moves exactly representable colours by one step, against GL's dithering rule)")
#define DRI_CONF_PCX_LOD_CENTROID(def) \
   DRI_CONF_OPT_B(pcx_lod_centroid, def, \
                  "MIP level coefficient from the texture derivatives at the object's centroid (false: at the screen origin, vendor)")
#define DRI_CONF_PCX_TEXMEM_REDUCE(def) \
   DRI_CONF_OPT_B(pcx_texmem_reduce, def, \
                  "Local memory full of the scene's textures: a texture gets a variant with its top MIP levels dropped (blurred) instead of a render inside the frame (which loses the depth)")
#define DRI_CONF_PCX_PRESERVE_BACK(def) \
   DRI_CONF_OPT_B(pcx_preserve_back, def, \
                  "Keep the back buffer over SwapBuffers (else the next frame starts on the last clear colour: no target read)")
#define DRI_CONF_PCX_TEX1555(def) \
   DRI_CONF_OPT_B(pcx_tex1555, def, "1555 and 444 textures (PCX2_003, transparency bit polarity inferred)")
#define DRI_CONF_PCX_BLEND_FACTORS(def) \
   DRI_CONF_OPT_B(pcx_blend_factors, def, "PCX2_003 source / destination factor one bits (vendor code never finished)")

/* Every decision from the chip row and driconf (pcx_screen.c pcx_init_quirks) */
struct pcx_quirks {
   uint8_t smooth;		/* enum pcx_smooth */
   uint8_t fog;			/* 0 table, 1 vertex passes, 2 off */
   bool fog_table;		/* uploaded fog table */
   bool wbuffer;
   uint8_t trans_sort;
   uint8_t alpha_test;
   bool clamp_shrink;
   bool blend_approx;
   bool modulate_swrast;
   bool shadow_volumes;
   bool polygons;
   bool hl_pass;
   uint8_t filter;
   bool overflow_drop;
   bool overflow_bands;
   bool preserve_back;
   bool dither;
   bool lod_centroid;
   bool texmem_reduce;
   bool tex1555;		/* 1555 / 444 (PCX2_003) */
   bool blend_factors;		/* control word 25 / 27 (PCX2_003) */
   bool surface_bilinear;	/* control word 17 (PCX2_003) */
   bool filter_reg;		/* global BILINEAR register (PCX2) */
};

struct pcx_screen {
   __DRIscreen *driScreen;
   int fd;			/* pcx device */
   bool own_fd;
   struct pcx_bo_manager bom;
   struct pcx_caps caps;
   struct pcx_quirks q;
   struct pcx_support_tex tex;
   uint32_t chip, rev, pci_id, features;
   bool tested;
   uint64_t lmem_size;
   uint32_t max_param, max_w, max_h, banks, tsp_limit;
   uint32_t plane_bytes;		/* PARAM plane area */

   /* textures in local memory, least recently used first (pcx_tex.c) */
   simple_mtx_t tex_lock;
   struct list_head textures;
   uint64_t tex_stamp;
   /* local bos of renamed textures, reused once idle (oldest first) */
   struct pcx_bo **free_bos;
   unsigned nfree, free_cap;
   uint64_t free_bytes;

   driOptionCache optionCache;
};

struct pcx_context;

void pcx_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable);
void pcxPrepareRender(struct pcx_context *pmesa);
const char *pcxGetRendererString(const struct pcx_screen *screen);
int pcx_get_param(int fd, uint32_t param, uint64_t *value);

const __DRIextension **__driDriverGetExtensions_pcx(void);

#endif
