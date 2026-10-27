/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * New fixes:
 *	Daniel Borca <dborca@users.sourceforge.net>, 19 Jul 2004
 *
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Brian Paul <brianp@valinux.com>
 *
 */

#include <math.h>
#include <stdlib.h>

#include "main/enums.h"
#include "main/samplerobj.h"
#include "tdfx_regs.h"
#include "tdfx_state.h"
#include "tdfx_tex.h"
#include "tdfx_texman.h"
#include "tdfx_texstate.h"


/*
 * The texture environment is computed by the combine units (spec 8.20,
 * 8.67): each texture unit combines its texel (local) with the output of
 * the upstream unit (other), the FBI color and alpha combine units combine
 * the texture unit output (or color1) with the iterated color (local).
 * GL texture unit 0 is sampled by the upstream TMU1 when both are used.
 *
 * Combine unit functions, see SST_CU_*:
 */
#define CU_ZERO			SST_CU_ZERO_OTHER
#define CU_LOCAL		(SST_CU_ZERO_OTHER | SST_CU_ADD_CLOCAL)
#define CU_OTHER		SST_CU_MSEL(SST_CU_M_ZERO)
#define CU_OTHER_MUL_LOCAL	(SST_CU_MSEL(SST_CU_M_CLOCAL) | SST_CU_REVERSE_BLEND)
#define CU_OTHER_MUL_INV_LOCAL	SST_CU_MSEL(SST_CU_M_CLOCAL)
#define CU_OTHER_ADD_LOCAL	(SST_CU_MSEL(SST_CU_M_ZERO) | SST_CU_ADD_CLOCAL)
/* (other - local) * m + local */
#define CU_MIX(m)		(SST_CU_SUB_CLOCAL | SST_CU_MSEL(m) | \
				 SST_CU_REVERSE_BLEND | SST_CU_ADD_CLOCAL)
/* (other - local) * (1 - m) + local */
#define CU_MIX_INV(m)		(SST_CU_SUB_CLOCAL | SST_CU_MSEL(m) | \
				 SST_CU_ADD_CLOCAL)
/* local * (1 - m) */
#define CU_LOCAL_MUL_INV(m)	(SST_CU_ZERO_OTHER | SST_CU_SUB_CLOCAL | \
				 SST_CU_MSEL(m) | SST_CU_REVERSE_BLEND | \
				 SST_CU_ADD_CLOCAL)

/* the FBI alpha unit adds its local alpha with add_alocal, as Glide does */
#define FBI_ALPHA(f)		(((f) & SST_CU_ADD_CLOCAL) ? \
				 ((f) & ~SST_CU_ADD_CLOCAL) | SST_CU_ADD_ALOCAL : \
				 (f))

#define TEX_COMBINE(rgb, a)	(((rgb) << SST_TC_SHIFT) | ((a) << SST_TCA_SHIFT))


/* =============================================================
 * Voodoo3/Banshee texture environment, textureMode and fbzColorPath
 */

/* Effect of a texture environment on the color or alpha channel */
enum tdfx_env_effect {
   ENV_NONE,				/* not provided */
   ENV_KEEP,				/* previous */
   ENV_REPLACE,				/* texture */
   ENV_MODULATE,			/* previous * texture */
   ENV_ADD,				/* previous + texture */
   ENV_DECAL,				/* mix(previous, texture, texture alpha) */
   ENV_BLEND,				/* mix(previous, constant, texture) */
};

/* Value of a channel after the first texture unit */
enum tdfx_env_term {
   TERM_NONE,
   TERM_CF,				/* fragment color */
   TERM_T,				/* texture */
   TERM_CF_MUL_T,
   TERM_CF_ADD_T,
   TERM_MIXED,				/* depends on both otherwise */
};

/* FBI combine of the texture unit output with the fragment color */
enum tdfx_fbi_op {
   FBI_CF,
   FBI_TEX,
   FBI_MUL,
   FBI_ADD,
   FBI_CF_MUL_INV_TEX,
   FBI_DECAL,
   FBI_BLEND,				/* with color1 */
};

static GLboolean
formatHasAlpha( GLenum format )
{
   return format == GL_ALPHA || format == GL_LUMINANCE_ALPHA ||
	  format == GL_INTENSITY || format == GL_RGBA;
}

static enum tdfx_env_effect
envEffect( GLenum mode, GLenum format, GLboolean alpha )
{
   const GLboolean color = format != GL_ALPHA;
   const GLboolean hasAlpha = formatHasAlpha(format);

   switch (mode) {
   case GL_REPLACE:
      if (alpha)
	 return hasAlpha ? ENV_REPLACE : ENV_KEEP;
      return color ? ENV_REPLACE : ENV_KEEP;
   case GL_MODULATE:
      if (alpha)
	 return hasAlpha ? ENV_MODULATE : ENV_KEEP;
      return color ? ENV_MODULATE : ENV_KEEP;
   case GL_ADD:
      if (alpha)
	 return !hasAlpha ? ENV_KEEP : format == GL_INTENSITY ? ENV_ADD :
		ENV_MODULATE;
      return color ? ENV_ADD : ENV_KEEP;
   case GL_DECAL:
      if (alpha)
	 return ENV_KEEP;
      return format == GL_RGB ? ENV_REPLACE :
	     format == GL_RGBA ? ENV_DECAL : ENV_KEEP;
   case GL_BLEND:
      if (alpha)
	 return !hasAlpha ? ENV_KEEP : format == GL_INTENSITY ? ENV_BLEND :
		ENV_MODULATE;
      return color ? ENV_BLEND : ENV_KEEP;
   default:
      return ENV_NONE;
   }
}

