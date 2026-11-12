/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_swap.h
 * Byte order of CPU accesses to video memory.
 *
 * The engine stores elements little-endian; big-endian hosts reverse the
 * bytes of each element of a packed format when copying.
 */

#ifndef SIS315_SWAP_H
#define SIS315_SWAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "main/formats.h"
#include "util/u_endian.h"

/* Bytes of the unit whose byte order follows the host. */
static inline unsigned
sis315_format_elem_size( mesa_format format )
{
   if (_mesa_get_format_layout(format) == MESA_FORMAT_LAYOUT_ARRAY)
      return _mesa_get_format_bytes(format) /
	     _mesa_format_num_components(format);
   return _mesa_get_format_bytes(format);
}

static inline bool
sis315_swap_needed( unsigned elem )
{
   return UTIL_ARCH_BIG_ENDIAN && elem > 1;
}

/**
 * Copy bytes between host memory and video memory, reversing the bytes of
 * each elem sized unit on big-endian hosts.
 */
static inline void
sis315_copy_swapped( void *dst, const void *src, size_t bytes, unsigned elem )
{
   uint8_t *d = dst;
   const uint8_t *s = src;
   size_t i;

   if (!sis315_swap_needed( elem )) {
      memcpy( dst, src, bytes );
      return;
   }

   for (i = 0; i + elem <= bytes; i += elem) {
      if (elem == 2) {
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
}

#endif
