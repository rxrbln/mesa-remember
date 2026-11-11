/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file impact_texext.c
 * Texture extensions of libGLcore's IMPACT string for 2/4 MiB TRAM (3D
 * command reference §5.14), opt-in IMPACT_DEBUG=texext:
 * SGIS_texture_select (DUAL/QUAD internal formats stored as LA / RGBA,
 * the group picked by the 0x111 channel select), SGIS_detail_texture (a
 * second TRAM image of 128² or 256², register 0x192, the 0x181 level code
 * and the 0x194 LOD function table) and SGI_texture_color_table (the RE
 * table 0x15c/0x15d and 0x111 bits 15:12).  Mesa 21.3 has none of these:
 * the driver hooks the exec dispatch entries in front of the previous ones
 * (impact_imaging.c's or Mesa's) and keeps the state.
 * SGIS_texture_filter4 (libGLcore: host software path) and
 * SGIX_pixel_texture are not done.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "glapi/glapi.h"
#include "main/glheader.h"
#include "main/context.h"
#include "main/dispatch.h"
#include "main/extensions.h"
#include "main/format_utils.h"
#include "main/glformats.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pack.h"
#include "main/pbo.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "util/u_math.h"

#include "impact_context.h"
#include "impact_texext.h"

#define TCT_MAX 256

struct impact_texext {
   struct gl_texture_object *detail;	/* DETAIL_TEXTURE_2D_SGIS binding */
   struct gl_texture_object *detail0;	/* the default detail texture */
   bool tct_on;
   GLenum tct_ifmt, tct_base;
   GLint tct_width;
   GLfloat tct_scale[4], tct_bias[4];
   GLfloat tct_rgba[TCT_MAX][4];
   GLenum proxy_ifmt;
   GLint proxy_width;
   struct { GLbitfield mask; bool tct_on; struct gl_texture_object *detail; }
      attr[MAX_ATTRIB_STACK_DEPTH];
   uint32_t dtab[IMPACT_DETAIL_ENTRIES];	/* 0x194 table the board holds */
   bool dtab_valid;
   unsigned attr_depth;
   char *ext;
};

#define PREV_LIST(X) \
   X(Enable, (GLenum)) X(Disable, (GLenum)) \
   X(GetBooleanv, (GLenum, GLboolean *)) X(GetIntegerv, (GLenum, GLint *)) \
   X(GetFloatv, (GLenum, GLfloat *)) X(GetDoublev, (GLenum, GLdouble *)) \
   X(PushAttrib, (GLbitfield)) X(PopAttrib, (void)) \
   X(BindTexture, (GLenum, GLuint)) X(DeleteTextures, (GLsizei, const GLuint *)) \
   X(TexImage1D, (GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const GLvoid *)) \
   X(TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *)) \
   X(TexImage3D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *)) \
   X(TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)) \
   X(CopyTexImage1D, (GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLint)) \
   X(CopyTexImage2D, (GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint)) \
   X(CopyTexSubImage2D, (GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei)) \
   X(GetTexImage, (GLenum, GLint, GLenum, GLenum, GLvoid *)) \
   X(GetTexLevelParameteriv, (GLenum, GLint, GLenum, GLint *)) \
   X(GetTexLevelParameterfv, (GLenum, GLint, GLenum, GLfloat *)) \
   X(TexParameteri, (GLenum, GLenum, GLint)) X(TexParameterf, (GLenum, GLenum, GLfloat)) \
   X(TexParameteriv, (GLenum, GLenum, const GLint *)) \
   X(TexParameterfv, (GLenum, GLenum, const GLfloat *)) \
   X(GetTexParameteriv, (GLenum, GLenum, GLint *)) \
   X(GetTexParameterfv, (GLenum, GLenum, GLfloat *)) \
   X(ColorTable, (GLenum, GLenum, GLsizei, GLenum, GLenum, const GLvoid *)) \
   X(ColorTableParameterfv, (GLenum, GLenum, const GLfloat *)) \
   X(ColorTableParameteriv, (GLenum, GLenum, const GLint *)) \
   X(CopyColorTable, (GLenum, GLenum, GLint, GLint, GLsizei)) \
   X(GetColorTable, (GLenum, GLenum, GLenum, GLvoid *)) \
   X(GetColorTableParameterfv, (GLenum, GLenum, GLfloat *)) \
   X(GetColorTableParameteriv, (GLenum, GLenum, GLint *))

static struct {
#define PREV_FIELD(name, args) void (GLAPIENTRYP name) args;
   PREV_LIST(PREV_FIELD)
#undef PREV_FIELD
   GLboolean (GLAPIENTRYP IsEnabled)(GLenum);
} prev;

static inline struct impact_texext *
TX(struct gl_context *ctx)
{
   return IMPACT_CONTEXT(ctx)->tx;
}

static inline struct impact_texext_obj *
EXT(const struct gl_texture_object *t)
{
   return &((struct impact_texture_object *) t)->ext;
}

/* ------------------------------------------------------------------ */
/* SGIS_texture_select: storage of the DUAL / QUAD formats [T: sel-*] */

static GLenum
sel_storage(GLenum f)
{
   switch (f) {
   case GL_DUAL_ALPHA4_SGIS: case GL_DUAL_LUMINANCE4_SGIS: case GL_DUAL_INTENSITY4_SGIS:
      return GL_LUMINANCE4_ALPHA4;
   case GL_DUAL_ALPHA8_SGIS: case GL_DUAL_LUMINANCE8_SGIS: case GL_DUAL_INTENSITY8_SGIS:
      return GL_LUMINANCE8_ALPHA8;
   case GL_DUAL_ALPHA12_SGIS: case GL_DUAL_LUMINANCE12_SGIS: case GL_DUAL_INTENSITY12_SGIS:
      return GL_LUMINANCE12_ALPHA12;
   case GL_DUAL_ALPHA16_SGIS: case GL_DUAL_LUMINANCE16_SGIS: case GL_DUAL_INTENSITY16_SGIS:
      return GL_LUMINANCE16_ALPHA16;
   case GL_DUAL_LUMINANCE_ALPHA4_SGIS: case GL_QUAD_ALPHA4_SGIS:
   case GL_QUAD_LUMINANCE4_SGIS: case GL_QUAD_INTENSITY4_SGIS:
      return GL_RGBA4;
   case GL_DUAL_LUMINANCE_ALPHA8_SGIS: case GL_QUAD_ALPHA8_SGIS:
   case GL_QUAD_LUMINANCE8_SGIS: case GL_QUAD_INTENSITY8_SGIS:
      return GL_RGBA8;
   default:
      return 0;
   }
}

bool
impact_texext_select(const struct gl_texture_object *t, struct impact_texsel *s)
{
   const GLenum f = EXT(t)->sel_ifmt[MIN2(t->Attrib.BaseLevel, MAX_TEXTURE_LEVELS - 1)];

   if (!f)
      return false;
   s->dual = f <= GL_DUAL_LUMINANCE_ALPHA8_SGIS;
   s->view = f == GL_DUAL_LUMINANCE_ALPHA4_SGIS || f == GL_DUAL_LUMINANCE_ALPHA8_SGIS;
   s->alpha = (f >= GL_DUAL_ALPHA4_SGIS && f <= GL_DUAL_ALPHA16_SGIS) ||
              f == GL_QUAD_ALPHA4_SGIS || f == GL_QUAD_ALPHA8_SGIS;
   if (s->alpha)
      s->map = 0x200;
   else if ((f >= GL_DUAL_INTENSITY4_SGIS && f <= GL_DUAL_INTENSITY16_SGIS) ||
            f == GL_QUAD_INTENSITY4_SGIS || f == GL_QUAD_INTENSITY8_SGIS)
      s->map = 0x600;
   else
      s->map = 0x400;
   return true;
}

