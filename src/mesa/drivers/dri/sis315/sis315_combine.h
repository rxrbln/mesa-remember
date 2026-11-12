/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_combine.h
 * GL texture environments to the 315 combiner words 0x8d34 / 0x8d44.
 */

#ifndef SIS315_COMBINE_H
#define SIS315_COMBINE_H

#include <stdbool.h>
#include <stdint.h>
#include "GL/gl.h"
#include "GL/glext.h"

struct sis315_texenv {
   GLenum mode;			/* GL_TEXTURE_ENV_MODE */
   GLenum combine_rgb, combine_a;
   GLenum src_rgb[3], op_rgb[3];
   GLenum src_a[3], op_a[3];
   unsigned shift_rgb, shift_a;	/* log2 of the scales */
};

#define SIS315_TEXENV_UNITS	4

/* Textures the environments can read (GL_TEXTURE, crossbar GL_TEXTUREn) */
struct sis315_texsrc {
   int stage[SIS315_TEXENV_UNITS];	/* hardware stage of GL unit n, -1 off */
   GLenum base[SIS315_TEXENV_UNITS];	/* GL base format of its texture */
};

/* Fills the GL defaults of a texture unit */
void sis315_texenv_defaults(struct sis315_texenv *env);

/*
 * Combiner words of GL unit `unit` (hardware stage src->stage[unit]);
 * returns false when the result is an approximation.
 */
bool sis315_texenv_encode_unit(const struct sis315_texenv *env, unsigned unit,
                               const struct sis315_texsrc *src,
                               uint32_t *color, uint32_t *alpha);

/* Same for GL unit `stage` on that hardware stage without other textures */
bool sis315_texenv_encode(const struct sis315_texenv *env, unsigned stage,
                          GLenum base_format, uint32_t *color,
                          uint32_t *alpha);

#endif