static const GLuint fbiFunc[2][FBI_BLEND + 1] = {
   {
      [FBI_CF] = CU_LOCAL,
      [FBI_TEX] = CU_OTHER,
      [FBI_MUL] = CU_OTHER_MUL_LOCAL,
      [FBI_ADD] = CU_OTHER_ADD_LOCAL,
      [FBI_CF_MUL_INV_TEX] = CU_LOCAL_MUL_INV(SST_CU_M_TEXRGB),
      [FBI_DECAL] = CU_MIX(SST_CU_M_TEXA),
      [FBI_BLEND] = CU_MIX(SST_CU_M_TEXRGB),
   }, {
      [FBI_CF] = FBI_ALPHA(CU_LOCAL),
      [FBI_TEX] = CU_OTHER,
      [FBI_MUL] = CU_OTHER_MUL_LOCAL,
      [FBI_ADD] = FBI_ALPHA(CU_OTHER_ADD_LOCAL),
      [FBI_CF_MUL_INV_TEX] = FBI_ALPHA(CU_LOCAL_MUL_INV(SST_CU_M_TEXA)),
      [FBI_DECAL] = FBI_ALPHA(CU_MIX(SST_CU_M_TEXA)),
      [FBI_BLEND] = FBI_ALPHA(CU_MIX(SST_CU_M_TEXA)),
   },
};

static GLuint
fbzColorPathFor( const enum tdfx_fbi_op op[2] )
{
   GLuint fbzColorPath = (fbiFunc[0][op[0]] << SST_CC_SHIFT) |
			 (fbiFunc[1][op[1]] << SST_CCA_SHIFT);

   fbzColorPath |= (op[0] == FBI_BLEND ? SST_SELECT_COLOR1 : SST_SELECT_TREX)
		   << SST_RGBSELECT_SHIFT;
   fbzColorPath |= (op[1] == FBI_BLEND ? SST_SELECT_COLOR1 : SST_SELECT_TREX)
		   << SST_ASELECT_SHIFT;
   if (op[0] != FBI_CF || op[1] != FBI_CF)
      fbzColorPath |= SST_ENTEXTUREMAP;
   return fbzColorPath;
}

/* One texture on TMU0, combined with the fragment color by the FBI */
static GLboolean
envSingleVoodoo3( GLenum mode, GLenum format, GLuint *fbzColorPath,
		  GLuint *tmu0 )
{
   enum tdfx_fbi_op op[2];
   GLuint c;

   for (c = 0; c < 2; c++) {
      switch (envEffect(mode, format, c)) {
      case ENV_KEEP:
	 op[c] = FBI_CF;
	 break;
      case ENV_REPLACE:
	 op[c] = FBI_TEX;
	 break;
      case ENV_MODULATE:
	 op[c] = FBI_MUL;
	 break;
      case ENV_ADD:
	 op[c] = FBI_ADD;
	 break;
      case ENV_DECAL:
	 op[c] = FBI_DECAL;
	 break;
      case ENV_BLEND:
	 op[c] = FBI_BLEND;
	 break;
      default:
	 return GL_FALSE;
      }
   }

   *fbzColorPath = fbzColorPathFor(op);
   *tmu0 = TEX_COMBINE(CU_LOCAL, CU_LOCAL);
   return GL_TRUE;
}

/*
 * Two textures: TMU1 passes texture 0, TMU0 combines it with texture 1 and
 * the FBI with the fragment color.  Provided are the environments which
 * factor into that order; constant colors are only available to the FBI.
 */
