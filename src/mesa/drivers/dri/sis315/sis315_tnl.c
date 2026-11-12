/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tnl.c
 * Hardware T&L stage: runs first in the tnl pipeline and, when the GL
 * state is one the vendor ICD keeps on the T&L engine (SiSCheckDisableTnL,
 * probed with icdemu, docs/sis315 TRACE-NOTES "Hardware T&L"), sends the
 * object space vertices itself and ends the pipeline.  Otherwise the
 * software stages and sis315_tris.c draw the vertex buffer.
 *
 * Like the ICD, primitives go out as lists, the engine clips, culls,
 * lights and fogs; S / T texgen, the texture matrix and w divides stay on
 * the CPU.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/state.h"
#include "math/m_matrix.h"
#include "util/bitscan.h"

#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_state.h"
#include "sis315_tnl.h"

/* Vertices per burst allocation, whole points, lines and triangles */
#define SIS315_TNL_CHUNK	48

static inline const GLfloat *
vec_elt(const GLvector4f *v, GLuint i)
{
   return (const GLfloat *) ((const GLubyte *) v->start + i * v->stride);
}

static inline uint32_t
pack_argb(const GLfloat *c, GLuint size)
{
   GLubyte r, g, b, a = 0xff;

   UNCLAMPED_FLOAT_TO_UBYTE(r, c[0]);
   UNCLAMPED_FLOAT_TO_UBYTE(g, c[1]);
   UNCLAMPED_FLOAT_TO_UBYTE(b, c[2]);
   if (size > 3)
      UNCLAMPED_FLOAT_TO_UBYTE(a, c[3]);
   return SIS315_PACK8888(a, r, g, b);
}

static inline bool
texgen_ok(GLenum mode)
{
   return mode == GL_OBJECT_LINEAR || mode == GL_EYE_LINEAR ||
          mode == GL_SPHERE_MAP;
}

/* GL states the hardware path does not take, NULL when it does */
static const char *
sis315TnlStateRefused(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const bool is330 = sis315_is_330(smesa->chip);
   unsigned i;

   if (smesa->Fallback)
      return "rasterization fallback";
   if (ctx->VertexProgram._Current)
      return "vertex program";
   /* SiSCheckDisableTnL (TRACED): clip planes, wide lines / points, line
    * stipple, front / back polygon modes, fog coordinates */
   if (ctx->Transform.ClipPlanesEnabled)
      return "user clip planes";
   if (smesa->wide_lines || smesa->wide_points)
      return "wide lines or points";
   if (ctx->Point._Attenuated || ctx->Point.PointSprite)
      return "point parameters";
   if (ctx->Line.StippleFlag || ctx->Polygon.StippleFlag)
      return "stipple";
   if (ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL)
      return "unfilled polygons";
   if (ctx->Fog.Enabled && ctx->Fog.FogCoordinateSource != GL_FRAGMENT_DEPTH)
      return "fog coordinate";
   if (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK)
      return "cull front and back";
   /* The ICD applies the units alone (viewport z offset), 330 no offset */
   if (ctx->Polygon.OffsetFill &&
       (is330 || ctx->Polygon.OffsetFactor != 0.0f))
      return "polygon offset factor";
   if (ctx->Light.ShadeModel == GL_FLAT &&
       ctx->Light.ProvokingVertex != GL_LAST_VERTEX_CONVENTION_EXT)
      return "first vertex convention";
   /* Both material sets follow the colour, the ICD ignores the face */
   if (ctx->Light.Enabled && ctx->Light.Model.TwoSide &&
       ctx->Light.ColorMaterialEnabled &&
       ctx->Light.ColorMaterialFace != GL_FRONT_AND_BACK)
      return "two sided colour material on one face";

   for (i = 0; i < smesa->nstages; i++) {
      const unsigned unit = smesa->tmu_source[i];
      const GLfloat *m = ctx->TextureMatrixStack[unit].Top->m;

      /* S / T texgen on the CPU like the ICD, cube map modes software */
      if (ctx->Texture._TexGenEnabled & (1u << unit)) {
         const struct gl_fixedfunc_texture_unit *u =
            &ctx->Texture.FixedFuncUnit[unit];

         if ((u->TexGenEnabled & (R_BIT | Q_BIT)) ||
             ((u->TexGenEnabled & S_BIT) && !texgen_ok(u->GenS.Mode)) ||
             ((u->TexGenEnabled & T_BIT) && !texgen_ok(u->GenT.Mode)))
            return "texgen mode";
      }
      if ((ctx->Texture._TexMatEnabled & ENABLE_TEXMAT(unit)) &&
          (m[3] != 0.0f || m[7] != 0.0f || m[11] != 0.0f || m[15] != 1.0f))
         return "projective texture matrix";
   }
   return NULL;
}

