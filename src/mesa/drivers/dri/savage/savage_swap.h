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
 * \file savage_swap.h
 * Byte order of CPU accesses to video memory.
 *
 * The hardware stores elements little-endian, the frame buffer aperture
 * reverses the bytes of each unit of SAVAGE_PARAM_APERTURE_SWAP bytes.  Host
 * data is converted by reversing the element bytes on big-endian hosts and
 * compensating the aperture swap; both steps are involutions, so the same
 * conversion is used for reading back.
 */

#ifndef SAVAGE_SWAP_H
#define SAVAGE_SWAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "main/formats.h"
#include "util/u_endian.h"

/* Bytes of the unit whose byte order follows the host. */
static inline unsigned
savage_format_elem_size( mesa_format format )
{
   /* S3TC blocks are little-endian byte streams */
   if (_mesa_is_format_compressed(format))
      return 1;
   if (_mesa_get_format_layout(format) == MESA_FORMAT_LAYOUT_ARRAY)
      return _mesa_get_format_bytes(format) /
	     _mesa_format_num_components(format);
   return _mesa_get_format_bytes(format);
}

static inline void
savage_swap_units( unsigned elem, unsigned aperture,
		unsigned *host, unsigned *aper )
{
   *host = (UTIL_ARCH_BIG_ENDIAN && elem > 1) ? elem : 0;
   *aper = aperture > 1 ? aperture : 0;
}

static inline bool
savage_swap_needed( unsigned elem, unsigned aperture )
{
   unsigned host, aper;

   savage_swap_units( elem, aperture, &host, &aper );
   return host != aper;
}

/**
 * Copy bytes between host memory and the CPU view of video memory.
 * The size should be a multiple of the swap units involved.
 */
static inline void
savage_copy_swapped( void *dst, const void *src, size_t bytes,
		  unsigned elem, unsigned aperture )
{
   unsigned host, aper;
   size_t i;

   savage_swap_units( elem, aperture, &host, &aper );

   if (host == aper) {
      memcpy( dst, src, bytes );
   } else if (host == 0 || aper == 0) {
      const unsigned unit = host | aper;
      uint8_t *d = dst;
      const uint8_t *s = src;

      for (i = 0; i + unit <= bytes; i += unit) {
	 if (unit == 2) {
	    d[i] = s[i + 1];
	    d[i + 1] = s[i];
	 } else {
	    uint32_t v;

	    memcpy( &v, s + i, 4 );
	    v = __builtin_bswap32( v );
	    memcpy( d + i, &v, 4 );
	 }
      }
      memcpy( d + i, s + i, bytes - i );
   } else {
      /* 2 and 4 byte units combined swap the half words of each dword */
      uint8_t *d = dst;
      const uint8_t *s = src;

      for (i = 0; i + 4 <= bytes; i += 4) {
	 uint32_t v;

	 memcpy( &v, s + i, 4 );
	 v = (v >> 16) | (v << 16);
	 memcpy( d + i, &v, 4 );
      }
      memcpy( d + i, s + i, bytes - i );
   }
}

#endif
