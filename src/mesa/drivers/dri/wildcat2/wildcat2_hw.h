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
#define WC2_ATTR_COLOR_UB	0x30004801	/* ABGR, R in bits 0..7 */
#define WC2_VTX_MAX		255

/* glBegin codes of the GA (ICD-NOTES) */
#define WC2_BEGIN_POINTS	0x62810300
#define WC2_BEGIN_LINES		0x62811315
#define WC2_BEGIN_TRIANGLES	0x6201433a

/* g1[0] */
#define WC2_G1_FLAT		(1u << 0)
#define WC2_G1_ALWAYS		0x00201000
#define WC2_G1_OFFSET_FILL	(1u << 16)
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

/* GA 0x0b0 routing words of the observed states (ICD probes) */
#define WC2_ROUTE		0x2000c302
#define WC2_ROUTE_LAST		0x2000c300
#define WC2_ROUTE_DEPTH		0x00000800
#define WC2_ROUTE_ALPHA_WRITE	0x00008000

/*
 * GA routine selectors and parameter words are entry points of one microcode
 * build: one table per wcgga2.img build, keyed by its main segment length.
 */
struct wc2_build {
	unsigned ucode_words;
	const char *name;
	const uint32_t *ga_ctx;		/* default GA context image (WC2_GA_CTX_WORDS) */
	uint32_t ga100, ga128, ga110[3], ga168, ga0e0, ga190, ga198, ga130;
	uint32_t shade_smooth, shade_flat;
	uint32_t offset_hdr;		/* GA packet header of the polygon offset factor */
};

const struct wc2_build *wc2_find_build(unsigned ucode_words);

/* the state the ICD sends: rasteriser registers and GA parameters */
struct wc2_hwstate {
	uint32_t g1[24], g3[24], g4[24];
	uint32_t viewport[6];		/* GA 0x080 */
	uint32_t route[5];		/* GA 0x0b0 */
	uint32_t shade;			/* GA 0x0f0 */
	uint32_t offset;		/* GA 0x1d0, polygon offset factor */
	uint32_t point;			/* GA 0x210, point size / 2 */
};

#endif
