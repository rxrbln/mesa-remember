/* SPDX-License-Identifier: MIT */
/*
 * SGI VPro (Odyssey) command words
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Values from /home/ai/src/sgi/docs/octane-odyssey-3d-command-reference.md
 * (3D) and the emulator captures it cites; grades T traced, S static,
 * I inference.  Header bits 9..0 register, 13..10 payload count (15 = 16
 * words), bit 14 primitives, bit 15 attribute/immediate words (3D 2).
 */
#ifndef ODYSSEY_HW_H
#define ODYSSEY_HW_H

/* flush/sync preamble words (3D 2, meaning I) */
#define ODY_SYNC_A		0x00010443
#define ODY_SYNC_A_LONG		0x000000fa
#define ODY_SYNC_A_SHORT	0x00000096
#define ODY_SEP			0x00010046
#define ODY_SYNC_B		0x00010019
#define ODY_PRE_BUFFER		0x90008116	/* precedes every 0x11017 (T) */

/* primitives (3D 11, T) */
#define ODY_BEGIN		0x00014400
#define ODY_END			0x00014001
#define ODY_VERTEX3F		0x8080cc03
#define ODY_VERTEX4F		0x8080d005
#define ODY_VERTEX2I_RP		0x8080c800	/* Vertex2i (type code 00): raster position of pixel rectangles */
#define ODY_COLOR3F		0xc580cc0e	/* Color3f r g b (T) */
#define ODY_COLOR4F		0xc580d015
#define ODY_TEXCOORD2F		0xc380c821
#define ODY_TEXCOORD4F		0xc380d025
#define ODY_COLOR4UB		0xc580d00f	/* + four zero-extended bytes (3D 11, T) */
#define ODY_CLEAR_RECT		0x8f80a944	/* + R G B A x0 y0 z x1 y1 z */
#define ODY_PIXEL_RECT		0xcf80a92f	/* + R G B A x0 y0 z x1 y1 z */
#define ODY_FAST_CLEAR_RECT	0x8f80a92f	/* in Begin 0x0a, + R G B A x0 y0 z x1 y1 z */
#define ODY_FAST_CLEAR_STRIP	48		/* Buzz A (3D 9, ClearBuffer, T) */
#define ODY_PRIM_RECT		0x0a		/* Begin mode of pixel rectangles */
#define ODY_TEX_RECT		0x8f80b968	/* + RGBA x0 y0 z0 x1 y1 z1 s0 t0 s1 t1 (texture 1.3) */

/* raster and fragment state (3D 9, T) */
#define ODY_R_ENABLES		0x00010404
#define ODY_R_ENABLES2		0x00010405
#define ODY_R_FRAG07		0x00010407	/* 0 before the colour sum block */
#define ODY_R_COLSUM		0x00011a50	/* 6 words, ValidateFragment's colour sum (T) */
#define ODY_R_STENCIL		0x0001041f
#define ODY_R_ALPHA		0x0001041e
#define ODY_R_DEPTHFUNC		0x00010420
#define ODY_R_LOGICOP		0x00010422
#define ODY_R_POLYMODE		0x00010415
#define ODY_R_POLYOFS		0x00010458
#define ODY_R_BLEND		0x00010c21	/* 3 words */
#define ODY_R_MASKS		0x00010452
#define ODY_R_SCISSOR		0x0001081d	/* 2 words */
#define ODY_R_WIDTHS		0x0001084a	/* 2 words */
#define ODY_R_LSTIPPLE		0x00010c48	/* 3 words */
#define ODY_R_PSTIPPLE_EN	0x0001043f
#define ODY_R_PSTIPPLE0		0x00013c4e	/* 16 words */
#define ODY_R_PSTIPPLE1		0x00013c4f	/* 16 words */
#define ODY_R_TEXENV		0x0001141b	/* 5 words */
#define ODY_R_FOG		0x0001181a	/* 6 words */
#define ODY_R_BUFFER		0x00011017	/* 4 words */
#define ODY_R_PLANEMASK		0x00011023	/* 4 words */
#define ODY_R_PIXMODE		0x00011453	/* 5 words */
#define ODY_R_HEIGHT		0x00010456
#define ODY_R_51		0x00010451
#define ODY_R_4C		0x0001044c
#define ODY_R_3D		0x0001083d	/* 2 words */
#define ODY_R_3A		0x0001103a	/* 4 words */
#define ODY_R_3E		0x00010c3e	/* 3 words */
#define ODY_R_3B		0x0001203b	/* 8 words */
#define ODY_R_38		0x00013c38	/* 16 words */
#define ODY_R_18		0x00010018
#define ODY_R_LUT_RG(i)		(0x00013e00 + (i))	/* 16 words: colour-table LUT R12 << 12 | G12, entries 16i.. */
#define ODY_R_LUT_BA(i)		(0x00013e10 + (i))	/* 16 words: B12 << 12 | A12 */
#define ODY_R_06		0x00010406
#define ODY_R_CLIPCTL		0x00010841	/* 2 words */
#define ODY_R_CLIPBASE		0x00010840	/* 2 words */
#define ODY_R_CLIPRECTS		0x0001204b	/* 8 words */
#define ODY_R_UNIT		0x00010658

