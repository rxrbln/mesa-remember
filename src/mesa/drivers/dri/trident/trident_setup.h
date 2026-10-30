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
	uint32_t spec;		/* specular RGB, fog factor in alpha (0xff: none) */
};

struct tr_setup_state {
	bool z;
	bool color;		/* untextured or texture modulate */
	bool color_rgb;		/* colour without the alpha word (specular pass) */
	bool flat;		/* colour of provoking, no gradients */
	unsigned provoking;	/* vertex of the flat colour and constant alpha */
	bool tex;
	bool perspective;
	bool clamp;		/* no rebasing of the texture coordinates */
	unsigned log2w, log2h, levels;
	unsigned lod_shift;	/* enlarged texture: levels finer than sent */
	bool fog;		/* fog factor in a colour: split for perspective */
};

/* Words of the largest triangle: two blocks with all attributes, close */
#define TR_SETUP_MAX_WORDS	(1 + 3 + 3 + 3 + 2 + 5 + 3 + 4 + 1)

/* Textured triangles larger than this are split, as the vendor does */
#define TR_SETUP_MAX_TEX_EXTENT	64

void tr_setup_rho_range(const struct tr_setup_state *st,
			const struct tr_setup_vertex v[3], float *lo, float *hi);

unsigned tr_setup_tri(const struct tr_setup_state *st,
		      const struct tr_setup_vertex v[3], uint32_t *out);

/* GL attributes at pixel centres from the engine's corner sampling */
void tr_setup_center(const struct tr_setup_state *st,
		     struct tr_setup_vertex v[3], bool color, bool spec);

/* Upper bound of the words of a triangle including the splits */
unsigned tr_setup_max_words(const struct tr_setup_state *st,
			    const struct tr_setup_vertex v[3]);

/* All pieces of a triangle; returns the words written */
unsigned tr_setup_tri_split(const struct tr_setup_state *st,
			    const struct tr_setup_vertex v[3], uint32_t *out);

/* Two pass draws (TRIDENT_PKT_STRIP_TRI): pieces fit the strip window */
#define TR_SETUP_MAX_STRIP_EXTENT	32

struct tr_setup_strip {
	unsigned x, y;		/* window origin */
	unsigned log2w;		/* window 2^log2w x 4096 >> log2w */
	unsigned n1, n2;	/* words of pass 1 and pass 2 */
};

/* Pass 1 then pass 2 into out (2 * TR_SETUP_MAX_WORDS); 0 when nothing is
 * drawn or the triangle does not fit a window */
unsigned tr_setup_strip(const struct tr_setup_state *st,
			const struct tr_setup_vertex v[3],
			struct tr_setup_strip *k, uint32_t *out);

/* Lines and points in the engine's 3D Bresenham mode, one block each
 * without the close word; 0 for zero length lines.  No W and no LOD:
 * perspective and mipmapping need the caller's fallback. */
#define TR_SETUP_MAX_LINE_WORDS	(4 + 3 + 3 + 5)
unsigned tr_setup_line(const struct tr_setup_state *st,
		       const struct tr_setup_vertex v[2], uint32_t *out);
unsigned tr_setup_point(const struct tr_setup_state *st,
			const struct tr_setup_vertex *v, uint32_t *out);

/* Small triangles through the vertex setup (0x21C0..0x21D4), as the
 * vendor sends them (docs/trident-3d/VERTEX-SETUP-NOTES.md): the mode word
 * and the three vertices.  0 when the vendor would use the edge setup. */
#define TR_SETUP_MAX_VTX_WORDS	(1 + 3 * 5)
unsigned tr_setup_vtx(const struct tr_setup_state *st,
		      const struct tr_setup_vertex v[3], uint32_t *out);

/* Calls fn for the pieces no larger than max_extent, split as the vendor
 * splits textured triangles */
typedef void (*tr_setup_piece_fn)(void *data, const struct tr_setup_vertex v[3]);
void tr_setup_pieces(const struct tr_setup_state *st,
		     const struct tr_setup_vertex v[3], float max_extent,
		     tr_setup_piece_fn fn, void *data);

#endif