static struct gl_texture_object *
current(struct gl_context *ctx, GLenum target)
{
   switch (target) {
   case GL_TEXTURE_1D: case GL_TEXTURE_2D: case GL_TEXTURE_3D:
      return _mesa_get_current_tex_object(ctx, target);
   case GL_DETAIL_TEXTURE_2D_SGIS:
      return TX(ctx)->detail;
   default:
      return NULL;
   }
}

static void
sel_record(struct gl_context *ctx, GLenum target, GLint level, GLenum f)
{
   struct gl_texture_object *t;

   if (_mesa_is_proxy_texture(target) || level < 0 || level >= MAX_TEXTURE_LEVELS)
      return;
   t = current(ctx, target);
   if (t)
      EXT(t)->sel_ifmt[level] = f;
}

/* ------------------------------------------------------------------ */
/* SGIS_detail_texture: commands on DETAIL_TEXTURE_2D_SGIS run on the
 * detail object bound to TEXTURE_2D for the call
 */

#define OBJ_SWAP(ctx, obj, call) do { \
   struct gl_texture_object *saved_ = NULL; \
   _mesa_reference_texobj(&saved_, _mesa_get_current_tex_object(ctx, GL_TEXTURE_2D)); \
   _mesa_bind_texture(ctx, GL_TEXTURE_2D, obj); \
   call; \
   _mesa_bind_texture(ctx, GL_TEXTURE_2D, saved_); \
   _mesa_reference_texobj(&saved_, NULL); \
} while (0)
#define DETAIL_SWAP(ctx, call) OBJ_SWAP(ctx, TX(ctx)->detail, call)

static void GLAPIENTRY
tx_BindTexture(GLenum target, GLuint name)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_texext *tx = TX(ctx);
   struct gl_texture_object *t;

   if (target != GL_DETAIL_TEXTURE_2D_SGIS) {
      t = name ? _mesa_lookup_texture(ctx, name) : NULL;
      /* detail and 2D objects are separate sets (vendor: INVALID_OPERATION [T]) */
      if (t && EXT(t)->detail_obj) {
         _mesa_error(ctx, GL_INVALID_OPERATION, "glBindTexture(detail texture)");
         return;
      }
      prev.BindTexture(target, name);
      return;
   }
   if (!name) {
      t = tx->detail0;
   } else {
      t = _mesa_lookup_texture(ctx, name);
      if (t && !EXT(t)->detail_obj && t->Target) {
         _mesa_error(ctx, GL_INVALID_OPERATION, "glBindTexture(DETAIL_TEXTURE_2D_SGIS)");
         return;
      }
      if (!t) {
         t = _mesa_lookup_or_create_texture(ctx, GL_TEXTURE_2D, name, false, false,
                                            "glBindTexture");
         if (!t)
            return;
      }
   }
   FLUSH_VERTICES(ctx, _NEW_TEXTURE_OBJECT, GL_TEXTURE_BIT);
   EXT(t)->detail_obj = true;
   /* a glGenTextures name gets its 2D initialisation by a bind */
   if (!t->Target)
      OBJ_SWAP(ctx, t, (void) 0);
   _mesa_reference_texobj(&tx->detail, t);
   IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
}

static void GLAPIENTRY
tx_DeleteTextures(GLsizei n, const GLuint *names)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_texext *tx = TX(ctx);
   GLsizei i;

   for (i = 0; names && i < n; i++)
      if (names[i] && tx->detail && tx->detail->Name == names[i])
         _mesa_reference_texobj(&tx->detail, tx->detail0);
   prev.DeleteTextures(n, names);
}

static bool
detail_size_ok(GLint level, GLsizei w, GLsizei h, GLint border)
{
   /* level 0, no border, 128² or 256² (mgrTM_TexImage2D_setup 0x0d978a68 [S, T]) */
   return !level && !border && w == h && (w == 128 || w == 256);
}

static void GLAPIENTRY
tx_TexImage1D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLint border,
              GLenum format, GLenum type, const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);
   const GLenum s = sel_storage(ifmt);

   prev.TexImage1D(target, level, s ? s : ifmt, w, border, format, type, pixels);
   sel_record(ctx, target, level, s ? ifmt : 0);
}

static void GLAPIENTRY
tx_TexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
              GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);
   const GLenum s = sel_storage(ifmt);

   if (target == GL_DETAIL_TEXTURE_2D_SGIS) {
      if (!detail_size_ok(level, w, h, border)) {
         _mesa_error(ctx, GL_INVALID_VALUE, "glTexImage2D(DETAIL_TEXTURE_2D_SGIS size)");
         return;
      }
      DETAIL_SWAP(ctx, prev.TexImage2D(GL_TEXTURE_2D, level, s ? s : ifmt, w, h, border,
                                       format, type, pixels));
   } else {
      prev.TexImage2D(target, level, s ? s : ifmt, w, h, border, format, type, pixels);
   }
   sel_record(ctx, target, level, s ? ifmt : 0);
}

static void GLAPIENTRY
tx_TexImage3D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
              GLsizei d, GLint border, GLenum format, GLenum type,
              const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);
   const GLenum s = sel_storage(ifmt);

   prev.TexImage3D(target, level, s ? s : ifmt, w, h, d, border, format, type, pixels);
   sel_record(ctx, target, level, s ? ifmt : 0);
}

static void GLAPIENTRY
tx_CopyTexImage1D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
                  GLsizei w, GLint border)
{
   GET_CURRENT_CONTEXT(ctx);
   const GLenum s = sel_storage(ifmt);

   prev.CopyTexImage1D(target, level, s ? s : ifmt, x, y, w, border);
   sel_record(ctx, target, level, s ? ifmt : 0);
}

static void GLAPIENTRY
tx_CopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
                  GLsizei w, GLsizei h, GLint border)
{
   GET_CURRENT_CONTEXT(ctx);
   const GLenum s = sel_storage(ifmt);

   if (target == GL_DETAIL_TEXTURE_2D_SGIS) {
      if (!detail_size_ok(level, w, h, border)) {
         _mesa_error(ctx, GL_INVALID_VALUE, "glCopyTexImage2D(DETAIL_TEXTURE_2D_SGIS size)");
         return;
      }
      DETAIL_SWAP(ctx, prev.CopyTexImage2D(GL_TEXTURE_2D, level, s ? s : ifmt, x, y, w, h,
                                           border));
   } else {
      prev.CopyTexImage2D(target, level, s ? s : ifmt, x, y, w, h, border);
   }
   sel_record(ctx, target, level, s ? ifmt : 0);
}

