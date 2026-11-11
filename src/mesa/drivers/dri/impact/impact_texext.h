/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * Texture extensions of libGLcore's 2/4 MiB TRAM string on IMPACT (3D
 * command reference §5.14): SGIS_texture_select, SGIS_detail_texture,
 * SGI_texture_color_table; opt-in IMPACT_DEBUG=texext.
 */
#ifndef IMPACT_TEXEXT_H
#define IMPACT_TEXEXT_H

#include <stdbool.h>
#include <stdint.h>

#include "main/glheader.h"
#include "main/config.h"

struct gl_context;
struct gl_texture_object;
struct impact_context;

/* detail function table: 32 entries of 5 bits in RE register 0x194 */
#define IMPACT_DETAIL_ENTRIES 32

/* per texture object */
struct impact_texext_obj {
   GLenum sel_ifmt[MAX_TEXTURE_LEVELS];	/* DUAL / QUAD internal format per level, 0 none */
   uint8_t dual_sel, quad_sel;
   bool detail_obj;		/* a DETAIL_TEXTURE_2D_SGIS object */
   GLenum mag_detail;		/* LINEAR_DETAIL(_COLOR)_SGIS, 0 none */
   GLint detail_level;
   GLfloat *dfunc;		/* (LOD, value) pairs, NULL: the default */
   unsigned dfunc_n;
};

/* texel view of a select format */
struct impact_texsel {
   uint32_t view;		/* 0x111 bits 4:3 */
   uint32_t map;		/* 0x111 bits 11:9 */
   bool alpha;			/* ALPHA groups: env field 3 */
   bool dual;
};

void impact_texext_init(struct impact_context *imp);
void impact_texext_destroy(struct impact_context *imp);
void impact_texext_obj_free(struct gl_texture_object *t);
const char *impact_texext_extensions(struct impact_context *imp);

/* select format of the texture's base level, false none */
bool impact_texext_select(const struct gl_texture_object *t,
                          struct impact_texsel *s);
/* 0x111 bits 15:12 of the texture colour table and the mapping bits it clears */
uint32_t impact_texext_tct_bits(struct impact_context *imp, unsigned kind,
                                uint32_t *clear);
/* the detail texture of t, NULL none; level code of 0x181, 0: not sampled */
struct gl_texture_object *impact_texext_detail(struct impact_context *imp,
                                               const struct gl_texture_object *t,
                                               unsigned *code);
/* 0x194 entries of t's detail function */
void impact_texext_detail_table(const struct gl_texture_object *t,
                                uint32_t tab[IMPACT_DETAIL_ENTRIES]);
/* 0x183 bits 15:10 of a draw with t's detail function */
uint32_t impact_texext_detail_r183(const struct gl_texture_object *t);
/* true when the board does not hold tab (recorded as sent) */
bool impact_texext_dtab_send(struct impact_context *imp,
                             const uint32_t tab[IMPACT_DETAIL_ENTRIES]);
/* board state unknown (context switch, rejected stream) */
void impact_texext_clobber(struct impact_context *imp);

#endif
