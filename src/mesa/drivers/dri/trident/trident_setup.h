/* SPDX-License-Identifier: MIT */
/*
 * Edge triangle setup of the Trident 3DImage 9750/9850.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Computes the setup blocks the vendor Direct3D HAL sends for a triangle
 * (docs/trident-3d/SETUP-NOTES.md, reference model tools/trident/
 * trsetup.py).  No Mesa dependencies, tools/trident-setup-test.c checks it.
 */
#ifndef __TRIDENT_SETUP_H__
#define __TRIDENT_SETUP_H__

#include <stdbool.h>
#include <stdint.h>

/* Window position, depth in [0, 1], 1/w, 0xAARRGGBB, texture coordinates */
struct tr_setup_vertex {
	float x, y, z, rhw;
	uint32_t argb;
	float u, v;
};

struct tr_setup_state {
	bool z;
	bool color;		/* untextured or texture modulate */
	bool flat;		/* colour of provoking, no gradients */
	unsigned provoking;	/* vertex of the flat colour and constant alpha */
	bool tex;
	bool perspective;
	bool clamp;		/* no rebasing of the texture coordinates */
	unsigned log2w, log2h, levels;
};

/* Words of the largest triangle: two blocks with all attributes, close */
#define TR_SETUP_MAX_WORDS	(1 + 3 + 3 + 3 + 2 + 5 + 3 + 4 + 1)

/* Textured triangles larger than this are split, as the vendor does */
#define TR_SETUP_MAX_TEX_EXTENT	64

unsigned tr_setup_tri(const struct tr_setup_state *st,
		      const struct tr_setup_vertex v[3], uint32_t *out);

/* Upper bound of the words of a triangle including the splits */
unsigned tr_setup_max_words(const struct tr_setup_state *st,
			    const struct tr_setup_vertex v[3]);

/* All pieces of a triangle; returns the words written */
unsigned tr_setup_tri_split(const struct tr_setup_state *st,
			    const struct tr_setup_vertex v[3], uint32_t *out);

#endif