static void GLAPIENTRY
tx_TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w,
                 GLsizei h, GLenum format, GLenum type, const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);

   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.TexSubImage2D(GL_TEXTURE_2D, level, x, y, w, h, format, type, pixels));
   else
      prev.TexSubImage2D(target, level, x, y, w, h, format, type, pixels);
}

static void GLAPIENTRY
tx_CopyTexSubImage2D(GLenum target, GLint level, GLint xo, GLint yo, GLint x,
                     GLint y, GLsizei w, GLsizei h)
{
   GET_CURRENT_CONTEXT(ctx);

   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.CopyTexSubImage2D(GL_TEXTURE_2D, level, xo, yo, x, y, w, h));
   else
      prev.CopyTexSubImage2D(target, level, xo, yo, x, y, w, h);
}

static void GLAPIENTRY
tx_GetTexImage(GLenum target, GLint level, GLenum format, GLenum type, GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);

   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.GetTexImage(GL_TEXTURE_2D, level, format, type, pixels));
   else
      prev.GetTexImage(target, level, format, type, pixels);
}

static bool
level_ifmt(struct gl_context *ctx, GLenum target, GLint level, GLenum pname, GLint *v)
{
   const struct gl_texture_object *t;

   if ((pname != GL_TEXTURE_INTERNAL_FORMAT) || level < 0 || level >= MAX_TEXTURE_LEVELS)
      return false;
   t = current(ctx, target);
   if (!t || !EXT(t)->sel_ifmt[level])
      return false;
   *v = EXT(t)->sel_ifmt[level];
   return true;
}

static void GLAPIENTRY
tx_GetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);

   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.GetTexLevelParameteriv(GL_TEXTURE_2D, level, pname, params));
   else
      prev.GetTexLevelParameteriv(target, level, pname, params);
   level_ifmt(ctx, target, level, pname, params);
}

static void GLAPIENTRY
tx_GetTexLevelParameterfv(GLenum target, GLint level, GLenum pname, GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLint v;

   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.GetTexLevelParameterfv(GL_TEXTURE_2D, level, pname, params));
   else
      prev.GetTexLevelParameterfv(target, level, pname, params);
   if (level_ifmt(ctx, target, level, pname, &v))
      params[0] = (GLfloat) v;
}

/* TexParameter of the extensions: true when handled (vendor rules
 * __glMgrim_TexParameteriv [S, T: sel-err, dt-*])
 */
static bool
tex_param(struct gl_context *ctx, GLenum target, GLenum pname, GLfloat v)
{
   struct gl_texture_object *t;
   struct impact_texext_obj *e;

   switch (pname) {
   case GL_DUAL_TEXTURE_SELECT_SGIS:
   case GL_QUAD_TEXTURE_SELECT_SGIS:
   case GL_DETAIL_TEXTURE_LEVEL_SGIS:
   case GL_DETAIL_TEXTURE_MODE_SGIS:
      break;
   case GL_TEXTURE_MAG_FILTER:
      if (v == GL_LINEAR_DETAIL_ALPHA_SGIS && target == GL_TEXTURE_2D) {
         /* not taken by libGLcore [T: dt-alpha] */
         _mesa_error(ctx, GL_INVALID_ENUM, "glTexParameter(LINEAR_DETAIL_ALPHA_SGIS)");
         return true;
      }
      if (target == GL_TEXTURE_2D) {
         t = current(ctx, target);
         if (t) {
            FLUSH_VERTICES(ctx, 0, 0);
            EXT(t)->mag_detail = (v == GL_LINEAR_DETAIL_SGIS ||
                                  v == GL_LINEAR_DETAIL_COLOR_SGIS) ? (GLenum) v : 0;
            IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
         }
         if (v == GL_LINEAR_DETAIL_SGIS || v == GL_LINEAR_DETAIL_COLOR_SGIS) {
            prev.TexParameteri(target, pname, GL_LINEAR);
            return true;
         }
      }
      return false;
   default:
      return false;
   }
   t = current(ctx, target);
   if (!t || ((pname == GL_DETAIL_TEXTURE_LEVEL_SGIS || pname == GL_DETAIL_TEXTURE_MODE_SGIS) &&
              target != GL_TEXTURE_2D)) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glTexParameter(target)");
      return true;
   }
   e = EXT(t);
   switch (pname) {
   case GL_DUAL_TEXTURE_SELECT_SGIS:
   case GL_QUAD_TEXTURE_SELECT_SGIS: {
      const GLint n = pname == GL_DUAL_TEXTURE_SELECT_SGIS ? 2 : 4;

      if (v < 0 || v >= n || v != (GLint) v) {
         _mesa_error(ctx, GL_INVALID_VALUE, "glTexParameter(TEXTURE_SELECT)");
         return true;
      }
      FLUSH_VERTICES(ctx, 0, 0);
      if (n == 2)
         e->dual_sel = v;
      else
         e->quad_sel = v;
      break;
   }
   case GL_DETAIL_TEXTURE_LEVEL_SGIS:
      if (v > 0) {
         _mesa_error(ctx, GL_INVALID_VALUE, "glTexParameter(DETAIL_TEXTURE_LEVEL_SGIS)");
         return true;
      }
      FLUSH_VERTICES(ctx, 0, 0);
      e->detail_level = (GLint) v;
      break;
   case GL_DETAIL_TEXTURE_MODE_SGIS:
      /* ADD only (MODULATE: INVALID_ENUM [T: dt-mode-mod]) */
      if (v != GL_ADD)
         _mesa_error(ctx, GL_INVALID_ENUM, "glTexParameter(DETAIL_TEXTURE_MODE_SGIS)");
      return true;
   }
   IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
   return true;
}

static void GLAPIENTRY
tx_TexParameterf(GLenum target, GLenum pname, GLfloat param)
{
   GET_CURRENT_CONTEXT(ctx);

   if (tex_param(ctx, target, pname, param))
      return;
   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.TexParameterf(GL_TEXTURE_2D, pname, param));
   else
      prev.TexParameterf(target, pname, param);
}

static void GLAPIENTRY
tx_TexParameteri(GLenum target, GLenum pname, GLint param)
{
   GET_CURRENT_CONTEXT(ctx);

   if (tex_param(ctx, target, pname, (GLfloat) param))
      return;
   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.TexParameteri(GL_TEXTURE_2D, pname, param));
   else
      prev.TexParameteri(target, pname, param);
}

static void GLAPIENTRY
tx_TexParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);

   if (params && tex_param(ctx, target, pname, params[0]))
      return;
   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.TexParameterfv(GL_TEXTURE_2D, pname, params));
   else
      prev.TexParameterfv(target, pname, params);
}

static void GLAPIENTRY
tx_TexParameteriv(GLenum target, GLenum pname, const GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);

   if (params && pname != GL_TEXTURE_BORDER_COLOR &&
       tex_param(ctx, target, pname, (GLfloat) params[0]))
      return;
   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.TexParameteriv(GL_TEXTURE_2D, pname, params));
   else
      prev.TexParameteriv(target, pname, params);
}

/* GetTexParameter of the extensions, spec values (libGLcore answers
 * INVALID_ENUM for the detail level and mode [T: dt-get-default])
 */