static enum sis315_tnl_colormat
sis315_colormat(GLenum mode)
{
   switch (mode) {
   case GL_EMISSION: return SIS315_TNL_CM_EMISSION;
   case GL_AMBIENT: return SIS315_TNL_CM_AMBIENT;
   case GL_DIFFUSE: return SIS315_TNL_CM_DIFFUSE;
   case GL_SPECULAR: return SIS315_TNL_CM_SPECULAR;
   default: return SIS315_TNL_CM_AMBIENT_AND_DIFFUSE;
   }
}

static void
sis315TnlParams(struct gl_context *ctx, struct sis315_tnl_params *p)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
   GLmatrix *mv = ctx->ModelviewMatrixStack.Top;
   GLbitfield lights;
   unsigned f;

   memset(p, 0, sizeof(*p));
   p->vp_x = vp->X;
   p->vp_y = vp->Y;
   p->vp_w = vp->Width;
   p->vp_h = vp->Height;
   p->buffer_h = ctx->DrawBuffer->Height;
   p->depth_near = vp->Near;
   p->depth_far = vp->Far;
   if (ctx->Polygon.OffsetFill)
      p->z_offset = ctx->Polygon.OffsetUnits * smesa->depth_scale *
                    ctx->DrawBuffer->_MRD;

   _math_matrix_analyse(mv);
   memcpy(p->mvp, ctx->_ModelProjectMatrix.m, sizeof(p->mvp));
   memcpy(p->mv, mv->m, sizeof(p->mv));
   memcpy(p->mv_inv, mv->inv, sizeof(p->mv_inv));
   p->normal_scale = 1.0f;
   if (ctx->Transform.RescaleNormals) {
      const GLfloat *m = mv->inv;
      const GLfloat s = m[2] * m[2] + m[6] * m[6] + m[10] * m[10];

      if (s > 1e-12f)
         p->normal_scale = 1.0f / sqrtf(s);
   }
   p->normalize = ctx->Transform.Normalize;

   p->lighting = ctx->Light.Enabled;
   p->two_side = ctx->Light.Model.TwoSide;
   p->local_viewer = ctx->Light.Model.LocalViewer;
   p->separate_specular =
      ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR;
   p->front_cw = ctx->Polygon.FrontFace == GL_CW;
   p->colormat = ctx->Light.ColorMaterialEnabled ?
                 sis315_colormat(ctx->Light.ColorMaterialMode) :
                 SIS315_TNL_CM_NONE;

   lights = ctx->Light._EnabledLights;
   while (lights && p->nlights < SIS315_TNL_MAX_LIGHTS) {
      const struct gl_light_uniforms *lu =
         &ctx->Light.LightSource[u_bit_scan(&lights)];
      struct sis315_tnl_light *l = &p->light[p->nlights++];

      l->type = lu->EyePosition[3] == 0.0f ? SIS315_TNL_LIGHT_DIRECTIONAL :
                lu->SpotCutoff == 180.0f ? SIS315_TNL_LIGHT_POINT :
                SIS315_TNL_LIGHT_SPOT;
      COPY_3V(l->position, lu->EyePosition);
      COPY_3V(l->spot_direction, lu->SpotDirection);
      l->spot_cos_cutoff = lu->_CosCutoff;
      l->spot_exponent = lu->SpotExponent;
      l->attenuation[0] = lu->ConstantAttenuation;
      l->attenuation[1] = lu->LinearAttenuation;
      l->attenuation[2] = lu->QuadraticAttenuation;
      COPY_3V(l->ambient, lu->Ambient);
      COPY_3V(l->diffuse, lu->Diffuse);
      COPY_3V(l->specular, lu->Specular);
   }

   for (f = 0; f < 2; f++) {
      GLfloat (*a)[4] = ctx->Light.Material.Attrib;
      struct sis315_tnl_material *m = &p->material[f];

      COPY_4V(m->emission, a[MAT_ATTRIB_EMISSION(f)]);
      COPY_4V(m->ambient, a[MAT_ATTRIB_AMBIENT(f)]);
      COPY_4V(m->diffuse, a[MAT_ATTRIB_DIFFUSE(f)]);
      COPY_4V(m->specular, a[MAT_ATTRIB_SPECULAR(f)]);
      m->shininess = a[MAT_ATTRIB_SHININESS(f)][0];
   }
   COPY_3V(p->model_ambient, ctx->Light.Model.Ambient);

   if (ctx->Fog.Enabled)
      p->fog = ctx->Fog.Mode == GL_LINEAR ? SIS315_TNL_FOG_LINEAR :
               ctx->Fog.Mode == GL_EXP2 ? SIS315_TNL_FOG_EXP2 :
               SIS315_TNL_FOG_EXP;
   p->fog_start = ctx->Fog.Start;
   p->fog_end = ctx->Fog.End;
   p->fog_density = ctx->Fog.Density;

   p->vtx_specular = !p->lighting && _mesa_need_secondary_color(ctx);
}

