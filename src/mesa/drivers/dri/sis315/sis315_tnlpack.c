/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tnlpack.c
 * Hardware T&L vertex emitters: the vertex layout of sis315_tnl_vtxfmt_init
 * (x y z [nx ny nz] [diffuse] [specular] [s0 t0] [s1 t1]) is a compile time
 * constant of each emitter, so the per vertex loop is plain dword moves.
 */

#include <GL/gl.h>

#include "sis315_tnlpack.h"

typedef uint32_t __attribute__((may_alias)) u32a;

static inline __attribute__((always_inline)) uint32_t *
emit_vertex(const struct sis315_tnl_src *s, uint32_t *restrict d, unsigned i,
            const unsigned fl, const unsigned ntex)
{
   const u32a *p = (const u32a *) (s->pos + i * s->pos_stride);

   d[0] = p[0];
   d[1] = p[1];
   d[2] = p[2];
   d += 3;
   if (fl & SIS315_TNL_VTX_NORMAL) {
      p = (const u32a *) (s->normal + i * s->normal_stride);
      d[0] = p[0];
      d[1] = p[1];
      d[2] = p[2];
      d += 3;
   }
   if (fl & SIS315_TNL_VTX_DIFFUSE)
      *d++ = *(const u32a *) (s->diffuse + i * s->diffuse_stride);
   if (fl & SIS315_TNL_VTX_SPECULAR)
      *d++ = *(const u32a *) (s->specular + i * s->specular_stride);
   if (ntex > 0) {
      p = (const u32a *) (s->tex[0] + i * s->tex_stride[0]);
      d[0] = p[0];
      d[1] = p[1];
      d += 2;
   }
   if (ntex > 1) {
      p = (const u32a *) (s->tex[1] + i * s->tex_stride[1]);
      d[0] = p[0];
      d[1] = p[1];
      d += 2;
   }
   return d;
}

static inline __attribute__((always_inline)) uint32_t *
emit_tmpl(const struct sis315_tnl_src *src, uint32_t *restrict d,
          const uint32_t *elts, unsigned start, unsigned n,
          const unsigned fl, const unsigned ntex)
{
   /* A local copy: the dword stores cannot alias the pointers and strides */
   const struct sis315_tnl_src s = *src;
   unsigned k;

   if (elts) {
      for (k = 0; k < n; k++)
         d = emit_vertex(&s, d, elts[k], fl, ntex);
   } else {
      for (k = 0; k < n; k++)
         d = emit_vertex(&s, d, start + k, fl, ntex);
   }
   return d;
}

#define EMITTER(fl, nt) \
static uint32_t * \
emit_##fl##_##nt(const struct sis315_tnl_src *src, uint32_t *d, \
                 const uint32_t *elts, unsigned start, unsigned n) \
{ \
   return emit_tmpl(src, d, elts, start, n, fl, nt); \
}

#define EMITTERS(fl) EMITTER(fl, 0) EMITTER(fl, 1) EMITTER(fl, 2)
EMITTERS(0) EMITTERS(1) EMITTERS(2) EMITTERS(3)
EMITTERS(4) EMITTERS(5) EMITTERS(6) EMITTERS(7)

#define ROW(fl) { emit_##fl##_0, emit_##fl##_1, emit_##fl##_2 }
static const sis315_tnl_emit_func emitters[8][3] = {
   ROW(0), ROW(1), ROW(2), ROW(3), ROW(4), ROW(5), ROW(6), ROW(7),
};

sis315_tnl_emit_func
sis315_tnl_emitter(unsigned vflags, unsigned ntex)
{
   return emitters[vflags & 7][ntex < 2 ? ntex : 2];
}

enum sis315_prim
sis315_tnl_prim_class(unsigned mode)
{
   return mode == GL_POINTS ? SIS315_PRIM_POINTS :
          mode <= GL_LINE_STRIP ? SIS315_PRIM_LINES : SIS315_PRIM_TRIANGLES;
}

bool
sis315_tnl_is_list(unsigned mode)
{
   return mode == GL_POINTS || mode == GL_LINES || mode == GL_TRIANGLES;
}

/* Whole points, lines or triangles of a list primitive */
unsigned
sis315_tnl_list_count(unsigned mode, unsigned count)
{
   switch (mode) {
   case GL_LINES: return count & ~1u;
   case GL_TRIANGLES: return count - count % 3;
   default: return count;
   }
}

