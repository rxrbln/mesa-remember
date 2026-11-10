/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * OpenGL imaging subset of libGLcore on IMPACT (3D command reference §5.12):
 * SGI_color_table, SGI_color_matrix, EXT_convolution, EXT_histogram.
 */
#ifndef IMPACT_IMAGING_H
#define IMPACT_IMAGING_H

#include <stdbool.h>
#include <stdint.h>

#include "main/glheader.h"

struct gl_context;
struct gl_pixelstore_attrib;
struct impact_context;

/* IMPACT_DEBUG: histogram / minmax and chains of 14+ stages on the board
 * (opt-in until board-verified)
 */
#define IMPACT_DEBUG_IMAGING_BOARD	0x10000000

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
struct impact_img_draw {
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
};

void impact_imaging_init(struct impact_context *imp);
void impact_imaging_destroy(struct impact_context *imp);
const char *impact_imaging_extensions(struct impact_context *imp);

/* imaging state that changes RGBA pixel transfers */
bool impact_imaging_active(struct impact_context *imp);
bool impact_imaging_bypass(struct impact_context *imp);
/* board stages of an RGBA ub transfer without zoom: false = software */
bool impact_imaging_board_possible(struct impact_context *imp);
bool impact_imaging_board(struct impact_context *imp, struct impact_img_draw *s);
void impact_imaging_board_done(struct impact_context *imp);

/* software path: the whole pipeline of a host image */
void impact_imaging_draw_pixels(struct impact_context *imp, GLint x, GLint y,
                                GLsizei w, GLsizei h, GLenum format,
                                GLenum type,
                                const struct gl_pixelstore_attrib *unpack,
                                const GLvoid *pixels);
void impact_imaging_copy_pixels(struct impact_context *imp, GLint sx, GLint sy,
                                GLsizei w, GLsizei h, GLint dx, GLint dy);
void impact_imaging_read_pixels(struct impact_context *imp, GLint x, GLint y,
                                GLsizei w, GLsizei h, GLenum format,
                                GLenum type,
                                const struct gl_pixelstore_attrib *pack,
                                GLvoid *pixels);

#endif