void
sis315TnlValidate(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_tnl *tnl = smesa->tnl;
   const char *refused;
   uint32_t en0;
   unsigned i;

   if (!tnl)
      return;

   refused = sis315TnlStateRefused(ctx);
   if ((SIS315_DEBUG & DEBUG_FALLBACKS) && tnl->active != !refused)
      fprintf(stderr, "sis315: %s T&L%s%s\n", refused ? "software" : "hardware",
              refused ? ": " : "", refused ? refused : "");
   tnl->active = !refused;

   if (tnl->active) {
      struct sis315_tnl_params *p = &tnl->params;

      sis315TnlParams(ctx, p);
      sis315_tnl_build(smesa->chip, p, &tnl->image);

      tnl->vflags = p->lighting ? SIS315_TNL_VTX_NORMAL : SIS315_TNL_VTX_DIFFUSE;
      if (p->lighting && p->colormat != SIS315_TNL_CM_NONE)
         tnl->vflags |= SIS315_TNL_VTX_DIFFUSE;
      if (p->vtx_specular)
         tnl->vflags |= SIS315_TNL_VTX_SPECULAR;
      tnl->ntex = smesa->nstages;
      for (i = 0; i < tnl->ntex; i++)
         tnl->texmat[i] = (ctx->Texture._TexMatEnabled &
                           ENABLE_TEXMAT(smesa->tmu_source[i])) != 0;
      sis315_tnl_vtxfmt_init(smesa->chip, tnl->vflags, tnl->ntex, &tnl->fmt);

      /* 0x8ae8 bit 31 as the ICD: cull FRONT with CCW or BACK with CW */
      tnl->cull = ctx->Polygon.CullFlag;
      tnl->cull_bit = (ctx->Polygon.CullFaceMode == GL_FRONT) != p->front_cw;
      for (i = 0; i <= SIS315_PRIM_TRIANGLES; i++)
         tnl->prim[i] = sis315_tnl_prim_word(smesa->chip, i, smesa->flat_shade,
                                             tnl->cull && tnl->cull_bit);
   }

   /* The engine culls T&L triangles (0x8b00 bit 11, TRACED); CPU culled
    * pre-transformed ones in the same state get the ICD's matching bit 31 */
   en0 = smesa->frame.en0 & ~SIS315_EN0_CULL;
   if (tnl->active && tnl->cull)
      en0 |= SIS315_EN0_CULL;
   smesa->cull_bit = tnl->active && tnl->cull && tnl->cull_bit;
   if (en0 != smesa->frame.en0) {
      smesa->frame.en0 = en0;
      smesa->dirty |= SIS315_UPLOAD_FRAME;
   }
}