static bool
get_tex_param(struct gl_context *ctx, GLenum target, GLenum pname, GLint *v)
{
   const struct gl_texture_object *t;

   switch (pname) {
   case GL_DUAL_TEXTURE_SELECT_SGIS: case GL_QUAD_TEXTURE_SELECT_SGIS:
   case GL_DETAIL_TEXTURE_LEVEL_SGIS: case GL_DETAIL_TEXTURE_MODE_SGIS:
   case GL_DETAIL_TEXTURE_FUNC_POINTS_SGIS: case GL_TEXTURE_MAG_FILTER:
      break;
   default:
      return false;
   }
   t = current(ctx, target);
   if (!t)
      return false;
   switch (pname) {
   case GL_DUAL_TEXTURE_SELECT_SGIS:
      *v = EXT(t)->dual_sel;
      return true;
   case GL_QUAD_TEXTURE_SELECT_SGIS:
      *v = EXT(t)->quad_sel;
      return true;
   case GL_DETAIL_TEXTURE_LEVEL_SGIS:
      *v = EXT(t)->detail_level;
      return true;
   case GL_DETAIL_TEXTURE_MODE_SGIS:
      *v = GL_ADD;
      return true;
   case GL_DETAIL_TEXTURE_FUNC_POINTS_SGIS:
      *v = EXT(t)->dfunc ? (GLint) EXT(t)->dfunc_n : 2;
      return true;
   default:
      if (!EXT(t)->mag_detail || t->Sampler.Attrib.MagFilter != GL_LINEAR)
         return false;
      *v = EXT(t)->mag_detail;
      return true;
   }
}

static void GLAPIENTRY
tx_GetTexParameteriv(GLenum target, GLenum pname, GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);

   if (get_tex_param(ctx, target, pname, params))
      return;
   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.GetTexParameteriv(GL_TEXTURE_2D, pname, params));
   else
      prev.GetTexParameteriv(target, pname, params);
}

static void GLAPIENTRY
tx_GetTexParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLint v;

   if (get_tex_param(ctx, target, pname, &v)) {
      params[0] = (GLfloat) v;
      return;
   }
   if (target == GL_DETAIL_TEXTURE_2D_SGIS)
      DETAIL_SWAP(ctx, prev.GetTexParameterfv(GL_TEXTURE_2D, pname, params));
   else
      prev.GetTexParameterfv(target, pname, params);
}

static void GLAPIENTRY
tx_DetailTexFuncSGIS(GLenum target, GLsizei n, const GLfloat *points)
{
   GET_CURRENT_CONTEXT(ctx);
   struct gl_texture_object *t;
   struct impact_texext_obj *e;
   GLfloat *p;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   /* TEXTURE_2D only (vendor INVALID_ENUM [T: dt-func-bad]) */
   if (target != GL_TEXTURE_2D) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glDetailTexFuncSGIS(target)");
      return;
   }
   if (n < 1 || !points) {
      _mesa_error(ctx, GL_INVALID_VALUE, "glDetailTexFuncSGIS(n)");
      return;
   }
   p = malloc(2 * n * sizeof(*p));
   if (!p) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "glDetailTexFuncSGIS");
      return;
   }
   memcpy(p, points, 2 * n * sizeof(*p));
   FLUSH_VERTICES(ctx, 0, 0);
   t = current(ctx, target);
   e = EXT(t);
   free(e->dfunc);
   e->dfunc = p;
   e->dfunc_n = n;
   IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
}

static void GLAPIENTRY
tx_GetDetailTexFuncSGIS(GLenum target, GLfloat *points)
{
   GET_CURRENT_CONTEXT(ctx);
   static const GLfloat def[4] = { 0.0f, 0.0f, -4.0f, 1.0f };
   const struct impact_texext_obj *e;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target != GL_TEXTURE_2D) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetDetailTexFuncSGIS(target)");
      return;
   }
   e = EXT(current(ctx, target));
   if (e->dfunc)
      memcpy(points, e->dfunc, 2 * e->dfunc_n * sizeof(*points));
   else
      memcpy(points, def, sizeof(def));
}

/* T[k] = log2((2k - 1) / 64) of the vendor's entry search (libGLcore
 * 0x0dac75c0, T[0] unused) [S]
 */
static const float detail_lod[IMPACT_DETAIL_ENTRIES] = {
   0.0f, -6.0f, -4.41504f, -3.67807f, -3.19265f, -2.83008f, -2.54057f, -2.29956f,
   -2.09311f, -1.91254f, -1.75207f, -1.60768f, -1.47644f, -1.35614f, -1.24511f,
   -1.14202f, -1.0458f, -0.955606f, -0.870717f, -0.790547f, -0.714598f,
   -0.642448f, -0.573735f, -0.508147f, -0.445411f, -0.38529f, -0.327575f,
   -0.27208f, -0.21864f, -0.16711f, -0.117357f, -0.069263f,
};

/* the table of the MakeCurrent stream [T: make-current] for the default function */
static const uint8_t detail_default[IMPACT_DETAIL_ENTRIES] = {
   31, 31, 31, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
   16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1,
};

/*
 * __glMgrim_DetailTexFuncSGIS [S, T: dt-func-*]: each point goes to the
 * entry k = the largest index >= 1 with T[k] <= LOD (else 0) as
 * trunc(value * 31.999); entries before the first point take its value,
 * entries between two points trunc(linear + 0.5) in single precision, the
 * ones after the last point its value, all held at 31
 */
void
impact_texext_detail_table(const struct gl_texture_object *t,
                           uint32_t tab[IMPACT_DETAIL_ENTRIES])
{
   const struct impact_texext_obj *e = EXT(t);
   int v[IMPACT_DETAIL_ENTRIES];
   int k, last = -1;
   unsigned i;

   if (!e->dfunc) {
      for (k = 0; k < IMPACT_DETAIL_ENTRIES; k++)
         tab[k] = detail_default[k];
      return;
   }
   for (k = 0; k < IMPACT_DETAIL_ENTRIES; k++)
      v[k] = -1;
   for (i = 0; i < e->dfunc_n; i++) {
      const float lod = e->dfunc[2 * i];
      int idx = 0, bit;

      for (bit = 16; bit; bit >>= 1)
         if (!(lod < detail_lod[idx | bit]))
            idx |= bit;
      v[idx] = (int) ((double) e->dfunc[2 * i + 1] * 31.999);
   }
   for (k = 0; k < IMPACT_DETAIL_ENTRIES; k++) {
      int a;

      if (v[k] < 0) {
         if (k == IMPACT_DETAIL_ENTRIES - 1 && last >= 0)
            for (a = last + 1; a < IMPACT_DETAIL_ENTRIES; a++)
               v[a] = MIN2(v[last], 31);
         continue;
      }
      if (last < 0) {
         for (a = 0; a < k; a++)
            v[a] = MIN2(v[k], 31);
      } else {
         float f = (float) v[last];
         const float step = ((float) v[k] - f) / (float) (k - last);

         for (a = last; a < k; a++, f += step) {
            const int r = (int) ((double) f + 0.5);

            v[a] = r < 32 ? r : 31;
         }
      }
      last = k;
   }
   for (k = 0; k < IMPACT_DETAIL_ENTRIES; k++)
      tab[k] = v[k] < 0 ? 0 : (uint32_t) v[k];
}

