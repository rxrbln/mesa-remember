/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_glenc.h
 * GL enums to 315 register fields (TRACE-NOTES "Per fragment state",
 * "Texture stage registers"); ~0u marks values without a hardware code.
 */

#ifndef SIS315_GLENC_H
#define SIS315_GLENC_H

#include <stdint.h>
#include "GL/gl.h"
#include "GL/glext.h"
#include "sis315_hw.h"

/* Depth, alpha and stencil compare functions: func - GL_NEVER */
static inline uint32_t
sis315_func(GLenum func)
{
   return (func >= GL_NEVER && func <= GL_ALWAYS) ? func - GL_NEVER : 7;
}

static inline uint32_t
sis315_blend_src(GLenum f)
{
   switch (f) {
   case GL_ZERO:                     return 0x0;
   case GL_ONE:                      return 0x1;
   case GL_SRC_COLOR:                return 0x2;
   case GL_ONE_MINUS_SRC_COLOR:      return 0x3;
   case GL_SRC_ALPHA:                return 0x4;
   case GL_ONE_MINUS_SRC_ALPHA:      return 0x5;
   case GL_DST_ALPHA:                return 0x6;
   case GL_ONE_MINUS_DST_ALPHA:      return 0x7;
   case GL_DST_COLOR:                return 0x8;
   case GL_ONE_MINUS_DST_COLOR:      return 0x9;
   case GL_SRC_ALPHA_SATURATE:       return 0xa;
   case GL_CONSTANT_COLOR:           return 0xd;
   case GL_ONE_MINUS_CONSTANT_COLOR: return 0xe;
   case GL_CONSTANT_ALPHA:           return 0xf;
   case GL_ONE_MINUS_CONSTANT_ALPHA: return 0x10;
   default:                          return ~0u;
   }
}

static inline uint32_t
sis315_blend_dst(GLenum f)
{
   switch (f) {
   case GL_ZERO:                     return 0x0;
   case GL_ONE:                      return 0x1;
   case GL_SRC_COLOR:                return 0x2;
   case GL_ONE_MINUS_SRC_COLOR:      return 0x3;
   case GL_SRC_ALPHA:                return 0x4;
   case GL_ONE_MINUS_SRC_ALPHA:      return 0x5;
   case GL_DST_ALPHA:                return 0x6;
   case GL_ONE_MINUS_DST_ALPHA:      return 0x7;
   case GL_DST_COLOR:                return 0x8;
   case GL_ONE_MINUS_DST_COLOR:      return 0x9;
   case GL_CONSTANT_COLOR:           return 0xb;
   case GL_ONE_MINUS_CONSTANT_COLOR: return 0xc;
   case GL_CONSTANT_ALPHA:           return 0xd;
   case GL_ONE_MINUS_CONSTANT_ALPHA: return 0xe;
   default:                          return ~0u;
   }
}

static inline bool
sis315_blend_constant(GLenum f)
{
   return f == GL_CONSTANT_COLOR || f == GL_ONE_MINUS_CONSTANT_COLOR ||
          f == GL_CONSTANT_ALPHA || f == GL_ONE_MINUS_CONSTANT_ALPHA;
}

/* 0x8b60 as the ICD packs glBlendColorEXT (___glim_BlendColorEXT):
 * R << 24 | G << 16 | B << 8 | A; whether the engine reads it is OPEN
 */
static inline uint32_t
sis315_blend_color_word(const uint8_t rgba[4])
{
   return (uint32_t) rgba[0] << 24 | (uint32_t) rgba[1] << 16 |
          (uint32_t) rgba[2] << 8 | rgba[3];
}

/* REVERSE_SUBTRACT only on the 330 (code 5, STATIC: ICD SiSPickBlendProcs,
 * the D3D HAL turns it into ADD on the 315PRO without the BLENDOP cap)
 */
static inline uint32_t
sis315_blend_eq(const struct sis315_chip *chip, GLenum eq)
{
   switch (eq) {
   case GL_FUNC_ADD:              return 0;
   case GL_FUNC_SUBTRACT:         return 1;
   case GL_MAX:                   return 2;
   case GL_MIN:                   return 3;
   case GL_FUNC_REVERSE_SUBTRACT: return sis315_is_330(chip) ? 5 : ~0u;
   default:                       return ~0u;
   }
}