void
sis315TnlStreamInit(struct sis315_context *smesa)
{
   sis315_tnl_shadow_init(smesa->chip, &smesa->tnl->shadow);
   smesa->tnl->live = false;
}

void
sis315TnlStartPrimitive(struct sis315_context *smesa)
{
   struct sis315_tnl *tnl = smesa->tnl;
   struct sis315_stream *s = &smesa->cmdbuf.s;

   sis315_tnl_emit(s, &tnl->image, &tnl->shadow);
   sis315_tnl_emit_vtxfmt(s, smesa->chip, tnl->prim[smesa->hw_prim], tnl->vflags,
                          &tnl->fmt);
   tnl->live = true;
}

void
sis315TnlLeave(struct sis315_context *smesa)
{
   struct sis315_tnl *tnl = smesa->tnl;

   if (tnl->live) {
      sis315_tnl_emit_leave(&smesa->cmdbuf.s, smesa->chip, &tnl->shadow);
      tnl->live = false;
   }
}

static bool
grow(void **buf, unsigned *size, unsigned n, unsigned elt)
{
   void *p;

   if (n <= *size)
      return true;
   n = MAX2(n, 2 * *size);
   p = realloc(*buf, (size_t) n * elt);
   if (!p)
      return false;
   *buf = p;
   *size = n;
   return true;
}

static inline GLfloat
dot4(const GLfloat *a, const GLfloat *b)
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
}

/* One generated coordinate, f = sphere map reflection with its 1 / m */
static inline GLfloat
texgen_coord(GLenum mode, const GLfloat *plane_obj, const GLfloat *plane_eye,
             const GLfloat *obj, const GLfloat *eye, GLfloat f, GLfloat m)
{
   switch (mode) {
   case GL_OBJECT_LINEAR: return dot4(plane_obj, obj);
   case GL_EYE_LINEAR: return dot4(plane_eye, eye);
   default: return f * m + 0.5f;
   }
}