static GLboolean
envDoubleVoodoo3( struct gl_context *ctx, GLenum format0, GLenum format1,
		  GLuint *fbzColorPath, GLuint *tmu0, GLuint *tmu1 )
{
   const struct gl_fixedfunc_texture_unit *u1 = &ctx->Texture.FixedFuncUnit[1];
   const GLenum mode0 = ctx->Texture.FixedFuncUnit[0].EnvMode;
   enum tdfx_fbi_op op[2];
   GLuint func[2], c;

   for (c = 0; c < 2; c++) {
      enum tdfx_env_effect e0 = envEffect(mode0, format0, c);
      enum tdfx_env_effect e1 = envEffect(u1->EnvMode, format1, c);
      enum tdfx_env_term t;
      GLboolean constZero;

      switch (e0) {
      case ENV_KEEP:
	 t = TERM_CF;
	 break;
      case ENV_REPLACE:
	 t = TERM_T;
	 break;
      case ENV_MODULATE:
	 t = TERM_CF_MUL_T;
	 break;
      case ENV_ADD:
	 t = TERM_CF_ADD_T;
	 break;
      case ENV_DECAL:
      case ENV_BLEND:
	 t = TERM_MIXED;
	 break;
      default:
	 return GL_FALSE;
      }

      /* blending with a zero constant scales by one minus the texture */
      constZero = c ? u1->EnvColor[3] == 0.0f :
		  u1->EnvColor[0] == 0.0f && u1->EnvColor[1] == 0.0f &&
		  u1->EnvColor[2] == 0.0f;

      if (e1 == ENV_REPLACE) {
	 func[c] = CU_LOCAL;
	 op[c] = FBI_TEX;
      } else if (e1 == ENV_KEEP && t != TERM_MIXED) {
	 func[c] = CU_OTHER;
	 op[c] = t == TERM_CF ? FBI_CF : t == TERM_T ? FBI_TEX :
		 t == TERM_CF_MUL_T ? FBI_MUL : FBI_ADD;
      } else if (e1 == ENV_MODULATE && t == TERM_CF) {
	 func[c] = CU_LOCAL;
	 op[c] = FBI_MUL;
      } else if (e1 == ENV_MODULATE && (t == TERM_T || t == TERM_CF_MUL_T)) {
	 func[c] = CU_OTHER_MUL_LOCAL;
	 op[c] = t == TERM_T ? FBI_TEX : FBI_MUL;
      } else if (e1 == ENV_ADD && t == TERM_CF) {
	 func[c] = CU_LOCAL;
	 op[c] = FBI_ADD;
      } else if (e1 == ENV_ADD && (t == TERM_T || t == TERM_CF_ADD_T)) {
	 func[c] = CU_OTHER_ADD_LOCAL;
	 op[c] = t == TERM_T ? FBI_TEX : FBI_ADD;
      } else if (e1 == ENV_BLEND && constZero && t == TERM_CF) {
	 func[c] = CU_LOCAL;
	 op[c] = FBI_CF_MUL_INV_TEX;
      } else if (e1 == ENV_BLEND && constZero &&
		 (t == TERM_T || t == TERM_CF_MUL_T)) {
	 func[c] = CU_OTHER_MUL_INV_LOCAL;
	 op[c] = t == TERM_T ? FBI_TEX : FBI_MUL;
      } else if (e1 == ENV_DECAL && t == TERM_T) {
	 func[c] = CU_MIX_INV(SST_CU_M_ALOCAL);
	 op[c] = FBI_TEX;
      } else if (e1 == ENV_DECAL && t == TERM_CF) {
	 /* the FBI mixes by the alpha of texture 1, passed by TMU0 */
	 func[c] = CU_LOCAL;
	 op[c] = FBI_DECAL;
      } else if (e1 == ENV_DECAL && t == TERM_CF_MUL_T &&
		 TDFX_CONTEXT(ctx)->texEnvApprox) {
	 /* approximation: the fragment color also scales texture 1 */
	 func[c] = CU_MIX_INV(SST_CU_M_ALOCAL);
	 op[c] = FBI_MUL;
      } else {
	 return GL_FALSE;
      }
   }

   /* the FBI decal needs the alpha of TMU0's own texture */
   if (op[0] == FBI_DECAL) {
      if (op[1] != FBI_CF)
	 return GL_FALSE;
      func[1] = CU_LOCAL;
   }

   *fbzColorPath = fbzColorPathFor(op);
   *tmu0 = TEX_COMBINE(func[0], func[1]);
   *tmu1 = TEX_COMBINE(CU_LOCAL, CU_LOCAL);
   return GL_TRUE;
}


/* =============================================================
 * VSA-100 texture environment, textureMode and combineMode
 *
 * The VSA-100 texture units extend the combine units with operand
 * selects and inversions in combineMode (Glide3 h5 sources), they
 * compute ((a) + (b)) * c + d on iterated, texel, upstream and constant
 * colors.  The FBI passes the result on.
 */

enum tdfx_src {
   SRC_ZERO,
   SRC_ITER_RGB, SRC_ITER_A,		/* iterated color */
   SRC_LOCAL_RGB, SRC_LOCAL_A,		/* texel */
   SRC_OTHER_RGB, SRC_OTHER_A,		/* upstream unit */
   SRC_CONST_RGB, SRC_CONST_A,		/* chromaKey/chromaRange constant */
   SRC_B,				/* operand b, for c and d */
   SRC_COUNT
};

enum tdfx_src_mode {
   MODE_ZERO,
   MODE_X,
   MODE_NEG_X,
   MODE_ONE_MINUS_X,
   MODE_X_MINUS_HALF,
};

struct tdfx_cu_ext {
   GLubyte a, a_mode, b, b_mode, c, d;
   GLboolean c_invert;
   GLuint shift;
};

struct tdfx_env_ext {
   struct tdfx_cu_ext rgb, a;
};

/* Select codes, -1 where the operand can not be selected */
static const signed char tcOther[SRC_COUNT] = {
   -1, 4, 5, 2, 3, 0, 1, 6, 7, -1,
};
static const signed char tcLocal[SRC_COUNT] = {
   -1, 4, 5, 0, 1, 2, 3, 6, 7, -1,
};
/* mselect, values >= 8 are the combineMode mselect 7 extension + 8 */
static const signed char tcMsel[SRC_COUNT] = {
   SST_CU_M_ZERO, 8 + 4, 8 + 5, 8 + 0, SST_CU_M_ALOCAL, 8 + 2,
   SST_CU_M_AOTHER, 8 + 6, 8 + 7, SST_CU_M_CLOCAL,
};
static const signed char tcaOther[SRC_COUNT] = {
   -1, -1, 2, -1, 1, -1, 0, -1, 3, -1,
};
static const signed char tcaLocal[SRC_COUNT] = {
   -1, -1, 2, -1, 0, -1, 1, -1, 3, -1,
};
static const signed char tcaMsel[SRC_COUNT] = {
   SST_CU_M_ZERO, -1, SST_CU_M_ITERA, -1, SST_CU_M_ALOCAL, -1,
   SST_CU_M_AOTHER, -1, SST_CU_M_EXT, SST_CU_M_CLOCAL,
};

static const GLubyte invertOther[] = {
   [MODE_ZERO] = SST_CM_INVERT_OTHER_X,
   [MODE_X] = SST_CM_INVERT_OTHER_X,
   [MODE_NEG_X] = SST_CM_INVERT_OTHER_ZERO_MINUS_X,
   [MODE_ONE_MINUS_X] = SST_CM_INVERT_OTHER_ONE_MINUS_X,
   [MODE_X_MINUS_HALF] = SST_CM_INVERT_OTHER_X_MINUS_HALF,
};
static const GLubyte invertLocal[] = {
   [MODE_ZERO] = SST_CM_INVERT_LOCAL_X,
   [MODE_X] = SST_CM_INVERT_LOCAL_X,
   [MODE_NEG_X] = SST_CM_INVERT_LOCAL_ZERO_MINUS_X,
   [MODE_ONE_MINUS_X] = SST_CM_INVERT_LOCAL_ONE_MINUS_X,
   [MODE_X_MINUS_HALF] = SST_CM_INVERT_LOCAL_X_MINUS_HALF,
};