/* __glMgrim_DetailTexFuncSGIS 0x0d97b380 / mgrTM_DrawSetup 0x0d99fa64: 2 x
 * the last nonzero entry; the default function 0 [S, T: dtl-2lv, dtl-6lv-lmn-256:
 * 0x183 1 / 0xf805]
 */
uint32_t
impact_texext_detail_r183(const struct gl_texture_object *t)
{
   uint32_t tab[IMPACT_DETAIL_ENTRIES];
   int k;

   if (!EXT(t)->dfunc)
      return 0;
   impact_texext_detail_table(t, tab);
   for (k = IMPACT_DETAIL_ENTRIES - 1; k > 0 && !tab[k]; k--)
      ;
   return (uint32_t) (2 * k) << 10;
}

bool
impact_texext_dtab_send(struct impact_context *imp,
                        const uint32_t tab[IMPACT_DETAIL_ENTRIES])
{
   struct impact_texext *tx = imp->tx;

   if (tx->dtab_valid && !memcmp(tx->dtab, tab, sizeof(tx->dtab)))
      return false;
   memcpy(tx->dtab, tab, sizeof(tx->dtab));
   tx->dtab_valid = true;
   return true;
}

void
impact_texext_clobber(struct impact_context *imp)
{
   if (imp->tx)
      imp->tx->dtab_valid = false;
}

/* Detail level code of 0x181 bits 18:16 (__glMgrim_TexParameteriv
 * 0x0d976e44: -5 1, -4 2, -3 3, -2..0 4, below 0 [S, T: dt-level-*])
 */
static unsigned
detail_code(GLint level)
{
   const GLint c = level + 6;

   return c <= 0 ? 0 : MIN2(c, 4);
}

/* Spec conditions: LINEAR_DETAIL(_COLOR) on a 2D texture, the detail
 * image defined, both base levels of the same internal format
 */
struct gl_texture_object *
impact_texext_detail(struct impact_context *imp, const struct gl_texture_object *t,
                     unsigned *code)
{
   const struct impact_texext *tx = imp->tx;
   const struct gl_texture_image *b, *d;
   const struct impact_texext_obj *e;

   if (!tx || !tx->detail || t->Target != GL_TEXTURE_2D)
      return NULL;
   e = EXT(t);
   if (!e->mag_detail || t->Sampler.Attrib.MagFilter != GL_LINEAR)
      return NULL;
   b = t->Image[0][t->Attrib.BaseLevel];
   d = tx->detail->Image[0][0];
   if (!b || !d || !d->Width || b->InternalFormat != d->InternalFormat ||
       EXT(t)->sel_ifmt[t->Attrib.BaseLevel] != EXT(tx->detail)->sel_ifmt[0])
      return NULL;
   /* the selected groups too (texture_select dependency) */
   if (EXT(t)->sel_ifmt[t->Attrib.BaseLevel] &&
       (e->dual_sel != EXT(tx->detail)->dual_sel || e->quad_sel != EXT(tx->detail)->quad_sel))
      return NULL;
   /* libGLcore samples it with base level 0 and a level 1 image, used or
    * not (mgrTM_DrawSetup 0x0d99f6c4 / 0x0d99f6d0 [S, T: dtl-1lv, dtl-2lv])
    */
   *code = t->Attrib.BaseLevel || !t->Image[0][1] ? 0 : detail_code(e->detail_level);
   return tx->detail;
}

/* ------------------------------------------------------------------ */
/* SGI_texture_color_table */

/*
 * 0x111 bits 15:12 by the table's base format (mgrTM_SendTexmode1
 * 0x0d9a0b14 [S, T: tct-*-on-*]): RGBA, RGB, LUMINANCE 0xe, ALPHA 1,
 * LUMINANCE_ALPHA 9, INTENSITY 0xe on RGB texels else 9; with an LA or
 * INTENSITY table luminance texels lose mapping 0x400, intensity ones
 * (0x600) take 0x200
 */
uint32_t
impact_texext_tct_bits(struct impact_context *imp, unsigned kind, uint32_t *clear)
{
   const struct impact_texext *tx = imp->tx;

   *clear = 0;
   if (!tx || !tx->tct_on || !tx->tct_width)
      return 0;
   switch (tx->tct_base) {
   case GL_ALPHA:
      return 0x1000;
   case GL_LUMINANCE_ALPHA:
   case GL_INTENSITY:
      *clear = 1;
      return tx->tct_base == GL_INTENSITY && kind == 2 ? 0xe000 : 0x9000;
   default:
      return 0xe000;
   }
}

static GLenum
tct_base(struct gl_context *ctx, GLenum ifmt)
{
   const GLint b = _mesa_base_tex_format(ctx, ifmt);

   switch (b) {
   case GL_ALPHA: case GL_LUMINANCE: case GL_LUMINANCE_ALPHA: case GL_INTENSITY:
   case GL_RGB: case GL_RGBA:
      return b;
   default:
      return 0;
   }
}

/*
 * The RE table (__glMgrLoadTextureColorLUT [S, T: tct-rgba-*]): 0x15c =
 * 0x90000000, then 256 bytes of red, of green, of blue, each entry 256 / n
 * times.  RGB / RGBA tables R, G, B; LUMINANCE L, L, L.  libGLcore loads
 * R, G, B for ALPHA / LA / INTENSITY too [T: tct-if-*], but the board's
 * alpha lookup (0x111 bits 12) reads the third table (board 2026-11-11:
 * alpha 127 = B[255] of gl-texext-check's table; libGLcore's LA data
 * layout L, 0, A [T: tct-fmt-la]): ALPHA A, A, A, LA L, L, A, INTENSITY
 * I, I, I [I]
 */
static void
tct_load(struct impact_context *imp)
{
   static const uint8_t comp[][3] = { { 0, 1, 2 }, { 0, 0, 0 }, { 3, 3, 3 }, { 0, 0, 3 } };
   struct impact_texext *tx = imp->tx;
   const uint32_t tag = imp->screen->ge_sym[78];
   const unsigned rep = TCT_MAX / tx->tct_width;
   const uint8_t *sel;
   uint32_t list[64][3];
   unsigned c, i, r, n = 0;

   switch (tx->tct_base) {
   case GL_LUMINANCE: case GL_INTENSITY:
      sel = comp[1];
      break;
   case GL_ALPHA:
      sel = comp[2];
      break;
   case GL_LUMINANCE_ALPHA:
      sel = comp[3];
      break;
   default:
      sel = comp[0];
      break;
   }
   impact_prim_close(imp);
   impact_reg1(&imp->cmd, 0x15c, 0x90000000, tag);
   for (c = 0; c < 3; c++) {
      for (i = 0; i < (unsigned) tx->tct_width; i++) {
         const GLfloat v = tx->tct_rgba[i][sel[c]];
         const uint32_t b = (uint32_t) (CLAMP(v, 0.0f, 1.0f) * 255.0f + 0.5f);

         for (r = 0; r < rep; r++) {
            list[n][0] = 0x15d;
            list[n][1] = b;
            list[n][2] = tag;
            if (++n == ARRAY_SIZE(list)) {
               impact_reglist(&imp->cmd, list, n);
               n = 0;
            }
         }
      }
   }
   if (n)
      impact_reglist(&imp->cmd, list, n);
   imp->dirty |= IMPACT_ST_TEXTURE;
}

