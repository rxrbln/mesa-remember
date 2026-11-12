/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tnlpack.h
 * Vertex packing for the hardware T&L input: one specialised emitter per
 * vertex layout gathers the source arrays straight into the vertex burst,
 * primitives become lists of vertex indices.  Mesa independent, host
 * tested and benchmarked by tools/sis315 (sis315-tnl-test, tnlpack-bench).
 */

#ifndef SIS315_TNLPACK_H
#define SIS315_TNLPACK_H

#include "sis315_tnlhw.h"

/*
 * Vertex k of a component at ptr + k * stride, stride 0 for constants:
 * position and normal three floats, diffuse / specular one ARGB dword,
 * texture coordinates two floats.
 */
struct sis315_tnl_src {
   const uint8_t *pos, *normal, *diffuse, *specular, *tex[2];
   unsigned pos_stride, normal_stride, diffuse_stride, specular_stride;
   unsigned tex_stride[2];
};

/* Vertices elts[0..n) (or start..start + n without elts) to dst, returns the end */
typedef uint32_t *(*sis315_tnl_emit_func)(const struct sis315_tnl_src *src,
                                          uint32_t *dst, const uint32_t *elts,
                                          unsigned start, unsigned n);

sis315_tnl_emit_func sis315_tnl_emitter(unsigned vflags, unsigned ntex);

/* GL primitive as lists in the order of t_vb_rendertmp.h, last vertex provoking */
unsigned sis315_tnl_lists(uint32_t *out, const uint32_t *elts, unsigned mode,
                          unsigned start, unsigned count, bool begin, bool end);
#define SIS315_TNL_LISTS_MAX(count)	(3 * (count) + 6)

/* Hardware class of a GL primitive, vertices per list element */
enum sis315_prim sis315_tnl_prim_class(unsigned mode);
bool sis315_tnl_is_list(unsigned mode);
unsigned sis315_tnl_list_count(unsigned mode, unsigned count);

/*
 * Native strips, fans and line strips (0x8ae8 [1:0], 3D-NOTES "Native
 * strips and fans"): topology of a GL mode (SIS315_TOPO_LIST: none), the
 * vertices it sends natively and as lists, its flat shading condition.
 */
enum sis315_topo sis315_native_topo(unsigned mode);
unsigned sis315_native_vertices(unsigned mode, unsigned count);
unsigned sis315_list_vertices(unsigned mode, unsigned count);

enum sis315_flat_need {
   SIS315_FLAT_NONE,		/* any vertex data */
   SIS315_FLAT_PAIRS,		/* quad strips: vertices 2k, 2k + 1 alike from k = 1 */
   SIS315_FLAT_UNIFORM,		/* all vertices alike */
};

/* strips 2 assumes the engine's flat vertex 3 / 2 is the newest one (OPEN) */
enum sis315_flat_need sis315_native_flat_need(unsigned mode, unsigned strips);

/* Native when the list vertices saved outweigh overhead stream dwords */
static inline bool
sis315_native_worth(unsigned mode, unsigned count, unsigned vdw, unsigned overhead)
{
   const unsigned l = sis315_list_vertices(mode, count);
   const unsigned n = sis315_native_vertices(mode, count);

   return l > n && (l - n) * vdw > overhead;
}

/* Vertices per native burst, even like the D3D HAL's 12k - 12 split */
#define SIS315_NATIVE_MAX	240

/*
 * Bursts of a native primitive of m vertices, split like the D3D HAL:
 * strips continue two vertices back, line strips one, fans one with the
 * centre (vertex 0, not in the ranges) sent first in every burst.  Starts
 * with *pos = 0, gives the next range [*first, *first + *n).
 */
static inline bool
sis315_native_next(enum sis315_topo topo, bool line, unsigned m, unsigned *pos,
                   unsigned *first, unsigned *n)
{
   const unsigned fan = topo == SIS315_TOPO_FAN;
   const unsigned back = line || fan ? 1 : 2;
   const unsigned max = SIS315_NATIVE_MAX - fan;

   if (*pos >= m)
      return false;
   *first = *pos ? *pos - back : fan;
   *n = m - *first < max ? m - *first : max;
   *pos = *first + *n;
   return true;
}

/* Flat shading inputs (normal, diffuse, specular) of the n vertices alike */
bool sis315_tnl_flat_alike(const struct sis315_tnl_src *src, unsigned vflags,
                           const uint32_t *elts, unsigned start, unsigned n,
                           bool pairs);

/* Colours as the software path converts them (UNCLAMPED_FLOAT_TO_UBYTE) */
static inline uint32_t
sis315_tnl_ub(float f)
{
   union { float f; int32_t i; } u;

   u.f = f;
   if (u.i < 0)
      return 0;
   if (u.i >= 0x3f800000)
      return 255;
   u.f = u.f * (255.0f / 256.0f) + 32768.0f;
   return u.i & 0xff;
}

static inline uint32_t
sis315_tnl_argb(const float *c, unsigned size)
{
   return (size > 3 ? sis315_tnl_ub(c[3]) : 0xffu) << 24 |
          sis315_tnl_ub(c[0]) << 16 | sis315_tnl_ub(c[1]) << 8 |
          sis315_tnl_ub(c[2]);
}

/* n colours of float RGB[A], unsigned byte RGBA or BGRA arrays to ARGB */
void sis315_tnl_argb_from_float(uint32_t *out, const void *in, unsigned stride,
                                unsigned size, unsigned n);
void sis315_tnl_argb_from_rgba8(uint32_t *out, const void *in, unsigned stride,
                                unsigned n);
void sis315_tnl_argb_from_bgra8(uint32_t *out, const void *in, unsigned stride,
                                unsigned n);

#endif
