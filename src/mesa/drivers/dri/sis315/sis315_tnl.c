/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tnl.c
 * Hardware T&L: when the GL state is one the vendor ICD keeps on the T&L
 * engine (SiSCheckDisableTnL, probed with icdemu, docs/sis315 TRACE-NOTES
 * "Hardware T&L"), the draw hook sends float arrays (byte colours) straight
 * into the burst; other inputs go through tnl's import to a stage running
 * first in the pipeline, which sends the object space vertices itself and
 * ends the pipeline.  Otherwise the software stages and sis315_tris.c draw
 * the vertex buffer.
 *
 * Strips, fans and line strips go out natively where they save stream
 * dwords, the rest as lists like the ICD; the engine clips, culls, lights
 * and fogs; S / T texgen, the texture matrix and w divides stay on the
 * CPU.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/condrender.h"
#include "main/macros.h"
#include "main/state.h"
#include "math/m_matrix.h"
#include "util/bitscan.h"
#include "vbo/vbo.h"

#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_screen.h"
#include "sis315_state.h"
#include "sis315_tnl.h"
#include "sis315_tnlpack.h"
#include "sis315_vbuf.h"

/* Vertices per burst allocation, whole points, lines and triangles */
#define SIS315_TNL_CHUNK	240

/* GL state the register image is built from (sis315TnlParams) */
#define SIS315_TNL_IMAGE_STATE	(_NEW_MODELVIEW | _NEW_PROJECTION | _NEW_VIEWPORT | \
				 _NEW_BUFFERS | _NEW_POLYGON | _NEW_TRANSFORM | \
				 _NEW_LIGHT_CONSTANTS | _NEW_LIGHT_STATE | \
				 _NEW_MATERIAL | _NEW_FOG | _NEW_PROGRAM)