/*
 * Combine unit controls and combineMode bits of one channel, alpha
 * selects the alpha unit.  Returns GL_FALSE if d can not be added.
 */
static GLboolean
encodeCombineExt( const struct tdfx_cu_ext *u, GLboolean alpha,
		  GLuint *func, GLuint *cm )
{
   const signed char *other = alpha ? tcaOther : tcOther;
   const signed char *local = alpha ? tcaLocal : tcLocal;
   const signed char *msel = alpha ? tcaMsel : tcMsel;
   GLuint aMode = other[u->a] < 0 ? MODE_ZERO : u->a_mode;
   GLuint bMode = local[u->b] < 0 ? MODE_ZERO : u->b_mode;
   GLuint f = 0, m = 0;

   if (aMode == MODE_ZERO)
      f |= SST_CU_ZERO_OTHER;
   else
      m |= other[u->a];
   if (bMode != MODE_ZERO) {
      f |= SST_CU_SUB_CLOCAL;
      m |= local[u->b] << (alpha ? 2 : 3);
   }

   if (msel[u->c] < 0)
      return GL_FALSE;
   if (msel[u->c] >= 8) {
      f |= SST_CU_MSEL(SST_CU_M_EXT);
      m |= (msel[u->c] - 8) << 6;
   } else {
      f |= SST_CU_MSEL(msel[u->c]);
   }
   if (!u->c_invert)
      f |= SST_CU_REVERSE_BLEND;

   /* d is the texel alpha, the iterated color or operand b */
   if (u->d == SRC_LOCAL_A)
      f |= SST_CU_ADD_ALOCAL;
   else if (u->d == (alpha ? SRC_ITER_A : SRC_ITER_RGB))
      f |= SST_CU_ADD_CLOCAL | SST_CU_ADD_ALOCAL;
   else if (u->d == SRC_B)
      f |= SST_CU_ADD_CLOCAL;
   else if (u->d != SRC_ZERO)
      return GL_FALSE;

   *func = f;
   if (alpha)
      *cm = (m << 16) |
	    (invertOther[aMode] << SST_CM_A_INVERT_OTHER_SHIFT) |
	    (invertLocal[bMode] << SST_CM_A_INVERT_LOCAL_SHIFT) |
	    (MIN2(u->shift, 2) << SST_CM_A_OUTSHIFT_SHIFT);
   else
      *cm = m |
	    (invertOther[aMode] << SST_CM_C_INVERT_OTHER_SHIFT) |
	    (invertLocal[bMode] << SST_CM_C_INVERT_LOCAL_SHIFT) |
	    (MIN2(u->shift, 2) << SST_CM_C_OUTSHIFT_SHIFT);
   return GL_TRUE;
}

static GLboolean
usesConst( const struct tdfx_cu_ext *u )
{
   return u->a == SRC_CONST_RGB || u->a == SRC_CONST_A ||
	  u->b == SRC_CONST_RGB || u->b == SRC_CONST_A ||
	  u->c == SRC_CONST_RGB || u->c == SRC_CONST_A;
}

static GLboolean
encodeEnvExt( const struct tdfx_env_ext *env, GLuint *texMode, GLuint *cm )
{
   GLuint fc, fa, cmc, cma;

   if (!encodeCombineExt(&env->rgb, GL_FALSE, &fc, &cmc) ||
       !encodeCombineExt(&env->a, GL_TRUE, &fa, &cma))
      return GL_FALSE;

   *texMode = TEX_COMBINE(fc, fa);
   *cm = cmc | cma | SST_CM_USE_COMBINE_MODE;
   /* the constant color comes from chromaKey and chromaRange */
   if (usesConst(&env->rgb) || usesConst(&env->a))
      *cm |= SST_CM_DISABLE_CHROMA_SUBSTITUTION;
   return GL_TRUE;
}

static void
setCU( struct tdfx_cu_ext *u, GLubyte a, GLubyte aMode, GLubyte b,
       GLubyte bMode, GLubyte c, GLboolean cInvert, GLubyte d )
{
   u->a = a;
   u->a_mode = aMode;
   u->b = b;
   u->b_mode = bMode;
   u->c = c;
   u->c_invert = cInvert;
   u->d = d;
   u->shift = 0;
}

/* Passes a, the factor is one minus zero */
#define PASS(u, a)	setCU(u, a, MODE_X, SRC_ZERO, MODE_ZERO, SRC_ZERO, \
			      GL_TRUE, SRC_ZERO)
/* a * c */
#define MUL(u, a, c)	setCU(u, a, MODE_X, SRC_ZERO, MODE_ZERO, c, \
			      GL_FALSE, SRC_ZERO)
/* a + b */
#define ADD(u, a, b)	setCU(u, a, MODE_X, b, MODE_X, SRC_ZERO, GL_TRUE, \
			      SRC_ZERO)
/* (a - b) * c + b */
#define MIX(u, a, b, c)	setCU(u, a, MODE_X, b, MODE_NEG_X, c, GL_FALSE, \
			      SRC_B)

