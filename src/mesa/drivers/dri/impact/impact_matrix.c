/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Matrix calls as libGLcore sends them: MatrixMode 0x2a04, LoadIdentity
 * 0x2c00, LoadMatrix 0x2b40, MultMatrix 0x2d40, Push 0x2f00, Pop 0x2e00,
 * Rotate 0x3010, Scale 0x310c, Translate 0x320c, Frustum 0x3418, Ortho
 * 0x3518 [T: irixemu scene captures].  The exec dispatch (display lists
 * replay through it) passes the modelview and projection calls to the GE
 * after Mesa's own; the matrix atom loads the computed matrix whenever the
 * GE top may differ (an unhooked change, a clobber, software T&L).  The GE
 * stack follows Mesa's only for verified pushes, up to IMPACT_GE_STACK.
 */

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/dispatch.h"
#include "main/matrix.h"

#include "impact_context.h"
#include "impact_cmd.h"

#define IMP_OP_MULT_MATRIX	0x2d
#define IMP_OP_POP_MATRIX	0x2e
#define IMP_OP_PUSH_MATRIX	0x2f
#define IMP_OP_ROTATE		0x30
#define IMP_OP_SCALE		0x31
#define IMP_OP_TRANSLATE	0x32
#define IMP_OP_FRUSTUM		0x34

static struct {
   void (GLAPIENTRYP LoadIdentity)(void);
   void (GLAPIENTRYP LoadMatrixf)(const GLfloat *);
   void (GLAPIENTRYP LoadMatrixd)(const GLdouble *);
   void (GLAPIENTRYP MultMatrixf)(const GLfloat *);
   void (GLAPIENTRYP MultMatrixd)(const GLdouble *);
   void (GLAPIENTRYP PushMatrix)(void);
   void (GLAPIENTRYP PopMatrix)(void);
   void (GLAPIENTRYP Rotatef)(GLfloat, GLfloat, GLfloat, GLfloat);
   void (GLAPIENTRYP Rotated)(GLdouble, GLdouble, GLdouble, GLdouble);
   void (GLAPIENTRYP Scalef)(GLfloat, GLfloat, GLfloat);
   void (GLAPIENTRYP Scaled)(GLdouble, GLdouble, GLdouble);
   void (GLAPIENTRYP Translatef)(GLfloat, GLfloat, GLfloat);
   void (GLAPIENTRYP Translated)(GLdouble, GLdouble, GLdouble);
   void (GLAPIENTRYP Frustum)(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
   void (GLAPIENTRYP Ortho)(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
   void (GLAPIENTRYP ShadeModel)(GLenum);
   void (GLAPIENTRYP Materialfv)(GLenum, GLenum, const GLfloat *);
} orig;

/* the matrix index of the current mode the GE follows: 0 projection, 2 modelview, -1 none */
static int
cur_index(struct gl_context *ctx)
{
   if (ctx->CurrentStack == &ctx->ProjectionMatrixStack)
      return 0;
   if (ctx->CurrentStack == &ctx->ModelviewMatrixStack)
      return 2;
   return -1;
}

static const GLenum ge_mode[3] = { GL_PROJECTION, GL_TEXTURE, GL_MODELVIEW };

/* the GE in the mode of matrix i, outside a primitive */
static void
ge_select(struct impact_context *imp, int i)
{
   impact_prim_close(imp);
   if (!imp->atom_cache[ffs(IMPACT_ST_MATRIX) - 1].ok || imp->mat_mode != ge_mode[i])
      impact_op1(&imp->cmd, IMP_OP_MATRIX_MODE, ge_mode[i]);
   imp->mat_mode = ge_mode[i];
}

/* the GE top again equal to Mesa's after an operation both did */
static void
synced(struct impact_context *imp, int i)
{
   struct gl_context *ctx = &imp->glCtx;

   memcpy(imp->mat_sent[i], ctx->CurrentStack->Top->m, sizeof(imp->mat_sent[i]));
}

/*
 * One transform: sent while the GE top equals Mesa's (load ops make it
 * equal), else left to the matrix atom's load
 */
static void
mat_op(unsigned op, unsigned n, const GLfloat *v, bool load)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   const int i = cur_index(ctx);

   if (i < 0 || imp->tcl_mode != IMPACT_TCL_HW ||
       !imp->atom_cache[ffs(IMPACT_ST_MATRIX) - 1].ok)
      return;
   if (!load && !imp->mat_valid[i])
      return;
   ge_select(imp, i);
   if (n)
      impact_opf(&imp->cmd, op, n, v);
   else
      impact_op0(&imp->cmd, op);
   imp->mat_valid[i] = true;
   synced(imp, i);
}

static void GLAPIENTRY
impact_LoadIdentity(void)
{
   orig.LoadIdentity();
   mat_op(IMP_OP_LOAD_IDENTITY, 0, NULL, true);
}

static void GLAPIENTRY
impact_LoadMatrixf(const GLfloat *m)
{
   orig.LoadMatrixf(m);
   mat_op(IMP_OP_LOAD_MATRIX, 16, m, true);
}

static void GLAPIENTRY
impact_LoadMatrixd(const GLdouble *m)
{
   GLfloat f[16];
   unsigned k;

   orig.LoadMatrixd(m);
   for (k = 0; k < 16; k++)
      f[k] = (GLfloat) m[k];
   mat_op(IMP_OP_LOAD_MATRIX, 16, f, true);
}

static void GLAPIENTRY
impact_MultMatrixf(const GLfloat *m)
{
   orig.MultMatrixf(m);
   mat_op(IMP_OP_MULT_MATRIX, 16, m, false);
}

static void GLAPIENTRY
impact_MultMatrixd(const GLdouble *m)
{
   GLfloat f[16];
   unsigned k;

   orig.MultMatrixd(m);
   for (k = 0; k < 16; k++)
      f[k] = (GLfloat) m[k];
   mat_op(IMP_OP_MULT_MATRIX, 16, f, false);
}

static void GLAPIENTRY
impact_Rotatef(GLfloat a, GLfloat x, GLfloat y, GLfloat z)
{
   const GLfloat v[4] = { a, x, y, z };

   orig.Rotatef(a, x, y, z);
   mat_op(IMP_OP_ROTATE, 4, v, false);
}

static void GLAPIENTRY
impact_Rotated(GLdouble a, GLdouble x, GLdouble y, GLdouble z)
{
   const GLfloat v[4] = { (GLfloat) a, (GLfloat) x, (GLfloat) y, (GLfloat) z };

   orig.Rotated(a, x, y, z);
   mat_op(IMP_OP_ROTATE, 4, v, false);
}

static void GLAPIENTRY
impact_Scalef(GLfloat x, GLfloat y, GLfloat z)
{
   const GLfloat v[3] = { x, y, z };

   orig.Scalef(x, y, z);
   mat_op(IMP_OP_SCALE, 3, v, false);
}

static void GLAPIENTRY
impact_Scaled(GLdouble x, GLdouble y, GLdouble z)
{
   const GLfloat v[3] = { (GLfloat) x, (GLfloat) y, (GLfloat) z };

   orig.Scaled(x, y, z);
   mat_op(IMP_OP_SCALE, 3, v, false);
}

static void GLAPIENTRY
impact_Translatef(GLfloat x, GLfloat y, GLfloat z)
{
   const GLfloat v[3] = { x, y, z };

   orig.Translatef(x, y, z);
   mat_op(IMP_OP_TRANSLATE, 3, v, false);
}

static void GLAPIENTRY
impact_Translated(GLdouble x, GLdouble y, GLdouble z)
{
   const GLfloat v[3] = { (GLfloat) x, (GLfloat) y, (GLfloat) z };

   orig.Translated(x, y, z);
   mat_op(IMP_OP_TRANSLATE, 3, v, false);
}

static void GLAPIENTRY
impact_Frustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
   const GLfloat v[6] = { (GLfloat) l, (GLfloat) r, (GLfloat) b, (GLfloat) t, (GLfloat) n, (GLfloat) f };