static inline const GLfloat *
vec_elt(const GLvector4f *v, GLuint i)
{
   return (const GLfloat *) ((const GLubyte *) v->start + i * v->stride);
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
sis315TnlValidate(struct gl_context *ctx, unsigned new_state)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_tnl *tnl = smesa->tnl;
   const char *refused;
   GLbitfield image_state = SIS315_TNL_IMAGE_STATE;
   uint32_t en0;
   unsigned i;

   if (!tnl)
      return;

   refused = sis315TnlStateRefused(ctx);
   if ((SIS315_DEBUG & DEBUG_FALLBACKS) && tnl->active != !refused)
      fprintf(stderr, "sis315: %s T&L%s%s\n", refused ? "software" : "hardware",
              refused ? ": " : "", refused ? refused : "");
   tnl->active = !refused;

   /* Colour material copies the current colour into the material */
   if (ctx->Light.Enabled && ctx->Light.ColorMaterialEnabled)
      image_state |= _NEW_CURRENT_ATTRIB;
   tnl->pending |= new_state;

   if (tnl->active) {
      struct sis315_tnl_params *p = &tnl->params;

      if (tnl->pending & image_state) {
         sis315TnlParams(ctx, p);
         sis315_tnl_build(smesa->chip, p, &tnl->image);
         tnl->pending = 0;
         tnl->synced = false;
      }

      tnl->vflags = p->lighting ? SIS315_TNL_VTX_NORMAL : SIS315_TNL_VTX_DIFFUSE;
      if (p->lighting && p->colormat != SIS315_TNL_CM_NONE)
         tnl->vflags |= SIS315_TNL_VTX_DIFFUSE;
      if (p->vtx_specular)
         tnl->vflags |= SIS315_TNL_VTX_SPECULAR;
      tnl->ntex = smesa->nstages;
      tnl->texgen = false;
      for (i = 0; i < tnl->ntex; i++) {
         const unsigned unit = smesa->tmu_source[i];

         tnl->texmat[i] = (ctx->Texture._TexMatEnabled & ENABLE_TEXMAT(unit)) != 0;
         tnl->texgen |= tnl->texmat[i] || (ctx->Texture._TexGenEnabled & (1u << unit));
      }
      sis315_tnl_vtxfmt_init(smesa->chip, tnl->vflags, tnl->ntex, &tnl->fmt);
      tnl->emit = sis315_tnl_emitter(tnl->vflags, tnl->ntex);

      /* Lit colours depend on the vertex inputs alone, not the position */
      tnl->flat_inputs = !p->lighting || !p->local_viewer;
      for (i = 0; p->lighting && i < p->nlights; i++)
         if (p->light[i].type != SIS315_TNL_LIGHT_DIRECTIONAL)
            tnl->flat_inputs = false;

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
   smesa->tnl->synced = false;
}

uint32_t
sis315TnlStartPrimitive(struct sis315_context *smesa, enum sis315_topo topo)
{
   struct sis315_tnl *tnl = smesa->tnl;
   struct sis315_stream *s = &smesa->cmdbuf.s;
   const uint32_t prim = tnl->prim[smesa->hw_prim];

   /* The shadow compare of the whole image only after a change */
   if (!tnl->synced) {
      sis315_tnl_emit(s, &tnl->image, &tnl->shadow);
      tnl->synced = true;
   }
   sis315_tnl_emit_vtxfmt(s, smesa->chip, prim | topo, tnl->vflags, &tnl->fmt);
   tnl->live = true;
   return prim;
}

void
sis315TnlLeave(struct sis315_context *smesa)
{
   struct sis315_tnl *tnl = smesa->tnl;

   if (tnl->live) {
      sis315_tnl_emit_leave(&smesa->cmdbuf.s, smesa->chip, &tnl->shadow);
      tnl->live = false;
      tnl->synced = false;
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

/* Colour k (0 diffuse, 1 specular) of n tnl vertices as ARGB dwords */
static bool
sis315TnlColorVB(struct sis315_tnl *tnl, const GLvector4f *v, unsigned k,
                 unsigned n, const uint8_t **ptr, unsigned *stride)
{
   if (v->stride == 0) {
      tnl->color_const[k] = sis315_tnl_argb(v->start, v->size);
      *ptr = (const uint8_t *) &tnl->color_const[k];
      *stride = 0;
      return true;
   }
   if (!grow((void **) &tnl->color_tmp[k], &tnl->color_size[k], n, sizeof(uint32_t)))
      return false;
   sis315_tnl_argb_from_float(tnl->color_tmp[k], v->start, v->stride, v->size, n);
   *ptr = (const uint8_t *) tnl->color_tmp[k];
   *stride = 4;
   return true;
}

/*
 * Sources of the tnl vertex buffer; positions and texture coordinates the
 * CPU changes (w divide, texgen, texture matrix) go through scratch arrays.
 * False for inputs only the software path handles (per vertex materials,
 * w <= 0, projective q).
 */
static bool
sis315TnlSourceVB(struct gl_context *ctx, struct sis315_tnl *tnl,
                  struct vertex_buffer *VB, struct sis315_tnl_src *src)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const unsigned n = VB->Count;
   const GLvector4f *v;
   unsigned i, t;

   if (tnl->params.lighting)
      for (i = _TNL_FIRST_MAT; i <= _TNL_LAST_MAT; i++)
         if (VB->AttribPtr[i]->stride)
            return false;

   /* Object space x y z, homogeneous positions divided like the ICD */
   v = VB->AttribPtr[_TNL_ATTRIB_POS];
   if (v->size == 3) {
      src->pos = (const uint8_t *) v->start;
      src->pos_stride = v->stride;
   } else {
      GLfloat *o;

      if (!grow((void **) &tnl->pos_tmp, &tnl->pos_size, 3 * n, sizeof(GLfloat)))
         return false;
      for (i = 0, o = tnl->pos_tmp; i < n; i++, o += 3) {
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
         o[0] = x;
         o[1] = y;
         o[2] = z;
      }
      src->pos = (const uint8_t *) tnl->pos_tmp;
      src->pos_stride = 3 * sizeof(GLfloat);
   }

   if (tnl->vflags & SIS315_TNL_VTX_NORMAL) {
      v = VB->AttribPtr[_TNL_ATTRIB_NORMAL];
      src->normal = (const uint8_t *) v->start;
      src->normal_stride = v->stride;
   }
   if ((tnl->vflags & SIS315_TNL_VTX_DIFFUSE) &&
       !sis315TnlColorVB(tnl, VB->AttribPtr[_TNL_ATTRIB_COLOR0], 0, n,
                         &src->diffuse, &src->diffuse_stride))
      return false;
   if ((tnl->vflags & SIS315_TNL_VTX_SPECULAR) &&
       !sis315TnlColorVB(tnl, VB->AttribPtr[_TNL_ATTRIB_COLOR1], 1, n,
                         &src->specular, &src->specular_stride))
      return false;

   for (t = 0; t < tnl->ntex; t++) {
      const unsigned unit = smesa->tmu_source[t];
      const GLfloat *m = ctx->TextureMatrixStack[unit].Top->m;
      const bool gen = ctx->Texture._TexGenEnabled & (1u << unit);
      GLfloat *o;

      v = VB->AttribPtr[_TNL_ATTRIB_TEX(unit)];
      if (v->size == 2 && !gen && !tnl->texmat[t]) {
         src->tex[t] = (const uint8_t *) v->start;
         src->tex_stride[t] = v->stride;
         continue;
      }

      if (!grow((void **) &tnl->tex_tmp[t], &tnl->tex_size[t], 2 * n, sizeof(GLfloat)))
         return false;
      for (i = 0, o = tnl->tex_tmp[t]; i < n; i++, o += 2) {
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
         o[0] = s;
         o[1] = tt;
      }
      src->tex[t] = (const uint8_t *) tnl->tex_tmp[t];
      src->tex_stride[t] = 2 * sizeof(GLfloat);
   }
   return true;
}

/*
 * A strip, fan or line strip natively (3D-NOTES "Native strips and
 * fans"), false leaves it to the lists; the engine culls the triangles.
 */
static bool
sis315TnlEmitNative(struct sis315_context *smesa, struct sis315_tnl *tnl,
                    const struct sis315_tnl_src *src, GLenum mode,
                    const uint32_t *elts, unsigned start, unsigned count,
                    bool begin, bool end)
{
   const enum sis315_topo topo = sis315_native_topo(mode);
   const bool line = mode == GL_LINE_STRIP || mode == GL_LINE_LOOP;
   const bool fan = topo == SIS315_TOPO_FAN;
   const unsigned vs = tnl->fmt.dwords;
   const unsigned m = sis315_native_vertices(mode, count);
   const uint32_t *list = elts ? elts + start : NULL;
   unsigned pos = 0, first, n, k;

   if (!smesa->strips || topo == SIS315_TOPO_LIST || !m ||
       (mode == GL_LINE_LOOP && !(begin && end)) ||
       !sis315_native_worth(mode, count, vs, sis315NativeOverhead(smesa)))
      return false;
   if (smesa->flat_shade) {
      const enum sis315_flat_need need = sis315_native_flat_need(mode, smesa->strips);

      if (need != SIS315_FLAT_NONE &&
          (!tnl->flat_inputs ||
           !sis315_tnl_flat_alike(src, tnl->vflags, list, start, MIN2(m, count),
                                  need == SIS315_FLAT_PAIRS)))
         return false;
   }

   /* Loops close on their first vertex */
   if (mode == GL_LINE_LOOP) {
      if (!grow((void **) &tnl->idx, &tnl->idx_size, m, sizeof(uint32_t)))
         return false;
      for (k = 0; k < count; k++)
         tnl->idx[k] = list ? list[k] : start + k;
      tnl->idx[count] = tnl->idx[0];
      list = tnl->idx;
   }

   while (sis315_native_next(topo, line, m, &pos, &first, &n)) {
      uint32_t *d = sis315AllocNative(smesa, topo, (n + fan) * vs);

      if (fan)
         d = tnl->emit(src, d, list, start, 1);
      tnl->emit(src, d, list ? list + first : NULL, start + first, n);
   }
   return true;
}

/* One GL primitive into the open burst, elts index the sources */
static void
sis315TnlEmitPrim(struct sis315_context *smesa, struct sis315_tnl *tnl,
                  const struct sis315_tnl_src *src, GLenum mode,
                  const uint32_t *elts, unsigned start, unsigned count,
                  bool begin, bool end)
{
   const unsigned vs = tnl->fmt.dwords;
   const enum sis315_prim cls = sis315_tnl_prim_class(mode);
   const uint32_t *list;
   unsigned n, i, seq;

   if (smesa->hw_prim != cls) {
      sis315FlushVertices(smesa);
      smesa->hw_prim = cls;
   }
   if (sis315TnlEmitNative(smesa, tnl, src, mode, elts, start, count, begin, end))
      return;

   if (sis315_tnl_is_list(mode)) {
      n = sis315_tnl_list_count(mode, count);
      list = elts ? elts + start : NULL;
      seq = start;
   } else {
      if (!grow((void **) &tnl->idx, &tnl->idx_size, SIS315_TNL_LISTS_MAX(count),
                sizeof(uint32_t)))
         return;
      n = sis315_tnl_lists(tnl->idx, elts, mode, start, count, begin, end);
      list = tnl->idx;
      seq = 0;
   }
   if (!n)
      return;

   for (i = 0; i < n; i += SIS315_TNL_CHUNK) {
      const unsigned k = MIN2(n - i, SIS315_TNL_CHUNK);

      tnl->emit(src, sis315AllocVerts(smesa, k * vs), list ? list + i : NULL,
                seq + i, k);
   }
}

/*
 * Indexed buffer mode (3D-NOTES "Vertex buffer and indexed buffer mode")
 * when the triangle primitives save bytes: source vertices 0 .. n - 1
 * once into the vertex buffer, true when they are there.
 */
static bool
sis315TnlVbuf(struct sis315_context *smesa, struct sis315_tnl *tnl,
              const struct sis315_tnl_src *src, const struct _mesa_prim *prim,
              unsigned nr_prims, unsigned n)
{
   unsigned inl = 0, nidx = 0, i;
   void *map;

   if (!smesa->vbuf.mode)
      return false;
   for (i = 0; i < nr_prims; i++) {
      if (!prim[i].count ||
          sis315_tnl_prim_class(prim[i].mode) != SIS315_PRIM_TRIANGLES)
         continue;
      nidx += sis315_vbuf_tri_indices(prim[i].mode, prim[i].count);
      inl += sis315_vbuf_inline_vertices(prim[i].mode, prim[i].count,
                                         smesa->strips);
   }
   if (!nidx || !sis315_vbuf_worth(n, nidx, inl, tnl->fmt.dwords))
      return false;
   map = sis315VbufVertices(smesa, n, tnl->fmt.dwords);
   if (!map)
      return false;
   tnl->emit(src, map, NULL, 0, n);
   sis315VbufDone(smesa);
   return true;
}

/* A triangle class primitive as indices into the vertex buffer */
static void
sis315TnlEmitPrimIdx(struct sis315_context *smesa, struct sis315_tnl *tnl,
                     GLenum mode, const uint32_t *elts, unsigned start,
                     unsigned count, bool begin, bool end)
{
   const uint32_t *list;
   unsigned n, i, k, j, seq;

   if (smesa->hw_prim != SIS315_PRIM_TRIANGLES) {
      sis315FlushVertices(smesa);
      smesa->hw_prim = SIS315_PRIM_TRIANGLES;
   }
   if (mode == GL_TRIANGLES) {
      n = sis315_tnl_list_count(mode, count);
      list = elts ? elts + start : NULL;
      seq = start;
   } else {
      if (!grow((void **) &tnl->idx, &tnl->idx_size, SIS315_TNL_LISTS_MAX(count),
                sizeof(uint32_t)))
         return;
      n = sis315_tnl_lists(tnl->idx, elts, mode, start, count, begin, end);
      list = tnl->idx;
      seq = 0;
   }

   for (i = 0; i < n; i += k) {
      k = MIN2(n - i, SIS315_TNL_CHUNK);
      if (!sis315AllocIdx(smesa, k))
         return;
      for (j = i; j < i + k; j++)
         sis315PutIdx(smesa, list ? list[j] : seq + j);
   }
}

static GLboolean
sis315RunTnl(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_tnl *tnl = smesa->tnl;
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   struct sis315_tnl_src src;
   unsigned i;
   bool vbuf;

   (void) stage;
   if (!tnl->active || smesa->Fallback || !sis315TnlSourceVB(ctx, tnl, VB, &src))
      return GL_TRUE;

   smesa->tnl_emit = true;
   vbuf = sis315TnlVbuf(smesa, tnl, &src, VB->Primitive, VB->PrimitiveCount,
                        VB->Count);
   for (i = 0; i < VB->PrimitiveCount; i++) {
      const struct _mesa_prim *pr = &VB->Primitive[i];

      if (!pr->count)
         continue;
      if (vbuf && sis315_tnl_prim_class(pr->mode) == SIS315_PRIM_TRIANGLES)
         sis315TnlEmitPrimIdx(smesa, tnl, pr->mode, VB->Elts, pr->start,
                              pr->count, pr->begin, pr->end);
      else
         sis315TnlEmitPrim(smesa, tnl, &src, pr->mode, VB->Elts, pr->start,
                           pr->count, pr->begin, pr->end);
   }
   smesa->tnl_emit = false;
   return GL_FALSE;
}

/* Array of an attribute as tnl's bind_inputs reads it, mapping its buffer */
static const GLubyte *
sis315TnlArrayPtr(struct gl_context *ctx, const struct tnl_vertex_array *a,
                  struct gl_buffer_object **bo, unsigned *nr_bo)
{
   const struct gl_vertex_buffer_binding *binding = a->BufferBinding;
   struct gl_buffer_object *obj = binding->BufferObj;

   if (!obj)
      return a->VertexAttrib->Ptr;
   if (!obj->Mappings[MAP_INTERNAL].Pointer) {
      ctx->Driver.MapBufferRange(ctx, 0, obj->Size, GL_MAP_READ_BIT, obj,
                                 MAP_INTERNAL);
      if (!obj->Mappings[MAP_INTERNAL].Pointer)
         return NULL;
      bo[(*nr_bo)++] = obj;
   }
   return ADD_POINTERS(obj->Mappings[MAP_INTERNAL].Pointer,
                       binding->Offset + a->VertexAttrib->RelativeOffset);
}

static inline bool
sis315_aligned(const void *p, unsigned stride)
{
   return !(((uintptr_t) p | stride) & 3);
}

/* Float array of size components, vertex lo first */
static bool
sis315TnlFloatArray(struct gl_context *ctx, const struct tnl_vertex_array *a,
                    unsigned size, unsigned lo, struct gl_buffer_object **bo,
                    unsigned *nr_bo, const uint8_t **ptr, unsigned *stride)
{
   const GLubyte *p;

   if (a->VertexAttrib->Format.Type != GL_FLOAT ||
       a->VertexAttrib->Format.Size != size)
      return false;
   p = sis315TnlArrayPtr(ctx, a, bo, nr_bo);
   *stride = a->BufferBinding->Stride;
   if (!p || !sis315_aligned(p, *stride))
      return false;
   *ptr = p + lo * *stride;
   return true;
}

/* Colour array as ARGB dwords: BGRA bytes as they are, others converted */
static bool
sis315TnlColorArray(struct gl_context *ctx, struct sis315_tnl *tnl,
                    const struct tnl_vertex_array *a, unsigned k, unsigned lo,
                    unsigned n, struct gl_buffer_object **bo, unsigned *nr_bo,
                    const uint8_t **ptr, unsigned *stride)
{
   const struct gl_vertex_format *f = &a->VertexAttrib->Format;
   const unsigned s = a->BufferBinding->Stride;
   const GLubyte *p;

   if (f->Type == GL_FLOAT ? f->Size < 3 :
       f->Type != GL_UNSIGNED_BYTE || f->Size != 4)
      return false;
   p = sis315TnlArrayPtr(ctx, a, bo, nr_bo);
   if (!p)
      return false;
   p += lo * s;

   if (f->Type == GL_UNSIGNED_BYTE && f->Format == GL_BGRA && sis315_aligned(p, s)) {
      *ptr = p;
      *stride = s;
      return true;
   }
   if (s == 0) {
      if (f->Type == GL_FLOAT)
         tnl->color_const[k] = sis315_tnl_argb((const GLfloat *) p, f->Size);
      else if (f->Format == GL_BGRA)
         sis315_tnl_argb_from_bgra8(&tnl->color_const[k], p, 0, 1);
      else
         sis315_tnl_argb_from_rgba8(&tnl->color_const[k], p, 0, 1);
      *ptr = (const uint8_t *) &tnl->color_const[k];
      *stride = 0;
      return true;
   }

   if ((f->Type == GL_FLOAT && !sis315_aligned(p, s)) ||
       !grow((void **) &tnl->color_tmp[k], &tnl->color_size[k], n, sizeof(uint32_t)))
      return false;
   if (f->Type == GL_FLOAT)
      sis315_tnl_argb_from_float(tnl->color_tmp[k], p, s, f->Size, n);
   else if (f->Format == GL_BGRA)
      sis315_tnl_argb_from_bgra8(tnl->color_tmp[k], p, s, n);
   else
      sis315_tnl_argb_from_rgba8(tnl->color_tmp[k], p, s, n);
   *ptr = (const uint8_t *) tnl->color_tmp[k];
   *stride = 4;
   return true;
}

/* Sources straight from the arrays for vertices lo .. lo + n - 1 */
static bool
sis315TnlSourceArrays(struct gl_context *ctx, struct sis315_tnl *tnl,
                      const struct tnl_vertex_array *arrays, unsigned lo,
                      unsigned n, struct gl_buffer_object **bo, unsigned *nr_bo,
                      struct sis315_tnl_src *src)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   unsigned t;

   if (!sis315TnlFloatArray(ctx, &arrays[VERT_ATTRIB_POS], 3, lo, bo, nr_bo,
                            &src->pos, &src->pos_stride))
      return false;
   if ((tnl->vflags & SIS315_TNL_VTX_NORMAL) &&
       !sis315TnlFloatArray(ctx, &arrays[VERT_ATTRIB_NORMAL], 3, lo, bo, nr_bo,
                            &src->normal, &src->normal_stride))
      return false;
   if ((tnl->vflags & SIS315_TNL_VTX_DIFFUSE) &&
       !sis315TnlColorArray(ctx, tnl, &arrays[VERT_ATTRIB_COLOR0], 0, lo, n,
                            bo, nr_bo, &src->diffuse, &src->diffuse_stride))
      return false;
   if ((tnl->vflags & SIS315_TNL_VTX_SPECULAR) &&
       !sis315TnlColorArray(ctx, tnl, &arrays[VERT_ATTRIB_COLOR1], 1, lo, n,
                            bo, nr_bo, &src->specular, &src->specular_stride))
      return false;
   for (t = 0; t < tnl->ntex; t++)
      if (!sis315TnlFloatArray(ctx, &arrays[VERT_ATTRIB_TEX(smesa->tmu_source[t])],
                               2, lo, bo, nr_bo, &src->tex[t], &src->tex_stride[t]))
         return false;
   return true;
}

/* Indices of a primitive relative to the first source vertex */
static const uint32_t *
sis315TnlElts(struct sis315_tnl *tnl, const void *ib, unsigned shift,
              unsigned start, unsigned count, int bias)
{
   unsigned i;

   if (shift == 2 && bias == 0)
      return (const uint32_t *) ib + start;
   if (!grow((void **) &tnl->elts, &tnl->elts_size, count, sizeof(uint32_t)))
      return NULL;
   if (shift == 2) {
      const uint32_t *in = (const uint32_t *) ib + start;

      for (i = 0; i < count; i++)
         tnl->elts[i] = in[i] + bias;
   } else if (shift == 1) {
      const uint16_t *in = (const uint16_t *) ib + start;

      for (i = 0; i < count; i++)
         tnl->elts[i] = in[i] + bias;
   } else {
      const uint8_t *in = (const uint8_t *) ib + start;

      for (i = 0; i < count; i++)
         tnl->elts[i] = in[i] + bias;
   }
   return tnl->elts;
}

/*
 * The draw without tnl's input import and pipeline: float arrays (unsigned
 * byte colours) go straight into the burst.  False leaves it to _tnl_draw
 * and the stage above (other types, texgen, texture matrices, w != 1).
 */
static bool
sis315TnlDrawDirect(struct gl_context *ctx, const struct _mesa_prim *prim,
                    unsigned nr_prims, const struct _mesa_index_buffer *ib,
                    bool index_bounds_valid, unsigned min_index, unsigned max_index)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_tnl *tnl = smesa->tnl;
   struct gl_buffer_object *bo[8];
   struct sis315_tnl_src src;
   const GLubyte *ibp = NULL;
   unsigned nr_bo = 0, i;
   int64_t lo, hi;
   bool ok = false, vbuf;

   if (!tnl->active || smesa->Fallback || tnl->texgen ||
       (tnl->params.lighting &&
        (ctx->Array._DrawVAOEnabledAttribs & VERT_BIT_MAT_ALL)))
      return false;
   if (!_mesa_check_conditional_render(ctx))
      return true;

   if (ib) {
      int bmin = prim[0].basevertex, bmax = bmin;

      for (i = 1; i < nr_prims; i++) {
         bmin = MIN2(bmin, prim[i].basevertex);
         bmax = MAX2(bmax, prim[i].basevertex);
      }
      if (!index_bounds_valid)
         vbo_get_minmax_indices(ctx, prim, ib, &min_index, &max_index, nr_prims,
                                false, 0);
      lo = (int64_t) min_index + bmin;
      hi = (int64_t) max_index + bmax;
   } else {
      lo = UINT32_MAX;
      hi = 0;
      for (i = 0; i < nr_prims; i++) {
         if (!prim[i].count)
            continue;
         lo = MIN2(lo, prim[i].start);
         hi = MAX2(hi, (int64_t) prim[i].start + prim[i].count - 1);
      }
   }
   if (lo < 0 || hi < lo || hi > UINT32_MAX)
      return hi < lo;

   if (!sis315TnlSourceArrays(ctx, tnl, _tnl_bind_inputs(ctx), lo, hi - lo + 1,
                              bo, &nr_bo, &src))
      goto unmap;

   if (ib) {
      struct gl_buffer_object *obj = ib->obj;

      if (!obj) {
         ibp = ib->ptr;
      } else {
         if (!obj->Mappings[MAP_INTERNAL].Pointer) {
            ctx->Driver.MapBufferRange(ctx, 0, obj->Size, GL_MAP_READ_BIT, obj,
                                       MAP_INTERNAL);
            if (!obj->Mappings[MAP_INTERNAL].Pointer)
               goto unmap;
            bo[nr_bo++] = obj;
         } else if (obj->Mappings[MAP_INTERNAL].Offset) {
            goto unmap;
         }
         ibp = ADD_POINTERS(obj->Mappings[MAP_INTERNAL].Pointer, ib->ptr);
      }
   }

   ok = true;
   smesa->tnl_emit = true;
   vbuf = sis315TnlVbuf(smesa, tnl, &src, prim, nr_prims, hi - lo + 1);
   for (i = 0; i < nr_prims; i++) {
      const struct _mesa_prim *pr = &prim[i];
      const bool idx = vbuf &&
                       sis315_tnl_prim_class(pr->mode) == SIS315_PRIM_TRIANGLES;

      if (!pr->count)
         continue;
      if (ib) {
         const uint32_t *elts = sis315TnlElts(tnl, ibp, ib->index_size_shift,
                                              pr->start, pr->count,
                                              pr->basevertex - (int) lo);
         if (elts && idx)
            sis315TnlEmitPrimIdx(smesa, tnl, pr->mode, elts, 0, pr->count,
                                 pr->begin, pr->end);
         else if (elts)
            sis315TnlEmitPrim(smesa, tnl, &src, pr->mode, elts, 0, pr->count,
                              pr->begin, pr->end);
      } else if (idx) {
         sis315TnlEmitPrimIdx(smesa, tnl, pr->mode, NULL, pr->start - lo,
                              pr->count, pr->begin, pr->end);
      } else {
         sis315TnlEmitPrim(smesa, tnl, &src, pr->mode, NULL, pr->start - lo,
                           pr->count, pr->begin, pr->end);
      }
   }
   smesa->tnl_emit = false;

unmap:
   for (i = 0; i < nr_bo; i++)
      ctx->Driver.UnmapBuffer(ctx, bo[i], MAP_INTERNAL);
   return ok;
}

