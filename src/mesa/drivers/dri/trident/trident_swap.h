/* SPDX-License-Identifier: MIT */
/*
 * Byte order of CPU accesses to Trident video memory.
 *
 * The frame buffer aperture is a plain little-endian linear WC mapping (no
 * aperture byte-swap unit like mach64), so on a big-endian host the only
 * conversion needed is reversing the bytes of each pixel element.
 *
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef TRIDENT_SWAP_H
#define TRIDENT_SWAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "main/formats.h"
#include "util/u_endian.h"

static inline unsigned trident_format_elem_size(mesa_format format)
{
	if (_mesa_get_format_layout(format) == MESA_FORMAT_LAYOUT_ARRAY)
		return _mesa_get_format_bytes(format) /
		       _mesa_format_num_components(format);
	return _mesa_get_format_bytes(format);
}

static inline bool trident_swap_needed(unsigned elem)
{
	return UTIL_ARCH_BIG_ENDIAN && elem > 1;
}

static inline void trident_copy_swapped(void *dst, const void *src,
					size_t bytes, unsigned elem)
{
	uint8_t *d = dst;
	const uint8_t *s = src;
	size_t i;

	if (!trident_swap_needed(elem)) {
		memcpy(dst, src, bytes);
		return;
	}
	if (elem == 2) {
		for (i = 0; i + 2 <= bytes; i += 2) {
			d[i] = s[i + 1];
			d[i + 1] = s[i];
		}
	} else {
		for (i = 0; i + 4 <= bytes; i += 4) {
			uint32_t v;
			memcpy(&v, s + i, 4);
			v = __builtin_bswap32(v);
			memcpy(d + i, &v, 4);
		}
	}
	memcpy(d + i, s + i, bytes - i);
}

#endif
