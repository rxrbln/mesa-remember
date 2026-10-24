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
 * \file i810_swap.h
 * Byte order of CPU accesses to buffer objects.
 *
 * The hardware stores elements little-endian in system memory, big-endian
 * hosts reverse the bytes of each element.  The conversion is an
 * involution, the same copy is used for reading back.
 */

#ifndef I810_SWAP_H
#define I810_SWAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "main/formats.h"
#include "util/u_endian.h"

/* Bytes of the unit whose byte order follows the host. */
static inline unsigned
i810_format_elem_size( mesa_format format )
{
   if (_mesa_get_format_layout(format) == MESA_FORMAT_LAYOUT_ARRAY)
      return _mesa_get_format_bytes(format) /
	     _mesa_format_num_components(format);
   return _mesa_get_format_bytes(format);
}

static inline bool
i810_swap_needed( unsigned elem )
{
   return UTIL_ARCH_BIG_ENDIAN && elem > 1;
}

/**
 * Copy bytes between host memory and a buffer object.  The size should be
 * a multiple of the element size.
 */
static inline void
i810_copy_swapped( void *dst, const void *src, size_t bytes, unsigned elem )
{
   uint8_t *d = dst;
   const uint8_t *s = src;
   size_t i;

   if (!i810_swap_needed( elem )) {
      memcpy( dst, src, bytes );
      return;
   }

   for (i = 0; i + elem <= bytes; i += elem) {
      if (elem == 2) {
	 uint8_t t = s[i];

	 d[i] = s[i + 1];
	 d[i + 1] = t;
      } else {
	 uint32_t v;

	 memcpy( &v, s + i, 4 );
	 v = __builtin_bswap32( v );
	 memcpy( d + i, &v, 4 );
      }
   }
   memmove( d + i, s + i, bytes - i );
}

#endif