/* one row of n pixels of format / type <-> RGBA float (byte swapping as
 * the pixel store asks; luminance packs as R + G + B)
 */
static void
row_convert(struct gl_context *ctx, bool pack, GLsizei n, GLfloat *rgba, GLenum format,
            GLenum type, GLvoid *mem, const struct gl_pixelstore_attrib *ps)
{
   GLubyte *row = _mesa_image_address(1, ps, mem, n, 1, format, type, 0, 0, 0);
   const GLint size = _mesa_sizeof_packed_type(type);
   const GLint comps = n * _mesa_components_in_format(format);
   void *swapped = NULL;
   GLsizei i;

   if (pack) {
      if (format == GL_LUMINANCE || format == GL_LUMINANCE_ALPHA)
         for (i = 0; i < n; i++)
            rgba[4 * i] += rgba[4 * i + 1] + rgba[4 * i + 2];
      _mesa_format_convert(row, _mesa_format_from_format_and_type(format, type), 0,
                           rgba, RGBA32_FLOAT, 4 * sizeof(GLfloat) * n, n, 1, NULL);
      if (ps->SwapBytes && size == 2)
         _mesa_swap2((GLushort *) row, comps);
      else if (ps->SwapBytes && size == 4)
         _mesa_swap4((GLuint *) row, comps);
      return;
   }
   if (ps->SwapBytes && (size == 2 || size == 4)) {
      swapped = malloc(comps * size);
      if (swapped) {
         memcpy(swapped, row, comps * size);
         if (size == 2)
            _mesa_swap2((GLushort *) swapped, comps);
         else
            _mesa_swap4((GLuint *) swapped, comps);
         row = swapped;
      }
   }
   _mesa_format_convert(rgba, RGBA32_FLOAT, 4 * sizeof(GLfloat) * n, row,
                        _mesa_format_from_format_and_type(format, type), 0, n, 1, NULL);
   free(swapped);
}

/* the table's components of each entry (scaled, biased, clamped) */
static bool
tct_store(struct gl_context *ctx, GLenum target, GLenum ifmt, GLsizei width,
          const GLfloat *rgba, const char *where)
{
   struct impact_texext *tx = TX(ctx);
   const GLenum base = tct_base(ctx, ifmt);
   GLsizei i;
   unsigned c;

   if (!base) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(internalformat)", where);
      return false;
   }
   if (width < 0 || !util_is_power_of_two_or_zero(width)) {
      _mesa_error(ctx, GL_INVALID_VALUE, "%s(width)", where);
      return false;
   }
   if (target == GL_PROXY_TEXTURE_COLOR_TABLE_SGI) {
      /* 256 entries at most (__glMgrTextureColorTable [S, T: tct-proxy]) */
      tx->proxy_width = width <= TCT_MAX ? width : 0;
      tx->proxy_ifmt = width <= TCT_MAX ? ifmt : 0;
      return false;
   }
   if (width > TCT_MAX) {
      _mesa_error(ctx, GL_TABLE_TOO_LARGE, "%s(width)", where);
      return false;
   }
   FLUSH_VERTICES(ctx, 0, 0);
   if (!width || !rgba) {
      tx->tct_width = 0;
      IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
      return false;
   }
   tx->tct_ifmt = ifmt;
   tx->tct_base = base;
   tx->tct_width = width;
   for (i = 0; i < width; i++)
      for (c = 0; c < 4; c++)
         tx->tct_rgba[i][c] = CLAMP(rgba[4 * i + c] * tx->tct_scale[c] + tx->tct_bias[c],
                                    0.0f, 1.0f);
   return true;
}

static void GLAPIENTRY
tx_ColorTable(GLenum target, GLenum ifmt, GLsizei width, GLenum format,
              GLenum type, const GLvoid *table)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat *rgba = NULL;
   const GLvoid *src;

   if (target != GL_TEXTURE_COLOR_TABLE_SGI && target != GL_PROXY_TEXTURE_COLOR_TABLE_SGI) {
      prev.ColorTable(target, ifmt, width, format, type, table);
      return;
   }
   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target == GL_TEXTURE_COLOR_TABLE_SGI && width > 0 && width <= TCT_MAX) {
      if (_mesa_error_check_format_and_type(ctx, format, type)) {
         _mesa_error(ctx, GL_INVALID_ENUM, "glColorTable(format or type)");
         return;
      }
      src = _mesa_map_validate_pbo_source(ctx, 1, &ctx->Unpack, width, 1, 1, format, type,
                                          INT_MAX, table, "glColorTable");
      if (!src)
         return;
      rgba = malloc(4 * width * sizeof(*rgba));
      if (rgba)
         row_convert(ctx, false, width, rgba, format, type, (GLvoid *) src, &ctx->Unpack);
      _mesa_unmap_pbo_source(ctx, &ctx->Unpack);
      if (!rgba) {
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "glColorTable");
         return;
      }
   }
   if (tct_store(ctx, target, ifmt, width, rgba, "glColorTable"))
      tct_load(IMPACT_CONTEXT(ctx));
   free(rgba);
}

static void GLAPIENTRY
tx_CopyColorTable(GLenum target, GLenum ifmt, GLint x, GLint y, GLsizei width)
{
   GET_CURRENT_CONTEXT(ctx);
   struct gl_pixelstore_attrib save;
   GLfloat *rgba;

   if (target != GL_TEXTURE_COLOR_TABLE_SGI) {
      prev.CopyColorTable(target, ifmt, x, y, width);
      return;
   }
   if (width <= 0 || width > TCT_MAX) {
      tct_store(ctx, target, ifmt, width, NULL, "glCopyColorTable");
      return;
   }
   rgba = malloc(4 * width * sizeof(*rgba));
   if (!rgba) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "glCopyColorTable");
      return;
   }
   /* the row through glReadPixels at the default pack state */
   save = ctx->Pack;
   ctx->Pack = ctx->DefaultPacking;
   CALL_ReadPixels(ctx->Exec, (x, y, width, 1, GL_RGBA, GL_FLOAT, rgba));
   ctx->Pack = save;
   if (tct_store(ctx, target, ifmt, width, rgba, "glCopyColorTable"))
      tct_load(IMPACT_CONTEXT(ctx));
   free(rgba);
}

static bool
tct_param(struct gl_context *ctx, GLenum target, GLenum pname, const GLfloat *v)
{
   struct impact_texext *tx = TX(ctx);

   if (target != GL_TEXTURE_COLOR_TABLE_SGI)
      return false;
   switch (pname) {
   case GL_COLOR_TABLE_SCALE_SGI:
      memcpy(tx->tct_scale, v, sizeof(tx->tct_scale));
      return true;
   case GL_COLOR_TABLE_BIAS_SGI:
      memcpy(tx->tct_bias, v, sizeof(tx->tct_bias));
      return true;
   default:
      _mesa_error(ctx, GL_INVALID_ENUM, "glColorTableParameter(pname)");
      return true;
   }
}

static void GLAPIENTRY
tx_ColorTableParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);

   if (!tct_param(ctx, target, pname, params))
      prev.ColorTableParameterfv(target, pname, params);
}