/*
 * 0x10424 (buffer select) and 0x608/0x609 (draw/read base) are written by
 * the kernel for SUBMIT's draw/read window and buffers (memory reference
 * 2a.1); the validator rejects them in client streams.
 */

/*
 * 0x11017 w2 of the drawables (3D 12e, memory reference 2a.1, 2b.4, T):
 * bits 15..13 bytes per pixel code of the main layer (4 = 32 B, 3 = 16 B,
 * 2 = 8 B), 12..10 3 double / 2 single buffered (2 for every 8 B window).
 */
#define ODY_BUF_WINDOW32_DOUBLE	0x20408d50
#define ODY_BUF_WINDOW32_SINGLE	0x20008950
#define ODY_BUF_WINDOW16_DOUBLE	0x20406d50	/* x-gl-share GL window */
#define ODY_BUF_WINDOW16_SINGLE	0x20006950	/* X TrueColor drawable */
/* 8-byte layer visuals (variants reference 5c, T) */
#define ODY_BUF_WINDOW8_DOUBLE	0x200048d0	/* RGBA8 double, no depth */
#define ODY_BUF_WINDOW8_DEPTH	0x20004950	/* RGBA8 single, depth 24 (+ stencil 8) */
#define ODY_BUF_WINDOW8_RGBA4	0x200049d0	/* RGBA4 double, depth 24 (+ stencil 8) */
/*
 * pbuffers (memory reference 2c.2, T): the single-buffered layout of the
 * 16 and 8-byte layers, 8-byte pixels (RGBA8, depth 24 + stencil 8); no
 * pbuffer is traced on the 32-byte layer.  0x2031 w4 and ReadPixels w4 of
 * it as source (2c.4, T)
 */
#define ODY_BUF_PBUFFER		0x20004950
#define ODY_COPY_SRC_PBUFFER	0x12223042
#define ODY_BUF_PIXEL_PATH	0x20000000	/* cleared for pixel rectangles (T) */

/* pixel paths (3D 12, 12b; memory reference 2a.2, T) */
#define ODY_R_RASTER_XF(i)	(0x00003cf8 + (i))	/* 16 words, raster position transform */
#define ODY_COPY		0x00002031	/* 8 words */
#define ODY_COPY_READ_BUF	0x30000019	/* GL read buffer code */
#define ODY_COPY_DRAW_BUF	0x30000010	/* GL draw buffer code */
#define ODY_COPY_PITCH_RGBA	0x00002000	/* w2 bits 15..8 of GL RGBA */
#define ODY_COPY_SRC_FMT	0x12643042	/* w4 of double-buffered windows, bit 31 logical front */
#define ODY_COPY_SRC_FMT_SINGLE	0x12243042	/* w4 of single-buffered windows (gl-drawbuffer-single) */
#define ODY_COPY_DST_FMT	0x3864204b	/* w7 of double-buffered windows */
#define ODY_COPY_DST_FMT_SINGLE	0x3824204b	/* w7 of single-buffered windows (T) */
/* 16-byte layer, double-buffered RGBA8 + Z (variants reference 5c table, V8 0x200023, T) */
#define ODY_COPY_SRC_FMT16	0x12633042
#define ODY_COPY_DST_FMT16	0x3863204b
/* 8-byte layer (variants reference 5c, T): w2 bit 13 and w4 bit 25 only with depth in the pixel */
#define ODY_COPY_SRC_FMT8	0x10223042
#define ODY_COPY_DST_FMT8	0x3822204b
#define ODY_COPY_SRC_DEPTH8	0x02000000
#define ODY_COPY_SRC_FMT8_RGBA4	0x10321069	/* RGBA4 windows: w4 (| bit 25), w7 */
#define ODY_COPY_DST_FMT8_RGBA4	0x383200cb
#define ODY_COPY_RTL		0x80000000	/* w7: right to left */
#define ODY_COPY_BTT		0x40000000	/* w7: bottom to top */
#define ODY_COPY_FRONT		0x80000000	/* w2 / w4: logical front */
#define ODY_COPY_TEX_DST	0x3801204b	/* w7 into an RGBA8 texture level (coverage 5.2, T) */
#define ODY_COPY_TEX_DST_RGBA4	0x380100cb	/* w7 into the RGBA8 staging level from an RGBA4 window (T) */
#define ODY_COPY_TEX		0x80000000	/* w2: texture destination */