   orig.Frustum(l, r, b, t, n, f);
   mat_op(IMP_OP_FRUSTUM, 6, v, false);
}

static void GLAPIENTRY
impact_Ortho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
   const GLfloat v[6] = { (GLfloat) l, (GLfloat) r, (GLfloat) b, (GLfloat) t, (GLfloat) n, (GLfloat) f };

   orig.Ortho(l, r, b, t, n, f);
   mat_op(IMP_OP_ORTHO, 6, v, false);
}

/* a push the GE follows only while its top equals Mesa's and below the cap */
static void GLAPIENTRY
impact_PushMatrix(void)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   const int i = cur_index(ctx);
   const GLuint depth = ctx->CurrentStack->Depth;
   unsigned s = i == 2 ? 1 : 0;

   orig.PushMatrix();
   if (ctx->CurrentStack->Depth == depth || i < 0)
      return;
   if (ctx->CurrentStack->Depth > IMPACT_GE_STACK)
      return;
   imp->ge_pushed[s][ctx->CurrentStack->Depth] = false;
   if (imp->tcl_mode != IMPACT_TCL_HW || !imp->mat_valid[i] ||
       !imp->atom_cache[ffs(IMPACT_ST_MATRIX) - 1].ok)
      return;
   ge_select(imp, i);
   impact_op0(&imp->cmd, IMP_OP_PUSH_MATRIX);
   imp->ge_pushed[s][ctx->CurrentStack->Depth] = true;
}

