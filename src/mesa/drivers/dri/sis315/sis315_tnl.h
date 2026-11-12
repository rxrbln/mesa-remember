/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tnl.h
 * Hardware transform and lighting: tnl pipeline stage in front of the
 * software stages, object space vertices to the 310 family T&L engine.
 */

#ifndef SIS315_TNL_H
#define SIS315_TNL_H

#include "sis315_tnlpack.h"

struct gl_context;
struct sis315_context;

/* 0 software T&L, 1 the vendor's choice per chip, 2 hardware on all chips */
#define DRI_CONF_SIS315_TNL(def) \
   DRI_CONF_OPT_I(sis315_tnl, def, 0, 2, \
                  "Hardware T&L: 0 off, 1 vendor default per chip, 2 on all chips (untested)")

struct sis315_tnl {
   bool active;			/* the GL state allows hardware T&L */
   bool live;			/* T&L registers in use in this submission */
   unsigned vflags, ntex;
   bool cull_bit, cull;
   bool texmat[2];
   struct sis315_vtxfmt fmt;
   uint32_t prim[3];		/* 0x8ae8 per enum sis315_prim */
   struct sis315_tnl_params params;
   struct sis315_tnl_image image;
   struct sis315_tnl_shadow shadow;
   bool synced;			/* the shadow holds the image */
   bool texgen;			/* texgen or texture matrix on a stage */
   unsigned pending;		/* _NEW_* since the last image build */
   sis315_tnl_emit_func emit;
   bool flat_inputs;		/* flat colours follow the compared vertex inputs */

   /* Scratch: CPU computed positions / coordinates, colours, indices */
   float *pos_tmp, *tex_tmp[2];
   uint32_t *color_tmp[2], color_const[2];
   uint32_t *elts, *idx;
   unsigned pos_size, tex_size[2], color_size[2], elts_size, idx_size;
};

void sis315InitTnl(struct gl_context *ctx);
void sis315DestroyTnl(struct sis315_context *smesa);

/* After the frame state: hardware T&L choice, register image on new_state */
void sis315TnlValidate(struct gl_context *ctx, unsigned new_state);

/* New submission, the init list resets the T&L registers */
void sis315TnlStreamInit(struct sis315_context *smesa);

/* Primitive start: T&L image and vertex format (returns 0x8ae8 without
 * the topology), or leaving T&L */
uint32_t sis315TnlStartPrimitive(struct sis315_context *smesa, enum sis315_topo topo);
void sis315TnlLeave(struct sis315_context *smesa);

#endif