/* S / T texgen of vertex i (t_vb_texgen.c math) */
static void
sis315TnlTexgen(struct gl_context *ctx, const struct sis315_tnl *tnl,
                const struct vertex_buffer *VB, unsigned unit, GLuint i,
                GLfloat *s, GLfloat *t)
{
   const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[unit];
   const GLvector4f *pv = VB->AttribPtr[_TNL_ATTRIB_POS];
   const GLfloat *p = vec_elt(pv, i), *m = tnl->params.mv;
   GLfloat obj[4] = { p[0], pv->size > 1 ? p[1] : 0.0f,
                      pv->size > 2 ? p[2] : 0.0f, pv->size > 3 ? p[3] : 1.0f };
   GLfloat eye[4], f[3] = { 0, 0, 0 }, mm = 0.0f;
   unsigned r;

   for (r = 0; r < 4; r++)
      eye[r] = m[r] * obj[0] + m[4 + r] * obj[1] + m[8 + r] * obj[2] + m[12 + r] * obj[3];

   if (((u->TexGenEnabled & S_BIT) && u->GenS.Mode == GL_SPHERE_MAP) ||
       ((u->TexGenEnabled & T_BIT) && u->GenT.Mode == GL_SPHERE_MAP)) {
      const GLfloat *nv = vec_elt(VB->AttribPtr[_TNL_ATTRIB_NORMAL], i);
      const GLfloat *inv = tnl->params.mv_inv;
      GLfloat n[3], e[3], two_nu;

      for (r = 0; r < 3; r++)
         n[r] = (inv[r * 4] * nv[0] + inv[r * 4 + 1] * nv[1] + inv[r * 4 + 2] * nv[2]) *
                tnl->params.normal_scale;
      if (tnl->params.normalize)
         NORMALIZE_3FV(n);
      COPY_3V(e, eye);
      NORMALIZE_3FV(e);
      two_nu = 2.0f * DOT3(n, e);
      for (r = 0; r < 3; r++)
         f[r] = e[r] - n[r] * two_nu;
      mm = f[0] * f[0] + f[1] * f[1] + (f[2] + 1.0f) * (f[2] + 1.0f);
      if (mm != 0.0f)
         mm = 0.5f / sqrtf(mm);
   }

   if (u->TexGenEnabled & S_BIT)
      *s = texgen_coord(u->GenS.Mode, u->ObjectPlane[GEN_S], u->EyePlane[GEN_S],
                        obj, eye, f[0], mm);
   if (u->TexGenEnabled & T_BIT)
      *t = texgen_coord(u->GenT.Mode, u->ObjectPlane[GEN_T], u->EyePlane[GEN_T],
                        obj, eye, f[1], mm);
}

/*
 * Vertices of the VB in the hardware layout; false for inputs only the
 * software path handles (per vertex materials, w <= 0, projective q).
 */
static bool
sis315TnlPack(struct gl_context *ctx, struct sis315_tnl *tnl,
              struct vertex_buffer *VB)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const unsigned n = VB->Count, vs = tnl->fmt.dwords;
   const GLvector4f *v;
   unsigned i, t, off;
   uint32_t *o;

   if (tnl->params.lighting)
      for (i = _TNL_FIRST_MAT; i <= _TNL_LAST_MAT; i++)
         if (VB->AttribPtr[i]->stride)
            return false;

   if (!grow((void **) &tnl->verts, &tnl->verts_size, n * vs, sizeof(uint32_t)))
      return false;

   /* Object space x y z, homogeneous positions divided like the ICD */
   v = VB->AttribPtr[_TNL_ATTRIB_POS];
   for (i = 0, o = tnl->verts; i < n; i++, o += vs) {
      const GLfloat *p = vec_elt(v, i);
      GLfloat x = p[0], y = v->size > 1 ? p[1] : 0.0f;
      GLfloat z = v->size > 2 ? p[2] : 0.0f;

      if (v->size > 3 && p[3] != 1.0f) {
         const GLfloat rw = 1.0f / p[3];

         if (!(p[3] > 0.0f))
            return false;
         x *= rw;
         y *= rw;
         z *= rw;
      }
      o[0] = sis315_fui(x);
      o[1] = sis315_fui(y);
      o[2] = sis315_fui(z);
   }
   off = 3;

   if (tnl->vflags & SIS315_TNL_VTX_NORMAL) {
      v = VB->AttribPtr[_TNL_ATTRIB_NORMAL];
      for (i = 0, o = tnl->verts + off; i < n; i++, o += vs) {
         const GLfloat *p = vec_elt(v, i);

         o[0] = sis315_fui(p[0]);
         o[1] = sis315_fui(p[1]);
         o[2] = sis315_fui(p[2]);
      }
      off += 3;
   }

   if (tnl->vflags & SIS315_TNL_VTX_DIFFUSE) {
      v = VB->AttribPtr[_TNL_ATTRIB_COLOR0];
      if (v->stride == 0) {
         const uint32_t c = pack_argb(v->start, v->size);

         for (i = 0, o = tnl->verts + off; i < n; i++, o += vs)
            *o = c;
      } else {
         for (i = 0, o = tnl->verts + off; i < n; i++, o += vs)
            *o = pack_argb(vec_elt(v, i), v->size);
      }
      off++;
   }

   if (tnl->vflags & SIS315_TNL_VTX_SPECULAR) {
      v = VB->AttribPtr[_TNL_ATTRIB_COLOR1];
      for (i = 0, o = tnl->verts + off; i < n; i++, o += vs)
         *o = pack_argb(vec_elt(v, i), v->size);
      off++;
   }

   for (t = 0; t < tnl->ntex; t++, off += 2) {
      const unsigned unit = smesa->tmu_source[t];
      const GLfloat *m = ctx->TextureMatrixStack[unit].Top->m;
      const bool gen = ctx->Texture._TexGenEnabled & (1u << unit);

      v = VB->AttribPtr[_TNL_ATTRIB_TEX(unit)];
      for (i = 0, o = tnl->verts + off; i < n; i++, o += vs) {
         const GLfloat *p = vec_elt(v, i);
         GLfloat s = p[0], tt = v->size > 1 ? p[1] : 0.0f;

         if (v->size > 3 && p[3] != 1.0f)
            return false;
         if (gen)
            sis315TnlTexgen(ctx, tnl, VB, unit, i, &s, &tt);
         if (tnl->texmat[t]) {
            const GLfloat r = v->size > 2 ? p[2] : 0.0f;
            const GLfloat s0 = s;

            s = m[0] * s0 + m[4] * tt + m[8] * r + m[12];
            tt = m[1] * s0 + m[5] * tt + m[9] * r + m[13];
         }
         o[0] = sis315_fui(s);
         o[1] = sis315_fui(tt);
      }
   }
   return true;
}