/* The color of an alpha texture is zero, its texels hold alpha in RGB */
static GLubyte
argSource( GLenum source, GLenum operand, GLboolean alpha, GLenum format,
	   GLubyte prevRGB, GLubyte prevA )
{
   alpha = alpha || operand == GL_SRC_ALPHA ||
	   operand == GL_ONE_MINUS_SRC_ALPHA;

   switch (source) {
   case GL_TEXTURE:
      if (!alpha && format == GL_ALPHA)
	 return SRC_ZERO;
      return alpha ? SRC_LOCAL_A : SRC_LOCAL_RGB;
   case GL_CONSTANT:
      return alpha ? SRC_CONST_A : SRC_CONST_RGB;
   case GL_PRIMARY_COLOR:
      return alpha ? SRC_ITER_A : SRC_ITER_RGB;
   case GL_PREVIOUS:
      return alpha ? prevA : prevRGB;
   default:
      return SRC_ZERO;
   }
}

static GLboolean
operandInverted( GLenum operand )
{
   return operand == GL_ONE_MINUS_SRC_COLOR ||
	  operand == GL_ONE_MINUS_SRC_ALPHA;
}

/* GL_COMBINE of one channel */
static GLboolean
envCombineExt( const struct gl_tex_env_combine_state *cmb, GLboolean alpha,
	       GLenum format, GLubyte prevRGB, GLubyte prevA,
	       struct tdfx_cu_ext *u )
{
   const GLenum mode = alpha ? cmb->ModeA : cmb->ModeRGB;
   const GLenum16 *src = alpha ? cmb->SourceA : cmb->SourceRGB;
   const GLenum16 *op = alpha ? cmb->OperandA : cmb->OperandRGB;
   GLubyte arg[3];
   GLuint i;

   for (i = 0; i < 3; i++)
      arg[i] = argSource(src[i], op[i], alpha, format, prevRGB, prevA);

   /* one minus a zero operand can not be selected */
   for (i = 0; i < 2; i++)
      if (arg[i] == SRC_ZERO && operandInverted(op[i]))
	 return GL_FALSE;

   switch (mode) {
   case GL_REPLACE:
      setCU(u, arg[0], operandInverted(op[0]) ? MODE_ONE_MINUS_X : MODE_X,
	    SRC_ZERO, MODE_ZERO, SRC_ZERO, GL_TRUE, SRC_ZERO);
      break;
   case GL_MODULATE:
      setCU(u, arg[0], operandInverted(op[0]) ? MODE_ONE_MINUS_X : MODE_X,
	    SRC_ZERO, MODE_ZERO, arg[1], operandInverted(op[1]), SRC_ZERO);
      break;
   case GL_ADD:
      setCU(u, arg[0], operandInverted(op[0]) ? MODE_ONE_MINUS_X : MODE_X,
	    arg[1], operandInverted(op[1]) ? MODE_ONE_MINUS_X : MODE_X,
	    SRC_ZERO, GL_TRUE, SRC_ZERO);
      break;
   case GL_ADD_SIGNED:
      /* one operand takes the - 1/2, which needs a plain one */
      if (!operandInverted(op[0]))
	 setCU(u, arg[0], MODE_X_MINUS_HALF, arg[1],
	       operandInverted(op[1]) ? MODE_ONE_MINUS_X : MODE_X,
	       SRC_ZERO, GL_TRUE, SRC_ZERO);
      else if (!operandInverted(op[1]))
	 setCU(u, arg[0], MODE_ONE_MINUS_X, arg[1], MODE_X_MINUS_HALF,
	       SRC_ZERO, GL_TRUE, SRC_ZERO);
      else
	 return GL_FALSE;
      break;
   case GL_SUBTRACT:
      if (operandInverted(op[1]))
	 return GL_FALSE;
      setCU(u, arg[0], operandInverted(op[0]) ? MODE_ONE_MINUS_X : MODE_X,
	    arg[1], MODE_NEG_X, SRC_ZERO, GL_TRUE, SRC_ZERO);
      break;
   case GL_INTERPOLATE:
      /* (arg0 - arg1) * arg2 + arg1 */
      if (operandInverted(op[1]))
	 return GL_FALSE;
      setCU(u, arg[0], operandInverted(op[0]) ? MODE_ONE_MINUS_X : MODE_X,
	    arg[1], MODE_NEG_X, arg[2], operandInverted(op[2]), SRC_B);
      break;
   default:
      return GL_FALSE;
   }

   u->shift = alpha ? cmb->ScaleShiftA : cmb->ScaleShiftRGB;
   return GL_TRUE;
}

/*
 * Texture environment of one VSA-100 texture unit, the previous color is
 * the iterated one or the output of the upstream unit.
 */