static void
sis315TnlDraw(struct gl_context *ctx, const struct _mesa_prim *prim,
              unsigned nr_prims, const struct _mesa_index_buffer *ib,
              bool index_bounds_valid, bool primitive_restart,
              unsigned restart_index, unsigned min_index, unsigned max_index,
              unsigned num_instances, unsigned base_instance)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   if (num_instances == 1 && !primitive_restart) {
      sis315PrepareRender(smesa);
      if (smesa->NewGLState)
         sis315ValidateState(ctx);
      if (sis315TnlDrawDirect(ctx, prim, nr_prims, ib, index_bounds_valid,
                              min_index, max_index))
         return;
   }
   _tnl_draw(ctx, prim, nr_prims, ib, index_bounds_valid, primitive_restart,
             restart_index, min_index, max_index, num_instances, base_instance);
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
   smesa->tnl->pending = ~0u;
   sis315_tnl_shadow_init(smesa->chip, &smesa->tnl->shadow);

   _tnl_destroy_pipeline(ctx);
   _tnl_install_pipeline(ctx, sis315_pipeline);
   ctx->Driver.Draw = sis315TnlDraw;
}

void
sis315DestroyTnl(struct sis315_context *smesa)
{
   struct sis315_tnl *tnl = smesa->tnl;
   unsigned i;

   if (!tnl)
      return;
   free(tnl->pos_tmp);
   for (i = 0; i < 2; i++) {
      free(tnl->color_tmp[i]);
      free(tnl->tex_tmp[i]);
   }
   free(tnl->elts);
   free(tnl->idx);
   free(tnl);
   smesa->tnl = NULL;
}