/* Lists of the primitive in the order of t_vb_rendertmp.h, last vertex provoking */
static unsigned
sis315TnlLists(struct sis315_tnl *tnl, const GLuint *elts, GLenum mode,
               GLuint start, GLuint count, bool begin, bool end)
{
   GLuint *d = tnl->idx;
   const GLuint e = start + count;
   GLuint j;

#define ELT(x) (elts ? elts[x] : (x))
#define TRI(a, b, c) do { *d++ = ELT(a); *d++ = ELT(b); *d++ = ELT(c); } while (0)
#define LINE(a, b) do { *d++ = ELT(a); *d++ = ELT(b); } while (0)

   switch (mode) {
   case GL_POINTS:
      for (j = start; j < e; j++)
         *d++ = ELT(j);
      break;
   case GL_LINES:
      for (j = start + 1; j < e; j += 2)
         LINE(j - 1, j);
      break;
   case GL_LINE_STRIP:
      for (j = start + 1; j < e; j++)
         LINE(j - 1, j);
      break;
   case GL_LINE_LOOP:
      if (count < 2)
         break;
      if (begin)
         LINE(start, start + 1);
      for (j = start + 2; j < e; j++)
         LINE(j - 1, j);
      if (end)
         LINE(e - 1, start);
      break;
   case GL_TRIANGLES:
      for (j = start + 2; j < e; j += 3)
         TRI(j - 2, j - 1, j);
      break;
   case GL_TRIANGLE_STRIP: {
      GLuint parity = 0;

      for (j = start + 2; j < e; j++, parity ^= 1)
         TRI(j - 2 + parity, j - 1 - parity, j);
      break;
   }
   case GL_TRIANGLE_FAN:
      for (j = start + 2; j < e; j++)
         TRI(start, j - 1, j);
      break;
   case GL_QUADS:
      for (j = start + 3; j < e; j += 4) {
         TRI(j - 3, j - 2, j);
         TRI(j - 2, j - 1, j);
      }
      break;
   case GL_QUAD_STRIP:
      for (j = start + 3; j < e; j += 2) {
         TRI(j - 1, j - 3, j);
         TRI(j - 3, j - 2, j);
      }
      break;
   case GL_POLYGON:
      for (j = start + 2; j < e; j++)
         TRI(j - 1, j, start);
      break;
   default:
      break;
   }
#undef ELT
#undef TRI
#undef LINE
   return d - tnl->idx;
}