static GLboolean
envNapalm( const struct gl_fixedfunc_texture_unit *texUnit, GLenum format,
	   GLboolean first, struct tdfx_env_ext *env )
{
   const GLubyte prgb = first ? SRC_ITER_RGB : SRC_OTHER_RGB;
   const GLubyte pa = first ? SRC_ITER_A : SRC_OTHER_A;
   const GLboolean hasAlpha = formatHasAlpha(format);

   switch (texUnit->EnvMode) {
   case GL_REPLACE:
      PASS(&env->rgb, format == GL_ALPHA ? prgb : SRC_LOCAL_RGB);
      PASS(&env->a, hasAlpha ? SRC_LOCAL_A : pa);
      break;
   case GL_MODULATE:
      if (format == GL_ALPHA)
	 PASS(&env->rgb, prgb);
      else
	 MUL(&env->rgb, prgb, SRC_LOCAL_RGB);
      if (hasAlpha)
	 MUL(&env->a, SRC_LOCAL_A, pa);
      else
	 PASS(&env->a, pa);
      break;
   case GL_DECAL:
      if (format == GL_RGBA)
	 MIX(&env->rgb, SRC_LOCAL_RGB, prgb, SRC_LOCAL_A);
      else if (format == GL_RGB)
	 PASS(&env->rgb, SRC_LOCAL_RGB);
      else
	 PASS(&env->rgb, prgb);
      PASS(&env->a, pa);
      break;
   case GL_BLEND:
      if (format == GL_ALPHA)
	 PASS(&env->rgb, prgb);
      else
	 MIX(&env->rgb, SRC_CONST_RGB, prgb, SRC_LOCAL_RGB);
      if (format == GL_INTENSITY)
	 MIX(&env->a, SRC_CONST_A, pa, SRC_LOCAL_A);
      else if (hasAlpha)
	 MUL(&env->a, SRC_LOCAL_A, pa);
      else
	 PASS(&env->a, pa);
      break;
   case GL_ADD:
      if (format == GL_ALPHA)
	 PASS(&env->rgb, prgb);
      else
	 ADD(&env->rgb, prgb, SRC_LOCAL_RGB);
      if (format == GL_INTENSITY)
	 ADD(&env->a, pa, SRC_LOCAL_A);
      else if (hasAlpha)
	 MUL(&env->a, SRC_LOCAL_A, pa);
      else
	 PASS(&env->a, pa);
      break;
   case GL_COMBINE:
      if (!envCombineExt(&texUnit->Combine, GL_FALSE, format, prgb, pa,
			 &env->rgb) ||
	  !envCombineExt(&texUnit->Combine, GL_TRUE, format, prgb, pa,
			 &env->a))
	 return GL_FALSE;
      break;
   default:
      return GL_FALSE;
   }
   return GL_TRUE;
}


/* =============================================================
 * Texture units
 */

static GLuint
envColor( const struct gl_fixedfunc_texture_unit *texUnit )
{
   GLubyte c[4];

   CLAMPED_FLOAT_TO_UBYTE(c[0], texUnit->EnvColor[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], texUnit->EnvColor[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], texUnit->EnvColor[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], texUnit->EnvColor[3]);
   return TDFX_PACK_ARGB(c[0], c[1], c[2], c[3]);
}

static GLfloat
unitLodBias( struct gl_context *ctx, GLuint unit )
{
   return ctx->Texture.Unit[unit].LodBias +
	  _mesa_get_samplerobj(ctx, unit)->Attrib.LodBias;
}

/*
 * textureMode and tLOD of a texture (spec 8.67, 8.68).  The LOD index 0
 * is the 256x256 level, 2048x2048 with the VSA-100 tBig mode; all levels
 * are addressed from texBaseAddr.
 */
static void
setupTMU( tdfxContextPtr fxMesa, GLuint tmu, struct gl_texture_object *tObj,
	  GLuint unit, GLuint combine, GLuint cm, GLuint lodMode )
{
   struct gl_context *ctx = &fxMesa->glCtx;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, unit);
   struct tdfx_hw_state *hw = &fxMesa->hw;
   const tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);
   const GLboolean tBig = ti->largeLog2 > 8;
   const GLint top = tBig ? 11 : 8;
   const GLint largeLod = top - ti->largeLog2;
   const GLint smallLod = ti->mipmap ? top - ti->smallLog2 : largeLod;
   /* LOD dither adds 3/8 on average (spec 5.86), mostly taken back */
   const GLint lodBias = lroundf(CLAMP(unitLodBias(ctx, unit), -8.0f, 7.75f) *
				 4.0f) - ((lodMode & SST_TLODDITHER) ? 1 : 0);
   GLint lodMin = largeLod << SST_LOD_FRACBITS;
   GLint lodMax = smallLod << SST_LOD_FRACBITS;
   GLuint lod;

   /* GL_TEXTURE_MIN/MAX_LOD clamp lambda inside the uploaded levels */
   if (ti->mipmap) {
      const GLint lo = lodMin, hi = lodMax;

      lodMin = CLAMP(lo + lroundf(CLAMP(samp->Attrib.MinLod, 0.0f, 16.0f) * 4.0f),
		     lo, hi);
      lodMax = CLAMP(lo + lroundf(CLAMP(samp->Attrib.MaxLod, 0.0f, 16.0f) * 4.0f),
		     lodMin, hi);
   }

   lod = ((GLuint) lodMin << SST_LODMIN_SHIFT) |
	 ((GLuint) lodMax << SST_LODMAX_SHIFT) | ti->lod |
	 (((GLuint) lodBias & 0x3f) << SST_LODBIAS_SHIFT) |
	 ((GLuint) abs(ti->aspect) << SST_LOD_ASPECT_SHIFT) |
	 (ti->aspect > 0 ? SST_LOD_S_IS_WIDER : 0) |
	 (tBig ? SST_TBIG : 0) | (lodMode & SST_LOD_ODD);

   tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_TEXTUREMODE),
	       SST_TPERSP_ST | SST_TCLAMPW | ti->mode |
	       ((GLuint) ti->format << SST_TFORMAT_SHIFT) | combine |
	       (lodMode & (SST_TLODDITHER | SST_TRILINEAR)));
   tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_TLOD), lod);
   tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_TDETAIL), 0);
   tdfx_hw_set_bo(hw, TDFX_R_TMU(tmu, TDFX_T_TEXBASEADDR),
		  TDFX_IS_CVG(fxMesa) ? ti->tmu_bo[tmu] : ti->bo,
		  (GLuint) ti->tex_base);
   if (TDFX_IS_NAPALM(fxMesa))
      tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_COMBINEMODE), cm);
}

