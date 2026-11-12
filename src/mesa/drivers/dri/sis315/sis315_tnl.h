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

#include "sis315_tnlhw.h"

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

   uint32_t *verts;		/* vertices of the VB in the hardware layout */
   unsigned verts_size;
   GLuint *idx;			/* primitives as lists */
   unsigned idx_size;
};

void sis315InitTnl(struct gl_context *ctx);
void sis315DestroyTnl(struct sis315_context *smesa);

/* After the frame state: hardware T&L choice, register image */
void sis315TnlValidate(struct gl_context *ctx);

/* New submission, the init list resets the T&L registers */
void sis315TnlStreamInit(struct sis315_context *smesa);

/* Primitive start: T&L image and vertex format, or leaving T&L */
void sis315TnlStartPrimitive(struct sis315_context *smesa);
void sis315TnlLeave(struct sis315_context *smesa);

#endif
