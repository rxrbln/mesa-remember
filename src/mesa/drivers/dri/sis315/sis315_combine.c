/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_combine.c
 * GL texture environments to the 315 combiner words.
 *
 * Both words compute (A + B) * C + D or (A - B) * C + D (TRACE-NOTES
 * "Texture combiners"); the fixed function modes are first turned into
 * their GL_COMBINE equivalents per base format, the way the traced ICD
 * words are built.  Crossbar sources GL_TEXTUREn read the texture of the
 * stage unit n runs on (source 6 + stage, TRACE-NOTES "Crossbar sources").
 */

#include "sis315_combine.h"
#include "sis315_hw.h"

void
sis315_texenv_defaults(struct sis315_texenv *env)
{
   env->mode = GL_MODULATE;
   env->combine_rgb = GL_MODULATE;
   env->combine_a = GL_MODULATE;
   env->src_rgb[0] = GL_TEXTURE;
   env->src_rgb[1] = GL_PREVIOUS;
   env->src_rgb[2] = GL_CONSTANT;
   env->src_a[0] = GL_TEXTURE;
   env->src_a[1] = GL_PREVIOUS;
   env->src_a[2] = GL_CONSTANT;
   env->op_rgb[0] = GL_SRC_COLOR;
   env->op_rgb[1] = GL_SRC_COLOR;
   env->op_rgb[2] = GL_SRC_ALPHA;
   env->op_a[0] = GL_SRC_ALPHA;
   env->op_a[1] = GL_SRC_ALPHA;
   env->op_a[2] = GL_SRC_ALPHA;
   env->shift_rgb = 0;
   env->shift_a = 0;
}

struct comb {
   GLenum func;
   GLenum src[3];
   GLenum op[3];
};

/* Texture a source reads, false for a disabled crossbar unit */
struct tsrc {
   unsigned stage;
   GLenum base;
};

static bool
tex_of(GLenum src, unsigned unit, const struct sis315_texsrc *ts,
       struct tsrc *t)
{
   unsigned u = unit;

   if (src >= GL_TEXTURE0 && src < GL_TEXTURE0 + SIS315_TEXENV_UNITS)
      u = src - GL_TEXTURE0;
   else if (src != GL_TEXTURE)
      return true;
   if (ts->stage[u] < 0)
      return false;
   t->stage = ts->stage[u];
   t->base = ts->base[u];
   return true;
}

static bool
is_tex(GLenum src)
{
   return src == GL_TEXTURE ||
          (src >= GL_TEXTURE0 && src < GL_TEXTURE0 + SIS315_TEXENV_UNITS);
}

static bool
has_alpha(GLenum base)
{
   return base != GL_RGB && base != GL_LUMINANCE;
}

static bool
has_color(GLenum base)
{
   return base != GL_ALPHA;
}

static void
set1(struct comb *c, GLenum func, GLenum s0, GLenum o0)
{
   c->func = func;
   c->src[0] = s0;
   c->op[0] = o0;
}

static void
set2(struct comb *c, GLenum func, GLenum s0, GLenum o0, GLenum s1, GLenum o1)
{
   set1(c, func, s0, o0);
   c->src[1] = s1;
   c->op[1] = o1;
}