/* texture setup (3D 12b, T) */
#define ODY_R_TEXSETUP		0x00011c16	/* 7 words */
#define ODY_R_TEX13		0x00011013	/* 4 words */
#define ODY_R_TEXLUT(i)		(0x00013e40 + (i))	/* 16 x 16 words */
#define ODY_R_TEXLEVEL(i)	(0x00010e80 + (i))	/* 3 words, 64 entries */
#define ODY_R_TEX1C		0x00010c1c	/* 3 words */
#define ODY_TEXLEVELS		64

/* PIO pixel rows (3D 12, T) */
#define ODY_R_PIXFMT		0x000004b0
#define ODY_R_ROW		0x00004570
#define ODY_ROW_START		0x00000071
#define ODY_PIXDATA(n)		(0x00014011 | ((n) == 16 ? (15 << 10) : ((n) << 10)))

/* GE data packets (3D 10, T): select word, then the block */
#define ODY_GE_SELECT(a)	(0x34008000 | ((a) & 0x3ff) | (((a) >> 10) << 23))
#define ODY_GE_MATRIX		0x9080bdc8	/* 16 words */
#define ODY_GE_VEC1DF		0x908091df	/* 4 words */
#define ODY_GE_SEL_COMB		0x000
#define ODY_GE_SEL_1DF		0x010
#define ODY_GE_SEL_MV		0x024
#define ODY_GE_SEL_NORM		0x034
#define ODY_GE_SEL_TEXMAT	0x014
/* count-0 control words: op in bits 31..24, address 9..0 and bit 23 (3D 10a, T) */
#define ODY_GE_CTL(op, a)	(((uint32_t)(op) << 24) | 0x8000 | ((a) & 0x3ff) | \
				 ((((a) >> 10) & 1) << 23))
#define ODY_GE_OP_PROGIDX	0x28	/* program list index */
#define ODY_GE_OP_PROG		0x60	/* program address of that index */
#define ODY_GE_OP_SECTION	0x29	/* entry / section */
#define ODY_GE_OP_ENTRY2	0x2a
#define ODY_GE_OP_ENTRY3	0x2c
#define ODY_GE_OP_VEC		0x31	/* vector parameters: light slots, texgen and clip planes */
#define ODY_GE_OP_COL		0x32	/* colours: light slots, scene ambient */
#define ODY_GE_OP_33		0x33
#define ODY_GE_OP_COLMAT	0x35	/* colour material mask */
#define ODY_GE_LIGHT		0x9080bda2	/* 16 words, light slot block */
#define ODY_GE_COLOUR		0x8e809015	/* 4 words */
#define ODY_GE_PLANE		0x908091bb	/* 4 words, texgen / clip plane */
#define ODY_GE_LMVEC		0x908091ea	/* 4 words, shininess vector */
#define ODY_GE_33DATA		0x90808800	/* 2 words */
#define ODY_GE_SEC_COLOURS	0x19a		/* section before light colour blocks */
#define ODY_GE_SEC_203		0x203
/* material attribute packets (3D 10, T): front ambient..emission, back */
#define ODY_MAT_FRONT(i)	(0xc680d02f + ((uint32_t)(i) << 24) + (i))
#define ODY_MAT_BACK(i)		(0xca80d035 + ((uint32_t)(i) << 24) + (i))
#define ODY_SHININESS_FRONT	0xd080c433
#define ODY_SHININESS_BACK	0xd080c439
#define ODY_NORMAL3F		0xc180cc19	/* lit vertex normal (gl-light, T) */
/* edge flag, no payload: 0x2000c02e | v << 24, v 0x10 FALSE, 0x0f TRUE (GE reference 2, S + T) */
#define ODY_EDGEFLAG(f)		((f) ? 0x2f00c02eu : 0x3000c02eu)

/* depth values of the clear rectangle and of the eye-linear depth scale (S) */
#define ODY_DEPTH_SCALE		8589901824.0	/* libGLcore .rodata 0xdaed080 */
#define ODY_DEPTH_MAX		0x1ffff800u	/* ctx+0x7a80 (S, 0xd96aaa0) */

#endif