/* a pop of a push the GE followed restores the GE top Mesa restores */
static void GLAPIENTRY
impact_PopMatrix(void)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   const int i = cur_index(ctx);
   const GLuint depth = ctx->CurrentStack->Depth;
   unsigned s = i == 2 ? 1 : 0;

   orig.PopMatrix();
   if (ctx->CurrentStack->Depth == depth || i < 0)
      return;
   if (depth > IMPACT_GE_STACK || !imp->ge_pushed[s][depth] ||
       !imp->atom_cache[ffs(IMPACT_ST_MATRIX) - 1].ok) {
      imp->mat_valid[i] = false;
      return;
   }
   imp->ge_pushed[s][depth] = false;
   ge_select(imp, i);
   impact_op0(&imp->cmd, IMP_OP_POP_MATRIX);
   /* the pushed GE top equalled Mesa's at the push */
   imp->mat_valid[i] = true;
   synced(imp, i);
}

/*
 * A clobber of the GE matrices (the matrix atom's cache invalid) leaves the
 * GE stack below the top as pushed: only the tops reload, so the pushes the
 * GE followed stay valid.  Software T&L (identity GE modelview) pushes
 * nothing.
 */
/*
 * libGLcore sends ShadeModel 0x4704 at every glShadeModel call [T: twice per
 * glxgears gear]: sent at the call after the pending vertices, the atom's
 * cache then holds it so validation does not send it again
 */
static void GLAPIENTRY
impact_ShadeModel(GLenum mode)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_atom_cache *c = &imp->atom_cache[ffs(IMPACT_ST_SHADE) - 1];
   const uint32_t w[2] = { IMP_HDR(IMP_OP_SHADE_MODEL, 4), mode };

   FLUSH_VERTICES(ctx, 0, 0);
   orig.ShadeModel(mode);
   if (ctx->Light.ShadeModel != mode || imp->tcl_mode != IMPACT_TCL_HW)
      return;
   impact_prim_close(imp);
   impact_op1(&imp->cmd, IMP_OP_SHADE_MODEL, mode);
   if (c->max < 2) {
      uint32_t *n = realloc(c->words, sizeof(w));

      if (!n) {
         c->ok = false;
         return;
      }
      c->words = n;
      c->max = 2;
   }
   memcpy(c->words, w, sizeof(w));
   c->len = 2;
   c->ok = true;
}

/*
 * libGLcore sends Material 0x1118 {face, pname, 4 values} at every
 * glMaterialfv outside Begin/End [T: one FRONT AMBIENT_AND_DIFFUSE packet per
 * glxgears gear]: sent at the call after the pending vertices, the faces'
 * values the material atom compares then hold it.  Display lists keep
 * glMaterial as vertex data (vbo save): there the atom sends it at the draw.
 */
static void GLAPIENTRY
impact_Materialfv(GLenum face, GLenum pname, const GLfloat *v)
{
   static const GLenum pnames[5] = { GL_AMBIENT, GL_DIFFUSE, GL_SPECULAR, GL_EMISSION, GL_SHININESS };
   GET_CURRENT_CONTEXT(ctx);
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   uint32_t w[6] = { face, pname, 0, 0, 0, 0 };
   unsigned n = pname == GL_SHININESS ? 1 : 4, k, f, p;

   FLUSH_VERTICES(ctx, 0, 0);
   orig.Materialfv(face, pname, v);
   if (imp->tcl_mode != IMPACT_TCL_HW || !ctx->Light.Enabled || imp->tex_replace_white ||
       !imp->atom_cache[ffs(IMPACT_ST_MATERIAL) - 1].ok ||
       (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK))
      return;
   for (p = 0; p < 5; p++)
      if (pname == pnames[p] || (pname == GL_AMBIENT_AND_DIFFUSE && p < 2))
         break;
   if (p == 5 || ctx->Light.ColorMaterialEnabled)
      return;
   impact_prim_close(imp);
   for (k = 0; k < n; k++)
      w[2 + k] = impact_fui(v[k]);
   impact_opv(&imp->cmd, IMP_OP_MATERIAL, 6, w);
   for (f = 0; f < 2; f++) {
      if ((f == 0 && face == GL_BACK) || (f == 1 && face == GL_FRONT))
         continue;
      for (p = 0; p < 5; p++)
         if (pname == pnames[p] || (pname == GL_AMBIENT_AND_DIFFUSE && p < 2))
            memcpy(imp->matl_sent[f][p], v, n * sizeof(GLfloat));
   }
}

void
impact_init_matrix_dispatch(struct impact_context *imp)
{
   struct _glapi_table *t = imp->glCtx.Exec;

   if (!(IMPACT_DEBUG & IMPACT_DEBUG_MAT_OPS))
      return;
#define HOOK(name) \
   orig.name = GET_##name(t); \
   SET_##name(t, impact_##name)
   HOOK(LoadIdentity);
   HOOK(LoadMatrixf);
   HOOK(LoadMatrixd);
   HOOK(MultMatrixf);
   HOOK(MultMatrixd);
   HOOK(PushMatrix);
   HOOK(PopMatrix);
   HOOK(Rotatef);
   HOOK(Rotated);
   HOOK(Scalef);
   HOOK(Scaled);
   HOOK(Translatef);
   HOOK(Translated);
   HOOK(Frustum);
   HOOK(Ortho);
   HOOK(ShadeModel);
   HOOK(Materialfv);
#undef HOOK
}
