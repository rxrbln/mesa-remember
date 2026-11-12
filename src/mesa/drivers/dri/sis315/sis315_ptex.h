/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_ptex.h
 * Projective texture coordinates in the pre-transformed vertex.
 *
 * The 315 vertex has one rhw and no q (TRACE-NOTES "Projective texture
 * coordinates"): like the ICD's T1P / T2P vertices rhw' = rhw * q_ref and
 * s' = s / q, t' = t / q, so the engine's divide by the interpolated rhw'
 * gives s / q per pixel.  Exact while every set's q is a fixed multiple of
 * q_ref over the primitive.  Plain floats, shared with the host tests.
 */

#ifndef SIS315_PTEX_H
#define SIS315_PTEX_H

/* v: vertex dwords, rhw at 3, set k at tex0 + 2k; q per set */
static inline void
sis315_ptex_vertex(float *v, unsigned tex0, unsigned ntex, unsigned ref,
                   const float *q)
{
   unsigned k;

   v[3] *= q[ref];
   for (k = 0; k < ntex; k++) {
      const float rq = q[k] != 0.0f ? 1.0f / q[k] : 0.0f;

      v[tex0 + 2 * k] *= rq;
      v[tex0 + 2 * k + 1] *= rq;
   }
}

/*
 * Clipped vertex vd between vo and vi at t, rhw of vd already 1 / w_d:
 * q_ref = rhw' * w and s = s' * q_ref interpolate linearly in clip space.
 */
static inline void
sis315_ptex_interp(float *vd, const float *vo, const float *vi, float wo,
                   float wi, float t, unsigned tex0, unsigned ntex)
{
   const float qo = vo[3] * wo, qi = vi[3] * wi;
   const float qd = qo + t * (qi - qo);
   const float rqd = qd != 0.0f ? 1.0f / qd : 0.0f;
   unsigned k;

   vd[3] *= qd;
   for (k = tex0; k < tex0 + 2 * ntex; k++) {
      const float so = vo[k] * qo, si = vi[k] * qi;

      vd[k] = (so + t * (si - so)) * rqd;
   }
}

#endif