static void
sis315TnlEmitList(struct sis315_context *smesa, struct sis315_tnl *tnl,
                  unsigned n)
{
   const unsigned vs = tnl->fmt.dwords;
   unsigned i = 0;

   while (i < n) {
      const unsigned k = MIN2(n - i, SIS315_TNL_CHUNK);
      uint32_t *dst = sis315AllocVerts(smesa, k * vs);
      unsigned j;

      for (j = 0; j < k; j++, dst += vs)
         memcpy(dst, tnl->verts + tnl->idx[i + j] * vs, vs * sizeof(uint32_t));
      i += k;
   }
}

static GLboolean
sis315RunTnl(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_tnl *tnl = smesa->tnl;
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   unsigned i;

   (void) stage;
   if (!tnl->active || smesa->Fallback || !sis315TnlPack(ctx, tnl, VB))
      return GL_TRUE;

   smesa->tnl_emit = true;
   for (i = 0; i < VB->PrimitiveCount; i++) {
      const struct _mesa_prim *pr = &VB->Primitive[i];
      const enum sis315_prim cls = pr->mode == GL_POINTS ? SIS315_PRIM_POINTS :
                                   pr->mode <= GL_LINE_STRIP ? SIS315_PRIM_LINES :
                                   SIS315_PRIM_TRIANGLES;
      unsigned n;

      if (!pr->count)
         continue;
      if (!grow((void **) &tnl->idx, &tnl->idx_size, 3 * pr->count + 6,
                sizeof(GLuint)))
         break;
      n = sis315TnlLists(tnl, VB->Elts, pr->mode, pr->start, pr->count,
                         pr->begin, pr->end);
      if (!n)
         continue;
      if (smesa->hw_prim != cls) {
         sis315FlushVertices(smesa);
         smesa->hw_prim = cls;
      }
      sis315TnlEmitList(smesa, tnl, n);
   }
   smesa->tnl_emit = false;
   return GL_FALSE;
}

static const struct tnl_pipeline_stage sis315_tnl_stage = {
   "sis315 hardware T&L",
   NULL, NULL, NULL, NULL,
   sis315RunTnl
};

static const struct tnl_pipeline_stage *sis315_pipeline[] = {
   &sis315_tnl_stage,
   &_tnl_vertex_transform_stage,
   &_tnl_normal_transform_stage,
   &_tnl_lighting_stage,
   &_tnl_texgen_stage,
   &_tnl_texture_transform_stage,
   &_tnl_point_attenuation_stage,
   &_tnl_vertex_program_stage,
   &_tnl_fog_coordinate_stage,
   &_tnl_render_stage,
   NULL
};

void
sis315InitTnl(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const int mode = driQueryOptioni(&smesa->optionCache, "sis315_tnl");

   if (mode == 0 || (mode == 1 && !sis315_tnl_default(smesa->chip)) ||
       smesa->chip->no_icd_3d)
      return;

   smesa->tnl = calloc(1, sizeof(*smesa->tnl));
   if (!smesa->tnl)
      return;
   sis315_tnl_shadow_init(smesa->chip, &smesa->tnl->shadow);

   _tnl_destroy_pipeline(ctx);
   _tnl_install_pipeline(ctx, sis315_pipeline);
}

void
sis315DestroyTnl(struct sis315_context *smesa)
{
   if (!smesa->tnl)
      return;
   free(smesa->tnl->verts);
   free(smesa->tnl->idx);
   free(smesa->tnl);
   smesa->tnl = NULL;
}