/* GL 1.3 tables 3.22 / 3.23 as combine functions */
static void
legacy_env(GLenum mode, GLenum base, struct comb *rgb, struct comb *a)
{
   const GLenum P = GL_PREVIOUS, T = GL_TEXTURE, K = GL_CONSTANT;
   const GLenum C = GL_SRC_COLOR, A = GL_SRC_ALPHA;

   set1(rgb, GL_REPLACE, P, C);
   set1(a, GL_REPLACE, P, A);

   switch (mode) {
   case GL_REPLACE:
      if (has_color(base))
         set1(rgb, GL_REPLACE, T, C);
      if (has_alpha(base))
         set1(a, GL_REPLACE, T, A);
      break;
   case GL_MODULATE:
      if (has_color(base))
         set2(rgb, GL_MODULATE, P, C, T, C);
      if (has_alpha(base))
         set2(a, GL_MODULATE, P, A, T, A);
      break;
   case GL_DECAL:
      if (base == GL_RGB)
         set1(rgb, GL_REPLACE, T, C);
      else if (base == GL_RGBA) {
         set2(rgb, GL_INTERPOLATE, T, C, P, C);
         rgb->src[2] = T;
         rgb->op[2] = A;
      }
      break;
   case GL_BLEND:
      if (has_color(base)) {
         set2(rgb, GL_INTERPOLATE, K, C, P, C);
         rgb->src[2] = T;
         rgb->op[2] = C;
      }
      if (base == GL_INTENSITY) {
         set2(a, GL_INTERPOLATE, K, A, P, A);
         a->src[2] = T;
         a->op[2] = A;
      } else if (has_alpha(base)) {
         set2(a, GL_MODULATE, P, A, T, A);
      }
      break;
   case GL_ADD:
      if (has_color(base))
         set2(rgb, GL_ADD, P, C, T, C);
      if (base == GL_INTENSITY)
         set2(a, GL_ADD, P, A, T, A);
      else if (has_alpha(base))
         set2(a, GL_MODULATE, P, A, T, A);
      break;
   default:
      break;
   }
}

static unsigned
csrc(GLenum src, const struct tsrc *t)
{
   if (is_tex(src))
      return SIS315_CSRC_TEXTURE(t->stage);
   switch (src) {
   case GL_CONSTANT:      return SIS315_CSRC_CONST;
   case GL_PRIMARY_COLOR: return SIS315_CSRC_PRIMARY;
   default:               return SIS315_CSRC_PREVIOUS;
   }
}

/* Texture alpha of formats without alpha is one */
static unsigned
comb_carg(GLenum src, GLenum op, const struct tsrc *t)
{
   if (is_tex(src) && !has_alpha(t->base)) {
      if (op == GL_SRC_ALPHA)
         return SIS315_CARG_ONE;
      if (op == GL_ONE_MINUS_SRC_ALPHA)
         return SIS315_CARG_ZERO;
   }

   switch (op) {
   case GL_ONE_MINUS_SRC_COLOR:
      return SIS315_CARG(csrc(src, t), SIS315_COP_INV_COLOR);
   case GL_SRC_ALPHA:
      return SIS315_CARG(csrc(src, t), SIS315_COP_ALPHA);
   case GL_ONE_MINUS_SRC_ALPHA:
      return SIS315_CARG(csrc(src, t), SIS315_COP_INV_ALPHA);
   default:
      return SIS315_CARG(csrc(src, t), SIS315_COP_COLOR);
   }
}

static unsigned
comb_aarg(GLenum src, GLenum op, const struct tsrc *t)
{
   const bool inv = op == GL_ONE_MINUS_SRC_ALPHA;

   if (is_tex(src) && !has_alpha(t->base))
      return inv ? SIS315_AARG_ZERO : SIS315_AARG_ONE;
   return SIS315_AARG(csrc(src, t), inv);
}

/* Arguments a, b, c, d and subtract of a combine function */
static bool
comb_args(GLenum func, const unsigned *arg, unsigned zero, unsigned one,
          unsigned half, unsigned *out, bool *sub)
{
   *sub = false;
   switch (func) {
   case GL_REPLACE:
      out[0] = arg[0]; out[1] = zero; out[2] = one; out[3] = zero;
      return true;
   case GL_MODULATE:
      out[0] = arg[0]; out[1] = zero; out[2] = arg[1]; out[3] = zero;
      return true;
   case GL_ADD:
      out[0] = arg[0]; out[1] = arg[1]; out[2] = one; out[3] = zero;
      return true;
   case GL_ADD_SIGNED:
      out[0] = arg[0]; out[1] = half; out[2] = one; out[3] = arg[1];
      *sub = true;
      return true;
   case GL_INTERPOLATE:
      out[0] = arg[0]; out[1] = arg[1]; out[2] = arg[2]; out[3] = arg[1];
      *sub = true;
      return true;
   case GL_SUBTRACT:
      /* INFERRED from the formula, the ICD emits MODULATE for it */
      out[0] = arg[0]; out[1] = arg[1]; out[2] = one; out[3] = zero;
      *sub = true;
      return true;
   default:
      out[0] = arg[0]; out[1] = zero; out[2] = one; out[3] = zero;
      return false;
   }
}

