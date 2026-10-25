/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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


/**
 * \file tdfx_swap.h
 * Byte order of CPU accesses to video memory.
 *
 * Video memory holds little-endian data.  The frame buffer aperture can
 * reverse the bytes of each dword (TDFX_SWIZZLE_BYTE) and exchange its
 * 16-bit halves (TDFX_SWIZZLE_WORD).  Host elements are converted by
 * reversing their bytes on big-endian hosts.  Each step permutes the bytes
 * of a dword, the permutations form a group in which every element is its
 * own inverse: bit 0 swaps the bytes of each half, bit 1 swaps the halves.
 */

#ifndef TDFX_SWAP_H
#define TDFX_SWAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "main/formats.h"
#include "util/u_endian.h"
#include "drm-uapi/tdfx_drm.h"

#define TDFX_PERM_HALF_BYTES	0x1
#define TDFX_PERM_HALVES	0x2

/* Bytes of the unit whose byte order follows the host. */
static inline unsigned
tdfx_format_elem_size( mesa_format format )
{
   if (_mesa_get_format_layout(format) == MESA_FORMAT_LAYOUT_ARRAY)
      return _mesa_get_format_bytes(format) /
	     _mesa_format_num_components(format);
   return _mesa_get_format_bytes(format);
}

static inline unsigned
tdfx_swap_perm( unsigned elem, unsigned swizzle )
{
   unsigned host = 0, aper = 0;

   if (UTIL_ARCH_BIG_ENDIAN && elem == 2)
      host = TDFX_PERM_HALF_BYTES;
   else if (UTIL_ARCH_BIG_ENDIAN && elem == 4)
      host = TDFX_PERM_HALF_BYTES | TDFX_PERM_HALVES;

   if (swizzle & TDFX_SWIZZLE_BYTE)
      aper ^= TDFX_PERM_HALF_BYTES | TDFX_PERM_HALVES;
   if (swizzle & TDFX_SWIZZLE_WORD)
      aper ^= TDFX_PERM_HALVES;
   return host ^ aper;
}

static inline bool
tdfx_swap_needed( unsigned elem, unsigned swizzle )
{
   return tdfx_swap_perm( elem, swizzle ) != 0;
}

static inline uint32_t
tdfx_swap_dword( uint32_t v, unsigned perm )
{
   if (perm & TDFX_PERM_HALF_BYTES)
      v = ((v & 0x00ff00ff) << 8) | ((v >> 8) & 0x00ff00ff);
   if (perm & TDFX_PERM_HALVES)
      v = (v << 16) | (v >> 16);
   return v;
}

/**
 * Copy bytes between host memory and the CPU view of video memory.
 * Both pointers have the same alignment modulo 4 relative to video memory
 * dwords; partial dwords at the end are copied unchanged.
 */
static inline void
tdfx_copy_swapped( void *dst, const void *src, size_t bytes,
		   unsigned elem, unsigned swizzle )
{
   const unsigned perm = tdfx_swap_perm( elem, swizzle );
   uint8_t *d = dst;
   const uint8_t *s = src;
   size_t i;

   if (!perm) {
      memcpy( dst, src, bytes );
      return;
   }

   for (i = 0; i + 4 <= bytes; i += 4) {
      uint32_t v;

      memcpy( &v, s + i, 4 );
      v = tdfx_swap_dword( v, perm );
      memcpy( d + i, &v, 4 );
   }
   memcpy( d + i, s + i, bytes - i );
}

#endif