/*
 * An idle unit samples the 1x1 level of a small null texture and outputs
 * zero, the downstream unit does not use it.
 */
static void
idleTMU( tdfxContextPtr fxMesa, GLuint tmu )
{
   struct tdfx_hw_state *hw = &fxMesa->hw;
   const int64_t off = tdfx_tex_level_offset(0, 0);

   tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_TEXTUREMODE),
	       SST_TPERSP_ST | SST_TCLAMPW |
	       (SST_TEXFMT_ALPHA_8 << SST_TFORMAT_SHIFT) |
	       TEX_COMBINE(CU_ZERO, CU_ZERO));
   tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_TLOD), SST_TLOD_MINMAX_INT(8, 8));
   tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_TDETAIL), 0);
   tdfx_hw_set_bo(hw, TDFX_R_TMU(tmu, TDFX_T_TEXBASEADDR), hw->null_tex[tmu],
		  (GLuint) -(int32_t) (off & ~15));
   if (TDFX_IS_NAPALM(fxMesa))
      tdfx_hw_set(hw, TDFX_R_TMU(tmu, TDFX_T_COMBINEMODE), 0);
}

static void
setConstant( tdfxContextPtr fxMesa, GLuint tmu, GLuint color )
{
   tdfx_hw_set(&fxMesa->hw, TDFX_R_TMU(tmu, TDFX_T_CHROMAKEY), color);
   tdfx_hw_set(&fxMesa->hw, TDFX_R_TMU(tmu, TDFX_T_CHROMARANGE), color);
}

static GLboolean
prepareTexture( struct gl_context *ctx, GLuint unit, GLuint tmu )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[unit]._Current;

   if (!tdfxTexValidate(ctx, tObj, unit)) {
      if (TDFX_DEBUG & DEBUG_VERBOSE_FALL)
	 fprintf(stderr, "tdfx: unit %u texture %u not valid\n", unit, tObj->Name);
      return GL_FALSE;
   }
   if (tdfxTMUploadTexture(fxMesa, tObj, tmu)) {
      if (TDFX_DEBUG & DEBUG_VERBOSE_FALL)
	 fprintf(stderr, "tdfx: unit %u texture %u upload to TMU%u failed\n",
		 unit, tObj->Name, tmu);
      return GL_FALSE;
   }
   return GL_TRUE;
}

static GLenum
baseFormat( struct gl_context *ctx, GLuint unit )
{
   const struct gl_texture_object *tObj = ctx->Texture.Unit[unit]._Current;

   return tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;
}

/* One GL texture unit, sampled by TMU0 */
static GLboolean setupTextureSingleTMU( struct gl_context *ctx, GLuint unit )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[unit];
   struct gl_texture_object *tObj = ctx->Texture.Unit[unit]._Current;
   const tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);
   GLuint fbzColorPath, combine, cm = 0;
   GLenum format;

   if (!prepareTexture(ctx, unit, 0))
      return GL_FALSE;
   format = baseFormat(ctx, unit);

   if (TDFX_IS_NAPALM(fxMesa)) {
      struct tdfx_env_ext env;

      if (!envNapalm(texUnit, format, GL_TRUE, &env) ||
	  !encodeEnvExt(&env, &combine, &cm))
	 return GL_FALSE;
      fbzColorPath = SST_ENTEXTUREMAP |
		     (SST_SELECT_TREX << SST_RGBSELECT_SHIFT) |
		     (SST_SELECT_TREX << SST_ASELECT_SHIFT) |
		     (CU_OTHER << SST_CC_SHIFT) | (CU_OTHER << SST_CCA_SHIFT);
      setConstant(fxMesa, 0, (cm & SST_CM_DISABLE_CHROMA_SUBSTITUTION) ?
		  envColor(texUnit) : 0);
   } else {
      if (!envSingleVoodoo3(texUnit->EnvMode, format, &fbzColorPath, &combine))
	 return GL_FALSE;
      if (texUnit->EnvMode == GL_BLEND)
	 tdfx_hw_set(&fxMesa->hw, TDFX_R_COLOR1, envColor(texUnit));
   }

   /* Glide one pass trilinear: TMU1 samples the odd levels, TMU0 the even
    * ones and blends by the LOD fraction; else LOD dither.  It reads finer
    * levels (Q3 640x480 37.2 -> 34.4 fps), so only with texture_lod_blend
    */
   if (ti->mipmap && ti->lodBlend && fxMesa->texLodBlend && ti->smallLog2 < ti->largeLog2 &&
       fxMesa->hw.num_tmus > 1 && !TDFX_IS_NAPALM(fxMesa) &&
       combine == TEX_COMBINE(CU_LOCAL, CU_LOCAL) &&
       prepareTexture(ctx, unit, 1)) {
      setupTMU(fxMesa, 0, tObj, unit,
	       TEX_COMBINE(CU_MIX(SST_CU_M_LODFRAC), CU_MIX(SST_CU_M_LODFRAC)),
	       cm, SST_TRILINEAR);
      setupTMU(fxMesa, 1, tObj, unit, TEX_COMBINE(CU_LOCAL, CU_LOCAL), 0,
	       SST_TRILINEAR | SST_LOD_ODD);
   } else {
      setupTMU(fxMesa, 0, tObj, unit, combine, cm,
	       ti->mipmap && ti->lodBlend && fxMesa->texLodBlend ? SST_TLODDITHER : 0);
      if (fxMesa->hw.num_tmus > 1)
	 idleTMU(fxMesa, 1);
   }
   tdfx_hw_set(&fxMesa->hw, TDFX_R_FBZCOLORPATH,
	       fbzColorPath | SST_PARMADJUST);

   fxMesa->sScale0 = ti->sScale;
   fxMesa->tScale0 = ti->tScale;
   return GL_TRUE;
}