/* 0x8b5c: equation [27:24], bit 20, src [8:4], dst [3:0] */
static inline uint32_t
sis315_blend_word(uint32_t eq, uint32_t src, uint32_t dst)
{
   return (eq << 24) | (1u << 20) | (src << 4) | dst;
}

static inline uint32_t
sis315_stencil_op(GLenum op)
{
   switch (op) {
   case GL_KEEP:      return 0;
   case GL_ZERO:      return 1;
   case GL_REPLACE:   return 2;
   case GL_INCR:      return 3;
   case GL_DECR:      return 4;
   case GL_INVERT:    return 5;
   case GL_INCR_WRAP: return 6;
   case GL_DECR_WRAP: return 7;
   default:           return 0;
   }
}

/* 0x8b54: write mask [31:24], sfail [23:20], zfail [19:16], zpass [15:12] */
static inline uint32_t
sis315_stencil_op_word(GLenum sfail, GLenum zfail, GLenum zpass,
                       unsigned writemask)
{
   return ((writemask & 0xffu) << 24) | (sis315_stencil_op(sfail) << 20) |
          (sis315_stencil_op(zfail) << 16) | (sis315_stencil_op(zpass) << 12);
}

/* 0x8b50: func [27:24], ref [15:8], value mask [7:0] */
static inline uint32_t
sis315_stencil_word(GLenum func, unsigned ref, unsigned mask)
{
   return (sis315_func(func) << 24) | ((ref & 0xffu) << 8) | (mask & 0xffu);
}

/* 4 bit ROP of 0x8b20 [27:24]: S = 1100, D = 1010 */
static inline uint32_t
sis315_rop(GLenum op)
{
   switch (op) {
   case GL_CLEAR:         return 0x0;
   case GL_AND:           return 0x8;
   case GL_AND_REVERSE:   return 0x4;
   case GL_COPY:          return 0xc;
   case GL_AND_INVERTED:  return 0x2;
   case GL_NOOP:          return 0xa;
   case GL_XOR:           return 0x6;
   case GL_OR:            return 0xe;
   case GL_NOR:           return 0x1;
   case GL_EQUIV:         return 0x9;
   case GL_INVERT:        return 0x5;
   case GL_OR_REVERSE:    return 0xd;
   case GL_COPY_INVERTED: return 0x3;
   case GL_OR_INVERTED:   return 0xb;
   case GL_NAND:          return 0x7;
   case GL_SET:           return 0xf;
   default:               return 0xc;
   }
}

/* Stage +0x00 wrap bits of one coordinate, t selects the T bits */
static inline uint32_t
sis315_wrap(GLenum wrap, bool t)
{
   switch (wrap) {
   case GL_REPEAT:
      return t ? SIS315_WRAP_T_REPEAT : SIS315_WRAP_S_REPEAT;
   case GL_MIRRORED_REPEAT:
      return t ? SIS315_WRAP_T_MIRROR : SIS315_WRAP_S_MIRROR;
   case GL_CLAMP_TO_BORDER:
      return t ? SIS315_WRAP_T_BORDER : SIS315_WRAP_S_BORDER;
   default:
      return t ? SIS315_WRAP_T_CLAMP : SIS315_WRAP_S_CLAMP;
   }
}

/* Stage +0x04, mipmap filters keep their mip bit without levels (TRACED) */
static inline uint32_t
sis315_filter(GLenum min, GLenum mag)
{
   uint32_t f = mag == GL_LINEAR ? SIS315_FILTER_MAG_LINEAR : 0;

   switch (min) {
   case GL_LINEAR:
      return f | SIS315_FILTER_MIN_LINEAR;
   case GL_NEAREST_MIPMAP_NEAREST:
      return f | SIS315_FILTER_MIP_NEAREST;
   case GL_LINEAR_MIPMAP_NEAREST:
      return f | SIS315_FILTER_MIN_LINEAR | SIS315_FILTER_MIP_NEAREST;
   case GL_NEAREST_MIPMAP_LINEAR:
      return f | SIS315_FILTER_MIP_LINEAR;
   case GL_LINEAR_MIPMAP_LINEAR:
      return f | SIS315_FILTER_MIN_LINEAR | SIS315_FILTER_MIP_LINEAR;
   default:
      return f;
   }
}

#endif