static void GLAPIENTRY
tx_ColorTableParameteriv(GLenum target, GLenum pname, const GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat v[4];
   unsigned i;

   if (target != GL_TEXTURE_COLOR_TABLE_SGI) {
      prev.ColorTableParameteriv(target, pname, params);
      return;
   }
   for (i = 0; i < 4; i++)
      v[i] = (GLfloat) params[i];
   tct_param(ctx, target, pname, v);
}

/* the table's components as GetTexImage returns a texture of its base format */
static void GLAPIENTRY
tx_GetColorTable(GLenum target, GLenum format, GLenum type, GLvoid *table)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_texext *tx = TX(ctx);
   GLfloat (*rgba)[4];
   GLvoid *dst;
   GLint i;

   if (target != GL_TEXTURE_COLOR_TABLE_SGI) {
      prev.GetColorTable(target, format, type, table);
      return;
   }
   if (!tx->tct_width)
      return;
   rgba = malloc(tx->tct_width * sizeof(*rgba));
   if (!rgba) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "glGetColorTable");
      return;
   }
   for (i = 0; i < tx->tct_width; i++) {
      const GLfloat *e = tx->tct_rgba[i];

      switch (tx->tct_base) {
      case GL_ALPHA:
         rgba[i][0] = rgba[i][1] = rgba[i][2] = 0.0f;
         rgba[i][3] = e[3];
         break;
      case GL_LUMINANCE: case GL_INTENSITY:
         rgba[i][0] = e[0];
         rgba[i][1] = rgba[i][2] = 0.0f;
         rgba[i][3] = 1.0f;
         break;
      case GL_LUMINANCE_ALPHA:
         rgba[i][0] = e[0];
         rgba[i][1] = rgba[i][2] = 0.0f;
         rgba[i][3] = e[3];
         break;
      case GL_RGB:
         memcpy(rgba[i], e, 3 * sizeof(GLfloat));
         rgba[i][3] = 1.0f;
         break;
      default:
         memcpy(rgba[i], e, 4 * sizeof(GLfloat));
         break;
      }
   }
   dst = _mesa_map_validate_pbo_dest(ctx, 1, &ctx->Pack, tx->tct_width, 1, 1, format, type,
                                     INT_MAX, table, "glGetColorTable");
   if (dst) {
      row_convert(ctx, true, tx->tct_width, (GLfloat *) rgba, format, type, dst, &ctx->Pack);
      _mesa_unmap_pbo_dest(ctx, &ctx->Pack);
   }
   free(rgba);
}

static bool
tct_get_param(struct gl_context *ctx, GLenum target, GLenum pname, GLfloat *v)
{
   const struct impact_texext *tx = TX(ctx);
   const bool proxy = target == GL_PROXY_TEXTURE_COLOR_TABLE_SGI;
   const GLenum ifmt = proxy ? tx->proxy_ifmt : tx->tct_ifmt;
   const GLint width = proxy ? tx->proxy_width : tx->tct_width;
   const GLenum base = ifmt ? tct_base(ctx, ifmt) : 0;
   GLint bits = 0;

   switch (pname) {
   case GL_COLOR_TABLE_SCALE_SGI:
   case GL_COLOR_TABLE_BIAS_SGI:
      if (proxy)
         return false;
      memcpy(v, pname == GL_COLOR_TABLE_SCALE_SGI ? tx->tct_scale : tx->tct_bias,
             4 * sizeof(*v));
      return true;
   case GL_COLOR_TABLE_FORMAT_SGI:
      v[0] = ifmt ? ifmt : GL_RGBA;
      return true;
   case GL_COLOR_TABLE_WIDTH_SGI:
      v[0] = width;
      return true;
   /* 8 bits of the RE table per component of the base format */
   case GL_COLOR_TABLE_RED_SIZE_SGI: case GL_COLOR_TABLE_GREEN_SIZE_SGI:
   case GL_COLOR_TABLE_BLUE_SIZE_SGI:
      bits = base == GL_RGB || base == GL_RGBA;
      break;
   case GL_COLOR_TABLE_ALPHA_SIZE_SGI:
      bits = base == GL_ALPHA || base == GL_LUMINANCE_ALPHA || base == GL_RGBA;
      break;
   case GL_COLOR_TABLE_LUMINANCE_SIZE_SGI:
      bits = base == GL_LUMINANCE || base == GL_LUMINANCE_ALPHA;
      break;
   case GL_COLOR_TABLE_INTENSITY_SIZE_SGI:
      bits = base == GL_INTENSITY;
      break;
   default:
      return false;
   }
   v[0] = width ? 8 * bits : 0;
   return true;
}

static void GLAPIENTRY
tx_GetColorTableParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);

   if (target != GL_TEXTURE_COLOR_TABLE_SGI && target != GL_PROXY_TEXTURE_COLOR_TABLE_SGI) {
      prev.GetColorTableParameterfv(target, pname, params);
      return;
   }
   if (!tct_get_param(ctx, target, pname, params))
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetColorTableParameter(pname)");
}

static void GLAPIENTRY
tx_GetColorTableParameteriv(GLenum target, GLenum pname, GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat v[4];
   unsigned i, n = pname == GL_COLOR_TABLE_SCALE_SGI || pname == GL_COLOR_TABLE_BIAS_SGI ? 4 : 1;

   if (target != GL_TEXTURE_COLOR_TABLE_SGI && target != GL_PROXY_TEXTURE_COLOR_TABLE_SGI) {
      prev.GetColorTableParameteriv(target, pname, params);
      return;
   }
   if (!tct_get_param(ctx, target, pname, v)) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetColorTableParameter(pname)");
      return;
   }
   for (i = 0; i < n; i++)
      params[i] = (GLint) v[i];
}

/* ------------------------------------------------------------------ */
/* enables, queries, attributes */

static void
set_tct(GLenum cap, bool on)
{
   GET_CURRENT_CONTEXT(ctx);

   if (cap != GL_TEXTURE_COLOR_TABLE_SGI) {
      if (on)
         prev.Enable(cap);
      else
         prev.Disable(cap);
      return;
   }
   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   TX(ctx)->tct_on = on;
   IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
}

static void GLAPIENTRY
tx_Enable(GLenum cap)
{
   set_tct(cap, true);
}

static void GLAPIENTRY
tx_Disable(GLenum cap)
{
   set_tct(cap, false);
}

static GLboolean GLAPIENTRY
tx_IsEnabled(GLenum cap)
{
   GET_CURRENT_CONTEXT(ctx);

   if (cap == GL_TEXTURE_COLOR_TABLE_SGI)
      return TX(ctx)->tct_on;
   return prev.IsEnabled(cap);
}

static bool
get_state(struct gl_context *ctx, GLenum pname, GLint *v)
{
   const struct impact_texext *tx = TX(ctx);

   switch (pname) {
   case GL_TEXTURE_COLOR_TABLE_SGI:
      *v = tx->tct_on;
      return true;
   case GL_DETAIL_TEXTURE_2D_BINDING_SGIS:
      *v = tx->detail ? tx->detail->Name : 0;
      return true;
   default:
      return false;
   }
}

static void GLAPIENTRY
tx_GetBooleanv(GLenum pname, GLboolean *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLint v;

   if (get_state(ctx, pname, &v))
      params[0] = v != 0;
   else
      prev.GetBooleanv(pname, params);
}