enum sis315_topo
sis315_native_topo(unsigned mode)
{
   switch (mode) {
   case GL_LINE_STRIP:
   case GL_LINE_LOOP:
   case GL_TRIANGLE_STRIP:
   case GL_QUAD_STRIP:
      return SIS315_TOPO_STRIP;
   case GL_TRIANGLE_FAN:
   case GL_POLYGON:
      return SIS315_TOPO_FAN;
   default:
      return SIS315_TOPO_LIST;
   }
}

/* Whole primitives only: quad strips drop an odd last vertex */
unsigned
sis315_native_vertices(unsigned mode, unsigned count)
{
   switch (mode) {
   case GL_LINE_STRIP: return count >= 2 ? count : 0;
   case GL_LINE_LOOP: return count >= 2 ? count + 1 : 0;
   case GL_QUAD_STRIP: return count >= 4 ? count & ~1u : 0;
   default: return count >= 3 ? count : 0;
   }
}

unsigned
sis315_list_vertices(unsigned mode, unsigned count)
{
   const unsigned n = sis315_native_vertices(mode, count);

   switch (mode) {
   case GL_LINE_STRIP:
   case GL_LINE_LOOP:
      return n ? 2 * (n - 1) : 0;
   default:
      return n ? 3 * (n - 2) : 0;
   }
}

enum sis315_flat_need
sis315_native_flat_need(unsigned mode, unsigned strips)
{
   /* Polygons take the first vertex, a fan has no fixed slot for it */
   if (strips < 2 || mode == GL_POLYGON)
      return SIS315_FLAT_UNIFORM;
   return mode == GL_QUAD_STRIP ? SIS315_FLAT_PAIRS : SIS315_FLAT_NONE;
}

static inline bool
alike(const uint8_t *p, unsigned stride, unsigned a, unsigned b, unsigned dw)
{
   const u32a *x = (const u32a *) (p + a * stride);
   const u32a *y = (const u32a *) (p + b * stride);
   unsigned i;

   for (i = 0; i < dw; i++)
      if (x[i] != y[i])
         return false;
   return true;
}

bool
sis315_tnl_flat_alike(const struct sis315_tnl_src *src, unsigned vflags,
                      const uint32_t *elts, unsigned start, unsigned n,
                      bool pairs)
{
   const bool nrm = (vflags & SIS315_TNL_VTX_NORMAL) && src->normal_stride;
   const bool dif = (vflags & SIS315_TNL_VTX_DIFFUSE) && src->diffuse_stride;
   const bool spc = (vflags & SIS315_TNL_VTX_SPECULAR) && src->specular_stride;
   unsigned k;

   if (!nrm && !dif && !spc)
      return true;
   for (k = pairs ? 3 : 1; k < n; k += pairs ? 2 : 1) {
      const unsigned a = elts ? elts[pairs ? k - 1 : 0] : start + (pairs ? k - 1 : 0);
      const unsigned b = elts ? elts[k] : start + k;

      if ((nrm && !alike(src->normal, src->normal_stride, a, b, 3)) ||
          (dif && !alike(src->diffuse, src->diffuse_stride, a, b, 1)) ||
          (spc && !alike(src->specular, src->specular_stride, a, b, 1)))
         return false;
   }
   return true;
}

unsigned
sis315_tnl_lists(uint32_t *out, const uint32_t *elts, unsigned mode,
                 unsigned start, unsigned count, bool begin, bool end)
{
   uint32_t *d = out;
   const unsigned e = start + count;
   unsigned j;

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
      unsigned parity = 0;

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
   return d - out;
}

void
sis315_tnl_argb_from_float(uint32_t *out, const void *in, unsigned stride,
                           unsigned size, unsigned n)
{
   const uint8_t *p = in;
   unsigned i;

   if (size > 3) {
      for (i = 0; i < n; i++, p += stride)
         out[i] = sis315_tnl_argb((const float *) p, 4);
   } else {
      for (i = 0; i < n; i++, p += stride)
         out[i] = sis315_tnl_argb((const float *) p, 3);
   }
}

void
sis315_tnl_argb_from_rgba8(uint32_t *out, const void *in, unsigned stride,
                           unsigned n)
{
   const uint8_t *p = in;
   unsigned i;

   for (i = 0; i < n; i++, p += stride)
      out[i] = (uint32_t) p[3] << 24 | (uint32_t) p[0] << 16 |
               (uint32_t) p[1] << 8 | p[2];
}

void
sis315_tnl_argb_from_bgra8(uint32_t *out, const void *in, unsigned stride,
                           unsigned n)
{
   const uint8_t *p = in;
   unsigned i;

   for (i = 0; i < n; i++, p += stride)
      out[i] = (uint32_t) p[3] << 24 | (uint32_t) p[2] << 16 |
               (uint32_t) p[1] << 8 | p[0];
}
