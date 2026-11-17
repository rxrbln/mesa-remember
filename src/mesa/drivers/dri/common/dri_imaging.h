/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * OpenGL imaging subset for classic DRI drivers: SGI_color_table,
 * SGI_color_matrix, EXT_convolution, EXT_histogram (dri_imaging.c).
 */
#ifndef DRI_IMAGING_H
#define DRI_IMAGING_H

#include <stdbool.h>

#include "main/glheader.h"

struct gl_context;
struct gl_pixelstore_attrib;

/* dri_imaging_stages: the active stages of an RGBA pixel transfer */
#define DRI_IMAGING_CT		(1u << 0)	/* colour table */
#define DRI_IMAGING_PCCT	(1u << 1)	/* post convolution colour table */
#define DRI_IMAGING_PCMCT	(1u << 2)	/* post colour matrix colour table */
#define DRI_IMAGING_CONV	(1u << 3)	/* 2-D or separable convolution */
#define DRI_IMAGING_HISTMM	(1u << 4)	/* histogram or minmax */
#define DRI_IMAGING_CM		(1u << 5)	/* colour matrix not identity */
#define DRI_IMAGING_PC_SB	(1u << 6)	/* post convolution scale / bias */
#define DRI_IMAGING_PCM_SB	(1u << 7)	/* post colour matrix scale / bias */

struct dri_imaging_table {
   GLenum base;			/* GL_RGBA, GL_RGB, GL_ALPHA, ... */
   GLint width;
   const GLfloat *rgba;		/* width x RGBA, scale / bias applied, clamped */
   unsigned serial;		/* changes with every definition and Enable */
};

/* exec dispatch entries and state; false: no memory (no imaging) */
bool dri_imaging_init(struct gl_context *ctx);
void dri_imaging_destroy(struct gl_context *ctx);
/* GL_EXTENSIONS with the imaging names, NULL without imaging */
const char *dri_imaging_extensions(struct gl_context *ctx);

/* imaging changes RGBA pixel transfers; bypass: inside its own transfers */
bool dri_imaging_active(struct gl_context *ctx);
bool dri_imaging_bypass(struct gl_context *ctx);
unsigned dri_imaging_stages(struct gl_context *ctx);
/* table 0 colour table, 1 post convolution, 2 post colour matrix */
bool dri_imaging_table(struct gl_context *ctx, unsigned i, struct dri_imaging_table *out);
/* the active colour tables as a map of 8-bit inputs when they are the only stages */
bool dri_imaging_tables_lut(struct gl_context *ctx, GLint max_width, GLfloat lut[256][4]);
/* the current colour matrix, column major */
const GLfloat *dri_imaging_color_matrix(struct gl_context *ctx);
/* post colour matrix scale and bias (RGBA) */
void dri_imaging_pcm_scale_bias(struct gl_context *ctx, const GLfloat **scale, const GLfloat **bias);

/* the 2-D or separable filter of DrawPixels (REDUCE), the post convolution
 * scale / bias; f, row and col with the filter scale / bias, reduced to base
 */
struct dri_imaging_conv {
   bool separable;
   GLenum base;
   GLint w, h;
   const GLfloat *f;		/* w x h x RGBA (separable: outer product) */
   const GLfloat *row, *col;	/* separable: w, h x RGBA */
   const GLfloat *pc_scale, *pc_bias;
};

bool dri_imaging_conv(struct gl_context *ctx, struct dri_imaging_conv *out);

struct dri_imaging_histmm {
   bool hist, mm;		/* enabled */
   GLint hist_width;
   GLboolean hist_sink, mm_sink;
};

bool dri_imaging_histmm(struct gl_context *ctx, struct dri_imaging_histmm *out);

/* a board's histogram / minmax memory beside the host's: define and reset
 * with the GL calls, read adds its counts / folds its min (v[0..3]) and
 * max (v[4..7]) into the host's at query time
 */
struct dri_imaging_hooks {
   void (*hist_define)(struct gl_context *ctx, GLint width);
   void (*hist_reset)(struct gl_context *ctx);
   void (*hist_read)(struct gl_context *ctx, GLuint *count, GLint width);
   void (*mm_reset)(struct gl_context *ctx);
   void (*mm_read)(struct gl_context *ctx, GLfloat v[8]);
};

void dri_imaging_set_hooks(struct gl_context *ctx, const struct dri_imaging_hooks *hooks);

/* the host pipeline of a transfer through the driver's plain paths */
void dri_imaging_draw_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
                             GLenum format, GLenum type,
                             const struct gl_pixelstore_attrib *unpack, const GLvoid *pixels);
void dri_imaging_copy_pixels(struct gl_context *ctx, GLint sx, GLint sy, GLsizei w, GLsizei h,
                             GLint dx, GLint dy);
void dri_imaging_read_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
                             GLenum format, GLenum type,
                             const struct gl_pixelstore_attrib *pack, GLvoid *pixels);

#endif