static void GLAPIENTRY
tx_GetIntegerv(GLenum pname, GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);

   if (!get_state(ctx, pname, params))
      prev.GetIntegerv(pname, params);
}

static void GLAPIENTRY
tx_GetFloatv(GLenum pname, GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLint v;

   if (get_state(ctx, pname, &v))
      params[0] = (GLfloat) v;
   else
      prev.GetFloatv(pname, params);
}

static void GLAPIENTRY
tx_GetDoublev(GLenum pname, GLdouble *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLint v;

   if (get_state(ctx, pname, &v))
      params[0] = v;
   else
      prev.GetDoublev(pname, params);
}

/* the enable in the enable and texture groups, the detail binding in the texture group */
static void GLAPIENTRY
tx_PushAttrib(GLbitfield mask)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_texext *tx = TX(ctx);
   const GLuint depth = ctx->AttribStackDepth;

   prev.PushAttrib(mask);
   if (ctx->AttribStackDepth != depth + 1 || tx->attr_depth >= MAX_ATTRIB_STACK_DEPTH)
      return;
   tx->attr[tx->attr_depth].mask = mask;
   tx->attr[tx->attr_depth].tct_on = tx->tct_on;
   tx->attr[tx->attr_depth].detail = NULL;
   _mesa_reference_texobj(&tx->attr[tx->attr_depth].detail, tx->detail);
   tx->attr_depth++;
}

static void GLAPIENTRY
tx_PopAttrib(void)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_texext *tx = TX(ctx);
   const GLuint depth = ctx->AttribStackDepth;

   prev.PopAttrib();
   if (ctx->AttribStackDepth + 1 != depth || !tx->attr_depth)
      return;
   tx->attr_depth--;
   if (tx->attr[tx->attr_depth].mask & (GL_ENABLE_BIT | GL_TEXTURE_BIT))
      tx->tct_on = tx->attr[tx->attr_depth].tct_on;
   if (tx->attr[tx->attr_depth].mask & GL_TEXTURE_BIT)
      _mesa_reference_texobj(&tx->detail, tx->attr[tx->attr_depth].detail);
   _mesa_reference_texobj(&tx->attr[tx->attr_depth].detail, NULL);
   IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
}

/* ------------------------------------------------------------------ */

/* libGLcore's names of these extensions [T: glinfo, TRAM code 4] */
const char *
impact_texext_extensions(struct impact_context *imp)
{
   /* Mesa's string ends each name with a space, these too (piglit glinfo) */
   static const char names[] =
      "GL_SGIS_detail_texture GL_SGIS_texture_select GL_SGI_texture_color_table ";
   struct impact_texext *tx = imp->tx;
   const char *img = dri_imaging_extensions(&imp->glCtx);
   char *base = NULL;

   if (tx->ext)
      return tx->ext;
   if (!img)
      img = base = (char *) _mesa_make_extension_string(&imp->glCtx);
   if (!img)
      return NULL;
   tx->ext = malloc(strlen(img) + sizeof(names));
   if (tx->ext) {
      strcpy(tx->ext, img);
      strcat(tx->ext, names);
   }
   free(base);
   return tx->ext;
}

/* a dispatch slot for an entry point Mesa 21.3 has no static one for */
static int
dyn_slot(const char *name, const char *sig)
{
   const char *names[2] = { name, NULL };

   return _glapi_add_dispatch(names, sig);
}

void
impact_texext_init(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct _glapi_table *t = ctx->Exec, *s = ctx->Save;
   struct impact_texext *tx;
   int slot;
   unsigned c;

   /* libGLcore lists all three with TRAM code 4 (4 MiB per RSS), the words
    * are traced there only (display-irq reference §5.3)
    */
   if (!(IMPACT_DEBUG & IMPACT_DEBUG_TEXEXT) || imp->screen->tex_mem >> 20 != 4)
      return;
   tx = calloc(1, sizeof(*tx));
   if (!tx)
      return;
   tx->detail0 = ctx->Driver.NewTextureObject(ctx, 0, GL_TEXTURE_2D);
   if (!tx->detail0) {
      free(tx);
      return;
   }
   EXT(tx->detail0)->detail_obj = true;
   _mesa_reference_texobj(&tx->detail, tx->detail0);
   for (c = 0; c < 4; c++)
      tx->tct_scale[c] = 1.0f;
   imp->tx = tx;

#define HOOK(name) \
   prev.name = (void *) GET_##name(t); \
   SET_##name(t, tx_##name)
#define PREV_HOOK(name, args) HOOK(name);
   PREV_LIST(PREV_HOOK)
#undef PREV_HOOK
   prev.IsEnabled = GET_IsEnabled(t);
   SET_IsEnabled(t, tx_IsEnabled);
#undef HOOK
   /* queries run at once in display-list compile mode too */
   if (s) {
      SET_IsEnabled(s, tx_IsEnabled);
      SET_GetBooleanv(s, tx_GetBooleanv);
      SET_GetIntegerv(s, tx_GetIntegerv);
      SET_GetFloatv(s, tx_GetFloatv);
      SET_GetDoublev(s, tx_GetDoublev);
      SET_GetTexParameteriv(s, tx_GetTexParameteriv);
      SET_GetTexParameterfv(s, tx_GetTexParameterfv);
      SET_GetTexLevelParameteriv(s, tx_GetTexLevelParameteriv);
      SET_GetTexLevelParameterfv(s, tx_GetTexLevelParameterfv);
      SET_GetColorTable(s, tx_GetColorTable);
      SET_GetColorTableParameterfv(s, tx_GetColorTableParameterfv);
      SET_GetColorTableParameteriv(s, tx_GetColorTableParameteriv);
   }
   /* no display-list opcodes in Mesa 21.3: executed at once when compiled */
   slot = dyn_slot("glDetailTexFuncSGIS", "iip");
   if (slot >= 0) {
      SET_by_offset(t, slot, tx_DetailTexFuncSGIS);
      if (s)
         SET_by_offset(s, slot, tx_DetailTexFuncSGIS);
   }
   slot = dyn_slot("glGetDetailTexFuncSGIS", "ip");
   if (slot >= 0) {
      SET_by_offset(t, slot, tx_GetDetailTexFuncSGIS);
      if (s)
         SET_by_offset(s, slot, tx_GetDetailTexFuncSGIS);
   }
}

void
impact_texext_obj_free(struct gl_texture_object *t)
{
   free(EXT(t)->dfunc);
   EXT(t)->dfunc = NULL;
}

/* the last reference deletes with this context, current or not */
static void
drop_ref(struct gl_context *ctx, struct gl_texture_object **p)
{
   if (*p && (*p)->RefCount == 1) {
      ctx->Driver.DeleteTexture(ctx, *p);
      *p = NULL;
   }
   _mesa_reference_texobj(p, NULL);
}

void
impact_texext_destroy(struct impact_context *imp)
{
   struct impact_texext *tx = imp->tx;

   if (!tx)
      return;
   while (tx->attr_depth)
      drop_ref(&imp->glCtx, &tx->attr[--tx->attr_depth].detail);
   drop_ref(&imp->glCtx, &tx->detail);
   drop_ref(&imp->glCtx, &tx->detail0);
   free(tx->ext);
   free(tx);
   imp->tx = NULL;
}
