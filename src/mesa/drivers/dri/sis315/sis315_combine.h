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

/* Fills the GL defaults of a texture unit */
void sis315_texenv_defaults(struct sis315_texenv *env);

/*
 * Combiner words of hardware stage `stage` for a texture of GL base format
 * base_format; returns false when the result is an approximation.
 */
bool sis315_texenv_encode(const struct sis315_texenv *env, unsigned stage,
                          GLenum base_format, uint32_t *color,
                          uint32_t *alpha);

#endif
