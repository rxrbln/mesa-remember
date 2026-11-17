/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * Board stages of the OpenGL imaging subset of libGLcore on IMPACT (3D
 * command reference §5.12) over the shared dri_imaging.
 */
#ifndef IMPACT_IMAGING_H
#define IMPACT_IMAGING_H

#include <stdbool.h>
#include <stdint.h>

#include "main/glheader.h"

#include "dri_imaging.h"

struct impact_context;

/* IMPACT_DEBUG: histogram / minmax on the host (board-verified 2026-11-11) */
#define IMPACT_DEBUG_NO_IMAGING_BOARD	0x10000000

/* .u symbol indices of the imaging stages [T values HQ4 / hq3.u] */
#define IMPACT_SYM_EMH		256	/* 0xc99 / 0xc0d ERAM resource variables */

/* One colour-table LUT stage group of a board transfer: index clamp (n - 1),
 * LUT, I2F 1/65535 (§5.12.1)
 */
struct impact_img_lut {
   uint32_t clamp, lut, i2f;	/* stage targets */
   uint32_t var;		/* emh + ERAM resource index */
   uint32_t ctl, off_ba;	/* LUT state word 5, B|A table offset */
   unsigned n;
   const uint32_t *rg, *ba;	/* tables to load in this transfer, NULL: loaded */
};

/* The stages imaging adds to an RGBA ub DrawPixels / CopyPixels */
/* the convolution stage of a draw (§5.12.3, imgscene c2-*, cs-*, cw-*) */
struct impact_img_conv {
   unsigned fw, fh, k;		/* filter, its class 3 / 5 / 7 */
   uint32_t entry, ctl, store;	/* chain entry, control CRAM, 0x19b word */
   uint32_t cap;		/* GE line capacity of the class */
   unsigned chunk;		/* input columns of a 1-GE line */
   uint32_t lb_var;		/* emh + line memory resource */
   uint32_t taps_addr;		/* CRAM of the taps, below 0xf2 moved to ERAM */
   unsigned ntaps;
   const uint32_t *taps;
   bool move;			/* 0x850c {move_n, taps_addr, move_var}, 0x8600 */
   uint32_t move_n;		/* the taps below 0xf2 */
   uint32_t move_var;
   int32_t e43;			/* pp_send word 0 */
};

struct impact_img_draw {
   unsigned nct;		/* LUT groups before the convolution (CT) */
   unsigned npre;		/* LUT groups before the colour matrix (CT, PCCT) */
   unsigned nlut;		/* npre + PCMCT */
   struct impact_img_lut lut[3];
   bool cm_sb;			/* post colour matrix scale/bias ERAM block */
   uint32_t cm_sb_addr;
   GLfloat cm_sbv[24];		/* (bias, scale) x 12 */
   /* histogram (CRAM 0x19d) and minmax (CRAM 0x1a5) stages, entries 0x12eb / 0x1375 */
   bool hist, mm;
   uint32_t hist_addr, hist_entry, hist_var, mm_addr, mm_entry;
   GLfloat hist_scale;		/* width - 1 */
   bool conv;
   struct impact_img_conv cv;
   bool pc_sb;			/* post convolution scale/bias (ERAM 0xd11) */
   uint32_t pc_sb_addr;
   GLfloat pc_sbv[24];		/* (bias, scale) x 12 */
};

/* dri_imaging (API, state, host pipeline) and the board stages below */
void impact_imaging_init(struct impact_context *imp);
void impact_imaging_destroy(struct impact_context *imp);

/* board stages of an RGBA ub transfer without zoom: false = software */
bool impact_imaging_board_possible(struct impact_context *imp);
bool impact_imaging_board(struct impact_context *imp, struct impact_img_draw *s);
void impact_imaging_board_done(struct impact_context *imp);

#endif
