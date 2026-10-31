/* SPDX-License-Identifier: MIT */
/*
 * 3Dlabs Wildcat II command stream (docs/wildcat2/ICD-NOTES.md, GL3D-NOTES.md):
 * rasteriser registers g1/g3/g4 and the geometry accelerator (GA) packets,
 * as the vendor ICD and display driver send them.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef WILDCAT2_HW_H
#define WILDCAT2_HW_H

#include <stdint.h>

#define WC2_RAST(n)		(0x00400000 | (n))	/* rasteriser block of n words */
#define WC2_RAST_OPEN		0x5b000002, 0x5a000000
#define WC2_RAST_CLOSE		0x5a000001, 0x5b000001
#define WC2_GA_END		0x61c00000
#define WC2_GA_CTX_LOAD		0x48000000	/* + WC2_GA_CTX_WORDS */
#define WC2_GA_CTX_WORDS	203
#define WC2_VTX_XYZW(n)		(0x74000600 | (n))
/* the ICD's xyz vertex header of a routine with the xyzw position (ICD probe cull_vertex4) */
#define WC2_VTX_HDR_XYZW(h)	(((h) & ~0x1ffu) | 0x200)
#define WC2_ATTR_COLOR_UB	0x30004801	/* ABGR, R in bits 0..7 */
#define WC2_ATTR_TEX_ST		0x30002002
#define WC2_ATTR_TEX_STRQ	0x30002004
#define WC2_ATTR_TEX(n)		(0x30002000 | (n))	/* st, str or strq */
/*
 * vertices per packet: W2K ICD 60, W2K display lists 132, XP 504 (9-bit
 * count, TCL-NOTES 8); the W2K microcode takes 504 (XVR-500, 2026-10-31)
 */
#define WC2_VTX_MAX_LIMIT	504
/* vertex header: routine bits 22..27, layout bits 9..21 (word >> 8), count bits 0..8 */
#define WC2_VTX_ROUTINE(h)	((h) & 0xffc00000u)
#define WC2_LAYOUT_XYZW		0x0006
#define WC2_LAYOUT_ABGR8	0x0070
#define WC2_LAYOUT_TC(n)	((n) << 7)	/* st 2, str 3, strq 4 */
#define WC2_LAYOUT_NORMAL	0x0008
#define WC2_ATTR_NORMAL		0x30001003
#define WC2_ATTR_EDGE		0x30003001	/* 1 or 0, before the vertex, on change */
#define WC2_SEL198_NONE_HW	0xa0		/* GA 0x198: no texgen, no texture matrix */

/* glBegin codes of the GA (ICD-NOTES) */
#define WC2_BEGIN_POINTS	0x62810300
#define WC2_BEGIN_LINES		0x62811315
#define WC2_BEGIN_TRIANGLES	0x6201433a

/* g1[0] */
#define WC2_G1_FLAT		(1u << 0)
#define WC2_G1_ALWAYS		0x00201000
#define WC2_G1_OFFSET_FILL	(1u << 16)	/* POINT 14, LINE 15, SPECULAR 18: wildcat2_gastate.h */
#define WC2_G1_FOG		(1u << 19)
#define WC2_G1_SCISSOR		(1u << 20)
#define WC2_G1_ALPHA_TEST	(1u << 23)
#define WC2_G1_STENCIL		(1u << 24)
#define WC2_G1_DEPTH		(1u << 25)
#define WC2_G1_BLEND		(3u << 26)

/* g3[7] */
#define WC2_G3_DEPTH_WRITE	(1u << 31)
#define WC2_G3_7_IMAGE		0x00f00000	/* set in every ICD state image, never in writes */

/* g4[9]: write back buffer, read back buffer; bit 24 = buffer displayed */
#define WC2_G4_9_BACK		0x02000208
#define WC2_G4_9_CLEAR_BACK	0x02000008
#define WC2_G4_9_DISPLAYED(x)	((uint32_t)(x) << 24)
#define WC2_G4_9_NO_ALPHA	0x80000000	/* pixel format without alpha (ICD 0x1c0aac57) */

/* g1[0] bit 17: texturing */
#define WC2_G1_TEXTURE		(1u << 17)

/*
 * One table per wcgga2.img build, keyed by its main segment length; the
 * GA routine numbers are the same for both builds (GASTATE-NOTES).
 */
struct wc2_build {
	unsigned ucode_words;
	const char *name;
	const uint32_t *ga_ctx;		/* default GA context image (WC2_GA_CTX_WORDS) */
};

const struct wc2_build *wc2_find_build(unsigned ucode_words);

/* the state the ICD sends: rasteriser registers and GA parameters */
struct wc2_hwstate {
	uint32_t g1[24], g3[24], g4[24];
	uint32_t viewport[6];		/* GA 0x080 */
	/* routine selectors (tools/wildcat2/gastate.py, ICD 0x1c076e7a and around) */
	uint32_t route[5];		/* GA 0x0b0 */
	uint32_t sel0d8, sel0e0[2], sel0f0[2], sel110[3], sel128, sel130[2], sel168, sel198;
	uint32_t offset;		/* GA 0x1d0, polygon offset factor */
	uint32_t point;			/* GA 0x210, point size / 2 */
	/* texture unit: g2[0], g2[1], g2[2], g2[23] and the level addresses g2[3 + k] */
	bool tex;
	uint32_t g2[4];
	uint32_t tex_levels;		/* mask of g2[3 + k] */
	uint32_t tex_addr[16];
	bool point_smooth;
	uint32_t vtx_hdr[10];		/* vertex packet header per GL primitive */
	uint32_t stipple[32];		/* polygon stipple rows, bit x = pixel x, with g1[7] bit 30 */
	/* fog (FEATURES-NOTES 1): table, GA 0x1a0/0x1b0 terms, 0x220 = inverse projection */
	uint32_t sel190;
	const unsigned int *fog_table;
	uint32_t fog_terms[4];
	uint32_t fog_eye[16];
	/* transform and lighting on the GA (wildcat2_tcl.c, TCL-NOTES) */
	bool tcl;			/* object-space vertices */
	bool tcl_model;			/* selectors from the full model: lighting, texgen, clip */
	uint32_t tcl_flags;		/* the ICD flag word of that model */
	uint32_t sel100, sel370[4];
	uint32_t amb150[3], amb170[3];	/* light model ambient, + light ambients */
	uint32_t cm;			/* colour material packet 510000mm */
	unsigned need;			/* 1 modelview 0x220, 2 normal matrix, 4 identity 0x2a0 */
	unsigned nlights;
};

#endif
