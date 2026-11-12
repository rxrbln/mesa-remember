/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tnlhw.h
 * Hardware transform and lighting of the 310 family: register image of
 * 0x9400-0x9f00, vertex formats and primitive words of the T&L vertex
 * input (docs/sis315 TRACE-NOTES "Hardware T&L", STATIC / TRACED there).
 * Mesa independent like sis315_hw.h, host tested by sis315-tnl-test.cc.
 */

#ifndef SIS315_TNLHW_H
#define SIS315_TNLHW_H

#include "sis315_stream.h"

#define SIS315_TNL_MAX_LIGHTS		8

#define SIS315_TNL_REG_FIRST		0x9400u
#define SIS315_TNL_REG_LAST		0x9f00u
#define SIS315_TNL_NREGS		((SIS315_TNL_REG_LAST - SIS315_TNL_REG_FIRST) / 4)

/* Worst case image: viewport, matrices, two materials, flags, lights */
#define SIS315_TNL_MAX_WRITES		(1 + 6 + 16 + 12 + 9 + 2 * 17 + 4 + 3 + 3 + \
					 SIS315_TNL_MAX_LIGHTS * 24)
/* Stream dwords of one full image */
#define SIS315_TNL_STATE_DWORDS		(2 * SIS315_TNL_MAX_WRITES + 2)

/* Light types of 0x9a04, two bits per active light from bit 31 down */
enum sis315_tnl_light_type {
   SIS315_TNL_LIGHT_POINT = 0,
   SIS315_TNL_LIGHT_SPOT = 1,
   SIS315_TNL_LIGHT_DIRECTIONAL = 2,
};

/* Light in eye space, GL units */
struct sis315_tnl_light {
   enum sis315_tnl_light_type type;
   float position[3];		/* directional: direction to the light */
   float spot_direction[3];
   float spot_cos_cutoff, spot_exponent;
   float attenuation[3];	/* constant, linear, quadratic */
   float ambient[3], diffuse[3], specular[3];
};

struct sis315_tnl_material {
   float emission[4], ambient[4], diffuse[4], specular[4];
   float shininess;
};

enum sis315_tnl_colormat {
   SIS315_TNL_CM_NONE,
   SIS315_TNL_CM_EMISSION,
   SIS315_TNL_CM_AMBIENT,
   SIS315_TNL_CM_DIFFUSE,
   SIS315_TNL_CM_SPECULAR,
   SIS315_TNL_CM_AMBIENT_AND_DIFFUSE,
};

enum sis315_tnl_fog {
   SIS315_TNL_FOG_NONE,
   SIS315_TNL_FOG_LINEAR,
   SIS315_TNL_FOG_EXP,
   SIS315_TNL_FOG_EXP2,
};

/* GL level inputs of the T&L image */
struct sis315_tnl_params {
   /* Viewport in GL window coordinates, buffer height for the y flip */
   float vp_x, vp_y, vp_w, vp_h, buffer_h;
   float depth_near, depth_far;
   float z_offset;		/* polygon offset units in window z */

   float mvp[16];		/* projection * modelview, column major */
   float mv[16];
   float mv_inv[16];		/* inverse modelview, column major */
   float normal_scale;		/* GL_RESCALE_NORMAL factor, 1 without */
   bool normalize;

   bool lighting, two_side, local_viewer, separate_specular;
   bool front_cw;		/* glFrontFace(GL_CW) */
   enum sis315_tnl_colormat colormat;
   unsigned nlights;
   struct sis315_tnl_light light[SIS315_TNL_MAX_LIGHTS];
   struct sis315_tnl_material material[2];	/* front, back */
   float model_ambient[3];

   enum sis315_tnl_fog fog;
   float fog_start, fog_end, fog_density;

   bool vtx_specular;		/* unlit secondary colour in the vertex */
};

/* Ordered register writes of one image */
struct sis315_tnl_image {
   unsigned count;
   uint16_t reg[SIS315_TNL_MAX_WRITES];
   uint32_t val[SIS315_TNL_MAX_WRITES];
};

/* Register values in the engine since the last init list */
struct sis315_tnl_shadow {
   uint32_t val[SIS315_TNL_NREGS];
   uint8_t valid[SIS315_TNL_NREGS];
};

/* The vendor ICD's default path: hardware T&L on 315PRO / 640 / 740 / 330 */
bool sis315_tnl_default(const struct sis315_chip *chip);

void sis315_tnl_build(const struct sis315_chip *chip,
                      const struct sis315_tnl_params *p,
                      struct sis315_tnl_image *img);

/* Writes the registers that differ from the shadow, returns their count */
unsigned sis315_tnl_emit(struct sis315_stream *s, const struct sis315_tnl_image *img,
                         struct sis315_tnl_shadow *shadow);

/* Back to pre-transformed vertices in the same stream (SiS330DisableTnL) */
void sis315_tnl_emit_leave(struct sis315_stream *s, const struct sis315_chip *chip,
                           struct sis315_tnl_shadow *shadow);

/* The init list's T&L values (Init310HW3D) */
void sis315_tnl_shadow_init(const struct sis315_chip *chip,
                            struct sis315_tnl_shadow *shadow);

/* Vertex: x y z [nx ny nz] [diffuse] [specular] [s0 t0] [s1 t1] */
#define SIS315_TNL_VTX_NORMAL		0x1u
#define SIS315_TNL_VTX_DIFFUSE		0x2u
#define SIS315_TNL_VTX_SPECULAR		0x4u

void sis315_tnl_vtxfmt_init(const struct sis315_chip *chip, unsigned flags,
                            unsigned ntex, struct sis315_vtxfmt *fmt);
uint32_t sis315_tnl_8adc(unsigned flags);

/* 0x8ae8 with bit 13, the T&L vertex input */
uint32_t sis315_tnl_prim_word(const struct sis315_chip *chip, enum sis315_prim prim,
                              bool flat, bool cull_bit);

/* Vertex format and primitive registers of a T&L burst */
void sis315_tnl_emit_vtxfmt(struct sis315_stream *s, const struct sis315_chip *chip,
                            uint32_t prim, unsigned flags,
                            const struct sis315_vtxfmt *fmt);

#endif
