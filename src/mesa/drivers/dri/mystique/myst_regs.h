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
 * \file myst_regs.h
 * Drawing engine registers of the MGA-1064SG (Mystique) and MGA-2164W
 * (Millennium II), from the MGA-2164W specification and the texture unit
 * traced from the Matrox Win9x Direct3D HAL (tools/mystemu/NOTES.md).
 */

#ifndef MYST_REGS_H
#define MYST_REGS_H

#define MYST_DWGCTL		0x1c00
#	define MYST_OPCOD_TRAP			(4 << 0)
#	define MYST_OPCOD_TEXTURE_TRAP		(6 << 0)
#	define MYST_ATYPE_MASK			(7 << 4)
#	define MYST_ATYPE_RPL			(0 << 4)
#	define MYST_ATYPE_RSTR			(1 << 4)
#	define MYST_ATYPE_ZI			(3 << 4)	/* depth test and write */
#	define MYST_ATYPE_I			(7 << 4)	/* depth test, no write */
#	define MYST_ZMODE_NOZCMP		(0 << 8)
#	define MYST_ZMODE_ZE			(2 << 8)
#	define MYST_ZMODE_ZNE			(3 << 8)
#	define MYST_ZMODE_ZLT			(4 << 8)
#	define MYST_ZMODE_ZLTE			(5 << 8)
#	define MYST_ZMODE_ZGT			(6 << 8)
#	define MYST_ZMODE_ZGTE			(7 << 8)
#	define MYST_SOLID			(1 << 11)
#	define MYST_ARZERO			(1 << 12)	/* RECT: no edge slopes */
#	define MYST_SGNZERO			(1 << 13)
#	define MYST_SHFTZERO			(1 << 14)
#	define MYST_BOP_COPY			(0xc << 16)
#	define MYST_TRANS_SHIFT			20	/* 4x4 pattern, 0 opaque */
#	define MYST_TRANS_MASK			(0xf << 20)
#	define MYST_TRANSC			(1 << 30)	/* 2164W solid fills */
#define MYST_MACCESS		0x1c04
#	define MYST_MA_PW16			(1 << 0)
#	define MYST_MA_PW32			(2 << 0)
#	define MYST_MA_NODITHER			(1 << 30)
#	define MYST_MA_DIT555			(1u << 31)
#define MYST_FCOL		0x1c24
#define MYST_DMAPAD		0x1c54
#define MYST_SGN		0x1c58
#	define MYST_SGN_SDXL			(1 << 1)	/* left edge x decreases */
#	define MYST_SGN_SDXR			(1 << 5)	/* right edge x decreases */
#define MYST_LEN		0x1c5c
#define MYST_FXBNDRY		0x1c84	/* fxright << 16 | fxleft */
#define MYST_YDSTLEN		0x1c88	/* ydst << 16 | len */
#define MYST_AR0		0x1c60	/* left edge dY */
#define MYST_AR1		0x1c64	/* left edge error term */
#define MYST_AR2		0x1c68	/* left edge -|dX| */
#define MYST_AR4		0x1c70	/* right edge error term */
#define MYST_AR5		0x1c74	/* right edge -|dX| */
#define MYST_AR6		0x1c78	/* right edge dY */
#define MYST_YDST		0x1c90
#define MYST_FXLEFT		0x1ca8
#define MYST_FXRIGHT		0x1cac
/* Data ALU: Z 17.15 (16 bit Z << 15), colors 9.15 (8 bit color << 15) */
#define MYST_DR0		0x1cc0	/* z */
#define MYST_DR2		0x1cc8	/* dz/dx */
#define MYST_DR3		0x1ccc	/* dz/dy */
#define MYST_DR4		0x1cd0	/* red */
#define MYST_DR6		0x1cd8	/* dr/dx */
#define MYST_DR7		0x1cdc	/* dr/dy */
#define MYST_DR8		0x1ce0	/* green */
#define MYST_DR10		0x1ce8
#define MYST_DR11		0x1cec
#define MYST_DR12		0x1cf0	/* blue */
#define MYST_DR14		0x1cf8
#define MYST_DR15		0x1cfc
#define MYST_EXEC		0x0100	/* 1dxx alias starts the engine */

/* Texture mapping: s/q, t/q and q in 8.24, s and t normalized */
#define MYST_TMR0		0x2c00	/* ds/dx */
#define MYST_TMR1		0x2c04	/* ds/dy */
#define MYST_TMR2		0x2c08	/* dt/dx */
#define MYST_TMR3		0x2c0c	/* dt/dy */
#define MYST_TMR4		0x2c10	/* dq/dx */
#define MYST_TMR5		0x2c14	/* dq/dy */
#define MYST_TMR6		0x2c18	/* s */
#define MYST_TMR7		0x2c1c	/* t */
#define MYST_TMR8		0x2c20	/* q */
#define MYST_TEXWIDTH		0x2c28
#define MYST_TEXHEIGHT		0x2c2c
#	define MYST_TW_LOG2_SETUP		0x40	/* | log2 in the texture packet */
#	define MYST_TW_LOG2_TRAP		0x80	/* | log2 + 4 before each trapezoid */
#	define MYST_TW_RFW_SHIFT		9
#	define MYST_TW_MASK_SHIFT		18
#define MYST_TEXCTL		0x2c30
#	define MYST_TC_TW8			1	/* palettized */
#	define MYST_TC_TW15			2	/* ARGB1555 */
#	define MYST_TC_TW16			3	/* RGB565 */
#	define MYST_TC_TPITCH_SHIFT		16	/* log2(pitch) - 3 */
#	define MYST_TC_TAKEY			(1 << 25)
#	define MYST_TC_TAMASK			(1 << 26)	/* alpha key: */
#	define MYST_TC_STRANS			(1 << 30)	/* texel alpha 0 drops */
#	define MYST_TC_CLAMPV			(1 << 27)
#	define MYST_TC_CLAMPU			(1 << 28)
#	define MYST_TC_TMODULATE		(1 << 29)

/* Pseudo-DMA register index, see MGA_PKT_DRAW */
#define MYST_INDEX(reg)		((reg) >= 0x2c00 ? (((reg) - 0x2c00) >> 2) | 0x80 : \
				 ((reg) - 0x1c00) >> 2)
#define MYST_PAD_HEADER		0x15151515

#endif