/* Two GL texture units, GL unit 0 is sampled by the upstream TMU1 */
static GLboolean setupTextureDoubleTMU( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct gl_texture_object *tObj0 = ctx->Texture.Unit[0]._Current;
   struct gl_texture_object *tObj1 = ctx->Texture.Unit[1]._Current;
   GLuint fbzColorPath, combine0, combine1, cm0 = 0, cm1 = 0;
   GLenum format0, format1;

   if (!prepareTexture(ctx, 0, 1) || !prepareTexture(ctx, 1, 0))
      return GL_FALSE;
   format0 = baseFormat(ctx, 0);
   format1 = baseFormat(ctx, 1);

   if (TDFX_IS_NAPALM(fxMesa)) {
      struct tdfx_env_ext env0, env1;

      if (!envNapalm(&ctx->Texture.FixedFuncUnit[0], format0, GL_TRUE,
		     &env1) ||
	  !envNapalm(&ctx->Texture.FixedFuncUnit[1], format1, GL_FALSE,
		     &env0) ||
	  !encodeEnvExt(&env1, &combine1, &cm1) ||
	  !encodeEnvExt(&env0, &combine0, &cm0))
	 return GL_FALSE;
      fbzColorPath = SST_ENTEXTUREMAP |
		     (SST_SELECT_TREX << SST_RGBSELECT_SHIFT) |
		     (SST_SELECT_TREX << SST_ASELECT_SHIFT) |
		     (CU_OTHER << SST_CC_SHIFT) | (CU_OTHER << SST_CCA_SHIFT);
      setConstant(fxMesa, 1, (cm1 & SST_CM_DISABLE_CHROMA_SUBSTITUTION) ?
		  envColor(&ctx->Texture.FixedFuncUnit[0]) : 0);
      setConstant(fxMesa, 0, (cm0 & SST_CM_DISABLE_CHROMA_SUBSTITUTION) ?
		  envColor(&ctx->Texture.FixedFuncUnit[1]) : 0);
   } else {
      if (!envDoubleVoodoo3(ctx, format0, format1, &fbzColorPath,
			    &combine0, &combine1))
	 return GL_FALSE;
   }

   setupTMU(fxMesa, 0, tObj1, 1, combine0, cm0,
	    TDFX_TEXTURE_DATA(tObj1)->mipmap && TDFX_TEXTURE_DATA(tObj1)->lodBlend &&
	    fxMesa->texLodBlend ?
	    SST_TLODDITHER : 0);
   setupTMU(fxMesa, 1, tObj0, 0, combine1, cm1,
	    TDFX_TEXTURE_DATA(tObj0)->mipmap && TDFX_TEXTURE_DATA(tObj0)->lodBlend &&
	    fxMesa->texLodBlend ?
	    SST_TLODDITHER : 0);
   tdfx_hw_set(&fxMesa->hw, TDFX_R_FBZCOLORPATH,
	       fbzColorPath | SST_PARMADJUST);

   fxMesa->sScale0 = TDFX_TEXTURE_DATA(tObj1)->sScale;
   fxMesa->tScale0 = TDFX_TEXTURE_DATA(tObj1)->tScale;
   fxMesa->sScale1 = TDFX_TEXTURE_DATA(tObj0)->sScale;
   fxMesa->tScale1 = TDFX_TEXTURE_DATA(tObj0)->tScale;
   return GL_TRUE;
}


static GLboolean
unitIs2D(struct gl_context *ctx, GLuint unit)
{
   const struct gl_texture_object *tObj = ctx->Texture.Unit[unit]._Current;

   return tObj && (tObj->Target == GL_TEXTURE_1D ||
                   tObj->Target == GL_TEXTURE_2D);
}


void
tdfxUpdateTextureState( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const GLboolean t0 = unitIs2D(ctx, 0);
   const GLboolean t1 = fxMesa->haveTwoTMUs && unitIs2D(ctx, 1);
   GLboolean ok;

   if (t0 && !ctx->Texture.Unit[1]._Current) {
      ok = setupTextureSingleTMU(ctx, 0);
   }
   else if (!ctx->Texture.Unit[0]._Current && t1) {
      ok = setupTextureSingleTMU(ctx, 1);
   }
   else if (t0 && t1) {
      ok = setupTextureDoubleTMU(ctx);
   }
   else {
      /* the iterated color, cube, rectangle and 3D textures by swrast */
      tdfx_hw_set(&fxMesa->hw, TDFX_R_FBZCOLORPATH,
		  (CU_LOCAL << SST_CC_SHIFT) |
		  (FBI_ALPHA(CU_LOCAL) << SST_CCA_SHIFT) |
		  SST_PARMADJUST);
      ok = !ctx->Texture.Unit[0]._Current && !ctx->Texture.Unit[1]._Current;
   }

   if (!ok && (TDFX_DEBUG & DEBUG_VERBOSE_FALL)) {
      GLuint u;

      for (u = 0; u < 2; u++) {
	 const struct gl_texture_object *tObj = ctx->Texture.Unit[u]._Current;

	 if (tObj)
	    fprintf(stderr, "tdfx: unit %u target %s env %s format %s\n", u,
		    _mesa_enum_to_string(tObj->Target),
		    _mesa_enum_to_string(ctx->Texture.FixedFuncUnit[u].EnvMode),
		    _mesa_enum_to_string(tObj->Image[0][tObj->Attrib.BaseLevel] ?
		       tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat : 0));
      }
   }
   FALLBACK(fxMesa, TDFX_FALLBACK_TEXTURE_ENV, !ok);
}