bool
sis315_texenv_encode_unit(const struct sis315_texenv *env, unsigned unit,
                          const struct sis315_texsrc *src, uint32_t *color,
                          uint32_t *alpha)
{
   const GLenum base = src->base[unit];
   struct comb rgb = { 0 }, a = { 0 };
   struct tsrc ct[3], at[3];
   unsigned ca[3], aa[3], co[4], ao[4], i;
   bool exact = true, csub, asub, dot3 = false, off = false;

   if (env->mode == GL_COMBINE) {
      rgb.func = env->combine_rgb;
      a.func = env->combine_a;
      for (i = 0; i < 3; i++) {
         rgb.src[i] = env->src_rgb[i];
         rgb.op[i] = env->op_rgb[i];
         a.src[i] = env->src_a[i];
         a.op[i] = env->op_a[i];
      }
   } else {
      legacy_env(env->mode, base, &rgb, &a);
   }

   /* A disabled crossbar unit disables the stage's blending (ARB spec) */
   for (i = 0; i < 3; i++) {
      ct[i].stage = at[i].stage = 0;
      ct[i].base = at[i].base = GL_RGBA;
      off |= !tex_of(rgb.src[i], unit, src, &ct[i]);
      off |= !tex_of(a.src[i], unit, src, &at[i]);
   }
   if (off) {
      set1(&rgb, GL_REPLACE, GL_PREVIOUS, GL_SRC_COLOR);
      set1(&a, GL_REPLACE, GL_PREVIOUS, GL_SRC_ALPHA);
   }

   for (i = 0; i < 3; i++) {
      ca[i] = comb_carg(rgb.src[i], rgb.op[i], &ct[i]);
      aa[i] = comb_aarg(a.src[i], a.op[i], &at[i]);
   }

   if (rgb.func == GL_DOT3_RGB || rgb.func == GL_DOT3_RGBA) {
      /* TRACED DOT3_RGB: A, B = arguments 0, 1, [1:0] = 3 */
      co[0] = ca[0]; co[1] = ca[1]; co[2] = SIS315_CARG_ONE;
      co[3] = SIS315_CARG_ZERO;
      csub = false;
      dot3 = true;
   } else {
      exact = comb_args(rgb.func, ca, SIS315_CARG_ZERO, SIS315_CARG_ONE,
                        SIS315_CARG(SIS315_CSRC_HALF, 0), co, &csub);
   }

   exact &= comb_args(a.func, aa, SIS315_AARG_ZERO, SIS315_AARG_ONE,
                      SIS315_AARG(SIS315_CSRC_HALF, 0), ao, &asub);

   *color = sis315_comb_color(co[0], co[1], co[2], co[3], csub,
                              env->mode == GL_COMBINE && !off ? env->shift_rgb : 0,
                              dot3);
   *alpha = sis315_comb_alpha(ao[0], ao[1], ao[2], ao[3], asub,
                              env->mode == GL_COMBINE && !off ? env->shift_a : 0);

   /* TRACED DOT3_RGBA alpha word (default operands), fields OPEN */
   if (rgb.func == GL_DOT3_RGBA)
      *alpha = 0x1002d1c0;
   return exact;
}

bool
sis315_texenv_encode(const struct sis315_texenv *env, unsigned stage,
                     GLenum base, uint32_t *color, uint32_t *alpha)
{
   struct sis315_texsrc src;
   unsigned i;

   for (i = 0; i < SIS315_TEXENV_UNITS; i++) {
      src.stage[i] = -1;
      src.base[i] = 0;
   }
   src.stage[stage] = stage;
   src.base[stage] = base;
   return sis315_texenv_encode_unit(env, stage, &src, color, alpha);
}
